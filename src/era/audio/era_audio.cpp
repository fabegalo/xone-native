// SPDX-License-Identifier: BSD-3-Clause
#include <initguid.h>
#include "era_audio.h"
#include "era_xma.h"
#include "../memory/era_memory.h"
#include "../../platform/file_path.h"
#include "../../content/sha256.h"
#include "xboxone_native/era_loader.h"
#include <audioclient.h>
#include <xaudio2.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <vector>
#include <list>
#include <intrin.h>
#include <filesystem>
#include <deque>
#include <map>
#include <thread>
#include <condition_variable>
#include <chrono>
#include <cmath>
#include <wrl/wrappers/corewrappers.h>

namespace xboxone::era {
namespace {
using Microsoft::WRL::ComPtr;
constexpr ULONGLONG acp_attributes = 0xec810000ull;
constexpr HRESULT acp_already_created = HRESULT(0x8aca0001u), acp_not_created = HRESULT(0x8aca0002u);
using AudioAllocate = void* (WINAPI*)(SIZE_T, ULONGLONG);
using AudioFree = void (WINAPI*)(void*, ULONGLONG);
std::recursive_mutex acp_mutex;
bool acp_bound = false;
bool audio_diagnostics = false;
UINT acp_data_bytes = 0x4000000, acp_control_bytes = 0x114000; // Original singleton 180001a2c.
struct AudioBlock { UINT offset, span, used = 0, padding = 0; };
struct AcpHeap {
    void* memory = nullptr;
    UINT bytes = 0;
    bool pinned = false;
    std::list<AudioBlock> blocks;
    ~AcpHeap() {
        if (memory) {
            const auto release = reinterpret_cast<AudioFree>(resolve_kernelx({"kernelx.dll", "XMemFree"}));
            release(memory, acp_attributes);
            if (pinned) unpin_title_audio_memory(memory);
        }
    }
};
std::array<std::unique_ptr<AcpHeap>, 2> acp_heaps;

template<class T> bool audio_output(T* output, const T& value) {
    SIZE_T written = 0;
    return output && WriteProcessMemory(GetCurrentProcess(), output, &value, sizeof value, &written) && written == sizeof value;
}
HRESULT make_acp_heap(UINT bytes, std::unique_ptr<AcpHeap>& result) {
    auto heap = std::make_unique<AcpHeap>();
    heap->bytes = bytes;
    heap->blocks.push_back({0, bytes});
    const auto allocate = reinterpret_cast<AudioAllocate>(resolve_kernelx({"kernelx.dll", "XMemAlloc"}));
    heap->memory = allocate(bytes, acp_attributes);
    if (!heap->memory) return E_OUTOFMEMORY;
    const auto address = reinterpret_cast<ULONG_PTR>(heap->memory);
    if (!address || address > UINT32_MAX || bytes > UINT32_MAX - address || (address & 4095)) return E_INVALIDARG;
    const HRESULT hr = pin_title_audio_memory(heap->memory, bytes);
    if (FAILED(hr)) return hr;
    heap->pinned = true;
    result = std::move(heap);
    return S_OK;
}
HRESULT initialize_acp_heaps() { // Caller holds acp_mutex, including callbacks through XMem.
    if (!acp_bound) return E_NOTIMPL;
    if (acp_heaps[0]) return S_OK;
    const auto finish = [&](HRESULT hr) {
        if (audio_diagnostics) std::fprintf(stderr, "xone-era: ACP heap creation HRESULT 0x%08lX requested=0x%X/0x%X backing=%p/%p thread=%lu\n",
            hr, acp_data_bytes, acp_control_bytes, acp_heaps[0] ? acp_heaps[0]->memory : nullptr,
            acp_heaps[1] ? acp_heaps[1]->memory : nullptr, GetCurrentThreadId());
        return hr;
    };
    try {
        std::array<std::unique_ptr<AcpHeap>, 2> heaps;
        HRESULT hr = make_acp_heap((acp_data_bytes + 4095u) & ~4095u, heaps[0]);
        // The original adds 8 KiB to the control heap before page rounding.
        if (SUCCEEDED(hr)) hr = make_acp_heap((acp_control_bytes + 8192u + 4095u) & ~4095u, heaps[1]);
        if (FAILED(hr)) return finish(hr);
        acp_heaps = std::move(heaps);
        return finish(S_OK);
    } catch (const std::bad_alloc&) { return finish(E_OUTOFMEMORY); }
}
HRESULT WINAPI apu_create_heap(UINT data_bytes, UINT control_bytes) {
    std::lock_guard lock(acp_mutex);
    if (!data_bytes) return E_INVALIDARG;
    if (acp_heaps[0]) return acp_already_created;
    if (data_bytes > 0x1f400000u || control_bytes > 0x1f3fe000u) return E_INVALIDARG;
    acp_data_bytes = data_bytes;
    if (control_bytes) acp_control_bytes = control_bytes;
    return initialize_acp_heaps();
}
void free_audio_block(AcpHeap& heap, std::list<AudioBlock>::iterator block) {
    block->used = block->padding = 0;
    auto next = std::next(block);
    if (next != heap.blocks.end() && !next->used) { block->span += next->span; heap.blocks.erase(next); }
    if (block != heap.blocks.begin()) {
        auto previous = std::prev(block);
        if (!previous->used) { previous->span += block->span; heap.blocks.erase(block); }
    }
}
HRESULT WINAPI apu_alloc(void** output, UINT* apu_output, UINT bytes, UINT alignment, UINT type) {
    if (!audio_output(output, static_cast<void*>(nullptr)) || (apu_output && !audio_output(apu_output, UINT{0}))) return E_INVALIDARG;
    if (!bytes || !alignment || (alignment & 3) || (alignment & (alignment - 1)) || type < 1 || type > 2) return E_INVALIDARG;
    alignment = (std::max)(alignment, 256u);
    if (bytes > UINT_MAX - (alignment - 1)) return E_OUTOFMEMORY;
    bytes = (bytes + alignment - 1) & ~(alignment - 1);
    std::lock_guard lock(acp_mutex);
    const HRESULT initialized = initialize_acp_heaps();
    if (FAILED(initialized)) return initialized;
    auto& heap = *acp_heaps[type - 1];
    auto best = heap.blocks.end();
    UINT padding = 0;
    const auto base = reinterpret_cast<ULONG_PTR>(heap.memory);
    for (auto block = heap.blocks.begin(); block != heap.blocks.end(); ++block) {
        const UINT pad = (UINT{0} - UINT(base + block->offset)) & (alignment - 1);
        if (!block->used && pad <= block->span && bytes <= block->span - pad &&
            (best == heap.blocks.end() || block->span < best->span)) { best = block; padding = pad; }
    }
    if (best == heap.blocks.end()) return E_OUTOFMEMORY;
    const UINT span = padding + bytes;
    try {
        if (span < best->span) heap.blocks.insert(std::next(best), {best->offset + span, best->span - span});
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    best->span = span; best->used = bytes; best->padding = padding;
    void* address = reinterpret_cast<void*>(base + best->offset + padding);
    if (!audio_output(output, address) || (apu_output && !audio_output(apu_output, UINT(reinterpret_cast<ULONG_PTR>(address))))) {
        free_audio_block(heap, best);
        (void)audio_output(output, static_cast<void*>(nullptr));
        return E_INVALIDARG;
    }
    return S_OK;
}
void WINAPI apu_free(void* address) {
    std::lock_guard lock(acp_mutex);
    if (FAILED(initialize_acp_heaps())) return;
    for (auto& heap : acp_heaps) if (heap) {
        for (auto block = heap->blocks.begin(); block != heap->blocks.end(); ++block)
            if (block->used && reinterpret_cast<ULONG_PTR>(heap->memory) + block->offset + block->padding == reinterpret_cast<ULONG_PTR>(address)) {
                free_audio_block(*heap, block); return;
            }
    }
}
UINT WINAPI apu_map_virtual_address(const void* address) {
    std::lock_guard lock(acp_mutex);
    if (FAILED(initialize_acp_heaps())) return 0;
    const auto value = reinterpret_cast<ULONG_PTR>(address);
    for (auto& heap : acp_heaps) if (heap) for (const auto& block : heap->blocks) if (block.used) {
        const auto start = reinterpret_cast<ULONG_PTR>(heap->memory) + block.offset + block.padding;
        if (value >= start && value - start < block.used) return UINT(value);
    }
    return 0;
}
void* WINAPI apu_map_apu_address(UINT address) {
    auto* pointer = reinterpret_cast<void*>(ULONG_PTR(address));
    return apu_map_virtual_address(pointer) ? pointer : nullptr;
}
void* apu_span(UINT address,SIZE_T bytes) {
    for(const auto& heap:acp_heaps)if(heap)for(const auto& block:heap->blocks)if(block.used) {
        const auto start=reinterpret_cast<ULONG_PTR>(heap->memory)+block.offset+block.padding;
        if(address>=start && address-start<=block.used && bytes<=block.used-(address-start))return reinterpret_cast<void*>(ULONG_PTR(address));
    }
    return nullptr;
}
bool WINAPI apu_is_virtual_address_valid(const void* address, UINT alignment) {
    const UINT mapped = apu_map_virtual_address(address);
    if (!alignment) alignment = 1;
    return mapped && !(mapped & (alignment - 1));
}
HRESULT WINAPI apu_heap_get_state(std::array<UINT, 5>* output, UINT type) {
    std::lock_guard lock(acp_mutex);
    if (!output || type < 1 || type > 2) return E_INVALIDARG;
    if (!acp_heaps[0]) return acp_not_created;
    std::array<UINT, 5> state{}; // free, used, alignment waste, largest free block, allocation count.
    for (const auto& block : acp_heaps[type - 1]->blocks) {
        if (block.used) { state[1] += block.used; state[2] += block.span - block.used; ++state[4]; }
        else { state[0] += block.span; state[3] = (std::max)(state[3], block.span); }
    }
    return audio_output(output, state) ? S_OK : E_INVALIDARG;
}
// AcpHal 11295: 1800026f8/18000215c, six counts followed by CPU and APU arrays.
struct ShapeContexts {
    std::array<UINT, 6> counts{};
    std::array<void*, 6> cpu{};
    std::array<UINT, 6> apu{};
};
static_assert(sizeof(ShapeContexts) == 96 && offsetof(ShapeContexts, cpu) == 24 && offsetof(ShapeContexts, apu) == 72);
std::unique_ptr<ShapeContexts> shape_contexts;
UINT connected_acp_clients = 0;
void free_shape_contexts(ShapeContexts& contexts) {
    for (unsigned i = 0; i < 4; ++i) if (contexts.cpu[i]) apu_free(contexts.cpu[i]);
    // XMA (64 bytes) and PCM (32 bytes) share a single allocation, including PCM-only.
    if (contexts.cpu[4] || contexts.cpu[5]) apu_free(contexts.cpu[4] ? contexts.cpu[4] : contexts.cpu[5]);
}
HRESULT WINAPI allocate_shape_contexts(ShapeContexts* output) {
    std::lock_guard lock(acp_mutex);
    HRESULT hr = initialize_acp_heaps();
    if (FAILED(hr)) return hr;
    if (shape_contexts) {
        // Original error path 1800021ac also releases a previously allocated set.
        free_shape_contexts(*shape_contexts); shape_contexts.reset();
        return HRESULT(0x8ac80001u);
    }
    ShapeContexts input{};
    SIZE_T read = 0;
    if (!output || !ReadProcessMemory(GetCurrentProcess(), output, &input, sizeof input, &read) || read != sizeof input)
        return E_INVALIDARG;
    const auto& counts = input.counts;
    if (counts[0] > 4096 || counts[1] > 4096 || counts[2] > 4096 || counts[3] > 4096 ||
        counts[4] > 512 || counts[5] > 3584 || ((counts[0] || counts[5]) && counts[0] != counts[4] + counts[5]))
        return E_INVALIDARG;
    try {
        auto contexts = std::make_unique<ShapeContexts>();
        contexts->counts = counts;
        constexpr UINT strides[]{32, 160, 32, 16};
        constexpr UINT alignments[]{32, 16, 32, 16};
        for (unsigned i = 0; i < 4 && SUCCEEDED(hr); ++i) if (counts[i])
            hr = apu_alloc(&contexts->cpu[i], &contexts->apu[i], counts[i] * strides[i], alignments[i], 2);
        if (SUCCEEDED(hr) && (counts[4] || counts[5])) {
            void* shared = nullptr; UINT address = 0;
            hr = apu_alloc(&shared, &address, (counts[4] * 2 + counts[5]) * 32, 64, 2);
            if (SUCCEEDED(hr)) {
                if (counts[4]) { contexts->cpu[4] = shared; contexts->apu[4] = address; }
                if (counts[5]) {
                    contexts->cpu[5] = static_cast<char*>(shared) + counts[4] * 64;
                    // Original 18000215c publishes this encoded value, not the CPU byte displacement.
                    contexts->apu[5] = address + counts[4];
                }
            }
        }
        if (SUCCEEDED(hr) && !audio_output(output, *contexts)) hr = E_INVALIDARG;
        if (FAILED(hr)) { free_shape_contexts(*contexts); return hr; }
        // Execute REGISTER_CONTEXT_ARRAYS (0x80000002) by retaining the actual shared arrays.
        // No flowgraph is started and no DSP completion or notification is manufactured.
        shape_contexts = std::move(contexts);
        if (audio_diagnostics) std::fprintf(stderr, "xone-era: ACP SHAPE contexts registered counts=%u/%u/%u/%u/%u/%u control=%p thread=%lu\n",
            counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], acp_heaps[1]->memory, GetCurrentThreadId());
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
HRESULT WINAPI release_shape_contexts() {
    std::lock_guard lock(acp_mutex);
    const HRESULT hr = initialize_acp_heaps();
    if (FAILED(hr)) return hr;
    if (!shape_contexts) return HRESULT(0x8ac80002u);
    if (connected_acp_clients) return HRESULT(0x8ac80010u);
    free_shape_contexts(*shape_contexts); shape_contexts.reset();
    return S_OK;
}
struct ShapeGraph {
    std::vector<UINT64> entries;
    UINT address=0,notification=0;
    UINT64 sequence=0;
};
struct ShapeVoice {
    XmaDecoder decoder;
    std::vector<std::int16_t> pcm;
    SIZE_T cursor=0;
    UINT channels=0,discard=0;
    bool initialized=false,starved=false,reported=false;
    std::array<float,80> history{}; // Forty frames per channel, reference 140551040.
};
struct AcpClient {
    const void* const* vtable = nullptr;
    std::array<void*, 3> queues{}; // Command packets, pending list, message packets.
    UINT command_count = 0, message_count = 0, message_mask = 0;
    UINT message_read = 0;
    bool connected = false;
    std::deque<ShapeGraph> graphs;
    std::map<UINT,ShapeVoice> voices;
    std::array<UINT64,512> disabled_after{};
    UINT64 sequence=0;
    UINT audio_frame=0;
    HRESULT processing_error=S_OK;
    ~AcpClient() { for (void* queue : queues) if (queue) apu_free(queue); }
};
std::list<std::unique_ptr<AcpClient>> acp_clients;
std::condition_variable_any acp_ready;
struct AcpWorker {
    std::thread thread;
    bool stopping=false;
    void stop() {
        {std::lock_guard lock(acp_mutex);stopping=true;acp_ready.notify_all();}
        if(thread.joinable())thread.join();
    }
    ~AcpWorker(){stop();}
} acp_worker;
UINT WINAPI acp_message_count(AcpClient* self);
void post_acp_message(AcpClient* self,const std::array<UINT,6>& message) {
    if(!(self->message_mask&message[0]))return;
    auto* packet=static_cast<char*>(self->queues[2])+((self->message_read+acp_message_count(self))%self->message_count)*256;
    std::memcpy(packet+4,message.data(),sizeof message);*reinterpret_cast<UINT*>(packet)=1;
}
UINT* shape_context(UINT type,UINT index,UINT stride) {
    if(!shape_contexts || index>=shape_contexts->counts[type] || !shape_contexts->cpu[type])return nullptr;
    return static_cast<UINT*>(apu_span(UINT(reinterpret_cast<ULONG_PTR>(shape_contexts->cpu[type]))+index*stride,stride));
}
HRESULT unsupported_shape(const char* profile,UINT a=0,UINT b=0,UINT c=0) {
    if(audio_diagnostics)std::fprintf(stderr,"xone-era: unsupported SHAPE %s: %08X %08X %08X\n",profile,a,b,c);
    return E_NOTIMPL;
}
const auto& src_filter() {
    // Reference 1405ee6f0: independently generated 20-tap Kaiser/sinc coefficients,
    // 272 fractional phases, cutoff 0.85, radius eight, beta six. No binary table copied.
    static const auto table=[] {
        std::array<std::array<float,20>,273> result{};
        const auto bessel=[](double x) {
            double sum=1,term=1;
            for(unsigned k=1;k<=31;++k){const double q=x/(2*k);term=k<=24 ? q*q*term:term*q*q;sum+=term;}
            return sum;
        };
        const double denominator=bessel(6);
        for(int phase=0;phase<=272;++phase)for(int tap=0;tap<20;++tap) {
            const int distance=std::abs(2448+phase-tap*272);
            if(distance>=2560)continue;
            const double x=distance*8./2560.,angle=x*3.141592653589793;
            result[phase][tap]=float(bessel(6*std::sqrt(1-x*x/64))*(x ? std::sin(angle)/angle:1)/denominator);
        }
        return result;
    }();
    return table;
}
void resample_shape(const float* samples,UINT channels,UINT fraction,UINT rate,float* left,float* right) {
    // Reference 1405ee970/1405ef060: interpolate neighboring coefficient phases;
    // the input pointer includes valid history before it and the checked lookahead after it.
    if(rate>0x40000) {
        // Reference 1405eeb50: scale the kernel before decimation, accumulating source
        // frames in order. Rational phase advancement avoids drift between coefficients.
        const auto& table=src_filter();
        const UINT width=UINT(std::ceil(8./((262144./rate)*.85)));
        const UINT initial=(width-1)*0x40000+fraction,steps=(initial+rate-1)/rate;
        const UINT numerator=(steps*rate-initial)*272;
        UINT phase=numerator/rate,remainder=numerator%rate;
        const UINT advance=0x4400000/rate,advance_remainder=0x4400000%rate;
        int first_output=-9-int(steps);
        const int end=int(((fraction+rate*127)>>18)+1+width);
        std::array<float,128> normalization{};
        std::fill_n(left,128,0.f);if(right)std::fill_n(right,128,0.f);
        const float fraction_scale=1.f/float(rate);
        for(int input=1-int(width);input<end;++input) {
            const float blend=float(remainder)*fraction_scale;
            const auto& a=table[phase];const auto& b=table[phase+1];
            for(int tap=0;tap<20;++tap) {
                const int output=first_output+tap;if(output<0 || output>=128)continue;
                const float weight=(b[tap]-a[tap])*blend+a[tap];
                normalization[output]+=weight;
                left[output]+=weight*samples[std::ptrdiff_t(input)*channels];
                if(right)right[output]+=weight*samples[std::ptrdiff_t(input)*channels+1];
            }
            phase+=advance;remainder+=advance_remainder;
            if(remainder>=rate){remainder-=rate;++phase;}
            if(phase>=272){phase-=272;++first_output;}
        }
        for(UINT i=0;i<128;++i){left[i]/=normalization[i];if(right)right[i]/=normalization[i];}
        return;
    }
    for(UINT frame=0;frame<128;++frame) {
        const UINT position=fraction+frame*rate,base=position>>18;
        if(rate==0x40000 && !fraction) {
            left[frame]=samples[SIZE_T(base)*channels];
            if(right)right[frame]=samples[SIZE_T(base)*channels+1];
            continue;
        }
        const auto& table=src_filter();
        const UINT phase=(position&0x3ffff)*272;
        const auto& a=table[phase>>18];const auto& b=table[(phase>>18)+1];
        const float blend=(phase&0x3ffff)*(1.f/262144.f);
        float weights[4]{},l[4]{},r[4]{};
        for(int tap=0;tap<20;++tap) {
            const float weight=(b[tap]-a[tap])*blend+a[tap];const UINT lane=tap&3;
            const auto* input=samples+(std::ptrdiff_t(base)+tap-9)*channels;
            weights[lane]+=weight;l[lane]+=weight*input[0];
            if(right)r[lane]+=weight*input[1];
        }
        const float normalization=((weights[2]+weights[0])+weights[3])+weights[1];
        // Preserve the reference's lane reduction order for each channel profile.
        left[frame]=(channels==1 ? ((l[2]+l[0])+l[3])+l[1]:((l[3]+l[1])+l[2])+l[0])/normalization;
        if(right)right[frame]=(((r[3]+r[1])+r[2])+r[0])/normalization;
    }
}
HRESULT fill_xma_ring(ShapeVoice& voice,UINT* xma,UINT needed) {
    const UINT blocks=(xma[0]>>22)&31;
    if(!blocks || (xma[0]>>27)>=blocks || (xma[9]&31)>=blocks)return E_INVALIDARG;
    auto* output=static_cast<std::int16_t*>(apu_span(xma[7],SIZE_T(blocks)*256));if(!output)return E_INVALIDARG;
    unsigned packets=0;
    for(;;) {
        UINT write=xma[0]>>27,read=xma[9]&31;
        const UINT available=write==read ? (xma[1]&0x80000000u ? 0:blocks):(write+blocks-read)%blocks;
        if(available>=needed || available==blocks)return S_OK;
        if(voice.pcm.size()-voice.cursor<128) {
            if(packets++==32)return S_FALSE; // Bound one worker turn; decoding resumes without completing the graph.
            UINT input=xma[4]>>31;
            if(!(xma[0]&(1u<<(20+input)))) {
                input^=1;
                if(!(xma[0]&(1u<<(20+input))))return S_OK; // Actual starvation: no published input.
                xma[4]=(xma[4]&0x7fffffffu)|(input<<31);xma[2]=(xma[2]&0xfc000000u)|32;
            }
            const UINT index=(xma[2]&0x3ffffffu)>>14;
            if(index>=(xma[input]&4095) || (voice.initialized && (xma[2]&0x3fff)!=32))return unsupported_shape("XMA packet position",xma[2],xma[input],input);
            const auto* input_data=static_cast<const BYTE*>(apu_span(xma[5+input],SIZE_T(xma[input]&4095)*2048));if(!input_data)return E_INVALIDARG;
            const auto* data=input_data+SIZE_T(index)*2048;
            if(!voice.initialized) {
                if((xma[0]>>12)&255)return unsupported_shape("XMA loop",xma[0]);
                UINT skipped_frames=0;
                const auto seek=xma_seek_frames(std::span(data,2048),xma[2]&0x3fff,skipped_frames);if(FAILED(seek))return seek;
                constexpr UINT rates[]{24000,32000,44100,48000};
                voice.channels=((xma[1]>>29)&1)+1;
                const auto hr=voice.decoder.initialize(voice.channels,rates[(xma[1]>>27)&3]);if(FAILED(hr))return hr;
                voice.discard=(((xma[1]>>24)&7)+skipped_frames*4)*128;voice.initialized=true;
                xma[2]=(xma[2]&0xffffc000u)|32;
            }
            std::vector<std::int16_t> decoded;
            const auto hr=voice.decoder.decode(std::span(data,2048),decoded);if(FAILED(hr))return hr;
            if(audio_diagnostics && !voice.reported && !decoded.empty()) {
                int peak=0;for(auto sample:decoded)peak=(std::max)(peak,std::abs(int(sample)));
                std::fprintf(stderr,"xone-era: ACP XMA2 decoded channels=%u samples=%zu peak_s16=%d\n",voice.channels,decoded.size(),peak);
                voice.reported=true;
            }
            const SIZE_T skip=(std::min)(SIZE_T(voice.discard),decoded.size()/voice.channels);
            voice.discard-=UINT(skip);
            if(voice.cursor){voice.pcm.erase(voice.pcm.begin(),voice.pcm.begin()+voice.cursor);voice.cursor=0;}
            voice.pcm.insert(voice.pcm.end(),decoded.begin()+skip*voice.channels,decoded.end());
            UINT next=index+1;
            if(next==(xma[input]&4095)){xma[0]&=~(1u<<(20+input));xma[4]^=0x80000000u;next=0;}
            xma[2]=(xma[2]&0xfc000000u)|(next<<14)|32;
            if(!voice.discard)xma[1]&=0xf8ffffffu;
            continue;
        }
        std::memcpy(output+SIZE_T(write)*128,voice.pcm.data()+voice.cursor,256);voice.cursor+=128;
        write=(write+1)%blocks;xma[0]=(xma[0]&0x7ffffffu)|(write<<27);
        if(write==read)xma[1]&=0x7fffffffu;
    }
}
// Reference 140552390: allocate 128-float mix buffers, SRC, planar DMA, then publish completion.
HRESULT process_shape_graph(AcpClient* self,const ShapeGraph& graph) try {
    struct Mix {UINT id;std::array<float,128> samples{};};
    struct Source {UINT index;UINT* src;UINT* xma;UINT left,right,rate,fraction,required,consumed;};
    struct Dma {UINT index;UINT* words;float* ring;UINT mix;};
    std::vector<Mix> mixes;std::vector<Source> sources;std::vector<Dma> outputs;
    mixes.reserve(graph.entries.size());sources.reserve(graph.entries.size());outputs.reserve(graph.entries.size());
    const auto find_mix=[&](UINT id)->Mix* {for(auto& mix:mixes)if(mix.id==id)return &mix;return nullptr;};
    UINT messages=(self->message_mask&2)!=0;
    for(auto entry:graph.entries) {
        if(entry&0xe0)return unsupported_shape("instruction flags",UINT(entry),UINT(entry>>32));
        const UINT op=UINT(entry)&31;
        if(op==1) {
            const UINT id=UINT(entry>>33)&8191;
            if((UINT(entry)&0x7fe000)!=0x2000 || ((entry>>23)&1023)!=1 || ((entry>>46)&7) || find_mix(id))return E_INVALIDARG;
            mixes.push_back({id,{}});
        } else if(op==2) {
            const UINT index=UINT(entry>>13)&4095,left=UINT(entry>>25)&8191,right=UINT(entry>>38)&8191;
            if(index>=512 || !find_mix(left))return E_INVALIDARG;
            if(self->disabled_after[index]>graph.sequence)continue;
            auto* src=shape_context(0,index,32);auto* xma=shape_context(4,index,64);
            if(!src || !xma)return E_INVALIDARG;
            if(((xma[1]>>29)&1) && !find_mix(right))return E_INVALIDARG;
            const UINT rate=src[1]&0x1fffff,fraction=src[3]&0x3ffff;
            const UINT width=rate ? UINT(std::ceil(8./((std::min)(1.,262144./rate)*.85))):0;
            if(!rate || width>40 || (src[4]&0x1fffff)!=rate ||
               (src[1]&0xc00000)!=0x400000 || ((src[0]>>21)&3))return unsupported_shape("SRC rate/state/position",src[1],src[3],src[4]);
            for(const auto& source:sources)if(source.index==index)return E_NOTIMPL;
            const UINT consumed=(fraction+128*rate)>>18;
            const UINT required=rate==0x40000 && !fraction ? consumed:(std::max)(consumed,((fraction+127*rate)>>18)+width+1);
            if(required>580)return E_INVALIDARG;
            sources.push_back({index,src,xma,left,right,rate,fraction,required,consumed});messages+=(self->message_mask&4)!=0;
        } else if(op==16) {
            if(entry&(UINT64{1}<<13))return E_NOTIMPL;
            const UINT index=UINT(entry>>27)&4095,mix=UINT(entry>>14)&8191;
            auto* dma=shape_context(3,index,16);if(!dma || !find_mix(mix))return E_INVALIDARG;
            if((dma[3]&~31u)!=0x100)return unsupported_shape("DMA format",dma[3]);
            const UINT blocks=(dma[3]&31)+1;
            if((dma[1]&31)>=blocks || ((dma[1]>>8)&31)>=blocks)return E_INVALIDARG;
            auto* ring=static_cast<float*>(apu_span(dma[2],SIZE_T(blocks)*512));if(!ring)return E_INVALIDARG;
            for(const auto& output:outputs)if(output.index==index)return E_NOTIMPL;
            outputs.push_back({index,dma,ring,mix});
        } else return unsupported_shape("opcode",op,UINT(entry),UINT(entry>>32));
    }
    if(outputs.empty())return E_INVALIDARG;
    if(messages>self->message_count)return E_INVALIDARG;
    if(messages>self->message_count-acp_message_count(self))return S_FALSE;
    for(const auto& dma:outputs)if(dma.words[1]&0x10000)return S_FALSE;
    auto* notification=graph.notification ? static_cast<UINT*>(apu_span(graph.notification,4)):nullptr;
    if(graph.notification && (!notification || (graph.notification&3)))return E_INVALIDARG;
    // Validate every source before DMA publication. Decoded bytes/positions survive retry, as in the reference.
    for(auto& source:sources) {
        auto [it,created]=self->voices.try_emplace(source.index);auto& voice=it->second;
        if(created && (source.src[2] || source.fraction))return unsupported_shape("SRC resume without voice",source.src[2],source.fraction);
        const UINT channels=((source.xma[1]>>29)&1)+1,block_frames=128/channels;
        const UINT position=(source.src[3]>>18)&127,blocks=(source.xma[0]>>22)&31;
        if(position>=block_frames || !blocks)return E_INVALIDARG;
        const UINT needed=(position+source.required+block_frames-1)/block_frames;
        const auto hr=fill_xma_ring(voice,source.xma,needed);if(hr!=S_OK)return hr;
    }
    // A pending decoder must not consume earlier sources twice on the next worker turn.
    for(auto& source:sources) {
        auto& voice=self->voices[source.index];
        const UINT channels=((source.xma[1]>>29)&1)+1,block_frames=128/channels;
        const UINT position=(source.src[3]>>18)&127,blocks=(source.xma[0]>>22)&31;
        const UINT needed=(position+source.required+block_frames-1)/block_frames;
        const UINT write=source.xma[0]>>27,read=source.xma[9]&31;
        const UINT available=write==read ? (source.xma[1]&0x80000000u ? 0:blocks):(write+blocks-read)%blocks;
        const bool starved=available<needed;
        if(starved) {
            if(!voice.starved)post_acp_message(self,{4,0,source.index,graph.address,0,0});
            voice.starved=true;continue;
        }
        voice.starved=false;
        const auto* samples=static_cast<const std::int16_t*>(apu_span(source.xma[7],SIZE_T(blocks)*256));if(!samples)return E_INVALIDARG;
        std::array<float,80+580*2> input{};
        std::copy_n(voice.history.data(),40*channels,input.data());
        for(UINT i=0;i<source.required;++i) {
            const UINT frame=position+i,block=(read+frame/block_frames)%blocks,offset=frame%block_frames;
            for(UINT channel=0;channel<channels;++channel)input[(40+i)*channels+channel]=samples[SIZE_T(block)*128+offset*channels+channel]*(1.f/32768.f);
        }
        std::array<float,128> left{},right{};
        resample_shape(input.data()+40*channels,channels,source.fraction,source.rate,left.data(),channels==2 ? right.data():nullptr);
        // The reference publishes planar channels in order, including aliased destinations.
        find_mix(source.left)->samples=left;
        if(channels==2)find_mix(source.right)->samples=right;
        std::copy_n(input.data()+source.consumed*channels,40*channels,voice.history.data());
        const UINT consumed=(position+source.consumed)/block_frames;
        if(consumed){source.xma[9]=(source.xma[9]&~31u)|((read+consumed)%blocks);source.xma[1]|=0x80000000u;}
        source.src[0]=(source.src[0]&~0x1fffffu)|(self->audio_frame&0x1fffff);
        source.src[2]+=source.consumed;
        source.src[3]=(source.src[3]&0xfe000000u)|(((position+source.consumed)%block_frames)<<18)|((source.fraction+128*source.rate)&0x3ffff);
    }
    for(const auto& dma:outputs) {
        const UINT write=(dma.words[1]>>8)&31,blocks=(dma.words[3]&31)+1,next=(write+1)%blocks;
        std::memcpy(dma.ring+SIZE_T(write)*128,find_mix(dma.mix)->samples.data(),512);
        dma.words[0]=(dma.words[0]&~0x1fffffu)|(self->audio_frame&0x1fffff);
        MemoryBarrier();
        dma.words[1]=(dma.words[1]&0xfffee0ffu)|(next<<8)|(next==(dma.words[1]&31) ? 0x10000u:0);
    }
    if(notification)InterlockedExchange(reinterpret_cast<volatile LONG*>(notification),1);
    post_acp_message(self,{2,0,graph.address,0,0,0});++self->audio_frame;
    return S_OK;
} catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
void run_acp_worker() {
    std::unique_lock lock(acp_mutex);
    while(!acp_worker.stopping) {
        for(auto& client:acp_clients)if(client->connected && SUCCEEDED(client->processing_error) && !client->graphs.empty()) {
            const auto result=process_shape_graph(client.get(),client->graphs.front());
            if(result==S_OK)client->graphs.pop_front();
            else if(FAILED(result)) {
                client->processing_error=result;
                std::fprintf(stderr,"xone-era: ACP graph processing failed 0x%08lX graph=0x%X; no graph completion published\n",result,client->graphs.front().address);
                if(stop_on_missing_service())ExitProcess(125);
            }
        }
        acp_ready.wait_for(lock,std::chrono::milliseconds(1));
    }
}
HRESULT WINAPI acp_disconnect(AcpClient* self) {
    std::lock_guard lock(acp_mutex);
    if (!self->connected) return HRESULT(0x8ac8000au);
    self->connected = false; self->message_mask = 0; --connected_acp_clients;
    self->graphs.clear();self->voices.clear();
    return S_OK;
}
HRESULT WINAPI acp_connect(AcpClient* self, UINT commands, UINT messages) {
    std::lock_guard lock(acp_mutex);
    if (self->connected) return HRESULT(0x8ac80009u);
    if (!commands || commands > UINT_MAX / 256 || messages > UINT_MAX / 256) return E_INVALIDARG;
    if (connected_acp_clients == 4) return HRESULT(0x8000ffffu);
    const HRESULT initialized = initialize_acp_heaps();
    if (FAILED(initialized)) return initialized;
    // Original 1800010ec: three XMem-backed allocations, all in the data heap.
    AcpClient pending;
    HRESULT hr = S_OK;
    if (self->command_count != commands) {
        hr = apu_alloc(&pending.queues[0], nullptr, commands * 256, 256, 1);
        if (SUCCEEDED(hr)) hr = apu_alloc(&pending.queues[1], nullptr, commands * 12, 256, 1);
    }
    if (SUCCEEDED(hr) && messages && self->message_count != messages)
        hr = apu_alloc(&pending.queues[2], nullptr, messages * 256, 256, 1);
    if (FAILED(hr)) return hr;
    for (unsigned i = 0; i < 3; ++i) if (pending.queues[i] || (i == 2 && !messages)) {
        if (self->queues[i]) apu_free(self->queues[i]);
        self->queues[i] = pending.queues[i]; pending.queues[i] = nullptr;
    }
    std::memset(self->queues[0], 0, commands * 256);
    std::memset(self->queues[1], 0, commands * 12);
    if (messages) std::memset(self->queues[2], 0, messages * 256);
    self->command_count = commands; self->message_count = messages;
    self->message_mask = 0; self->message_read = 0; self->connected = true; ++connected_acp_clients;
    self->processing_error=S_OK;self->sequence=0;self->audio_frame=0;self->disabled_after.fill(0);
    if (audio_diagnostics) std::fprintf(stderr, "xone-era: ACP client connected commands=%u messages=%u thread=%lu\n", commands, messages, GetCurrentThreadId());
    return S_OK;
}
UINT WINAPI acp_message_count(AcpClient* self);
HRESULT WINAPI acp_submit(AcpClient* self, UINT command, UINT64 id, UINT frame, const void* parameters, UINT notification) {
    std::lock_guard lock(acp_mutex);
    if (!self->connected) return HRESULT(0x8000000eu);
    if (!command || command > 27 || (!parameters && command != 4)) return E_INVALIDARG;
    if(FAILED(self->processing_error))return self->processing_error;
    if(command==19 && frame==UINT_MAX) {
        // Reference 140551ef0: index, input, packets/update flag, address update flag/address.
        std::array<UINT,6> input{};SIZE_T read=0;
        if(!ReadProcessMemory(GetCurrentProcess(),parameters,input.data(),sizeof input,&read) || read!=sizeof input)return E_INVALIDARG;
        auto* xma=shape_context(4,input[0],64);
        if(!xma || input[1]>1 || input[2]>4095 || input[3]>1 || input[4]>1)return E_INVALIDARG;
        const UINT slot=input[1],flag=1u<<(20+slot);
        if(xma[0]&flag)return E_INVALIDARG;
        const UINT packets=input[3] ? input[2]:xma[slot]&4095;
        const UINT address=input[4] ? input[5]:xma[5+slot];
        if(!packets || !apu_span(address,SIZE_T(packets)*2048))return E_INVALIDARG;
        auto* word=notification ? static_cast<UINT*>(apu_span(notification,4)):nullptr;
        if(notification && ((notification&3) || !word))return E_INVALIDARG;
        if(id && (self->message_mask&0x10) && acp_message_count(self)==self->message_count)return HRESULT(0x8ac80003u);
        if(input[3])xma[slot]=(xma[slot]&0xfffff000u)|packets;
        if(input[4])xma[5+slot]=address;
        MemoryBarrier();xma[0]|=flag;++self->sequence;
        if(word)InterlockedExchange(reinterpret_cast<volatile LONG*>(word),1);
        if(id)post_acp_message(self,{0x10,0,command,UINT(id),UINT(id>>32),self->audio_frame});
        acp_ready.notify_all();return S_OK;
    }
    if(command==16 && frame==UINT_MAX) {
        // Reference 140551ef0/140550bb0: consume only produced planar DMA blocks.
        std::array<UINT,2> input{};SIZE_T read=0;
        if(!ReadProcessMemory(GetCurrentProcess(),parameters,input.data(),sizeof input,&read) || read!=sizeof input)return E_INVALIDARG;
        auto* dma=shape_context(3,input[0],16);if(!dma)return E_INVALIDARG;
        const UINT blocks=(dma[3]&31)+1,head=dma[1]&31,tail=(dma[1]>>8)&31;
        if(head>=blocks || tail>=blocks)return E_INVALIDARG;
        const UINT available=(dma[1]&0x10000) ? blocks:(tail+blocks-head)%blocks;
        if(!input[1] || input[1]>available)return E_INVALIDARG;
        auto* word=notification ? static_cast<UINT*>(apu_span(notification,4)):nullptr;
        if(notification && ((notification&3) || !word))return E_INVALIDARG;
        if(id && (self->message_mask&0x10) && acp_message_count(self)==self->message_count)return HRESULT(0x8ac80003u);
        dma[1]=(dma[1]&0xfffeffe0u)|((head+input[1])%blocks);
        ++self->sequence;
        if(word)InterlockedExchange(reinterpret_cast<volatile LONG*>(word),1);
        if(id)post_acp_message(self,{0x10,0,command,UINT(id),UINT(id>>32),self->audio_frame});
        acp_ready.notify_all();return S_OK;
    }
    if(command==1 && frame==UINT_MAX) try {
        std::array<UINT,4> input{};SIZE_T read=0;
        if(!ReadProcessMemory(GetCurrentProcess(),parameters,input.data(),sizeof input,&read) || read!=sizeof input || !input[0] || input[0]>0x600)return E_INVALIDARG;
        if(input[2] || input[3])return E_NOTIMPL;
        const auto* entries=static_cast<const UINT64*>(apu_span(input[1],SIZE_T(input[0])*8));if(!entries)return E_INVALIDARG;
        if(notification && ((notification&3) || !apu_span(notification,4)))return E_INVALIDARG;
        if(self->graphs.size()>=self->command_count || (id && (self->message_mask&0x10) && acp_message_count(self)==self->message_count))return HRESULT(0x8ac80003u);
        ShapeGraph graph;graph.entries.resize(input[0]);std::memcpy(graph.entries.data(),entries,SIZE_T(input[0])*8);
        graph.address=input[1];graph.notification=notification;graph.sequence=self->sequence+1;
        if(!acp_worker.thread.joinable()) {acp_worker.stopping=false;acp_worker.thread=std::thread(run_acp_worker);}
        self->graphs.push_back(std::move(graph));++self->sequence;
        if(id)post_acp_message(self,{0x10,0,1,UINT(id),UINT(id>>32),self->audio_frame});
        acp_ready.notify_all();return S_OK;
    } catch(const std::bad_alloc&){return E_OUTOFMEMORY;}catch(const std::system_error&){return E_OUTOFMEMORY;}
    if ((command == 2 || command == 3) && !notification && frame == UINT_MAX) {
        UINT mask = 0; SIZE_T read = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), parameters, &mask, sizeof mask, &read) || read != sizeof mask) return E_INVALIDARG;
        // The subscription changes real client state; it does not emit any audio/DSP event.
        if (command == 2) self->message_mask |= mask; else self->message_mask &= ~mask;
        if (audio_diagnostics) std::fprintf(stderr, "xone-era: ACP notification mask=0x%X command=%u id=0x%llX frame=0x%X\n", self->message_mask, command, id, frame);
        return S_OK;
    }
    if ((command == 7 || command == 8) && frame == UINT_MAX) {
        // Reference 1401747e0/1401746f0: DISABLE_XMA_CONTEXT(S) stops and forgets each context's decoder.
        const UINT xma = shape_contexts ? (std::min)(shape_contexts->counts[4], 512u) : 0;
        std::array<UINT, 16> selected{}; SIZE_T read = 0;
        const SIZE_T bytes = command == 7 ? sizeof(UINT) : sizeof selected;
        if (!ReadProcessMemory(GetCurrentProcess(), parameters, selected.data(), bytes, &read) || read != bytes) return E_INVALIDARG;
        if (command == 7) {
            if (selected[0] >= xma) return E_INVALIDARG;
        } else for (UINT index = xma; index < 512; ++index)
            if (selected[index / 32] >> (index % 32) & 1) return E_INVALIDARG;
        // Completion (reference 140175440/140175280): the notification word becomes 1 and, when the
        // client subscribed to type 0x10, a {0x10, 0, command, id, frame} message is queued.
        UINT* word = nullptr;
        if (notification) {
            if (notification & 3) return E_INVALIDARG;
            word = static_cast<UINT*>(apu_map_apu_address(notification));
            if (!word) return E_INVALIDARG;
        }
        char* packet = nullptr;
        if (id && (self->message_mask & 0x10) && self->message_count) {
            const UINT pending = acp_message_count(self);
            if (pending == self->message_count) return HRESULT(0x8ac80003u);
            packet = static_cast<char*>(self->queues[2]) + ((self->message_read + pending) % self->message_count) * 256;
        }
        if (word) *word = 1;
        ++self->sequence;
        for(UINT index=0;index<xma;++index)if(command==7 ? index==selected[0] : ((selected[index/32]>>(index%32))&1)!=0) {
            self->voices.erase(index);self->disabled_after[index]=self->sequence;
        }
        if (packet) {
            const std::array<UINT, 6> message{0x10, 0, command, UINT(id), UINT(id >> 32), self->audio_frame};
            std::memcpy(packet + 4, message.data(), sizeof message);
            *reinterpret_cast<UINT*>(packet) = 1;
        }
        return S_OK;
    }
    if (audio_diagnostics) {
        const auto caller = reinterpret_cast<ULONG_PTR>(_ReturnAddress());
        MEMORY_BASIC_INFORMATION region{}; VirtualQuery(reinterpret_cast<void*>(caller), &region, sizeof region);
        std::fprintf(stderr, "xone-era: untranslated ACP command=%u id=0x%llX frame=0x%X notification=0x%X caller+0x%llX parameters=%p; HRESULT 0x80004001\n",
            command, id, frame, notification, caller - reinterpret_cast<ULONG_PTR>(region.AllocationBase), parameters);
        std::array<UINT, 4> words{}; SIZE_T read = 0;
        if (parameters && ReadProcessMemory(GetCurrentProcess(), parameters, words.data(), sizeof words, &read) && read == sizeof words)
            std::fprintf(stderr, "xone-era: ACP parameter prefix %08X %08X %08X %08X\n", words[0], words[1], words[2], words[3]);
        // Flowgraph (reference 140551ef0): entry count, then the APU address of 8-byte entries.
        if (command == 1 && words[0] && words[0] <= 0x600)
            if (const auto* entries = static_cast<const UINT64*>(apu_span(words[1],SIZE_T(words[0])*8)))
                for (UINT i = 0; i < (std::min)(words[0], 16u); ++i) {
                    const auto entry=entries[i];
                    std::fprintf(stderr,"xone-era: ACP graph entry %u %016llX\n",i,entry);
                    if(!shape_contexts)continue;
                    const UINT op=UINT(entry)&31,index=UINT(entry>>(op==2 ? 13:27))&4095;
                    const auto dump=[&](UINT type,UINT stride) {
                        if(index>=shape_contexts->counts[type] || !shape_contexts->cpu[type])return;
                        const auto* data=reinterpret_cast<const UINT*>(static_cast<const BYTE*>(shape_contexts->cpu[type])+SIZE_T(index)*stride);
                        std::fprintf(stderr,"xone-era: ACP context type=%u index=%u",type,index);
                        for(UINT word=0;word<stride/4;++word)std::fprintf(stderr," %08X",data[word]);
                        std::fputc('\n',stderr);
                    };
                    if(op==2){dump(0,32);dump(4,64);}else if(op==16)dump(3,16);
                }
    }
    return E_NOTIMPL;
}
bool WINAPI acp_get_message(AcpClient* self, void* output) {
    std::lock_guard lock(acp_mutex);
    if (!self->message_count || !output) return false;
    auto* packet = static_cast<char*>(self->queues[2]) + self->message_read * 256;
    if (!*reinterpret_cast<UINT*>(packet)) return false;
    std::array<UINT, 6> message{}; std::memcpy(message.data(), packet + 4, sizeof message);
    if (!audio_output(static_cast<std::array<UINT, 6>*>(output), message)) return false;
    *reinterpret_cast<UINT*>(packet) = 0;
    self->message_read = (self->message_read + 1) % self->message_count;
    acp_ready.notify_all();
    return true;
}
UINT WINAPI acp_message_count(AcpClient* self) {
    std::lock_guard lock(acp_mutex);
    UINT count = 0;
    while (count < self->message_count && *reinterpret_cast<UINT*>(static_cast<char*>(self->queues[2]) +
        ((self->message_read + count) % self->message_count) * 256)) ++count;
    return count;
}
std::atomic<DWORD_PTR> wasapi_affinity{0};
DWORD_PTR WINAPI set_wasapi_affinity(DWORD_PTR mask) {
    // Original 1800081f0 targets MMDevAPI's own workers, never the calling title thread. Reference 1400c4510
    // accepts masks within the six title cores, records the mask and returns the previous one (the full set at first).
    // Desktop shared-mode WASAPI mixes in audiodg, so this process has no MMDevAPI workers for the mask to move.
    constexpr DWORD_PTR title_cores = 0x3f;
    if (mask & ~title_cores) {
        if (audio_diagnostics) std::fprintf(stderr, "xone-era: WASAPI worker affinity mask=0x%llX outside title cores\n", UINT64(mask));
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    const DWORD_PTR previous = wasapi_affinity.exchange(mask);
    return previous ? previous : title_cores;
}
HRESULT WINAPI acp_reserved() { return HRESULT(0x8ac80f0eu); } // Original slots 6-9, 18000184c.
void WINAPI acp_release(AcpClient* self) {
    std::lock_guard lock(acp_mutex);
    if (self->connected) (void)acp_disconnect(self);
    for (auto it = acp_clients.begin(); it != acp_clients.end(); ++it)
        if (it->get() == self) { acp_clients.erase(it); return; }
}
HRESULT WINAPI acp_create(AcpClient** output) {
    std::lock_guard lock(acp_mutex);
    if (!acp_bound) return E_NOTIMPL;
    if (!output) return E_INVALIDARG;
    static const void* const table[]{reinterpret_cast<void*>(&acp_connect), reinterpret_cast<void*>(&acp_disconnect),
        reinterpret_cast<void*>(&acp_submit), reinterpret_cast<void*>(&acp_get_message), reinterpret_cast<void*>(&acp_message_count),
        reinterpret_cast<void*>(&acp_release), reinterpret_cast<void*>(&acp_reserved), reinterpret_cast<void*>(&acp_reserved),
        reinterpret_cast<void*>(&acp_reserved), reinterpret_cast<void*>(&acp_reserved)};
    try {
        auto client = std::make_unique<AcpClient>(); client->vtable = table;
        acp_clients.push_back(std::move(client));
        if (!audio_output(output, acp_clients.back().get())) { acp_clients.pop_back(); return E_INVALIDARG; }
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
HMODULE host_xaudio2() {
    static const HMODULE module = [] {
        wchar_t system[MAX_PATH]{};
        const UINT length=GetSystemDirectoryW(system,MAX_PATH);
        if (!length || length>=MAX_PATH) return HMODULE{};
        const std::wstring path=std::wstring(system,length)+L"\\xaudio2_9.dll";
        return LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    }();
    return module;
}
class XAudioEngine final : public IXAudio2 {
    std::atomic<ULONG> refs{1};
    ComPtr<IXAudio2> host;
public:
    explicit XAudioEngine(IXAudio2* engine) : host(engine) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IXAudio2)) return E_NOINTERFACE;
        *out = static_cast<IXAudio2*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { auto left=--refs; if (!left) delete this; return left; }
    HRESULT STDMETHODCALLTYPE RegisterForCallbacks(IXAudio2EngineCallback* callback) override { return host->RegisterForCallbacks(callback); }
    void STDMETHODCALLTYPE UnregisterForCallbacks(IXAudio2EngineCallback* callback) override { host->UnregisterForCallbacks(callback); }
    HRESULT STDMETHODCALLTYPE CreateSourceVoice(IXAudio2SourceVoice** out,const WAVEFORMATEX* format,UINT32 flags,float ratio,
            IXAudio2VoiceCallback* callback,const XAUDIO2_VOICE_SENDS* sends,const XAUDIO2_EFFECT_CHAIN* effects) override {
        // PCM/float voice and callback slots match the observed Xbox ABI. Other
        // codecs and XAPO contracts need validation before reaching the host.
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!format) return E_INVALIDARG;
        if ((format->wFormatTag != WAVE_FORMAT_PCM && format->wFormatTag != WAVE_FORMAT_IEEE_FLOAT) || format->cbSize || effects) {
            static std::atomic<unsigned> reported{0};
            if (reported.fetch_add(1) < 8)
                std::fprintf(stderr,"xone-era: XAudio2 source voice format 0x%X channels %u rate %lu bits %u cbSize %u effects %p flags 0x%X is not implemented\n",
                    format->wFormatTag,format->nChannels,format->nSamplesPerSec,format->wBitsPerSample,format->cbSize,effects,flags);
            return E_NOTIMPL;
        }
        return host->CreateSourceVoice(out,format,flags,ratio,callback,sends,nullptr);
    }
    HRESULT STDMETHODCALLTYPE CreateSubmixVoice(IXAudio2SubmixVoice** out,UINT32 channels,UINT32 rate,UINT32 flags,UINT32 stage,
            const XAUDIO2_VOICE_SENDS* sends,const XAUDIO2_EFFECT_CHAIN* effects) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (effects) return E_NOTIMPL;
        return host->CreateSubmixVoice(out,channels,rate,flags,stage,sends,nullptr);
    }
    HRESULT STDMETHODCALLTYPE CreateMasteringVoice(IXAudio2MasteringVoice** out,UINT32 channels,UINT32 rate,UINT32 flags,
            LPCWSTR id,const XAUDIO2_EFFECT_CHAIN* effects,AUDIO_STREAM_CATEGORY category) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id || effects) return E_NOTIMPL;
        // Xbox default is an eight-channel 48 kHz mix. The host audio engine
        // performs the real endpoint conversion; retain all logical channels.
        return host->CreateMasteringVoice(out,channels ? channels : 8,rate ? rate : 48000,flags,nullptr,nullptr,category);
    }
    HRESULT STDMETHODCALLTYPE StartEngine() override { return host->StartEngine(); }
    void STDMETHODCALLTYPE StopEngine() override { host->StopEngine(); }
    HRESULT STDMETHODCALLTYPE CommitChanges(UINT32 operation) override { return host->CommitChanges(operation); }
    void STDMETHODCALLTYPE GetPerformanceData(XAUDIO2_PERFORMANCE_DATA*) override { unsupported("GetPerformanceData layout"); }
    void STDMETHODCALLTYPE SetDebugConfiguration(const XAUDIO2_DEBUG_CONFIGURATION*,void*) override { unsupported("SetDebugConfiguration layout"); }
private:
    static void unsupported(const char* operation) {
        std::fprintf(stderr,"xone-era: XAudio2 %s is not implemented\n",operation);
        if (stop_on_missing_service()) ExitProcess(125);
        RaiseFailFastException(nullptr,nullptr,0);
    }
};
HRESULT WINAPI create_xaudio2_object(IXAudio2** out,UINT32 flags,UINT32 processor,void* reserved) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if ((flags & ~0x400u) || !processor || (processor!=0xffffffffu && (processor & ~0xffu)) || reserved) {
        std::fprintf(stderr,"xone-era: unsupported XAudio2 creation flags 0x%X processor 0x%X reserved %p\n",flags,processor,reserved);
        return E_NOTIMPL;
    }
    using Create = HRESULT(WINAPI*)(IXAudio2**,UINT32,XAUDIO2_PROCESSOR);
    const auto create = reinterpret_cast<Create>(GetProcAddress(host_xaudio2(),"XAudio2Create"));
    if (!create) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    ComPtr<IXAudio2> engine;
    // Original 11295 initializer 180004684: bit 10 bypasses ACP hardware setup.
    // The host mixer is software; logical Xbox processors (including ANY) are not Windows CPU indices.
    HRESULT hr = create(&engine,0,XAUDIO2_DEFAULT_PROCESSOR);
    if (FAILED(hr)) return hr;
    try { *out = new XAudioEngine(engine.Get()); return S_OK; }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
void audio_error(const char* operation, HRESULT hr) {
    static std::atomic<unsigned> count{0};
    const unsigned n = count.fetch_add(1);
    if (n < 8) std::fprintf(stderr, "xone-era: audio %s failed 0x%08lX\n", operation, hr);
    else if (n == 8) std::fputs("xone-era: further audio diagnostics suppressed\n", stderr);
}
HRESULT channel_count(IMMDeviceEnumerator* host, UINT32& count) {
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    HRESULT hr = host->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                                            reinterpret_cast<void**>(client.GetAddressOf()));
    WAVEFORMATEX* format = nullptr;
    if (SUCCEEDED(hr)) hr = client->GetMixFormat(&format);
    if (SUCCEEDED(hr)) {
        if (!format || !format->nChannels) hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
        else count = format->nChannels;
    }
    CoTaskMemFree(format);
    return hr;
}

struct ChannelState : std::enable_shared_from_this<ChannelState> {
    ComPtr<IMMDeviceEnumerator> host;
    std::mutex mutex;
    std::vector<ComPtr<IUnknown>> callbacks;
    UINT32 last_count = 0;
    std::atomic<bool> active{true}, pending{false};
    std::atomic<unsigned> version{0};

    static void CALLBACK update(PTP_CALLBACK_INSTANCE, void* context) {
        std::unique_ptr<std::shared_ptr<ChannelState>> holder(static_cast<std::shared_ptr<ChannelState>*>(context));
        auto state = *holder;
        const unsigned version = state->version.load();
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(initialized)) {
            try {
                UINT32 count = 0;
                const HRESULT queried = state->active ? channel_count(state->host.Get(), count) : S_FALSE;
                if (FAILED(queried)) audio_error("channel query", queried);
                if (state->active && queried == S_OK) {
                    std::vector<ComPtr<IUnknown>> snapshot;
                    {
                        std::lock_guard lock(state->mutex);
                        if (state->active && count != state->last_count) {
                            snapshot = state->callbacks;
                            state->last_count = count;
                        }
                    }
                    for (auto& handler : snapshot) {
                        if (!state->active) break;
                        const HRESULT hr = reinterpret_cast<ChannelCountNotification*>(handler.Get())->OnChannelCountChanged(count, count);
                        if (FAILED(hr)) audio_error("channel callback", hr);
                    }
                }
            } catch (const std::bad_alloc&) {
                audio_error("notification allocation", E_OUTOFMEMORY);
            }
            CoUninitialize();
        } else audio_error("notification COM initialization", initialized);
        state->pending = false;
        if (state->active && state->version.load() != version) state->queue();
    }
    void queue() {
        // MMDevice callbacks cannot wait or call guest code. A coalesced worker
        // performs the COM query and dispatch; the version prevents lost updates.
        if (!active || pending.exchange(true)) return;
        auto* context = new (std::nothrow) std::shared_ptr<ChannelState>(shared_from_this());
        if (!context || !TrySubmitThreadpoolCallback(&update, context, nullptr)) {
            const HRESULT error = context ? HRESULT_FROM_WIN32(GetLastError()) : E_OUTOFMEMORY;
            delete context;
            pending = false;
            audio_error("notification submission", error);
        }
    }
    void changed() { ++version; queue(); }
};

class Notifications final : public IMMNotificationClient {
    std::atomic<ULONG> refs{1};
    std::shared_ptr<ChannelState> state;
public:
    explicit Notifications(std::shared_ptr<ChannelState> s) : state(std::move(s)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IMMNotificationClient)) return E_NOINTERFACE;
        *out = static_cast<IMMNotificationClient*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { const auto n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) state->changed();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { state->changed(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { state->changed(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { state->changed(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override {
        if (key.fmtid == PKEY_AudioEngine_DeviceFormat.fmtid && key.pid == PKEY_AudioEngine_DeviceFormat.pid) state->changed();
        return S_OK;
    }
};

class Enumerator final : public TitleAudioEnumerator {
    std::atomic<ULONG> refs{1};
    std::shared_ptr<ChannelState> state;
    ComPtr<IMMNotificationClient> notifications;
    std::mutex registration;
    bool subscribed = false;
public:
    explicit Enumerator(IMMDeviceEnumerator* host) : state(std::make_shared<ChannelState>()) {
        state->host = host;
        notifications.Attach(new Notifications(state));
    }
    ~Enumerator() {
        state->active = false;
        if (subscribed) {
            const HRESULT hr = state->host->UnregisterEndpointNotificationCallback(notifications.Get());
            if (FAILED(hr)) {
                audio_error("notification shutdown", hr);
                // Keep the inactive target alive if the host may still call it.
                // Process termination owns recovery from a failed host unregister.
                (void)notifications.Detach();
            }
        }
        std::vector<ComPtr<IUnknown>> handlers;
        { std::lock_guard lock(state->mutex); handlers.swap(state->callbacks); }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IMMDeviceEnumerator) && iid != __uuidof(TitleAudioEnumerator))
            return E_NOINTERFACE;
        *out = static_cast<TitleAudioEnumerator*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { const auto n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow flow, DWORD mask, IMMDeviceCollection** out) override {
        return state->host->EnumAudioEndpoints(flow, mask, out);
    }
    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role, IMMDevice** out) override {
        return state->host->GetDefaultAudioEndpoint(flow, role, out);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice** out) override { return state->host->GetDevice(id, out); }
    HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient* callback) override {
        return state->host->RegisterEndpointNotificationCallback(callback);
    }
    HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient* callback) override {
        return state->host->UnregisterEndpointNotificationCallback(callback);
    }
    HRESULT STDMETHODCALLTYPE GetChannelCounts(UINT32* first, UINT32* second) override {
        if (!first || !second) return E_POINTER;
        *first = *second = 0;
        UINT32 count = 0;
        const HRESULT hr = channel_count(state->host.Get(), count);
        if (SUCCEEDED(hr)) *first = *second = count;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE RegisterChannelCallback(IUnknown* callback) override {
        if (!callback) return E_POINTER;
        std::lock_guard api_lock(registration);
        {
            std::lock_guard lock(state->mutex);
            if (std::any_of(state->callbacks.begin(), state->callbacks.end(), [&](const auto& h){return h.Get() == callback;})) return S_FALSE;
        }
        const bool was_subscribed = subscribed;
        if (!subscribed) {
            UINT32 count = 0;
            const HRESULT queried = channel_count(state->host.Get(), count);
            if (FAILED(queried)) return queried;
            { std::lock_guard lock(state->mutex); state->last_count = count; }
            const HRESULT hr = state->host->RegisterEndpointNotificationCallback(notifications.Get());
            if (FAILED(hr)) return hr;
            subscribed = true;
        }
        try {
            std::lock_guard lock(state->mutex);
            state->callbacks.emplace_back(callback);
        } catch (const std::bad_alloc&) {
            if (!was_subscribed) {
                const HRESULT hr = state->host->UnregisterEndpointNotificationCallback(notifications.Get());
                if (SUCCEEDED(hr)) subscribed = false;
                else audio_error("registration rollback", hr);
            }
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnregisterChannelCallback(IUnknown* callback) override {
        if (!callback) return E_POINTER;
        ComPtr<IUnknown> removed;
        std::lock_guard api_lock(registration);
        bool empty = false;
        {
            std::lock_guard lock(state->mutex);
            auto found = std::find_if(state->callbacks.begin(), state->callbacks.end(), [&](const auto& h){return h.Get() == callback;});
            if (found == state->callbacks.end()) return S_FALSE;
            removed = std::move(*found);
            state->callbacks.erase(found);
            empty = state->callbacks.empty();
        }
        if (empty && subscribed) {
            const HRESULT hr = state->host->UnregisterEndpointNotificationCallback(notifications.Get());
            if (FAILED(hr)) {
                std::lock_guard lock(state->mutex);
                state->callbacks.push_back(std::move(removed)); // Erase retained capacity; no new allocation.
                return hr;
            }
            subscribed = false;
        }
        return S_OK;
    }
};
} // namespace

HRESULT bind_acp_module(const std::wstring& original) {
    std::lock_guard lock(acp_mutex);
    if (acp_heaps[0]) return HRESULT_FROM_WIN32(ERROR_BUSY);
    acp_bound = false;
    try {
        const auto path = detail::file_path(std::filesystem::path(original));
        Microsoft::WRL::Wrappers::FileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!file.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
        LARGE_INTEGER bytes{};
        if (!GetFileSizeEx(file.Get(), &bytes)) return HRESULT_FROM_WIN32(GetLastError());
        if (bytes.QuadPart != 21504) return HRESULT_FROM_WIN32(ERROR_CRC);
        std::array<std::uint8_t, 21504> data{}; DWORD read = 0;
        if (!ReadFile(file.Get(), data.data(), DWORD(data.size()), &read, nullptr)) return HRESULT_FROM_WIN32(GetLastError());
        if (read != data.size()) return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        detail::Sha256 hash; hash.update(data);
        if (hash.finish() != "34e6beaf67f2900145ecfb9afb6ed6b48747eb63aafc2edb5974c38c480f99a1") return HRESULT_FROM_WIN32(ERROR_CRC);
        acp_bound = true;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
void reset_acp_heaps() {
    acp_worker.stop();
    std::lock_guard lock(acp_mutex);
    acp_clients.clear(); connected_acp_clients = 0;
    if (shape_contexts) { free_shape_contexts(*shape_contexts); shape_contexts.reset(); }
    acp_bound = false;
    for (auto& heap : acp_heaps) heap.reset();
    acp_data_bytes = 0x4000000; acp_control_bytes = 0x114000;
}
void set_audio_diagnostics(bool enabled) {
    std::lock_guard lock(acp_mutex);
    audio_diagnostics = enabled;
}
void* resolve_acp(const ImportRequest& request) {
    std::lock_guard lock(acp_mutex);
    if (!acp_bound || !same_library(request.library, "AcpHal.dll") || request.name.empty()) return nullptr;
    if (request.name == "ApuCreateHeap") return reinterpret_cast<void*>(&apu_create_heap);
    if (request.name == "ApuAlloc") return reinterpret_cast<void*>(&apu_alloc);
    if (request.name == "ApuFree") return reinterpret_cast<void*>(&apu_free);
    if (request.name == "ApuMapVirtualAddress") return reinterpret_cast<void*>(&apu_map_virtual_address);
    if (request.name == "ApuMapApuAddress") return reinterpret_cast<void*>(&apu_map_apu_address);
    if (request.name == "ApuIsVirtualAddressValid") return reinterpret_cast<void*>(&apu_is_virtual_address_valid);
    if (request.name == "ApuHeapGetState") return reinterpret_cast<void*>(&apu_heap_get_state);
    if (request.name == "AcpHalAllocateShapeContexts") return reinterpret_cast<void*>(&allocate_shape_contexts);
    if (request.name == "AcpHalReleaseShapeContexts") return reinterpret_cast<void*>(&release_shape_contexts);
    if (request.name == "AcpHalCreate") return reinterpret_cast<void*>(&acp_create);
    return nullptr; // Other ACP exports remain unaudited.
}
namespace {
// Reference FmodAudioClient (1400c5c00..1400c6b50): the console WASAPI contract FMOD expects on top of
// a desktop shared-mode IAudioClient2. Mix format is 48 kHz, the period is 256 frames, the buffer is a
// virtual latency-sized ring whose free space equals the host's, oversized writes land in a scratch
// block of which only what fits is submitted, and a lost endpoint keeps running silently.
// shortcut: a lost endpoint is not reopened (reference 1400c5560 re-initializes); upgrade if titles need audio back after device changes.
constexpr bool endpoint_lost(HRESULT hr) { return hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING; }
DWORD speaker_mask(WORD channels) { return channels == 2 ? 0x3 : channels == 6 ? 0x3f : channels == 8 ? 0x63f : 0; }
DWORD format_mask(const WAVEFORMATEX* f) {
    return f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22 ? reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f)->dwChannelMask : 0;
}
void console_mix_format(WAVEFORMATEX* f) { // Reference 1400c7370/1400c7300.
    const WORD channels = f->nChannels == 6 || f->nChannels == 8 ? f->nChannels : 2;
    if (f->nSamplesPerSec == 48000 && f->nChannels == channels) return;
    if (f->nChannels != channels && f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22)
        reinterpret_cast<WAVEFORMATEXTENSIBLE*>(f)->dwChannelMask = speaker_mask(channels);
    f->nChannels = channels; f->nSamplesPerSec = 48000;
    f->nBlockAlign = WORD(f->wBitsPerSample * channels / 8); f->nAvgBytesPerSec = f->nBlockAlign * 48000u;
}
class TitleAudioClient final : public IAudioClient2 {
    std::atomic<ULONG> refs{1};
    ComPtr<IAudioClient2> host;
    ComPtr<IAudioRenderClient> render;
    std::vector<BYTE> scratch;
    HANDLE event = nullptr;
    PTP_TIMER timer = nullptr;
    UINT32 rate = 0, virtual_frames = 0, host_frames = 0, submitted = 0, scratch_frames = 0;
    WORD frame_bytes = 0;
    bool lost = false, scratch_active = false;
    HRESULT survive(HRESULT hr) { if (endpoint_lost(hr)) { lost = true; return S_OK; } return hr; }
    static void CALLBACK tick(PTP_CALLBACK_INSTANCE, void* event, PTP_TIMER) { SetEvent(event); }
    class Render final : public IAudioRenderClient {
        std::atomic<ULONG> refs{1};
        ComPtr<TitleAudioClient> owner;
    public:
        explicit Render(TitleAudioClient* client) : owner(client) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (iid != __uuidof(IUnknown) && iid != __uuidof(IAudioRenderClient)) return E_NOINTERFACE;
            *out = static_cast<IAudioRenderClient*>(this); AddRef(); return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override { const auto n = --refs; if (!n) delete this; return n; }
        HRESULT STDMETHODCALLTYPE GetBuffer(UINT32 frames, BYTE** data) override { return owner->get_buffer(frames, data); }
        HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 frames, DWORD flags) override { return owner->release_buffer(frames, flags); }
    };
    HRESULT get_buffer(UINT32 frames, BYTE** data) { // Reference 1400c6b50.
        std::lock_guard guard(lock);
        UINT32 free = 0;
        if (!lost) {
            free = host_frames - (std::min)(submitted, host_frames);
            if (!virtual_frames || frames <= free) {
                const HRESULT hr = render->GetBuffer(frames, data);
                if (!endpoint_lost(hr)) return hr;
                lost = true;
            }
        }
        if (!data) return E_POINTER;
        try { scratch.assign(size_t((std::max)(frames, 1u)) * frame_bytes, 0); }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        *data = scratch.data(); scratch_active = true; scratch_frames = lost ? 0 : free;
        return S_OK;
    }
    HRESULT release_buffer(UINT32 frames, DWORD flags) { // Reference 1400c5a80.
        std::lock_guard guard(lock);
        const bool staged = std::exchange(scratch_active, false);
        if (!staged) {
            const HRESULT hr = render->ReleaseBuffer(frames, flags);
            if (SUCCEEDED(hr)) submitted += frames;
            return survive(hr);
        }
        frames = (std::min)(frames, scratch_frames);
        if (!frames || lost) return S_OK;
        BYTE* target = nullptr;
        HRESULT hr = render->GetBuffer(frames, &target);
        if (SUCCEEDED(hr)) {
            if (target && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) std::memcpy(target, scratch.data(), size_t(frames) * frame_bytes);
            hr = render->ReleaseBuffer(frames, flags);
            if (SUCCEEDED(hr)) submitted += frames;
        }
        return survive(hr);
    }
public:
    std::mutex lock;
    explicit TitleAudioClient(IAudioClient2* client) : host(client) {}
    ~TitleAudioClient() {
        if (timer) { SetThreadpoolTimer(timer, nullptr, 0, 0); WaitForThreadpoolTimerCallbacks(timer, TRUE); CloseThreadpoolTimer(timer); }
        if (event) CloseHandle(event);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IAudioClient) && iid != __uuidof(IAudioClient2)) return E_NOINTERFACE;
        *out = static_cast<IAudioClient2*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { const auto n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE Initialize(AUDCLNT_SHAREMODE mode, DWORD flags, REFERENCE_TIME duration, REFERENCE_TIME period,
                                         const WAVEFORMATEX* format, LPCGUID session) override {
        WAVEFORMATEXTENSIBLE masked{};
        if (format && format->wFormatTag == WAVE_FORMAT_EXTENSIBLE && format->cbSize == 22 && !format_mask(format) &&
            speaker_mask(format->nChannels)) {
            masked = *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format);
            masked.dwChannelMask = speaker_mask(format->nChannels);
            format = &masked.Format;
        }
        std::lock_guard guard(lock);
        if (mode == AUDCLNT_SHAREMODE_SHARED && format) {
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(host->GetMixFormat(&mix)) && mix) {
                if (mix->nSamplesPerSec != format->nSamplesPerSec || mix->nChannels != format->nChannels || format_mask(mix) != format_mask(format))
                    flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
                if (audio_diagnostics) std::fprintf(stderr, "xone-era: audio output %lu Hz %u ch tag 0x%X on host %lu Hz %u ch flags 0x%lX\n",
                    format->nSamplesPerSec, format->nChannels, format->wFormatTag, mix->nSamplesPerSec, mix->nChannels, flags);
            }
            CoTaskMemFree(mix);
        }
        const HRESULT hr = host->Initialize(mode, flags, duration, period, format, session);
        if (FAILED(hr) || !format) return hr;
        if (mode == AUDCLNT_SHAREMODE_SHARED && SUCCEEDED(host->GetBufferSize(&host_frames)))
            virtual_frames = duration < 1 ? 0xa00 : (UINT32(double(format->nSamplesPerSec) * double(duration) / 1e7 + 0.5) + 0xff) & ~0xffu;
        frame_bytes = format->nBlockAlign;
        rate = format->nSamplesPerSec;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetBufferSize(UINT32* frames) override {
        std::lock_guard guard(lock);
        const HRESULT hr = host->GetBufferSize(frames);
        if (SUCCEEDED(hr) && frames && virtual_frames) *frames = virtual_frames;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetStreamLatency(REFERENCE_TIME* latency) override { std::lock_guard guard(lock); return host->GetStreamLatency(latency); }
    HRESULT STDMETHODCALLTYPE GetCurrentPadding(UINT32* padding) override { // Reference 1400c6050.
        std::lock_guard guard(lock);
        HRESULT hr = S_OK;
        if (!lost) {
            hr = host->GetCurrentPadding(padding);
            if (endpoint_lost(hr)) lost = true;
        }
        if (lost) { if (padding) *padding = virtual_frames; return S_OK; }
        if (SUCCEEDED(hr) && padding && virtual_frames) {
            submitted = *padding;
            const INT64 view = INT64(*padding) - host_frames + virtual_frames;
            *padding = UINT32((std::clamp)(view, INT64(0), INT64(virtual_frames)));
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE IsFormatSupported(AUDCLNT_SHAREMODE mode, const WAVEFORMATEX* format, WAVEFORMATEX** closest) override {
        std::lock_guard guard(lock);
        WAVEFORMATEX* mix = nullptr;
        if (mode == AUDCLNT_SHAREMODE_SHARED && format && SUCCEEDED(host->GetMixFormat(&mix)) && mix) {
            console_mix_format(mix);
            const bool same = format->nSamplesPerSec == mix->nSamplesPerSec && format->nChannels == mix->nChannels &&
                              format->wBitsPerSample == mix->wBitsPerSample && format->wFormatTag == mix->wFormatTag;
            CoTaskMemFree(mix);
            if (same) { if (closest) *closest = nullptr; return S_OK; }
        } else CoTaskMemFree(mix);
        return host->IsFormatSupported(mode, format, closest);
    }
    HRESULT STDMETHODCALLTYPE GetMixFormat(WAVEFORMATEX** format) override {
        std::lock_guard guard(lock);
        const HRESULT hr = host->GetMixFormat(format);
        if (SUCCEEDED(hr) && format && *format) console_mix_format(*format);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetDevicePeriod(REFERENCE_TIME* standard, REFERENCE_TIME* minimum) override {
        std::lock_guard guard(lock);
        if (!rate) return host->GetDevicePeriod(standard, minimum);
        if (!standard && !minimum) return E_POINTER;
        const REFERENCE_TIME period = REFERENCE_TIME(2560000000ull / rate); // 256 frames.
        if (standard) *standard = period;
        if (minimum) *minimum = period;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Start() override { std::lock_guard guard(lock); return lost ? S_OK : survive(host->Start()); }
    HRESULT STDMETHODCALLTYPE Stop() override { std::lock_guard guard(lock); return lost ? S_OK : survive(host->Stop()); }
    HRESULT STDMETHODCALLTYPE Reset() override { std::lock_guard guard(lock); return lost ? S_OK : survive(host->Reset()); }
    HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE handle) override { // Reference 1400c6600: a 256-frame cadence keeps FMOD's mixer awake.
        std::lock_guard guard(lock);
        if (!event && handle && DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &event, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            timer = CreateThreadpoolTimer(&tick, event, nullptr);
            if (timer) {
                const DWORD ms = (std::max)(DWORD(2560000000ull / (rate ? rate : 48000) / 10000), DWORD(1));
                FILETIME due{}; const LONGLONG relative = -LONGLONG(ms) * 10000;
                std::memcpy(&due, &relative, sizeof due);
                SetThreadpoolTimer(timer, &due, ms, 0);
            }
            handle = event;
        }
        return host->SetEventHandle(handle);
    }
    HRESULT STDMETHODCALLTYPE GetService(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        std::lock_guard guard(lock);
        if (iid != __uuidof(IAudioRenderClient)) return host->GetService(iid, out);
        if (!render) { const HRESULT hr = host->GetService(IID_PPV_ARGS(&render)); if (FAILED(hr)) return hr; }
        try { *out = static_cast<IAudioRenderClient*>(new Render(this)); return S_OK; }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    }
    HRESULT STDMETHODCALLTYPE IsOffloadCapable(AUDIO_STREAM_CATEGORY category, BOOL* capable) override { std::lock_guard guard(lock); return host->IsOffloadCapable(category, capable); }
    HRESULT STDMETHODCALLTYPE SetClientProperties(const AudioClientProperties* properties) override { std::lock_guard guard(lock); return host->SetClientProperties(properties); }
    HRESULT STDMETHODCALLTYPE GetBufferSizeLimits(const WAVEFORMATEX* format, BOOL event_driven, REFERENCE_TIME* minimum, REFERENCE_TIME* maximum) override {
        std::lock_guard guard(lock); return host->GetBufferSizeLimits(format, event_driven, minimum, maximum);
    }
};

// Reference DesktopAudioActivation 1400c7040/1400c6d80: open the endpoint id on a worker, wrap the client, then complete.
class AudioActivation final : public IActivateAudioInterfaceAsyncOperation, public IAgileObject {
    std::atomic<ULONG> refs{1};
    std::mutex lock;
    std::wstring device;
    IID iid;
    ComPtr<IActivateAudioInterfaceCompletionHandler> handler;
    ComPtr<IUnknown> result;
    HRESULT status = E_ILLEGAL_METHOD_CALL;
    bool done = false;
    static void CALLBACK run(PTP_CALLBACK_INSTANCE, void* context) {
        ComPtr<AudioActivation> self; self.Attach(static_cast<AudioActivation*>(context));
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> endpoint; ComPtr<IAudioClient2> client; ComPtr<IUnknown> wrapped;
        HRESULT hr = initialized;
        if (SUCCEEDED(hr)) hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
        // Windows.Media.Devices ids are MMDevice interface paths (\\?\SWD#MMDEVAPI#<endpoint>#{e6327cad-...});
        // the bare render interface class names the default render endpoint.
        std::wstring id = self->device;
        constexpr std::wstring_view prefix = L"\\\\?\\SWD#MMDEVAPI#";
        if (id.size() > prefix.size() && _wcsnicmp(id.c_str(), prefix.data(), prefix.size()) == 0) {
            id.erase(0, prefix.size());
            if (const auto suffix = id.rfind(L'#'); suffix != std::wstring::npos) id.erase(suffix);
        }
        if (SUCCEEDED(hr)) hr = _wcsicmp(id.c_str(), L"{E6327CAD-DCEC-4949-AE8A-991E976A79D2}") == 0
            ? enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &endpoint) : enumerator->GetDevice(id.c_str(), &endpoint);
        if (SUCCEEDED(hr)) hr = endpoint->Activate(__uuidof(IAudioClient2), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            auto* adapter = new (std::nothrow) TitleAudioClient(client.Get());
            hr = adapter ? adapter->QueryInterface(self->iid, reinterpret_cast<void**>(wrapped.GetAddressOf())) : E_OUTOFMEMORY;
            if (adapter) adapter->Release();
        }
        if (audio_diagnostics || FAILED(hr)) std::fprintf(stderr, "xone-era: audio activation %ls -> 0x%08lX\n", self->device.c_str(), hr);
        ComPtr<IActivateAudioInterfaceCompletionHandler> handler;
        { std::lock_guard guard(self->lock); self->status = hr; self->result = wrapped; self->done = true; handler.Swap(self->handler); }
        handler->ActivateCompleted(self.Get());
        if (SUCCEEDED(initialized)) CoUninitialize();
    }
public:
    AudioActivation(LPCWSTR id, REFIID requested, IActivateAudioInterfaceCompletionHandler* completion) : device(id), iid(requested), handler(completion) {}
    HRESULT start() {
        AddRef();
        if (TrySubmitThreadpoolCallback(&run, this, nullptr)) return S_OK;
        Release();
        return HRESULT_FROM_WIN32(GetLastError());
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID requested, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (requested == __uuidof(IUnknown) || requested == __uuidof(IActivateAudioInterfaceAsyncOperation)) *out = static_cast<IActivateAudioInterfaceAsyncOperation*>(this);
        else if (requested == __uuidof(IAgileObject)) *out = static_cast<IAgileObject*>(this);
        else return E_NOINTERFACE;
        AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { const auto n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE GetActivateResult(HRESULT* activated, IUnknown** out) override {
        if (!activated || !out) return E_POINTER;
        *out = nullptr;
        std::lock_guard guard(lock);
        if (!done) return E_ILLEGAL_METHOD_CALL;
        *activated = status;
        if (result) { *out = result.Get(); result->AddRef(); }
        return S_OK;
    }
};

HRESULT WINAPI activate_audio_interface(LPCWSTR device, REFIID iid, PROPVARIANT* parameters,
                                        IActivateAudioInterfaceCompletionHandler* handler, IActivateAudioInterfaceAsyncOperation** operation) {
    if (!operation) return E_POINTER;
    *operation = nullptr;
    if (!device || !*device || !handler) return E_INVALIDARG;
    if (parameters || (iid != __uuidof(IAudioClient) && iid != __uuidof(IAudioClient2))) {
        std::fprintf(stderr, "xone-era: ActivateAudioInterfaceAsync unsupported parameters or interface\n");
        if (stop_on_missing_service()) ExitProcess(125);
        RaiseFailFastException(nullptr, nullptr, 0);
    }
    auto* activation = new (std::nothrow) AudioActivation(device, iid, handler);
    if (!activation) return E_OUTOFMEMORY;
    const HRESULT hr = activation->start();
    if (SUCCEEDED(hr)) *operation = activation; else activation->Release();
    return hr;
}
} // namespace

void* resolve_audio_device(const ImportRequest& request) {
    if (same_library(request.library, "mmdevapi.dll") && request.name == "ActivateAudioInterfaceAsync")
        return reinterpret_cast<void*>(&activate_audio_interface);
    if (same_library(request.library, "mmdevapi.dll") && request.name == "SetWasapiThreadAffinityMask")
        return reinterpret_cast<void*>(&set_wasapi_affinity);
    return nullptr;
}

HRESULT wrap_audio_enumerator(IMMDeviceEnumerator* host, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!host) return E_INVALIDARG;
    try {
        auto* object = new Enumerator(host);
        const HRESULT hr = object->QueryInterface(iid, out);
        object->Release();
        return hr;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
FARPROC resolve_xaudio2_export(HMODULE module,LPCSTR name) {
    if (reinterpret_cast<ULONG_PTR>(name) <= 0xffff || std::strcmp(name,"CreateXAudio2Object") != 0) return nullptr;
    if (!module || module != host_xaudio2()) return nullptr;
    return reinterpret_cast<FARPROC>(&create_xaudio2_object);
}
} // namespace xboxone::era
