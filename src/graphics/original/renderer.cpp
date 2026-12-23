// SPDX-License-Identifier: BSD-3-Clause
#include "renderer.h"

#include "formats.h"
#include "../../era/kernel/era_lz.h"
#include "../../era/memory/era_memory.h"
#include "../../era/services/era_winrt_classes.h"
#include "../device/native_device.h"
#include "../presentation/era_display.h"
#include "../presentation/present_clock.h"
#include "../shaders/era_shader_translation.h"

#include <d3d11.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <thread>
#include <tuple>
#include <unordered_map>

#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <intrin.h>

namespace xboxone::era::graphics::original {
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT64 page_bytes = 4u << 20;
constexpr UINT view_count = 500000, sampler_count = 2048, kept_view_count = 65536;
constexpr UINT64 scratch_bytes = 16u << 20;
float number(Word value) { float out; std::memcpy(&out, &value, 4); return out; }
UINT64 mix(UINT64 hash, UINT64 value) { hash = (hash * 0xFF51AFD7ED558CCDull ^ value) * 0x9E3779B97F4A7C15ull; return hash ^ (hash >> 32); } // the order counts
UINT64 hash_memory(const void* data, SIZE_T bytes) {
    UINT64 lanes[4]{1, 2, 3, 4};
    const auto* at = static_cast<const std::uint8_t*>(data);
    SIZE_T i = 0;
    for (; i + 32 <= bytes; i += 32) for (int k = 0; k < 4; ++k) { UINT64 v; std::memcpy(&v, at + i + k * 8, 8); lanes[k] = (_rotl64(lanes[k], 29) ^ v) * 0x9E3779B97F4A7C15ull; }
    UINT64 out = bytes;
    for (; i < bytes; ++i) out = mix(out, at[i]);
    for (const UINT64 lane : lanes) out = mix(out, lane);
    return out;
}

// Tables may still name memory the title has given back; its GPU would only fail on a texel really read there.
template <class Read> bool still_there(const Read& read) {
    __try { read(); return true; } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return false; }
}
// The same over whatever part of the range is there: a title may give memory only to the levels it has loaded.
bool hash_present(const std::uint8_t* data, SIZE_T bytes, UINT64& hash) {
    constexpr SIZE_T page = 65536;
    bool any = false;
    hash = bytes;
    for (SIZE_T at = 0; at < bytes;) {
        const SIZE_T step = (std::min)(bytes - at, page - reinterpret_cast<UINT64>(data + at) % page);
        UINT64 part = 0;
        if (still_there([&] { part = hash_memory(data + at, step); })) { hash = mix(hash, part); any = true; at += step; continue; }
        MEMORY_BASIC_INFORMATION gap{};
        VirtualQuery(data + at, &gap, sizeof gap);
        const auto end = reinterpret_cast<const std::uint8_t*>(gap.BaseAddress) + gap.RegionSize;
        hash = mix(hash, at);
        at = gap.State != MEM_COMMIT && end > data + at + step ? SIZE_T(end - data) : at + step;
    }
    return any;
}
struct TitleBlock;
struct Surface { // one texture of the title, wherever commands name it
    UINT64 address = 0;
    Word width = 0, height = 0, depth = 1, layers = 1, levels = 1, samples = 1, tile_mode = 0;
    Format format;
    bool volume = false, line = false, depth_target = false, swapped = false; // line: one-dimensional; swapped: blue is stored first
    ComPtr<ID3D12Resource> image;
    std::vector<D3D12_RESOURCE_STATES> states;
    TitleTextureLayout layout;
    bool in_memory = false;  // layout is usable
    bool gpu_owned = false; // the GPU wrote it: title memory no longer holds the contents
    UINT64 seen = 0, memory_shape = 0; // when the memory was last looked at for writes of the title
    std::vector<std::pair<TitleBlock*, UINT64>> memory; // the pieces it lies in, with their serial numbers
    std::vector<UINT64> level_places; // where the levels below the first are, when others may name them
    UINT64 checked = 0, contents = 0, fingerprint = 0, owned = 0; // fingerprint: of the memory below when the GPU last wrote
    std::map<UINT64, D3D12_CPU_DESCRIPTOR_HANDLE> targets;
    struct Twin { ComPtr<ID3D12Resource> image; std::vector<D3D12_RESOURCE_STATES> states; Format format; std::map<UINT64, D3D12_CPU_DESCRIPTOR_HANDLE> targets; } twin; // the same texels as another format: titles go back and forth
    UINT subresource(UINT level, UINT layer) const { return level + layer * levels; }
};
struct Binding { D3D_SHADER_INPUT_TYPE type; UINT slot, stride; D3D_SRV_DIMENSION dimension; bool compare; D3D_RESOURCE_RETURN_TYPE returns; };
struct Shader {
    UINT64 id = 0;
    std::vector<std::uint8_t> code;
    std::vector<Binding> constants, inputs, outputs, samplers; // b, t, u, s
    ComPtr<ID3D11ShaderReflection> reflection; // owns the names below
    std::vector<D3D12_INPUT_ELEMENT_DESC> attributes; // what a vertex program reads, as if nothing were bound
    std::vector<UINT> attribute_registers;
};
struct Layout { // root signature of the shaders of a draw
    ComPtr<ID3D12RootSignature> root;
    std::array<int, 3> constants{-1, -1, -1}, inputs{-1, -1, -1}, outputs{-1, -1, -1}, samplers{-1, -1, -1}; // first parameter by shader
};
struct Access { UINT64 read = 0, written = 0; }; // counted by the moments of a list
struct Block { // memory
    ComPtr<ID3D12Resource> buffer;
    UINT64 bytes = 0, list = 0; // list: the last one that used it
    Access access;
};
constexpr UINT64 part_bytes = 65536;
struct TitleBlock : Block { // a piece of the title's memory, and what the graphics card holds of it
    struct Part {
        UINT64 looked = 0, written = 0, copied = 0; // when, on the clock of `looks`; copied: 0 while the card has no copy that holds
        UINT64 tried = 0, next_try = 0; // the frame in which it may be found worth copying
        Word patience = 1; // frames until then; longer for what the title keeps writing
        bool gpu = false; // the GPU writes here
    };
    UINT64 address = 0, serial = 0;
    bool watched = false; // Windows notes the title's writes
    std::vector<Part> parts;
    std::unique_ptr<Block> copy;
};
struct Batch {
    ComPtr<ID3D12CommandAllocator> allocator;
    std::vector<ComPtr<ID3D12Resource>> pages;
    std::vector<ComPtr<IUnknown>> kept;
    std::vector<std::unique_ptr<Block>> scratch;
    std::vector<MemoryWrite> writes;
    UINT views = 0;
    UINT64 value = 0, serial = 0;
};
constexpr bool read_only(D3D12_RESOURCE_STATES state) {
    return !(state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST));
}
} // namespace

struct Renderer::Device {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12DescriptorHeap> views, samplers, targets, depths;
    UINT view_step = 0, sampler_step = 0, target_step = 0, depth_step = 0;
    UINT next_view = 0, next_sampler = 0, next_target = 0, next_depth = 0;
    UINT64 submitted = 0, frame = 1;
    std::unique_ptr<Batch> batch;
    bool recording = false, broken = false;
    ComPtr<ID3D12Resource> counters; // the memory all shaders share
    D3D12_RESOURCE_STATES counters_state = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> zero; // read where the title bound nothing

    ComPtr<ID3D12Resource> page; std::uint8_t* page_data = nullptr; UINT64 page_used = page_bytes;

    // Finished batches: a thread of its own tells the title what the GPU has done.
    std::mutex guard;
    std::condition_variable wake;
    std::deque<std::unique_ptr<Batch>> waiting;
    std::vector<std::unique_ptr<Batch>> free_batches;
    std::vector<ComPtr<ID3D12Resource>> free_pages;
    std::atomic<UINT> live_views{0};
    std::atomic<UINT64> finished{0};
    bool stopping = false, retiring_batch = false; // a finished batch still holds what it used
    std::thread finisher, opener;

    struct Place : std::vector<std::unique_ptr<Surface>> { UINT64 shape = 0; }; // shape: grows when one of them is made or made anew
    std::map<UINT64, Place> surfaces; // by address
    struct Level { Surface* surface; UINT level; };
    std::unordered_map<UINT64, std::vector<Level>> levels; // by the address of a level below the first, which commands may name by itself
    // Views of what programs read, ready to be copied to the heap programs see.
    struct ViewKey {
        std::array<Word, 8> words{};
        UINT64 kind = 0;
        bool operator==(const ViewKey&) const = default;
    };
    struct ViewHash { std::size_t operator()(const ViewKey& key) const { UINT64 h = key.kind; for (unsigned i = 0; i < 8; i += 2) h = mix(h, key.words[i] | UINT64{key.words[i + 1]} << 32); return h; } };
    struct KnownView { UINT slot = 0; UINT64 shape = 0; const Place* place = nullptr; Surface* surface = nullptr; }; // place: none for buffers
    std::unordered_map<ViewKey, KnownView, ViewHash> known_views;
    ComPtr<ID3D12DescriptorHeap> kept_views;
    // Tables of such views programs already saw, usable again while the views are still in the heap.
    struct KnownTable {
        UINT64 at = 0, changes = 0, blocks_shape = 0; // at: on the clock of views_taken
        UINT count = 0;
        std::vector<std::pair<KnownView, bool>> textures; // and whether the title may write them
        struct Use { UINT64 address, bytes; TitleBlock* block; bool copied; };
        std::vector<Use> memory;
        UINT64 looked = 0, copies_shape = 0;
    };
    std::unordered_map<UINT64, KnownTable> known_tables;
    KnownTable* making = nullptr; // the table being made; none once it holds something that does not last
    UINT64 changes = 1, views_taken = 0; // changes: grows with every state, content or shape of a texture
    // How the current list uses title memory. One buffer is a whole block of it, shared by unrelated things that a draw
    // may read and write together, so there are no states here: one barrier covers all memory when an access needs it.
    ComPtr<IDXGIAdapter3> adapter;
    bool copies = false; // of title memory in the card's own
    std::array<TitleBlock*, 1024> block_places{}; // where some addresses were found in:
    std::map<UINT64, TitleBlock> blocks; // of title memory, by address, until the title gives them back
    struct Pending { UINT64 first, end, serial; };
    std::vector<Pending> pending; // of those, what batches on their way still write
    UINT64 batches = 0;
    std::atomic<UINT64> retired = 0; // the last batch the GPU finished and whose values are written
    std::map<UINT64, UINT64> gpu_written; // ranges shaders and copies wrote, by start
    std::vector<Access*> bound_to_read, bound_to_write; // by the draw being prepared
    UINT64 moment = 0, last_barrier = 0, lists = 0, blocks_shape = 0; // blocks_shape: grows when a block goes away
    UINT64 looks = 1, noted = 0, copies_shape = 0, block_serial = 0; // noted: orders what was found written; looks: grows when the title may have written; copies_shape: when a copy stops holding
    std::vector<std::unique_ptr<Block>> free_scratch; // memory for copies that live as long as a list
    UINT64 scratch_used = 0;
    ComPtr<ID3D12GraphicsCommandList7> barriers;
    struct Scratch { Block* block = nullptr; UINT64 offset = 0; };
    struct WholeCopy { Scratch from; UINT64 address, bytes; };
    std::vector<WholeCopy> returned; // written by the draw being prepared, to go back to title memory after it
    std::set<UINT64> cleared; // compression metadata that still says "cleared"
    std::unordered_map<UINT64, std::unique_ptr<Shader>> shaders;
    std::unordered_map<UINT64, std::unique_ptr<Layout>> layouts;
    std::unordered_map<UINT64, ComPtr<ID3D12PipelineState>> pipelines;
    std::unordered_map<UINT64, D3D12_GPU_DESCRIPTOR_HANDLE> sampler_tables;
    std::map<std::pair<std::string, UINT64>, UINT> reports;

    struct { ID3D12PipelineState* pipeline = nullptr; ID3D12RootSignature* root = nullptr; UINT64 targets = 0, samplers[3]{}; D3D_PRIMITIVE_TOPOLOGY topology{}; } now; // on the list

    ComPtr<IDXGISwapChain3> chain;
    UINT chain_width = 0, chain_height = 0;
    DisplayTransfer display;
    PresentClock clock;
    std::map<DXGI_FORMAT, MipmapTransfer> mipmaps; // by the target's format

    void report(const char* what, UINT64 detail) {
        broken = true;
        if (reports[{what, detail}]++ == 0) std::fprintf(stderr, "xone-era: original driver: unsupported %s 0x%llX\n", what, detail);
    }
    bool check(HRESULT hr, const char* what) { if (FAILED(hr)) report(what, static_cast<UINT>(hr)); return SUCCEEDED(hr); }

    Device() {
        if (!check(create_native_device(&device), "graphics device")) return;
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof options)) || !options.EnhancedBarriersSupported) { check(DXGI_ERROR_UNSUPPORTED, "graphics card without enhanced barriers"); return; }
        ComPtr<IDXGIFactory4> factory;
        D3D12_FEATURE_DATA_ARCHITECTURE kind{};
        copies = SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &kind, sizeof kind)) && !kind.UMA;
        const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
        check(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)), "command queue");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        const auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool visible, ComPtr<ID3D12DescriptorHeap>& out, UINT& step) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
            check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&out)), "descriptor heap");
            step = device->GetDescriptorHandleIncrementSize(type);
        };
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, view_count, true, views, view_step);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kept_view_count, false, kept_views, view_step);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, sampler_count, true, samplers, sampler_step);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16384, false, targets, target_step);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4096, false, depths, depth_step);
        finisher = std::thread([this] { finish(); });
        opener = std::thread([this] { open_memory(); });
        if (!broken) zero = buffer(65536, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    }
    ~Device() {
        if (!finisher.joinable()) return;
        { const std::lock_guard lock(guard); stopping = true; }
        wake.notify_all();
        finisher.join();
        opener.join();
    }
    // New title memory is opened while the title still fills it, not when the first draw needs it.
    void open_memory() {
        constexpr ULONGLONG age = 500, pause = 50; // milliseconds
        UINT64 seen = 0;
        ULONGLONG until = 0;
        for (std::unique_lock lock(guard); !wake.wait_for(lock, std::chrono::milliseconds(pause), [&] { return stopping; });) {
            const ULONGLONG time = GetTickCount64();
            if (const UINT64 shape = title_memory_shape(); shape != seen) { seen = shape; until = time + age + 2 * pause; }
            if (time > until) continue;
            lock.unlock();
            for (std::uintptr_t from = 0; prepare_title_memory_buffer(from, device.Get(), age);) std::this_thread::yield();
            lock.lock();
        }
    }
    void finish() {
        std::unique_lock lock(guard);
        for (;;) {
            wake.wait(lock, [&] { return stopping || !waiting.empty(); });
            if (waiting.empty()) return;
            auto done = std::move(waiting.front());
            waiting.pop_front();
            retiring_batch = true;
            lock.unlock();
            if (fence->GetCompletedValue() < done->value) (void)fence->SetEventOnCompletion(done->value, nullptr); // waits
            _mm_sfence();
            for (const auto& write : done->writes) {
                if (write.wide) *reinterpret_cast<volatile UINT64*>(write.address) = write.clock ? __rdtsc() : write.value;
                else *reinterpret_cast<volatile UINT32*>(write.address) = static_cast<UINT32>(write.value);
            }
            done->writes.clear(); done->kept.clear();
            live_views -= done->views; done->views = 0;
            lock.lock();
            for (auto& used : done->pages) free_pages.push_back(std::move(used));
            done->pages.clear();
            for (auto& used : done->scratch) free_scratch.push_back(std::move(used));
            if (free_scratch.size() > 32) free_scratch.erase(free_scratch.begin(), free_scratch.end() - 32);
            done->scratch.clear();
            retiring_batch = false;
            finished = done->value; retired = done->serial;
            free_batches.push_back(std::move(done));
            wake.notify_all();
        }
    }

    ComPtr<ID3D12Resource> buffer(UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, bool writable = false, bool states = false) { // states: its owner keeps them; else see order()
        const D3D12_HEAP_PROPERTIES heap{type};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = bytes; desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (writable) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> out;
        if (type != D3D12_HEAP_TYPE_DEFAULT || states) check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)), "buffer");
        else if (ComPtr<ID3D12Device10> newer; check(device.As(&newer), "buffer")) {
            const D3D12_RESOURCE_DESC1 newer_desc{desc.Dimension, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, desc.Layout, desc.Flags};
            check(newer->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &newer_desc, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&out)), "buffer");
        }
        return out;
    }

    ID3D12GraphicsCommandList* record() {
        if (recording) return list.Get();
        if (!batch) take_batch();
        if (!list) check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, batch->allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "command list") && check(list.As(&barriers), "command list");
        else list->Reset(batch->allocator.Get(), nullptr);
        recording = true;
        now = {};
        ++lists; forget_bound(); moment = last_barrier = 0; scratch_used = scratch_bytes;
        ID3D12DescriptorHeap* heaps[]{views.Get(), samplers.Get()};
        list->SetDescriptorHeaps(2, heaps);
        return list.Get();
    }
    void take_batch() {
        const std::lock_guard lock(guard);
        if (free_batches.empty()) {
            batch = std::make_unique<Batch>();
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&batch->allocator)), "command allocator");
        } else { batch = std::move(free_batches.back()); free_batches.pop_back(); batch->allocator->Reset(); }
        batch->serial = ++batches;
    }
    void flush() {
        if (!batch || (!recording && batch->writes.empty())) return;
        if (recording) {
            check(list->Close(), "command list");
            ID3D12CommandList* closed[]{list.Get()};
            queue->ExecuteCommandLists(1, closed);
            check(queue->Signal(fence.Get(), ++submitted), "queue signal");
            recording = false;
        }
        batch->value = submitted;
        { const std::lock_guard lock(guard); waiting.push_back(std::move(batch)); }
        wake.notify_all();
        if (const HRESULT lost = device->GetDeviceRemovedReason(); FAILED(lost)) report("device removal", static_cast<UINT>(lost));
    }
    void wait() {
        flush();
        std::unique_lock lock(guard);
        wake.wait(lock, [&] { return waiting.empty() && finished == submitted; });
    }

    struct Upload { ID3D12Resource* resource; UINT64 offset; std::uint8_t* data; D3D12_GPU_VIRTUAL_ADDRESS address() const { return resource->GetGPUVirtualAddress() + offset; } };
    Upload upload(UINT64 bytes, UINT64 alignment) {
        record();
        if (bytes > page_bytes) {
            auto own = buffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* data = nullptr;
            own->Map(0, nullptr, &data);
            batch->kept.push_back(own);
            return {own.Get(), 0, static_cast<std::uint8_t*>(data)};
        }
        page_used = (page_used + alignment - 1) / alignment * alignment;
        if (page_used + bytes > page_bytes || !page || batch->pages.empty() || batch->pages.back() != page) {
            { const std::lock_guard lock(guard); page = nullptr; if (!free_pages.empty()) { page = std::move(free_pages.back()); free_pages.pop_back(); } }
            if (!page) page = buffer(page_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* data = nullptr;
            page->Map(0, nullptr, &data);
            page_data = static_cast<std::uint8_t*>(data);
            batch->pages.push_back(page);
            page_used = 0;
        }
        const Upload out{page.Get(), page_used, page_data + page_used};
        page_used += bytes;
        return out;
    }
    UINT take_views(UINT count) {
        record();
        while (live_views + count > view_count / 2) { wait(); record(); }
        if (next_view + count > view_count) { views_taken += view_count - next_view; next_view = 0; } // half the heap is never in use, so the start is free
        const UINT at = next_view;
        next_view += count; views_taken += count; live_views += count; batch->views += count;
        return at;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE view_cpu(UINT at) { auto h = views->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T{at} * view_step; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE view_gpu(UINT at) { auto h = views->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64{at} * view_step; return h; }

    // ---- title memory
    struct Memory { ComPtr<ID3D12Resource> resource; UINT64 offset = 0; D3D12_GPU_VIRTUAL_ADDRESS address() const { return resource->GetGPUVirtualAddress() + offset; } };
    TitleBlock* block_at(UINT64 address) {
        auto& place = block_places[(address >> 16) % block_places.size()];
        if (place && address - place->address < place->bytes) return place;
        const auto block = blocks.upper_bound(address);
        if (block == blocks.begin() || address - std::prev(block)->first >= std::prev(block)->second.bytes) return nullptr;
        return place = &std::prev(block)->second;
    }
    TitleBlock& add_block(UINT64 address, UINT64 bytes, bool watched) {
        if (blocks.erase(address)) { ++blocks_shape; block_places = {}; }
        TitleBlock& block = blocks[address];
        block.address = address; block.bytes = bytes; block.watched = watched; block.serial = ++block_serial;
        block.parts.resize((bytes + part_bytes - 1) / part_bytes);
        for (const auto& [first, end] : gpu_written) if (first < address + bytes && end > address) mark_gpu(first, end);
        return block;
    }
    bool import(TitleBlock*& block, UINT64 address) {
        if (block && block->buffer) return true;
        ComPtr<ID3D12Resource> buffer;
        UINT64 offset = 0;
        const HRESULT hr = title_memory_buffer(reinterpret_cast<const void*>(address), device.Get(), buffer, offset);
        if (FAILED(hr)) { report(hr == DXGI_ERROR_UNSUPPORTED ? "GPU use of ESRAM" : "GPU use of unknown memory", address); return false; }
        if (!block) {
            TitleMemoryBlock known;
            const bool watched = title_memory_block(address, address + 1, known) && known.address == address - offset && known.watched;
            block = &add_block(address - offset, buffer->GetDesc().Width, watched);
        }
        block->buffer = std::move(buffer);
        return true;
    }
    // Asks Windows what the title wrote to some parts since the last time.
    std::vector<void*> many;
    void look(TitleBlock& block, std::size_t first, std::size_t end) {
        for (; first < end && block.parts[first].looked == looks; ++first) {}
        for (; first < end && block.parts[end - 1].looked == looks; --end) {}
        if (first == end) return;
        ++noted;
        const auto wrote = [&](TitleBlock::Part& part) { part.written = noted; drop_copy(part); };
        const UINT64 start = first * part_bytes, bytes = (std::min)(end * part_bytes, block.bytes) - start;
        // Most memory has nothing new, and Windows takes longer the more room it is given for its answer.
        std::array<void*, 32> few;
        std::span<void*> pages = few;
        for (bool more = true; more;) {
            ULONG_PTR count = pages.size(); DWORD unit = 0;
            if (!block.watched || GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(block.address + start), bytes, pages.data(), &count, &unit)) {
                for (auto i = first; i < end; ++i) wrote(block.parts[i]);
                break;
            }
            for (ULONG_PTR i = 0; i < count; ++i) wrote(block.parts[(reinterpret_cast<UINT64>(pages[i]) - block.address) / part_bytes]);
            if ((more = count == pages.size())) {
                many.resize((std::max)(many.size(), SIZE_T(bytes / 4096 + 1)));
                pages = many;
            }
        }
        for (auto i = first; i < end; ++i) block.parts[i].looked = looks;
    }
    // The console's GPU reads its memory as fast as any; a graphics card reads the computer's much slower than its own.
    // So it gets copies of what the title leaves alone. Whether the copies of a range hold now, made if they are due.
    bool copied(TitleBlock& block, UINT64 offset, UINT64 bytes) {
        if (!copies || !block.watched || !bytes || offset + bytes > block.bytes) return false;
        const std::size_t first = offset / part_bytes, end = (offset + bytes - 1) / part_bytes + 1;
        bool all = true, due = true;
        for (auto i = first; i < end; ++i) {
            const auto& part = block.parts[i];
            all = all && part.copied; due = due && !part.gpu && (part.copied || part.next_try <= frame);
        }
        if (!all && !due) return false;
        look(block, first, end);
        all = due = true;
        for (auto i = first; i < end; ++i) {
            auto& part = block.parts[i];
            if (part.copied) continue;
            all = false;
            if (part.next_try > frame) { due = false; continue; }
            // Unwritten since the last try: worth it.
            if (part.next_try && part.written <= part.tried) continue;
            if (part.next_try) part.patience = (std::min)(part.patience * 2, Word{64});
            part.tried = noted; part.next_try = frame + part.patience;
            due = false;
        }
        if (all || !due) return all;
        if (!block.copy) {
            if (!room_for(block.bytes)) return false;
            auto copy = std::make_unique<Block>();
            copy->bytes = block.bytes;
            copy->buffer = buffer(block.bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            if (!copy->buffer) { copies = false; return false; }
            block.copy = std::move(copy);
        }
        TitleBlock* source = &block;
        if (!import(source, block.address)) return false;
        access(block, D3D12_RESOURCE_STATE_COPY_SOURCE);
        access(*block.copy, D3D12_RESOURCE_STATE_COPY_DEST);
        for (auto i = first; i < end;) {
            if (block.parts[i].copied) { ++i; continue; }
            auto last = i;
            for (; last < end && !block.parts[last].copied; ++last) { block.parts[last].copied = looks; block.parts[last].patience = 1; }
            list->CopyBufferRegion(block.copy->buffer.Get(), i * part_bytes, block.buffer.Get(), i * part_bytes, (std::min)(last * part_bytes, block.bytes) - i * part_bytes);
            i = last;
        }
        return true;
    }
    // Copies stay well within what Windows grants this program of the card's memory.
    bool room_for(UINT64 bytes) {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        return adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) && info.CurrentUsage + bytes < info.Budget / 8 * 7;
    }
    // bytes: how much of it is read, when that is known; only then a copy may stand in.
    bool memory(UINT64 address, D3D12_RESOURCE_STATES use, Memory& out, UINT64 bytes = 0) {
        TitleBlock* block = block_at(address);
        if (!import(block, address)) return false;
        out.offset = address - block->address;
        record();
        const bool stands_in = bytes && copied(*block, out.offset, bytes = (std::min)(bytes, block->bytes - out.offset));
        Block& from = stands_in ? *block->copy : *block;
        out.resource = from.buffer;
        if (making) making->memory.push_back({address, bytes, block, stands_in});
        access(from, use);
        return true;
    }
    void access(Block& block, D3D12_RESOURCE_STATES use) {
        record();
        if (block.list != lists) { block.list = lists; block.access = {}; batch->kept.push_back(block.buffer); }
        const bool writes = !read_only(use);
        if (block.access.written > last_barrier || (writes && block.access.read > last_barrier)) order();
        if (use == D3D12_RESOURCE_STATE_COPY_SOURCE || use == D3D12_RESOURCE_STATE_COPY_DEST) (writes ? block.access.written : block.access.read) = ++moment; // the copy follows at once
        else (writes ? bound_to_write : bound_to_read).push_back(&block.access);
    }
    void forget_bound() { bound_to_read.clear(); bound_to_write.clear(); }
    // Memory of the graphics card for the commands of this list alone.
    Scratch scratch(UINT64 bytes, UINT64 alignment) {
        record();
        if (bytes <= scratch_bytes) scratch_used = (scratch_used + alignment - 1) / alignment * alignment;
        if (bytes > scratch_bytes || scratch_used + bytes > scratch_bytes) {
            auto block = std::make_unique<Block>();
            const std::unique_lock lock(guard);
            const auto fits = std::ranges::find_if(free_scratch, [&](const auto& b) { return b->bytes >= bytes && b->bytes <= (std::max)(bytes * 2, scratch_bytes); });
            if (fits != free_scratch.end()) { block = std::move(*fits); free_scratch.erase(fits); block->list = 0; }
            else { block->bytes = (std::max)(bytes, scratch_bytes); block->buffer = buffer(block->bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true); }
            if (!block->buffer) return {};
            scratch_used = 0;
            batch->scratch.push_back(std::move(block));
        }
        const Scratch out{batch->scratch.back().get(), scratch_used};
        scratch_used += bytes;
        return out;
    }
    // The title gives a block of its memory back: nothing may hold on to it when this returns.
    void release(UINT64 address) {
        const auto block = blocks.find(address);
        if (block == blocks.end()) return;
        const auto buffer = std::move(block->second.buffer);
        const UINT64 limit = address + block->second.bytes;
        for (auto at = gpu_written.begin(); at != gpu_written.end() && at->first < limit;) { // new memory starts afresh
            const auto [first, end] = *at;
            if (end <= address) { ++at; continue; }
            at = gpu_written.erase(at);
            if (first < address) gpu_written.emplace(first, address);
            if (end > limit) gpu_written.emplace(limit, end);
        }
        blocks.erase(block);
        ++blocks_shape; block_places = {};
        const auto uses = [&](const std::unique_ptr<Batch>& b) { return b && std::ranges::any_of(b->kept, [&](const auto& kept) { return kept.Get() == buffer.Get(); }); };
        if (!buffer) return;
        if (uses(batch)) flush();
        const UINT64 last = submitted;
        std::unique_lock lock(guard);
        if (std::ranges::any_of(waiting, uses) || retiring_batch) wake.wait(lock, [&] { return finished >= last && !retiring_batch; });
    }
    // Memory shaders and copies wrote: the title's own writes are not all that can change a texture there.
    void written_by_gpu(UINT64 first, UINT64 bytes) {
        UINT64 end = first + bytes;
        const UINT64 serial = batch ? batch->serial : batches + 1;
        std::erase_if(pending, [&](const Pending& p) { return p.serial <= retired || (p.first == first && p.end == end); });
        pending.push_back({first, end, serial});
        auto at = gpu_written.upper_bound(first);
        if (at != gpu_written.begin() && std::prev(at)->second >= first) { --at; if (at->second >= end) return; first = at->first; }
        while (at != gpu_written.end() && at->first <= end) { end = (std::max)(end, at->second); at = gpu_written.erase(at); }
        gpu_written.emplace(first, end);
        mark_gpu(first, end);
    }
    void mark_gpu(UINT64 first, UINT64 end) { each_part(first, end, [&](TitleBlock::Part& part) { part.gpu = true; drop_copy(part); }); }
    void drop_copy(TitleBlock::Part& part) { if (part.copied) { part.copied = 0; ++copies_shape; } }
    template <class Change> void each_part(UINT64 first, UINT64 end, const Change& change) {
        auto block = blocks.upper_bound(first);
        if (block != blocks.begin()) --block;
        for (; block != blocks.end() && block->first < end; ++block)
            for (UINT64 at = (std::max)(first, block->first); at < end && at - block->first < block->second.bytes; at = at / part_bytes * part_bytes + part_bytes)
                change(block->second.parts[(at - block->first) / part_bytes]);
    }
    // The processor is about to read this memory: what the GPU still writes there has to arrive first.
    void settle(UINT64 first, UINT64 bytes) {
        if (std::ranges::any_of(pending, [&](const Pending& p) { return p.serial > retired && p.first < first + bytes && p.end > first; })) wait();
    }
    // Whether the commands wait for a value of their own that is on its way: the GPU works in order, so what follows
    // only has to stay behind what came before.
    bool ordered(UINT64 address, Word mask, Word& value) {
        const Signal& own = signal(address);
        if (own.write.address != address || own.serial <= retired) return false;
        value = static_cast<Word>(own.write.value) & mask;
        return true;
    }
    void order() {
        if (!recording) return; // lists wait for each other
        const D3D12_GLOBAL_BARRIER all{D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COMMON};
        D3D12_BARRIER_GROUP group{D3D12_BARRIER_TYPE_GLOBAL, 1};
        group.pGlobalBarriers = &all;
        barriers->Barrier(1, &group);
        last_barrier = ++moment;
    }
    // The title may have written since the commands before.
    void look_again() { ++looks; }
    // The last values the commands themselves wrote: when one is waited for, the title had nothing to do with it.
    struct Signal { MemoryWrite write; UINT64 serial = 0; };
    std::array<Signal, 256> signals{};
    Signal& signal(UINT64 address) { return signals[(address >> 2) % signals.size()]; }
    bool may_have_changed(Surface& s) {
        const UINT64 end = s.address + s.layout.bytes;
        bool changed = false;
        if (const UINT64 shape = title_memory_shape() + (blocks_shape << 32); s.memory_shape != shape) {
            s.memory_shape = shape;
            std::vector<std::pair<TitleBlock*, UINT64>> now_in;
            TitleMemoryBlock found;
            for (UINT64 at = s.address; at < end && title_memory_block(at, end, found); at = found.address + found.bytes) {
                TitleBlock* block = block_at((std::max)(at, UINT64{found.address}));
                if (!block) block = &add_block(found.address, found.bytes, found.watched);
                now_in.emplace_back(block, block->serial);
            }
            changed = now_in != s.memory || now_in.empty();
            s.memory = std::move(now_in);
        }
        for (const auto& [block, serial] : s.memory) {
            const std::size_t first = (std::max)(s.address, block->address) / part_bytes - block->address / part_bytes, last = ((std::min)(end, block->address + block->bytes) - 1 - block->address) / part_bytes + 1;
            look(*block, first, last);
            for (auto i = first; i < last && !changed; ++i) changed = block->parts[i].written > s.seen;
        }
        s.seen = noted;
        const auto after = gpu_written.lower_bound(end);
        return changed || (after != gpu_written.begin() && std::prev(after)->second > s.address);
    }
    // Elements that start where Direct3D 12 cannot put a view are used from a copy.
    Scratch whole_elements(UINT64 address, UINT64 bytes, UINT step, bool writable) {
        Memory from;
        const Scratch copy = scratch(bytes, step % 16 ? UINT64{step} * 16 : step);
        if (!copy.block || !memory(address, D3D12_RESOURCE_STATE_COPY_SOURCE, from)) return {};
        access(*copy.block, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(copy.block->buffer.Get(), copy.offset, from.resource.Get(), from.offset, bytes);
        access(*copy.block, writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (writable) returned.push_back({copy, address, bytes});
        return copy;
    }
    void drawn() { // or dispatched
        ++moment;
        for (Access* const access : bound_to_read) access->read = moment;
        for (Access* const access : bound_to_write) access->written = moment;
        forget_bound();
        for (const WholeCopy& copy : std::exchange(returned, {})) {
            written_by_gpu(copy.address, copy.bytes);
            access(*copy.from.block, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Memory to;
            if (memory(copy.address, D3D12_RESOURCE_STATE_COPY_DEST, to)) list->CopyBufferRegion(to.resource.Get(), to.offset, copy.from.block->buffer.Get(), copy.from.offset, copy.bytes);
        }
    }

    // ---- surfaces
    void transition(Surface& surface, D3D12_RESOURCE_STATES to, UINT first = 0, UINT count = ~0u) {
        std::vector<D3D12_RESOURCE_BARRIER> changed;
        if (first >= surface.states.size()) { report("part of a texture", surface.address); return; }
        count = (std::min)(count, UINT(surface.states.size()) - first);
        for (UINT i = first; i < first + count; ++i) if (surface.states[i] != to) {
            auto& barrier = changed.emplace_back();
            barrier.Transition = {surface.image.Get(), i, surface.states[i], to};
            surface.states[i] = to;
        } else if (to == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && i == first) {
            auto& barrier = changed.emplace_back();
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; barrier.UAV.pResource = surface.image.Get();
        }
        if (!changed.empty()) ++changes, record()->ResourceBarrier(UINT(changed.size()), changed.data());
    }
    bool create(Surface& s) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = s.volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : s.line ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = s.width; desc.Height = s.height; desc.DepthOrArraySize = UINT16(s.volume ? s.depth : s.layers); desc.MipLevels = UINT16(s.levels);
        desc.Format = s.format.typeless; desc.SampleDesc.Count = s.samples;
        if (s.depth_target) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        else if (s.format.block == 1) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{s.format.view ? s.format.view : s.format.typeless};
            device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support);
            if (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (s.samples == 1 && support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s.image));
        if (!check(hr, "texture")) return false;
        const UINT planes = s.format.typeless == DXGI_FORMAT_R32G8X24_TYPELESS || s.format.typeless == DXGI_FORMAT_R24G8_TYPELESS ? 2 : 1;
        s.states.assign(SIZE_T{s.levels} * (s.volume ? 1 : s.layers) * planes, D3D12_RESOURCE_STATE_COMMON);
        return true;
    }
    // Where each texel lies in title memory depends on the size of a texel, not on what it means.
    static DXGI_FORMAT stored(Word bytes) {
        return bytes == 1 ? DXGI_FORMAT_R8_UNORM : bytes == 2 ? DXGI_FORMAT_R16_UNORM : bytes == 4 ? DXGI_FORMAT_R8G8B8A8_UNORM : bytes == 8 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT;
    }
    void describe(Surface& s) {
        for (const UINT64 at : s.level_places) std::erase_if(levels[at], [&](const Level& known) { return known.surface == &s; });
        s.level_places.clear();
        if (s.samples != 1 || s.depth_target) return;
        const DXGI_FORMAT kept = s.format.block != 1 ? s.format.typeless : stored(s.format.bytes);
        s.in_memory = SUCCEEDED(s.volume ? create_xg_texture3d_layout(s.width, s.height, s.depth, s.levels, kept, D3D11_BIND_SHADER_RESOURCE, s.layout, s.tile_mode) :
            create_xg_texture_layout(s.width, s.height, s.levels, s.layers, kept, s.tile_mode, s.layout, D3D11_BIND_SHADER_RESOURCE, 1));
        if (!s.in_memory || s.levels < 2 || s.format.block != 1 || !s.layout.subresource_range) return;
        for (UINT level = 1; level < s.levels; ++level) {
            TitleTextureRange range;
            if (FAILED(s.layout.subresource_range(s.layout.context.get(), s.subresource(level, 0), &range))) continue;
            levels[s.level_places.emplace_back(s.address + range.offset)].push_back({&s, level});
        }
    }
    // The bits of one part of a texture, also between formats Direct3D 12 does not copy directly.
    void copy_part(ID3D12Resource* into, UINT to, ID3D12Resource* source, UINT from, UINT x = 0, UINT y = 0, const D3D12_BOX* box = nullptr) {
        D3D12_TEXTURE_COPY_LOCATION target_part{into, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, part{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        target_part.SubresourceIndex = to; part.SubresourceIndex = from;
        const auto desc = source->GetDesc(), wanted = into->GetDesc();
        if (desc.Format == wanted.Format) { list->CopyTextureRegion(&target_part, x, y, 0, &part, box); return; }
        D3D12_RESOURCE_DESC piece = desc;
        piece.MipLevels = 1; piece.Alignment = 0;
        if (box) { piece.Width = box->right - box->left; piece.Height = box->bottom - box->top; }
        else { const UINT level = from % desc.MipLevels; piece.Width = (std::max)(UINT64{1}, desc.Width >> level); piece.Height = (std::max)(1u, desc.Height >> level); if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) piece.DepthOrArraySize = (std::max)(UINT16{1}, UINT16(desc.DepthOrArraySize >> level)); }
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) piece.DepthOrArraySize = 1;
        D3D12_TEXTURE_COPY_LOCATION between{nullptr, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        UINT64 total = 0;
        device->GetCopyableFootprints(&piece, 0, 1, 0, &between.PlacedFootprint, nullptr, nullptr, &total);
        const Scratch memory = scratch(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (!memory.block) return;
        between.pResource = memory.block->buffer.Get(); between.PlacedFootprint.Offset = memory.offset;
        access(*memory.block, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyTextureRegion(&between, 0, 0, 0, &part, box);
        access(*memory.block, D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto& laid = between.PlacedFootprint.Footprint; // the same elements, which may stand for blocks of texels on one side
        const auto block = [](DXGI_FORMAT format) { return (format >= DXGI_FORMAT_BC1_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) || (format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB) ? 4u : 1u; };
        laid.Width = laid.Width / block(desc.Format) * block(wanted.Format); laid.Height = laid.Height / block(desc.Format) * block(wanted.Format);
        laid.Format = wanted.Format;
        list->CopyTextureRegion(&target_part, x, y, 0, &between, nullptr);
    }
    // Commands show a texture a piece at a time: a target names only the layer it draws to, a copy only the size of
    // its texels. The surface takes the larger or newer description and keeps what the GPU wrote.
    bool remake(Surface& s, const Surface& like) { // like: the size, format and use wanted, no fewer layers and levels than now
        if (s.gpu_owned) transition(s, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const auto old = s.image;
        const auto states = s.states;
        const UINT old_layers = s.layers, old_levels = s.levels;
        const bool only_format = s.width == like.width && s.height == like.height && s.layers == like.layers && s.levels == like.levels && s.depth_target == like.depth_target;
        Surface::Twin before{s.image, s.states, s.format, std::move(s.targets)};
        if (only_format && s.twin.image && s.twin.format.typeless == like.format.typeless) {
            s.image = s.twin.image; s.states = s.twin.states; s.targets = std::move(s.twin.targets);
        } else {
            Surface next;
            next.width = like.width; next.height = like.height; next.depth = s.depth; next.volume = s.volume; next.line = s.line; next.samples = s.samples;
            next.layers = like.layers; next.levels = like.levels; next.format = like.format; next.depth_target = like.depth_target;
            if (!create(next)) { s.targets = std::move(before.targets); return false; }
            s.image = next.image; s.states = next.states; s.width = next.width; s.height = next.height;
            s.layers = next.layers; s.levels = next.levels; s.depth_target = next.depth_target;
            s.targets.clear();
        }
        ++surfaces[s.address].shape; ++changes;
        const bool same_places = only_format && s.format.bytes == like.format.bytes && s.format.block == 1 && like.format.block == 1;
        s.format = like.format;
        s.twin = only_format ? std::move(before) : Surface::Twin{};
        if (!same_places) describe(s);
        s.checked = s.contents = 0;
        if (!s.gpu_owned) return true;
        if (s.in_memory && (s.layers != old_layers || s.levels != old_levels)) refresh(s); // the parts the GPU has not written
        transition(s, D3D12_RESOURCE_STATE_COPY_DEST);
        record();
        batch->kept.push_back(old);
        const UINT parts = s.volume ? 1 : old_layers, planes = UINT(states.size()) / (parts * old_levels);
        for (UINT plane = 0; plane < planes; ++plane) for (UINT layer = 0; layer < parts; ++layer) for (UINT level = 0; level < old_levels; ++level)
            copy_part(s.image.Get(), s.subresource(level, layer) + plane * s.layers * s.levels, old.Get(), level + layer * old_levels + plane * old_layers * old_levels);
        return true;
    }
    bool deepen(Surface& s, UINT layers) { Surface like; like.width = s.width; like.height = s.height; like.layers = layers; like.levels = s.levels; like.format = s.format; like.depth_target = s.depth_target; return remake(s, like); }
    // Finds the surface commands mean, or makes it. The same memory seen with another shape is another surface; when
    // the GPU wrote the first one, its pixels would have to be carried over, which is reported instead of guessed.
    // A title may put a new texture where the GPU drew an old one. A few of its words tell.
    UINT64 fingerprint(const Surface& s) {
        if (!s.in_memory) return 0;
        settle(s.address, s.layout.bytes);
        UINT64 hash = 1;
        const SIZE_T words = s.layout.bytes / 8, step = (std::max)(SIZE_T{1}, words / 256);
        const auto* const at = reinterpret_cast<const UINT64*>(s.address);
        return still_there([&] { for (SIZE_T i = 0; i < words; i += step) hash = mix(hash, at[i]); }) ? hash : 0;
    }
    void own(Surface& s) {
        if (!s.gpu_owned || s.owned != frame) { s.fingerprint = fingerprint(s); s.owned = frame; }
        s.gpu_owned = true;
    }
    void disown(Surface& s) { ++changes; s.gpu_owned = false; s.checked = s.contents = 0; }
    // Memory the copy engine wrote: textures there are read again, and those Direct3D 12 keeps apart start as it left them.
    void renewed(UINT64 first, UINT64 end, bool changed = true) { // changed: or it held the same before
        if (changed) { ++noted; each_part(first, end, [&](TitleBlock::Part& part) { part.written = noted; drop_copy(part); }); }
        for (auto at = surfaces.lower_bound(first); at != surfaces.end() && at->first < end; ++at) for (auto& s : at->second)
            if (s->in_memory) disown(*s); else if (s->address + plain_bytes(*s) <= end) start(*s);
    }
    static UINT64 plain_bytes(const Surface& s) { return UINT64{s.width} * s.height * s.format.bytes * s.samples * s.layers / (s.format.block * s.format.block); }
    // Targets whose memory cannot be read back one by one still take over a single value repeated all through it.
    void start(Surface& s) {
        const auto* const words = reinterpret_cast<const Word*>(s.address);
        const SIZE_T count = SIZE_T(plain_bytes(s) / 4);
        Word value = 0;
        bool even = count != 0;
        if (!still_there([&] { value = words[0]; for (SIZE_T i = 0; i < count && even; i += 64) even = words[i] == value; }) || !even) return;
        if (!s.depth_target) { if (value) report("filled target", s.address); return; }
        const float depth = s.format.typeless == DXGI_FORMAT_R16_TYPELESS ? float(value & 0xFFFF) / 65535 : s.format.typeless == DXGI_FORMAT_R24G8_TYPELESS ? float(value & 0xFFFFFF) / 16777215 : number(value);
        if (!(depth >= 0 && depth <= 1)) return;
        transition(s, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        for (UINT layer = 0; layer < s.layers; ++layer) record()->ClearDepthStencilView(target(s, s.format.view, 0, layer), D3D12_CLEAR_FLAG_DEPTH, depth, 0, 0, nullptr);
        own(s);
    }
    void current(Surface& s) { // the title may have written the memory since the last frame
        if (s.checked == frame) return;
        if (s.gpu_owned && s.fingerprint && s.owned != frame) {
            s.checked = frame;
            if (may_have_changed(s) && fingerprint(s) != s.fingerprint) disown(s);
        }
        if (!s.gpu_owned && s.checked != frame) refresh(s);
    }
    static bool level_like(const Level& at, Word width, Word height) { return (std::max)(1u, at.surface->width >> at.level) == width && (std::max)(1u, at.surface->height >> at.level) == height; }
    static bool level_like(const Level& at, const Surface& wanted) {
        const Surface& s = *at.surface;
        return level_like(at, wanted.width, wanted.height) && wanted.samples == 1 && !wanted.depth_target && s.volume == wanted.volume && s.line == wanted.line && s.format.typeless == wanted.format.typeless &&
            s.levels >= at.level + wanted.levels && (s.volume ? (std::max)(1u, s.depth >> at.level) == wanted.depth : s.layers >= wanted.layers);
    }
    // The GPU may have written levels as textures of their own before anything named the texture they belong to.
    void gather(Surface& s) {
        for (UINT i = 0; i < s.level_places.size(); ++i) {
            const auto here = surfaces.find(s.level_places[i]);
            if (here == surfaces.end()) continue;
            ++here->second.shape; ++changes; // views of them give way to views of this one
            for (auto& part : here->second) {
                if (!part->gpu_owned || !level_like({&s, i + 1}, *part)) continue;
                current(*part);
                if (!part->gpu_owned) continue; // the title wrote it since
                if (!s.gpu_owned && s.checked != frame) refresh(s);
                transition(*part, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(s, D3D12_RESOURCE_STATE_COPY_DEST);
                record();
                batch->kept.push_back(part->image);
                for (UINT layer = 0; layer < (s.volume ? 1 : part->layers); ++layer) for (UINT level = 0; level < part->levels; ++level)
                    copy_part(s.image.Get(), s.subresource(i + 1 + level, layer), part->image.Get(), part->subresource(level, layer));
                own(s);
                disown(*part);
            }
        }
    }
    Surface* find(const Surface& wanted, bool load, UINT* level = nullptr) { // level: what the address names may be one of a larger texture
        if (level) {
            *level = 0;
            if (const auto known = levels.find(wanted.address); known != levels.end()) for (const Level& at : known->second) if (level_like(at, wanted)) {
                *level = at.level;
                if (load) current(*at.surface);
                return at.surface;
            }
        }
        auto& here = surfaces[wanted.address];
        Surface* found = nullptr;
        for (auto& s : here) if (s->width == wanted.width && s->height == wanted.height && s->samples == wanted.samples && s->volume == wanted.volume && s->line == wanted.line && s->format.bytes == wanted.format.bytes &&
            (s->format.typeless == wanted.format.typeless || s->depth_target) && (s->depth_target || !wanted.depth_target) && s->levels >= wanted.levels && (s->volume ? s->depth == wanted.depth : s->layers >= wanted.layers)) { found = s.get(); break; }
        const auto elements = [](Word texels, const Format& format) { return (texels + format.block - 1) / format.block; };
        if (!found && wanted.samples == 1) for (auto& s : here)
            if (elements(s->width, s->format) == elements(wanted.width, wanted.format) && elements(s->height, s->format) == elements(wanted.height, wanted.format) && s->samples == 1 && s->volume == wanted.volume && s->line == wanted.line && s->depth == wanted.depth &&
                s->format.bytes == wanted.format.bytes && (s->format.block == wanted.format.block || s->format.block == 1) && (s->format.typeless == wanted.format.typeless || !wanted.depth_target)) {
                Surface like = wanted;
                like.layers = (std::max)(s->layers, wanted.layers); like.levels = (std::max)(s->levels, wanted.levels);
                if (s->depth_target) { like.format = s->format; like.depth_target = true; }
                if (remake(*s, like)) { found = s.get(); gather(*s); break; }
            }
        if (!found) {
            for (auto& s : here) if (s->gpu_owned && load) report("texture seen with another shape", wanted.address);
            auto made = std::make_unique<Surface>(wanted);
            if (!create(*made)) return nullptr;
            describe(*made);
            found = here.emplace_back(std::move(made)).get();
            ++here.shape; ++changes;
            if (found->depth_target) start(*found);
            gather(*found);
        }
        if (load) current(*found);
        return found;
    }
    void refresh(Surface& s) {
        s.checked = frame;
        if (!s.in_memory) { report("texture layout", s.address); return; }
        if (!may_have_changed(s) && s.contents) return;
        settle(s.address, s.layout.bytes);
        auto* const tiled = reinterpret_cast<std::uint8_t*>(s.address);
        UINT64 contents = 0;
        if (!hash_present(tiled, s.layout.bytes, contents)) { report("texture in released memory", s.address); return; }
        contents |= 1;
        if (contents == s.contents) return;
        s.contents = contents;
        transition(s, D3D12_RESOURCE_STATE_COPY_DEST);
        const auto desc = s.image->GetDesc();
        const UINT count = UINT(s.states.size());
        for (UINT i = 0; i < count; ++i) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            UINT rows = 0; UINT64 row = 0, total = 0;
            device->GetCopyableFootprints(&desc, i, 1, 0, &footprint, &rows, &row, &total);
            const auto at = upload(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            HRESULT copied = E_FAIL;
            if (!still_there([&] { copied = s.layout.copy(s.layout.context.get(), false, at.data, tiled, i, footprint.Footprint.RowPitch, footprint.Footprint.RowPitch * rows, nullptr); })) continue; // not loaded yet
            if (!check(copied, "texture contents")) return;
            footprint.Offset = at.offset;
            D3D12_TEXTURE_COPY_LOCATION to{s.image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{at.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.SubresourceIndex = i; from.PlacedFootprint = footprint;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
    }
    // Levels and layers have addresses of their own in clears, copies and level generation.
    bool locate(const TextureDescriptor& t, Surface*& surface, UINT& subresource) {
        const auto drawn = surfaces.find(t.address());
        if (drawn == surfaces.end() || std::ranges::none_of(drawn->second, [&](const auto& s) { return s->gpu_owned && s->width == t.width(); }))
            if (const auto known = levels.find(t.address()); known != levels.end()) for (const Level& at : known->second)
                if (level_like(at, t.width(), t.height()) && t.first_slice() < at.surface->layers) { surface = at.surface; subresource = surface->subresource(at.level, t.first_slice()); return true; }
        for (auto at = surfaces.upper_bound(t.address()); at != surfaces.begin();) {
            --at;
            if (t.address() - at->first > (256ull << 20)) break;
            for (auto& s : at->second) {
                if (s->address == t.address()) { if (s->width == t.width() * s->format.block || s->width == t.width()) {
                    if (s->volume ? t.first_slice() != 0 : t.first_slice() >= s->layers && (s->samples > 1 || !deepen(*s, t.first_slice() + 1))) { report("layer of a texture", t.address()); return false; }
                    surface = s.get(); subresource = s->subresource(0, t.first_slice()); return true;
                } continue; }
                if (!s->in_memory || !s->layout.subresource_range || t.address() - s->address >= s->layout.bytes) continue;
                for (UINT i = 0; i < s->states.size(); ++i) {
                    TitleTextureRange range;
                    if (SUCCEEDED(s->layout.subresource_range(s->layout.context.get(), i, &range)) && s->address + range.offset == t.address()) { surface = s.get(); subresource = i; return true; }
                }
            }
        }
        return false;
    }
    // The driver limits drawing to the bound targets, in one of two places.
    static std::pair<Word, Word> target_size(const State& state) {
        const Word a = state.context[reg::target_scissor + 1], b = state.context[reg::screen_scissor];
        return {b ? (std::min)(bits(a, 0, 15), bits(b, 0, 16)) : bits(a, 0, 15), b ? (std::min)(bits(a, 16, 15), bits(b, 16, 16)) : bits(a, 16, 15)};
    }
    struct Part { UINT level = 0, layer = 0; };
    Surface* color(const State& state, UINT index, Part& part, DXGI_FORMAT& view) { // the same texels can be targets of several formats
        const Word* const c = &state.context[reg::color_base + index * reg::color_stride];
        const Word info = c[reg::color_info];
        Surface want;
        want.address = std::uint64_t{c[0]} << 8;
        want.format = format_of(bits(info, 2, 5), color_number(bits(info, 8, 3)));
        want.swapped = bits(info, 11, 2) == 1 && bits(info, 2, 5) == 10;
        if (want.swapped) want.format = swapped(want.format);
        const auto [target_width, target_height] = target_size(state);
        want.width = (std::min)(target_width, (bits(c[reg::color_pitch], 0, 11) + 1) * 8); want.height = target_height;
        want.samples = 1u << bits(c[reg::color_attributes], 12, 3);
        want.tile_mode = bits(c[reg::color_attributes], 0, 5);
        part.layer = bits(c[reg::color_view], 0, 11);
        view = want.format.view;
        want.layers = part.layer + 1;
        if (!want.format.view || !want.width || !want.height) { report("color target", info); return nullptr; }
        return find(want, want.samples == 1, &part.level);
    }
    static Format swapped(Format format) {
        format.typeless = DXGI_FORMAT_B8G8R8A8_TYPELESS;
        format.view = format.view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
        return format;
    }
    Surface* depth(const State& state) {
        const Word z = state.context[reg::db_z_info], stencil = state.context[reg::db_stencil_info];
        Surface want;
        want.address = std::uint64_t{state.context[reg::db_z_base]} << 8;
        want.depth_target = true;
        const bool planes = bits(stencil, 0, 1) != 0;
        switch (bits(z, 0, 2)) {
        case 1: want.format = {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, 2}; break;
        case 2: want.format = {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, 4}; break;
        case 3: want.format = planes ? Format{DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 4} : Format{DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, 4}; break;
        default: return nullptr;
        }
        std::tie(want.width, want.height) = target_size(state);
        want.samples = 1u << bits(z, 2, 2);
        want.tile_mode = bits(z, 20, 3);
        want.layers = bits(state.context[reg::db_depth_view], 0, 11) + 1;
        if (!want.width || !want.height) { report("depth target", z); return nullptr; }
        return find(want, false);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE target(Surface& s, DXGI_FORMAT format, UINT level, UINT layer, bool read_only_depth = false) {
        const UINT64 key = UINT64(format) | (UINT64{level} << 16) | (UINT64{layer} << 32) | (UINT64{read_only_depth} << 24);
        if (const auto known = s.targets.find(key); known != s.targets.end()) return known->second;
        D3D12_CPU_DESCRIPTOR_HANDLE at{};
        if (s.depth_target) {
            if (next_depth >= 4096) { report("number of depth targets", next_depth); return at; }
            at = depths->GetCPUDescriptorHandleForHeapStart(); at.ptr += SIZE_T{next_depth++} * depth_step;
            D3D12_DEPTH_STENCIL_VIEW_DESC desc{format};
            if (s.samples > 1) desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            else { desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY; desc.Texture2DArray = {level, layer, 1}; }
            device->CreateDepthStencilView(s.image.Get(), &desc, at);
        } else {
            if (next_target >= 16384) { report("number of color targets", next_target); return at; }
            at = targets->GetCPUDescriptorHandleForHeapStart(); at.ptr += SIZE_T{next_target++} * target_step;
            D3D12_RENDER_TARGET_VIEW_DESC desc{format};
            if (s.volume) { desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D; desc.Texture3D = {level, layer, 1}; }
            else if (s.samples > 1) desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
            else { desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY; desc.Texture2DArray = {level, layer, 1, 0}; }
            device->CreateRenderTargetView(s.image.Get(), &desc, at);
        }
        return s.targets.emplace(key, at).first->second;
    }
    void clear(Surface& s, Part part, DXGI_FORMAT view, const std::array<float, 4>& color) {
        transition(s, D3D12_RESOURCE_STATE_RENDER_TARGET, s.subresource(part.level, part.layer), 1);
        record()->ClearRenderTargetView(target(s, view, part.level, part.layer), color.data(), 0, nullptr);
        own(s);
    }
    // A compressed clear only marks the target's metadata; the color arrives with the next use of the target.
    void settle(const State& state, UINT index, Surface& s, Part part, DXGI_FORMAT view) {
        const Word* const c = &state.context[reg::color_base + index * reg::color_stride];
        const UINT64 metadata = std::uint64_t{c[reg::color_cmask]} << 8;
        if (!bits(c[reg::color_info], 13, 1) || !cleared.erase(metadata)) return;
        std::array<float, 4> value{};
        if (!unpack(c[reg::color_info], &c[reg::color_clear], value)) { report("clear color format", c[reg::color_info]); return; }
        clear(s, part, view, value);
    }
    static bool unpack(Word info, const Word* packed, std::array<float, 4>& out) {
        const Word data = bits(info, 2, 5), kind = bits(info, 8, 3);
        const auto half = [](Word h) { const Word e = bits(h, 10, 5), m = bits(h, 0, 10); const float v = e == 31 ? (m ? NAN : INFINITY) : e ? std::ldexp(float(m | 1024), int(e) - 25) : std::ldexp(float(m), -24); return h & 0x8000 ? -v : v; };
        const auto srgb = [&](float v) { return kind == 6 ? (v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f)) : v; };
        if (kind == 4) { // integer targets take the numbers themselves
            constexpr Word sizes[][4]{{8}, {16}, {8, 8}, {32}, {16, 16}, {}, {}, {}, {10, 10, 10, 2}, {8, 8, 8, 8}, {32, 32}, {16, 16, 16, 16}};
            if (data < 1 || data > std::size(sizes) || !sizes[data - 1][0]) return false;
            const UINT64 all = packed[0] | UINT64{packed[1]} << 32;
            for (int i = 0, at = 0; i < 4 && sizes[data - 1][i]; at += sizes[data - 1][i++]) out[i] = float(all >> at & ((1ull << sizes[data - 1][i]) - 1));
            return true;
        }
        switch (data) {
        case 10: if (kind != 0 && kind != 6) return false; for (int i = 0; i < 4; ++i) out[i] = float(bits(packed[0], i * 8, 8)) / 255; for (int i = 0; i < 3; ++i) out[i] = srgb(out[i]); if (bits(info, 11, 2) == 1) std::swap(out[0], out[2]); return true;
        case 9: if (kind != 0) return false; for (int i = 0; i < 3; ++i) out[i] = float(bits(packed[0], i * 10, 10)) / 1023; out[3] = float(packed[0] >> 30) / 3; return true;
        case 12: if (kind != 7) return false; for (int i = 0; i < 4; ++i) out[i] = half(bits(packed[i / 2], (i & 1) * 16, 16)); return true;
        case 5: if (kind != 7) return false; for (int i = 0; i < 2; ++i) out[i] = half(bits(packed[0], i * 16, 16)); return true;
        case 4: if (kind != 7) return false; out[0] = number(packed[0]); return true;
        case 11: if (kind != 7) return false; out[0] = number(packed[0]); out[1] = number(packed[1]); return true;
        case 1: if (kind != 0) return false; out[0] = float(packed[0] & 255) / 255; return true;
        case 2: if (kind == 7) out[0] = half(packed[0] & 0xffff); else if (kind == 0) out[0] = float(packed[0] & 0xffff) / 65535; else return false; return true;
        case 6: if (kind != 7) return false; { const auto tiny_float = [](Word v, int mantissa) { const Word e = v >> mantissa, m = v & ((1u << mantissa) - 1); return e ? std::ldexp(float(m | (1u << mantissa)), int(e) - 15 - mantissa) : std::ldexp(float(m), -14 - mantissa); };
            out = {tiny_float(bits(packed[0], 0, 11), 6), tiny_float(bits(packed[0], 11, 11), 6), tiny_float(bits(packed[0], 22, 10), 5), 1}; } return true;
        default: return false;
        }
    }

    // ---- shaders
    Shader* shader(const std::shared_ptr<const ShaderSource>& source) {
        auto& known = shaders[source->id];
        if (known) return known->id ? known.get() : nullptr;
        known = std::make_unique<Shader>();
        known->code = source->code;
        ComPtr<ID3D11ShaderReflection> reflection;
        D3D11_SHADER_DESC desc{};
        static const HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        static const auto reflect = reinterpret_cast<decltype(&D3DReflect)>(compiler ? GetProcAddress(compiler, "D3DReflect") : nullptr);
        if (!reflect) { report("shader reflection", 0); return nullptr; }
        if (!check(reflect(known->code.data(), known->code.size(), IID_PPV_ARGS(&reflection)), "shader") || !check(reflection->GetDesc(&desc), "shader")) return nullptr;
        std::vector<D3D11_SHADER_INPUT_BIND_DESC> found(desc.BoundResources);
        for (UINT i = 0; i < desc.BoundResources; ++i) reflection->GetResourceBindingDesc(i, &found[i]);
        if (!check(translate_reference_shader(known->code, desc.Creator), "shader translation") || !check(add_declared_bindings(known->code, found), "shader bindings")) return nullptr;
        if (source->stage == stage_pixel) drop_unread_inputs(known->code);
        for (const auto& b : found) for (UINT i = 0; i < (std::max)(1u, b.BindCount); ++i) {
            const Binding binding{b.Type, b.BindPoint + i, b.NumSamples, b.Dimension, (b.uFlags & D3D_SIF_COMPARISON_SAMPLER) != 0, b.ReturnType};
            switch (b.Type) {
            case D3D_SIT_CBUFFER: known->constants.push_back(binding); break;
            case D3D_SIT_SAMPLER: known->samplers.push_back(binding); break;
            case D3D_SIT_TBUFFER: case D3D_SIT_TEXTURE: case D3D_SIT_STRUCTURED: case D3D_SIT_BYTEADDRESS: known->inputs.push_back(binding); break;
            default: known->outputs.push_back(binding);
            }
        }
        if (source->stage == stage_vertex) for (UINT i = 0; i < desc.InputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC p{};
            if (!check(reflection->GetInputParameterDesc(i, &p), "shader") || p.SystemValueType != D3D_NAME_UNDEFINED) continue;
            const DXGI_FORMAT format = p.ComponentType == D3D_REGISTER_COMPONENT_FLOAT32 ? DXGI_FORMAT_R32G32B32A32_FLOAT : p.ComponentType == D3D_REGISTER_COMPONENT_UINT32 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_SINT;
            known->attribute_registers.push_back(p.Register);
            known->attributes.push_back({p.SemanticName, p.SemanticIndex, format, unbound_slot, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
        }
        known->reflection = reflection;
        known->id = source->id;
        return known.get();
    }
    // Of the shaders a program may be, the ones that speak of the same things as those of the stage next to it.
    struct Pair { Shader *before = nullptr, *after = nullptr; std::shared_ptr<const Places> before_places, after_places; UINT64 recorded = 0; };
    std::unordered_map<UINT64, Pair> pairs;
    const Pair& paired(const Program& before, const Program& after) {
        Pair& known = pairs[mix(reinterpret_cast<UINT64>(before.compiled.get()), reinterpret_cast<UINT64>(after.compiled.get()))];
        if (known.recorded == recorded_shaders()) return known;
        std::size_t best = ~std::size_t{0};
        for (const auto& a : shaders_alike(before)) for (const auto& b : shaders_alike(after)) {
            Shader *const first = shader(a.shader), *const second = shader(b.shader);
            if (!first || !second) continue;
            const std::size_t apart = unmatched(*first, *second).size();
            if (apart < best) { best = apart; known.before = first; known.after = second; known.before_places = a.places; known.after_places = b.places; }
        }
        known.recorded = recorded_shaders();
        return known;
    }
    static std::vector<D3D11_SIGNATURE_PARAMETER_DESC> unmatched(const Shader& before, const Shader& ps) { // what it reads that nobody writes
        std::vector<D3D11_SIGNATURE_PARAMETER_DESC> out;
        D3D11_SHADER_DESC writes{}, reads{};
        before.reflection->GetDesc(&writes); ps.reflection->GetDesc(&reads);
        for (UINT i = 0; i < reads.InputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC in{}, other{};
            if (FAILED(ps.reflection->GetInputParameterDesc(i, &in)) || in.SystemValueType != D3D_NAME_UNDEFINED || !in.ReadWriteMask) continue;
            bool written = false;
            for (UINT o = 0; o < writes.OutputParameters && !written; ++o)
                written = SUCCEEDED(before.reflection->GetOutputParameterDesc(o, &other)) && other.SemanticIndex == in.SemanticIndex && !_stricmp(other.SemanticName, in.SemanticName);
            if (!written) out.push_back(in);
        }
        return out;
    }
    static constexpr UINT unbound_slot = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1;
    Layout* layout(const Shader* first, const Shader* second, const Shader* third = nullptr) {
        auto& known = layouts[mix(mix(first ? first->id : 0, second ? second->id : 0), third ? third->id : 0)];
        if (known) return known->root ? known.get() : nullptr;
        known = std::make_unique<Layout>();
        std::vector<D3D12_ROOT_PARAMETER> parameters;
        std::deque<std::vector<D3D12_DESCRIPTOR_RANGE>> ranges;
        const Shader* const used[]{first, second, third};
        for (int i = 0; i < 3; ++i) if (const Shader* const s = used[i]) {
            const auto visibility = !second ? D3D12_SHADER_VISIBILITY_ALL : i == 2 ? D3D12_SHADER_VISIBILITY_GEOMETRY : i ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_VERTEX;
            if (!s->constants.empty()) known->constants[i] = int(parameters.size());
            for (const auto& c : s->constants) { auto& p = parameters.emplace_back(); p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p.Descriptor = {c.slot, 0}; p.ShaderVisibility = visibility; }
            const auto table = [&](const std::vector<Binding>& all, D3D12_DESCRIPTOR_RANGE_TYPE type, int& out) {
                if (all.empty()) return;
                out = int(parameters.size());
                auto& list_of = ranges.emplace_back();
                for (UINT k = 0; k < all.size(); ++k) list_of.push_back({type, 1, all[k].slot, 0, k});
                auto& p = parameters.emplace_back(); p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p.DescriptorTable = {UINT(list_of.size()), list_of.data()}; p.ShaderVisibility = visibility;
            };
            table(s->inputs, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, known->inputs[i]);
            table(s->outputs, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, known->outputs[i]);
            table(s->samplers, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, known->samplers[i]);
        }
        const D3D12_ROOT_SIGNATURE_DESC desc{UINT(parameters.size()), parameters.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        ComPtr<ID3DBlob> serialized;
        if (!check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr), "root signature") ||
            !check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&known->root)), "root signature")) return nullptr;
        return known.get();
    }

    // ---- bindings
    void show(const KnownView& view, D3D12_CPU_DESCRIPTOR_HANDLE at) {
        auto from = kept_views->GetCPUDescriptorHandleForHeapStart(); from.ptr += SIZE_T{view.slot} * view_step;
        device->CopyDescriptorsSimple(1, at, from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    void keep(const ViewKey& key, KnownView view, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) {
        const auto old = known_views.find(key);
        if (old == known_views.end() && known_views.size() == kept_view_count) known_views.clear(); // starts over
        view.slot = old == known_views.end() ? UINT(known_views.size()) : old->second.slot;
        auto at = kept_views->GetCPUDescriptorHandleForHeapStart(); at.ptr += SIZE_T{view.slot} * view_step;
        device->CreateShaderResourceView(resource, &desc, at);
        known_views.insert_or_assign(key, view);
    }
    void buffer_view(const Binding& b, const BufferDescriptor& v, bool writable, D3D12_CPU_DESCRIPTOR_HANDLE at, Word counter) {
        bool lasting = !writable;
        const Format format = format_of(v.data_format(), v.number_format());
        const bool raw = b.type == D3D_SIT_BYTEADDRESS || b.type == D3D_SIT_UAV_RWBYTEADDRESS;
        const bool typed = b.type == D3D_SIT_TEXTURE || b.type == D3D_SIT_TBUFFER || b.type == D3D_SIT_UAV_RWTYPED;
        const UINT step = raw ? 4 : typed ? format.bytes : (b.stride ? b.stride : v.stride());
        D3D12_SHADER_RESOURCE_VIEW_DESC read{typed ? format.view : raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        D3D12_UNORDERED_ACCESS_VIEW_DESC write_to{read.Format, D3D12_UAV_DIMENSION_BUFFER};
        read.Buffer.StructureByteStride = write_to.Buffer.StructureByteStride = raw || typed ? 0 : step;
        read.Buffer.Flags = raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
        write_to.Buffer.Flags = raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
        if (typed && !format.view) { if (!v.empty()) report("buffer format", v.w[3]); read.Format = write_to.Format = DXGI_FORMAT_R32_FLOAT; }
        Memory from;
        if (v.empty() || !step || !memory(v.address(), writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, from, writable ? 0 : v.bytes())) {
            if (!read.Buffer.StructureByteStride && read.Format == DXGI_FORMAT_UNKNOWN) read.Format = write_to.Format = DXGI_FORMAT_R32_FLOAT;
            if (writable) device->CreateUnorderedAccessView(nullptr, nullptr, &write_to, at); else device->CreateShaderResourceView(nullptr, &read, at);
            return;
        }
        ViewKey key{{v.w[0], v.w[1], v.w[2], v.w[3], Word(b.type), Word(b.dimension), b.stride}, UINT64{1} << 32};
        if (!writable) {
            key.words[7] = from.resource != block_at(v.address())->buffer;
            if (const auto known = known_views.find(key); known != known_views.end() && known->second.shape == blocks_shape) { show(known->second, at); return; }
        }
        ID3D12Resource* resource = from.resource.Get();
        UINT64 offset = from.offset;
        const UINT64 bytes = (std::min)(v.bytes(), resource->GetDesc().Width - offset);
        if (writable) written_by_gpu(v.address(), bytes);
        if (offset % (raw ? 16 : step)) { // Direct3D 12 views start at whole elements; the console's anywhere
            const Scratch copy = whole_elements(v.address(), bytes, raw ? 16 : step, writable);
            if (!copy.block) return;
            resource = copy.block->buffer.Get(); offset = copy.offset;
            lasting = false;
        }
        read.Buffer.FirstElement = write_to.Buffer.FirstElement = offset / step;
        read.Buffer.NumElements = write_to.Buffer.NumElements = UINT(bytes / step);
        const bool counted = b.type == D3D_SIT_UAV_APPEND_STRUCTURED || b.type == D3D_SIT_UAV_CONSUME_STRUCTURED || b.type == D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER;
        if (counted && shared(D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) write_to.Buffer.CounterOffsetInBytes = UINT64{counter / 4} * D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT;
        if (writable) device->CreateUnorderedAccessView(resource, counted ? counters.Get() : nullptr, &write_to, at);
        else if (lasting) { keep(key, {0, blocks_shape}, resource, read); show(known_views[key], at); }
        else { making = nullptr; device->CreateShaderResourceView(resource, &read, at); }
    }
    Surface* texture(const TextureDescriptor& t, UINT& base) { // base: the level its first one is
        Surface want;
        want.address = t.address();
        want.format = format_of(t.data_format(), t.number_format());
        const bool samples = t.type() >= 14;
        want.volume = t.type() == 10;
        want.line = t.type() == 8 || t.type() == 12;
        want.width = t.width(); want.height = want.line ? 1 : t.height();
        want.depth = want.volume ? t.depth() : 1;
        want.levels = samples ? 1 : t.last_level() + 1; want.samples = samples ? 1u << t.last_level() : 1;
        want.layers = t.type() == 11 ? (std::max)(6u, t.last_slice() + 1) : t.type() >= 11 && t.type() != 14 ? t.last_slice() + 1 : 1;
        want.tile_mode = t.tile_mode();
        if (!want.format.view) { report("texture format", t.data_format() | (t.number_format() << 8)); return nullptr; }
        for (auto& s : surfaces[want.address]) if (s->swapped && t.data_format() == 10) want.format = swapped(want.format);
        return find(want, !samples, &base);
    }
    void texture_view(const Binding& b, const TextureDescriptor& t, bool writable, D3D12_CPU_DESCRIPTOR_HANDLE at, D3D12_RESOURCE_STATES state) {
        const ViewKey key{t.w, UINT64(b.dimension)};
        if (!writable) if (const auto known = known_views.find(key); known != known_views.end()) {
            const KnownView view = known->second;
            if (!view.surface) { show(view, at); return; } // reads as zero
            if (view.shape == view.place->shape) {
                if (t.type() < 14) current(*view.surface);
                if (view.shape == view.place->shape) { transition(*view.surface, state); show(view, at); if (making) making->textures.push_back({view, t.type() < 14}); return; }
            }
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC read{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SRV_DIMENSION(b.dimension), D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        D3D12_UNORDERED_ACCESS_VIEW_DESC write_to{DXGI_FORMAT_R32_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
        switch (b.dimension) {
        case D3D_SRV_DIMENSION_TEXTURE1D: write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D; break;
        case D3D_SRV_DIMENSION_TEXTURE1DARRAY: write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY; break;
        case D3D_SRV_DIMENSION_TEXTURE2DARRAY: write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY; break;
        case D3D_SRV_DIMENSION_TEXTURE3D: write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D; break;
        default: break;
        }
        UINT base = 0;
        Surface* s = t.empty() ? nullptr : texture(t, base);
        // A program may find a texture of a kind it cannot read; Direct3D 12 takes no such view.
        if (s && !(b.dimension == D3D_SRV_DIMENSION_TEXTURE3D ? s->volume : b.dimension == D3D_SRV_DIMENSION_TEXTURE1D || b.dimension == D3D_SRV_DIMENSION_TEXTURE1DARRAY ? s->line :
            b.dimension == D3D_SRV_DIMENSION_TEXTURE2DMS || b.dimension == D3D_SRV_DIMENSION_TEXTURE2DMSARRAY ? s->samples > 1 : !s->volume && !s->line && s->samples == 1 &&
            (b.dimension != D3D_SRV_DIMENSION_TEXTURECUBE && b.dimension != D3D_SRV_DIMENSION_TEXTURECUBEARRAY || s->layers >= t.first_slice() + 6 && s->width == s->height))) { report("texture of another kind than the program reads", t.address()); s = nullptr; }
        if (s && writable && !(s->image->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) { report("program that writes this texture", t.address()); s = nullptr; }
        if (!s) {
            if (writable) device->CreateUnorderedAccessView(nullptr, nullptr, &write_to, at); else device->CreateShaderResourceView(nullptr, &read, at);
            if (!writable && t.empty()) keep(key, {}, nullptr, read); else making = nullptr;
            return;
        }
        DXGI_FORMAT format = format_of(t.data_format(), t.number_format()).view;
        if (s->swapped) format = swapped(format_of(t.data_format(), t.number_format())).view;
        if (s->depth_target) format = s->format.typeless == DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_R16_UNORM : s->format.typeless == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS :
            s->format.typeless == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
        const UINT first = base + t.first_level(), mips = t.type() >= 14 ? 1 : base + t.last_level() - first + 1, slice = t.first_slice();
        const UINT slices = s->volume ? 1 : (std::max)(1u, (std::min)(s->layers, t.last_slice() + 1) - slice);
        if (!writable) transition(*s, state);
        else for (UINT i = 0; i < slices; ++i) transition(*s, state, s->subresource(first, s->volume ? 0 : slice + i), 1); // it may read another level meanwhile
        if (writable) {
            write_to.Format = format;
            switch (write_to.ViewDimension) {
            case D3D12_UAV_DIMENSION_TEXTURE2D: write_to.Texture2D = {first, 0}; if (slice) { write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY; write_to.Texture2DArray = {first, slice, 1, 0}; } break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: write_to.Texture2DArray = {first, slice, slices, 0}; break;
            case D3D12_UAV_DIMENSION_TEXTURE1D: write_to.Texture1D = {first}; if (slice) { write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY; write_to.Texture1DArray = {first, slice, 1}; } break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: write_to.Texture1DArray = {first, slice, slices}; break;
            case D3D12_UAV_DIMENSION_TEXTURE3D: write_to.Texture3D = {first, 0, UINT_MAX}; break;
            default: break;
            }
            own(*s);
            device->CreateUnorderedAccessView(s->image.Get(), nullptr, &write_to, at);
            return;
        }
        UINT mapping[4]{};
        for (unsigned i = 0; i < 4; ++i) {
            const Word from = t.swizzle(i);
            UINT component = from >= 4 ? from - 4 : from == 1 ? 5 : 4;
            if (s->swapped && from >= 4 && component != 3) component = component == 1 ? 1 : 2 - component;
            mapping[i] = component;
        }
        read.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(mapping[0], mapping[1], mapping[2], mapping[3]);
        read.Format = format;
        const float least = (std::min)(base + t.least_level(), float(first + mips - 1));
        switch (read.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE2D: if (slice) { read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; read.Texture2DArray = {first, mips, slice, 1, 0, least}; } else read.Texture2D = {first, mips, 0, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: read.Texture2DArray = {first, mips, slice, slices, 0, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE1D: if (slice) { read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY; read.Texture1DArray = {first, mips, slice, 1, least}; } else read.Texture1D = {first, mips, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: read.Texture1DArray = {first, mips, slice, slices, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE3D: read.Texture3D = {first, mips, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE: read.TextureCube = {first, mips, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: read.TextureCubeArray = {first, mips, slice, slices / 6, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMS: break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: read.Texture2DMSArray = {slice, slices}; break;
        default: break;
        }
        const Place& place = surfaces[s->address];
        const KnownView made{0, place.shape, &place, s};
        keep(key, made, s->image.Get(), read);
        show(known_views[key], at);
        if (making) making->textures.push_back({made, t.type() < 14});
    }
    D3D12_SAMPLER_DESC sampler(const std::array<Word, 4>& w, bool compare) {
        D3D12_SAMPLER_DESC out{};
        const auto address = [&](unsigned at) {
            switch (bits(w[0], at, 3)) {
            case 0: return D3D12_TEXTURE_ADDRESS_MODE_WRAP; case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR; case 2: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            case 3: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE; default: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
            }
        };
        out.AddressU = address(0); out.AddressV = address(3); out.AddressW = address(6);
        const Word mag = bits(w[2], 20, 2), min = bits(w[2], 22, 2), mip = bits(w[2], 26, 2);
        const auto reduction = compare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
        out.MaxAnisotropy = 1u << (std::min)(4u, bits(w[0], 9, 3));
        out.Filter = mag >= 2 || min >= 2 ? D3D12_ENCODE_ANISOTROPIC_FILTER(reduction) :
            D3D12_ENCODE_BASIC_FILTER(min ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, mag ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, mip == 2 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, reduction);
        out.ComparisonFunc = D3D12_COMPARISON_FUNC(bits(w[0], 12, 3) + 1);
        out.MinLOD = float(bits(w[1], 0, 12)) / 256;
        out.MaxLOD = mip ? float(bits(w[1], 12, 12)) / 256 : out.MinLOD;
        out.MipLODBias = float(int(bits(w[2], 0, 14) << 18) >> 18) / 256;
        const Word border = w[3] >> 30;
        for (int i = 0; i < 4; ++i) out.BorderColor[i] = border == 2 || (border == 1 && i == 3) ? 1.0f : 0.0f;
        return out;
    }
    // Whether a table can be shown again as it is; what it names is then ready to be read.
    bool again(KnownTable& table) {
        constexpr auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (views_taken - table.at > view_count / 2 - 4096 || table.blocks_shape != blocks_shape) return false; // the views of lists on their way are never half a heap old
        if (table.changes != changes) {
            for (const auto& [view, titles] : table.textures) if (view.shape != view.place->shape) return false;
            for (const auto& [view, titles] : table.textures) {
                if (titles) current(*view.surface);
                if (view.shape != view.place->shape) return false;
                transition(*view.surface, state);
            }
            table.changes = changes;
        }
        if (table.looked != looks || table.copies_shape != copies_shape) {
            for (const auto& use : table.memory) if (copied(*use.block, use.address - use.block->address, use.bytes) != use.copied) return false;
            table.looked = looks; table.copies_shape = copies_shape;
        }
        for (const auto& use : table.memory) access(use.copied ? *use.block->copy : *use.block, state);
        return true;
    }
    void bind(const Shader& s, const Layout& l, int index, const Table* table, const Places& places, bool compute) {
        static const Table nothing;
        if (!table) table = &nothing;
        const auto fetch = [&](const auto& slots, UINT slot, auto& out) { return slot < slots.size() && slots[slot] != Places::absent && table->read(slots[slot], out); };
        for (UINT i = 0; i < s.constants.size(); ++i) {
            BufferDescriptor v;
            D3D12_GPU_VIRTUAL_ADDRESS at = zero->GetGPUVirtualAddress();
            if (fetch(places.constants, s.constants[i].slot, v) && !v.empty()) {
                Memory from;
                if (memory(v.address(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, from, (std::min)(UINT64{65536}, v.bytes()))) {
                    at = from.address();
                    if (at % 256) { const UINT64 bytes = (std::min)(UINT64{65536}, v.bytes()); const auto copy = upload((bytes + 255) & ~255ull, 256); std::memcpy(copy.data, reinterpret_cast<const void*>(v.address()), bytes); at = copy.address(); }
                }
            }
            if (compute) list->SetComputeRootConstantBufferView(l.constants[index] + i, at); else list->SetGraphicsRootConstantBufferView(l.constants[index] + i, at);
        }
        const auto resources = [&](const std::vector<Binding>& all, int parameter, bool writable) {
            if (all.empty()) return;
            const auto set = [&](UINT at) { if (compute) list->SetComputeRootDescriptorTable(parameter, view_gpu(at)); else list->SetGraphicsRootDescriptorTable(parameter, view_gpu(at)); };
            KnownTable fresh;
            UINT64 key = 0;
            if (!writable) {
                key = reinterpret_cast<UINT64>(&all);
                for (const Binding& b : all) {
                    if (b.slot >= places.textures.size() || places.textures[b.slot] == Places::absent) { key = mix(key, 1); continue; }
                    const bool whole = b.slot < places.whole_textures.size() && places.whole_textures[b.slot];
                    std::array<UINT64, 4> words{};
                    if (whole) (void)table->read(places.textures[b.slot], words); else { std::array<UINT64, 2> half{}; if (table->read(places.textures[b.slot], half)) std::copy(half.begin(), half.end(), words.begin()); }
                    key = mix(key, whole ? 2 : 3);
                    for (const UINT64 w : words) key = mix(key, w);
                }
                record();
                if (const auto known = known_tables.find(key); known != known_tables.end() && again(known->second)) { set(UINT(known->second.at % view_count)); return; }
                making = &fresh;
            }
            const UINT first = take_views(UINT(all.size()));
            fresh.at = views_taken - all.size();
            for (UINT i = 0; i < all.size(); ++i) {
                TextureDescriptor t;
                BufferDescriptor v;
                const bool whole = writable ? all[i].slot < places.whole_images.size() && places.whole_images[all[i].slot] : all[i].slot < places.whole_textures.size() && places.whole_textures[all[i].slot];
                const auto read = [&](auto& out) { return writable ? fetch(places.images, all[i].slot, out) : fetch(places.textures, all[i].slot, out); };
                if (!whole) (void)read(v); else if (read(t)) std::copy_n(t.w.begin(), 4, v.w.begin());
                const bool buffer_type = all[i].type != D3D_SIT_TEXTURE && all[i].type != D3D_SIT_UAV_RWTYPED ? true : all[i].dimension == D3D_SRV_DIMENSION_BUFFER || all[i].dimension == D3D_SRV_DIMENSION_BUFFEREX;
                if (buffer_type && v.w[3] >> 31) v = {}; // a texture left bound where the program reads a buffer
                if (buffer_type) buffer_view(all[i], v, writable, view_cpu(first + i), (compute ? 0x100 : 0) + all[i].slot * 4); // the driver's places for the counters
                else texture_view(all[i], whole && t.texture() ? t : TextureDescriptor{}, writable, view_cpu(first + i),
                    writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            set(first);
            if (making) {
                making = nullptr;
                fresh.changes = 0; fresh.blocks_shape = blocks_shape; fresh.count = UINT(all.size());
                fresh.looked = looks; fresh.copies_shape = copies_shape;
                if (known_tables.size() > view_count / 8) known_tables.clear();
                known_tables.insert_or_assign(key, std::move(fresh));
            }
        };
        resources(s.inputs, l.inputs[index], false);
        resources(s.outputs, l.outputs[index], true);
        if (!s.samplers.empty()) {
            std::array<std::array<Word, 4>, D3D12_COMMONSHADER_SAMPLER_SLOT_COUNT> all_words{};
            const std::span words(all_words.data(), s.samplers.size());
            UINT64 key = words.size();
            for (UINT i = 0; i < words.size(); ++i) {
                (void)fetch(places.samplers, s.samplers[i].slot, words[i]);
                for (const Word w : words[i]) key = mix(key, w);
                key = mix(key, s.samplers[i].compare);
            }
            auto known = sampler_tables.find(key);
            if (known == sampler_tables.end()) {
                if (next_sampler + words.size() > sampler_count) { report("number of sampler tables", next_sampler); return; }
                auto cpu = samplers->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += SIZE_T{next_sampler} * sampler_step;
                auto gpu = samplers->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += UINT64{next_sampler} * sampler_step;
                for (UINT i = 0; i < words.size(); ++i, cpu.ptr += sampler_step) { const auto desc = sampler(words[i], s.samplers[i].compare); device->CreateSampler(&desc, cpu); }
                next_sampler += UINT(words.size());
                known = sampler_tables.emplace(key, gpu).first;
            }
            if (compute) list->SetComputeRootDescriptorTable(l.samplers[index], known->second);
            else if (now.samplers[index] != known->second.ptr) { list->SetGraphicsRootDescriptorTable(l.samplers[index], known->second); now.samplers[index] = known->second.ptr; }
        }
    }

    // ---- draws
    static D3D12_BLEND blend_factor(Word f) {
        constexpr D3D12_BLEND table[]{D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA,
            D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_DEST_COLOR, D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR,
            D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_INV_SRC1_COLOR, D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_INV_SRC1_ALPHA, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR};
        return f < _countof(table) ? table[f] : D3D12_BLEND_ONE;
    }
    static D3D12_BLEND alpha_factor(D3D12_BLEND f) { // the console also takes the color factors here
        switch (f) {
        case D3D12_BLEND_SRC_COLOR: return D3D12_BLEND_SRC_ALPHA; case D3D12_BLEND_INV_SRC_COLOR: return D3D12_BLEND_INV_SRC_ALPHA;
        case D3D12_BLEND_DEST_COLOR: return D3D12_BLEND_DEST_ALPHA; case D3D12_BLEND_INV_DEST_COLOR: return D3D12_BLEND_INV_DEST_ALPHA;
        case D3D12_BLEND_SRC1_COLOR: return D3D12_BLEND_SRC1_ALPHA; case D3D12_BLEND_INV_SRC1_COLOR: return D3D12_BLEND_INV_SRC1_ALPHA;
        default: return f;
        }
    }
    static D3D12_BLEND_OP blend_op(Word op) {
        constexpr D3D12_BLEND_OP table[]{D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX, D3D12_BLEND_OP_REV_SUBTRACT};
        return op < 5 ? table[op] : D3D12_BLEND_OP_ADD;
    }
    static D3D12_STENCIL_OP stencil_op(Word op) {
        switch (op) {
        case 0: return D3D12_STENCIL_OP_KEEP; case 1: return D3D12_STENCIL_OP_ZERO; case 3: case 4: return D3D12_STENCIL_OP_REPLACE; case 5: return D3D12_STENCIL_OP_INCR_SAT; case 6: return D3D12_STENCIL_OP_DECR_SAT;
        case 7: return D3D12_STENCIL_OP_INVERT; case 8: return D3D12_STENCIL_OP_INCR; case 9: return D3D12_STENCIL_OP_DECR; default: return D3D12_STENCIL_OP_KEEP;
        }
    }

    void draw(const State& state, const Draw& call) {
        if (!device || (!call.arguments && (!call.count || !call.instances))) return;
        const auto& c = state.context;
        const Word stages = c[reg::stages];
        const bool geometry_stage = bits(stages, 5, 1) != 0;
        if (bits(stages, 0, 3) || bits(stages, 3, 2) == 1) { report("tessellation", stages); return; }
        const UINT64 vertex_program = geometry_stage ? std::uint64_t{state.shader[shader::export_program]} << 8 : state.programs[stage_vertex];
        const Program vertex = find_program(stage_vertex, vertex_program);
        const Program geometry = geometry_stage ? find_program(stage_geometry, state.programs[stage_geometry]) : Program{};
        if (geometry_stage && !geometry.shader) { report("geometry program", state.programs[stage_geometry]); return; }
        // A depth-only draw leaves the last pixel program in place but asks nothing of it.
        const bool shades = c[reg::pixel_color_format] || c[reg::pixel_depth_format] || c[reg::db_shader_control];
        const Program pixel = shades && state.programs[stage_pixel] ? find_program(stage_pixel, state.programs[stage_pixel]) : Program{};
        if (!vertex.shader) { report("vertex program", vertex_program); return; }
        const Word mask = shades && bits(c[reg::color_control], 4, 3) ? c[reg::cb_target_mask] & c[reg::cb_shader_mask] : 0;
        std::array<Surface*, 8> colors{};
        std::array<Part, 8> parts{};
        std::array<DXGI_FORMAT, 8> formats{};
        UINT color_count = 0;
        Word width = 16384, height = 16384;
        for (UINT i = 0; i < 8; ++i) {
            const Word* const target_words = &c[reg::color_base + i * reg::color_stride];
            if (!bits(mask, i * 4, 4) || !bits(target_words[reg::color_info], 2, 5) || !target_words[0]) continue;
            colors[i] = color(state, i, parts[i], formats[i]);
            if (!colors[i]) return;
            settle(state, i, *colors[i], parts[i], formats[i]);
            color_count = i + 1;
            width = (std::min)(width, (std::max)(1u, colors[i]->width >> parts[i].level)); height = (std::min)(height, (std::max)(1u, colors[i]->height >> parts[i].level));
        }
        const Word depth_control = c[reg::depth_control];
        const bool depth_test = bits(depth_control, 1, 1), depth_write = depth_test && bits(depth_control, 2, 1), stencil_test = bits(depth_control, 0, 1);
        Surface* const z = (depth_test || stencil_test) && bits(c[reg::db_z_info], 0, 2) && c[reg::db_z_base] ? depth(state) : nullptr;
        if (z) { width = (std::min)(width, z->width); height = (std::min)(height, z->height); }

        Shader* vs = shader(vertex.shader);
        Shader* ps = pixel.shader ? shader(pixel.shader) : nullptr;
        Shader* gs = geometry.shader ? shader(geometry.shader) : nullptr;
        const Places *vertex_places = vertex.places.get(), *pixel_places = pixel.places.get(), *geometry_places = geometry.places.get();
        if (gs) { const Pair& pair = paired(vertex, geometry); vs = pair.before; gs = pair.after; vertex_places = pair.before_places.get(); geometry_places = pair.after_places.get(); }
        else if (ps) { const Pair& pair = paired(vertex, pixel); vs = pair.before; ps = pair.after; vertex_places = pair.before_places.get(); pixel_places = pair.after_places.get(); }
        if (!vs || (pixel.shader && !ps) || (geometry.shader && !gs)) { report("shader of a draw", vertex.shader->id); return; }
        if (!pixel.shader && color_count) { report("pixel program", state.programs[stage_pixel]); return; }
        if (!color_count && !z && (!ps || ps->outputs.empty()) && (!vs || vs->outputs.empty()) && (!gs || gs->outputs.empty())) return; // leaves nothing behind
        const Layout* const signature = layout(vs, ps ? ps : &no_shader, gs);
        if (!signature) return;

        // Pipeline: every state that Direct3D 12 fixes at creation.
        const Word primitive = state.primitive >> 9;
        const D3D_PRIMITIVE_TOPOLOGY topology = primitive == 4 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST : primitive == 6 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : primitive == 1 ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST :
            primitive == 2 ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : primitive == 3 ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP : D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        if (!topology) { report("primitive type", state.primitive); return; }
        const bool restart = primitive == 6 || primitive == 3 ? call.indexed && bits(c[reg::restart_enable], 0, 1) : false;
        UINT64 key = mix(mix(vs->id, ps ? ps->id : 0), gs ? gs->id : 0);
        for (const UINT64 v : {UINT64{vertex.reads_id}, UINT64{c[reg::step_rates]} | UINT64{c[reg::step_rates + 1]} << 32, UINT64{primitive}, UINT64{mask}, UINT64{depth_control}, UINT64{c[reg::stencil_control]}, UINT64{c[reg::stencil_reference]} >> 8, UINT64{c[reg::raster_control]}, UINT64{c[reg::clip_control]},
            UINT64{c[reg::offset_clamp]}, UINT64{c[reg::offset_front_scale]}, UINT64{c[reg::offset_front]}, UINT64{c[reg::sample_mask]}, UINT64{c[reg::color_control]}, UINT64{restart} | UINT64{state.index_type & 1} << 1}) key = mix(key, v);
        for (UINT i = 0; i < color_count; ++i) { key = mix(key, formats[i]); key = mix(key, c[reg::blend + i]); key = mix(key, colors[i] ? colors[i]->samples : 0); }
        key = mix(key, z ? UINT64{UINT(z->format.view)} | UINT64{z->samples} << 32 : 0);
        auto& pipeline = pipelines[key];
        if (!pipeline) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = signature->root.Get();
            std::vector<std::uint8_t> vertex_code = vs->code;
            if (const auto missing = ps ? unmatched(*(gs ? gs : vs), *ps) : std::vector<D3D11_SIGNATURE_PARAMETER_DESC>{}; !missing.empty()) {
                if (gs || !check(add_zero_outputs(vertex_code, missing), "shader linkage")) report("inputs the stage before leaves out", ps->id);}
            desc.VS = {vertex_code.data(), vertex_code.size()};
            if (ps) desc.PS = {ps->code.data(), ps->code.size()};
            if (gs) desc.GS = {gs->code.data(), gs->code.size()};
            desc.SampleMask = c[reg::sample_mask] & 0xffff ? c[reg::sample_mask] & 0xffff : UINT_MAX;
            desc.SampleDesc.Count = 1;
            desc.BlendState.IndependentBlendEnable = TRUE;
            for (UINT i = 0; i < 8; ++i) {
                auto& to = desc.BlendState.RenderTarget[i];
                const Word b = c[reg::blend + i];
                const Word kind = bits(c[reg::color_base + i * reg::color_stride + reg::color_info], 8, 3);
                to.BlendEnable = colors[i] && bits(b, 30, 1) && kind != 4 && kind != 5; // whole numbers are never blended
                to.SrcBlend = blend_factor(bits(b, 0, 5)); to.DestBlend = blend_factor(bits(b, 8, 5)); to.BlendOp = blend_op(bits(b, 5, 3));
                const bool separate = bits(b, 29, 1);
                to.SrcBlendAlpha = separate ? blend_factor(bits(b, 16, 5)) : alpha_factor(to.SrcBlend); to.DestBlendAlpha = separate ? blend_factor(bits(b, 24, 5)) : alpha_factor(to.DestBlend);
                to.SrcBlendAlpha = alpha_factor(to.SrcBlendAlpha); to.DestBlendAlpha = alpha_factor(to.DestBlendAlpha);
                to.BlendOpAlpha = separate ? blend_op(bits(b, 21, 3)) : to.BlendOp;
                to.LogicOp = D3D12_LOGIC_OP_NOOP;
                to.RenderTargetWriteMask = UINT8(bits(mask, i * 4, 4));
                if (colors[i]) { desc.RTVFormats[i] = formats[i]; desc.SampleDesc.Count = colors[i]->samples; }
            }
            desc.NumRenderTargets = color_count;
            if (bits(c[reg::color_control], 16, 8) != 0xCC) report("logic operation", c[reg::color_control]);
            const Word raster = c[reg::raster_control];
            desc.RasterizerState.FillMode = bits(raster, 3, 2) && bits(raster, 5, 3) == 1 ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = bits(raster, 0, 1) ? D3D12_CULL_MODE_FRONT : bits(raster, 1, 1) ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
            desc.RasterizerState.FrontCounterClockwise = !bits(raster, 2, 1);
            if (bits(raster, 11, 1)) {
                desc.RasterizerState.DepthBias = INT(number(c[reg::offset_front])); desc.RasterizerState.DepthBiasClamp = number(c[reg::offset_clamp]);
                desc.RasterizerState.SlopeScaledDepthBias = number(c[reg::offset_front_scale]) / 16;
            }
            desc.RasterizerState.DepthClipEnable = !bits(c[reg::clip_control], 26, 1);
            desc.RasterizerState.MultisampleEnable = desc.SampleDesc.Count > 1;
            if (z) {
                desc.DSVFormat = z->format.view; desc.SampleDesc.Count = z->samples;
                auto& d = desc.DepthStencilState;
                d.DepthEnable = depth_test; d.DepthWriteMask = depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO; d.DepthFunc = D3D12_COMPARISON_FUNC(bits(depth_control, 4, 3) + 1);
                d.StencilEnable = stencil_test; d.StencilReadMask = UINT8(bits(c[reg::stencil_reference], 8, 8)); d.StencilWriteMask = UINT8(bits(c[reg::stencil_reference], 16, 8));
                const auto face = [&](unsigned at, unsigned function) { return D3D12_DEPTH_STENCILOP_DESC{stencil_op(bits(c[reg::stencil_control], at, 4)), stencil_op(bits(c[reg::stencil_control], at + 8, 4)), stencil_op(bits(c[reg::stencil_control], at + 4, 4)), D3D12_COMPARISON_FUNC(bits(depth_control, function, 3) + 1)}; };
                d.FrontFace = face(0, 8); d.BackFace = bits(depth_control, 7, 1) ? face(12, 20) : d.FrontFace;
            }
            auto elements = vs->attributes; // the console reads zeroes where the layout has nothing for the program
            for (const VertexRead& read : *vertex.reads) for (UINT i = 0; i < elements.size(); ++i) if (vs->attribute_registers[i] == read.input) {
                auto& e = elements[i];
                e.Format = read.format; e.InputSlot = read.slot; e.AlignedByteOffset = read.offset;
                if (e.InputSlot >= unbound_slot) { report("vertex buffer slot", read.slot); return; }
                if (read.index == VertexRead::by_vertex) continue;
                e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
                e.InstanceDataStepRate = read.index == VertexRead::by_instance ? read.instances : c[reg::step_rates + (read.index == VertexRead::by_second_rate)];
            }
            desc.InputLayout = {elements.data(), UINT(elements.size())};
            desc.IBStripCutValue = !restart ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED : state.index_type & 1 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
            desc.PrimitiveTopologyType = primitive == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT : primitive <= 3 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            if (!check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)), "pipeline")) { pipelines.erase(key); return; }
        }

        record();
        if (now.root != signature->root.Get()) { list->SetGraphicsRootSignature(signature->root.Get()); now.root = signature->root.Get(); now.samplers[0] = now.samplers[1] = now.samplers[2] = 0; }
        forget_bound(); returned.clear(); // of a draw given up on
        bind(*vs, *signature, 0, call.vertex, *vertex_places, false);
        if (ps) bind(*ps, *signature, 1, call.pixel, *pixel_places, false);
        if (gs) bind(*gs, *signature, 2, call.geometry, *geometry_places, false);
        // Targets last: a texture of an earlier pass may have become a target now.
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> handles{};
        UINT64 target_key = color_count + 1;
        for (UINT i = 0; i < color_count; ++i) {
            if (!colors[i]) { handles[i] = null_target(); continue; }
            transition(*colors[i], D3D12_RESOURCE_STATE_RENDER_TARGET, colors[i]->subresource(parts[i].level, parts[i].layer), 1);
            handles[i] = target(*colors[i], formats[i], parts[i].level, parts[i].layer);
            own(*colors[i]);
            target_key = mix(target_key, handles[i].ptr);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE depth_handle{};
        if (z) {
            transition(*z, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            depth_handle = target(*z, z->format.view, 0, bits(c[reg::db_depth_view], 0, 11));
            own(*z);
            target_key = mix(target_key, depth_handle.ptr);
        }
        if (now.targets != target_key) { list->OMSetRenderTargets(color_count, handles.data(), FALSE, z ? &depth_handle : nullptr); now.targets = target_key; }
        if (now.pipeline != pipeline.Get()) { list->SetPipelineState(pipeline.Get()); now.pipeline = pipeline.Get(); }
        if (now.topology != topology) { list->IASetPrimitiveTopology(topology); now.topology = topology; }

        const float x_scale = number(c[reg::viewport]), x = number(c[reg::viewport + 1]), y_scale = number(c[reg::viewport + 2]), y = number(c[reg::viewport + 3]);
        const float z_scale = number(c[reg::viewport + 4]), z_offset = number(c[reg::viewport + 5]);
        const D3D12_VIEWPORT viewport{x - x_scale, y + y_scale, 2 * x_scale, -2 * y_scale, z_offset, z_offset + z_scale};
        list->RSSetViewports(1, &viewport);
        const Word low = c[reg::scissor], high = c[reg::scissor + 1];
        const D3D12_RECT area{LONG(bits(low, 0, 15)), LONG(bits(low, 16, 15)), LONG((std::min)(width, bits(high, 0, 15))), LONG((std::min)(height, bits(high, 16, 15)))};
        list->RSSetScissorRects(1, &area);
        if (stencil_test) list->OMSetStencilRef(bits(c[reg::stencil_reference], 0, 8));
        const float factor[]{number(c[reg::blend_constant]), number(c[reg::blend_constant + 1]), number(c[reg::blend_constant + 2]), number(c[reg::blend_constant + 3])};
        list->OMSetBlendFactor(factor);

        UINT slots = 0;
        for (const VertexRead& read : *vertex.reads) if (read.slot == slots) {
            BufferDescriptor v;
            Memory from;
            D3D12_VERTEX_BUFFER_VIEW view{};
            if (call.vertex && call.vertex->read(read.table, v) && !v.empty() && memory(v.address(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, from, v.bytes()))
                view = {from.address(), UINT((std::min)(v.bytes(), from.resource->GetDesc().Width - from.offset)), v.stride()};
            list->IASetVertexBuffers(slots++, 1, &view);
        }
        if (call.indexed) {
            const bool wide = state.index_type & 1;
            Memory from;
            const UINT64 bytes = call.arguments ? UINT64{0xFFFFFFFF} : UINT64{call.count} * (wide ? 4 : 2), at = state.index_address + UINT64{call.first} * (wide ? 4 : 2);
            if (!memory(at, D3D12_RESOURCE_STATE_INDEX_BUFFER, from, call.arguments ? 0 : bytes)) return;
            const D3D12_INDEX_BUFFER_VIEW view{from.address(), UINT((std::min)(bytes, from.resource->GetDesc().Width - from.offset)), wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
            list->IASetIndexBuffer(&view);
        }
        if (call.arguments) indirect(call.indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, call.arguments);
        else if (call.indexed) list->DrawIndexedInstanced(call.count, call.instances, 0, call.base_vertex, call.first_instance);
        else list->DrawInstanced(call.count, call.instances, call.first, call.first_instance);
        drawn();
    }
    // The amounts come from memory the GPU itself may have written; both systems lay them out alike.
    std::map<D3D12_INDIRECT_ARGUMENT_TYPE, ComPtr<ID3D12CommandSignature>> indirect_kinds;
    void indirect(D3D12_INDIRECT_ARGUMENT_TYPE type, UINT64 arguments) {
        auto& kind = indirect_kinds[type];
        if (!kind) {
            D3D12_INDIRECT_ARGUMENT_DESC argument{};
            argument.Type = type;
            const D3D12_COMMAND_SIGNATURE_DESC desc{type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ? 16u : type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? 20u : 12u, 1, &argument, 0};
            if (!check(device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&kind)), "indirect draw")) return;
        }
        Memory from;
        if (memory(arguments, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, from)) list->ExecuteIndirect(kind.Get(), 1, from.resource.Get(), from.offset, nullptr, 0);
    }
    Shader no_shader;
    D3D12_CPU_DESCRIPTOR_HANDLE nothing_{};
    D3D12_CPU_DESCRIPTOR_HANDLE null_target() {
        if (!nothing_.ptr) {
            nothing_ = targets->GetCPUDescriptorHandleForHeapStart(); nothing_.ptr += SIZE_T{next_target++} * target_step;
            const D3D12_RENDER_TARGET_VIEW_DESC desc{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
            device->CreateRenderTargetView(nullptr, &desc, nothing_);
        }
        return nothing_;
    }

    void dispatch(const State& state, const Table* table, Word x, Word y, Word z, UINT64 arguments) {
        const Program program = find_program(stage_compute, state.programs[stage_compute]);
        if (!program.shader) { report("compute program", state.programs[stage_compute]); return; }
        Shader* const cs = shader(program.shader);
        const Layout* const signature = cs ? layout(cs, nullptr) : nullptr;
        if (!signature) return;
        auto& pipeline = pipelines[mix(cs->id, 0xC5)];
        if (!pipeline) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = signature->root.Get(); desc.CS = {cs->code.data(), cs->code.size()};
            if (!check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)), "compute pipeline")) return;
        }
        record();
        list->SetComputeRootSignature(signature->root.Get());
        list->SetPipelineState(pipeline.Get());
        now.pipeline = pipeline.Get();
        forget_bound(); returned.clear();
        bind(*cs, *signature, 0, table, *program.places, true);
        if (arguments) indirect(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, arguments); else list->Dispatch(x, y, z);
        drawn();
    }

    // ---- the driver's own operations
    void clear_color(const State& state, bool compressed) {
        if (compressed) { cleared.insert(std::uint64_t{state.context[reg::color_base]} << 8); return; }
        Part part;
        DXGI_FORMAT view{};
        Surface* const s = color(state, 0, part, view);
        if (!s) return;
        std::array<float, 4> value{};
        const Word kind = bits(state.context[reg::color_base + reg::color_info], 8, 3);
        for (int i = 0; i < 4; ++i) {
            const Word given = state.shader[shader::pixel_data + i];
            value[i] = kind == 4 ? float(given) : kind == 5 ? float(static_cast<std::int32_t>(given)) : number(given);
        }
        clear(*s, part, view, value);
    }
    // A writable view is cleared as a target. Buffers come as rows of untiled texels.
    void clear_view(const State& state) {
        const Word* const c = &state.context[reg::color_base];
        if (bits(c[reg::color_attributes], 0, 5) != 31) { clear_color(state, false); return; }
        const auto [width, height] = target_size(state);
        const Format format = format_of(bits(c[reg::color_info], 2, 5), color_number(bits(c[reg::color_info], 8, 3)));
        const Word* const value = &state.shader[shader::pixel_data];
        const bool nothing = !(value[0] | value[1] | value[2] | value[3]);
        if (!format.bytes || height != 1 || (!nothing && bits(c[reg::color_info], 2, 5) != 4)) { report("buffer clear", c[reg::color_info]); return; }
        fill_memory(std::uint64_t{c[0]} << 8, value[0], width * format.bytes);
    }
    void clear_depth(const State& state) {
        Surface* const s = depth(state);
        if (!s) return;
        const Word control = state.context[reg::depth_control], flags = state.context[reg::db_render_control];
        D3D12_CLEAR_FLAGS what{};
        if ((bits(control, 1, 1) && bits(control, 2, 1)) || bits(flags, 0, 1)) what |= D3D12_CLEAR_FLAG_DEPTH;
        const bool stencil = s->format.typeless == DXGI_FORMAT_R32G8X24_TYPELESS || s->format.typeless == DXGI_FORMAT_R24G8_TYPELESS;
        if (stencil && (bits(control, 0, 1) || bits(flags, 1, 1))) what |= D3D12_CLEAR_FLAG_STENCIL;
        if (!what) { report("depth clear", control); return; }
        const UINT layer = bits(state.context[reg::db_depth_view], 0, 11);
        const float value = bits(flags, 0, 1) ? number(state.context[reg::db_depth_clear]) : number(state.shader[shader::vertex_data]);
        const UINT8 mark = UINT8(bits(flags, 1, 1) ? state.context[reg::db_stencil_clear] : bits(state.context[reg::stencil_reference], 0, 8));
        transition(*s, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        record()->ClearDepthStencilView(target(*s, s->format.view, 0, layer), what, value, mark, 0, nullptr);
        own(*s);
    }
    void finish_fast_clear(const State& state) {
        Part part;
        DXGI_FORMAT view{};
        if (!state.context[reg::color_base + reg::color_info]) return; // of a depth target only: Direct3D 12 expands those by itself
        if (Surface* const s = color(state, 0, part, view)) settle(state, 0, *s, part, view);
    }
    std::map<std::array<Word, 4>, TitleTextureLayout> copy_layouts;
    void copy_texture(const TextureDescriptor& from, const TextureDescriptor& to, Word width, Word height, Word depth_) {
        Surface *source = nullptr, *target_surface = nullptr;
        UINT from_index = 0, to_index = 0;
        const bool on_gpu = locate(from, source, from_index);
        if (!locate(to, target_surface, to_index)) {
            Surface want; // the copy names texels of a size only: they are what the source holds
            want.format = on_gpu && !source->depth_target ? source->format : format_of(to.data_format(), to.number_format());
            if (!want.format.view) { report("texture format", to.data_format() | (to.number_format() << 8)); return; }
            want.address = to.address(); want.width = to.width() * want.format.block; want.height = to.height() * want.format.block;
            want.volume = to.type() == 10; want.depth = want.volume ? to.depth() : 1; want.levels = to.last_level() + 1; want.layers = want.volume ? 1 : to.last_slice() + 1;
            want.tile_mode = to.tile_mode();
            target_surface = find(want, false);
            if (!target_surface) return;
            to_index = target_surface->subresource(0, want.volume ? 0 : to.first_slice());
        }
        const Word block = target_surface->format.block;
        const D3D12_BOX box{from.w[6] * block, from.w[7] * block, 0, (from.w[6] + width) * block, (from.w[7] + height) * block, depth_};
        if (!target_surface->gpu_owned && target_surface->in_memory) refresh(*target_surface); // what the copy leaves alone stays
        D3D12_TEXTURE_COPY_LOCATION into{target_surface->image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, out{nullptr, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        into.SubresourceIndex = to_index;
        if (on_gpu) {
            if (!source->gpu_owned && source->checked != frame) refresh(*source);
            out.pResource = source->image.Get(); out.SubresourceIndex = from_index;
            transition(*source, D3D12_RESOURCE_STATE_COPY_SOURCE, from_index, 1);
        } else { // pixels the CPU left in memory for this copy
            Surface want;
            want.width = from.width() * block; want.height = from.height() * block; want.format = target_surface->format; want.format.typeless = target_surface->format.typeless;
            TitleTextureLayout& layout_of = copy_layouts[{from.width(), from.height(), want.format.bytes, from.tile_mode()}]; // it learns where the texels are
            if (from.first_slice() || (!layout_of.context && !check(create_xg_texture_layout(from.width(), from.height(), 1, 1, stored(want.format.bytes), from.tile_mode(), layout_of, D3D11_BIND_SHADER_RESOURCE, 1), "copy source"))) return;
            const UINT pitch = (from.width() * want.format.bytes + 255) & ~255u;
            const auto at = upload(UINT64{pitch} * from.height(), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            if (!check(layout_of.copy(layout_of.context.get(), false, at.data, reinterpret_cast<void*>(from.address()), 0, pitch, pitch * from.height(), nullptr), "copy source")) return;
            out.pResource = at.resource; out.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            out.PlacedFootprint = {at.offset, {want.format.typeless, want.width, want.height, 1, pitch}};
        }
        transition(*target_surface, D3D12_RESOURCE_STATE_COPY_DEST, to_index, 1);
        record();
        if (on_gpu) copy_part(target_surface->image.Get(), to_index, source->image.Get(), from_index, to.w[6] * block, to.w[7] * block, &box);
        else list->CopyTextureRegion(&into, to.w[6] * block, to.w[7] * block, 0, &out, &box);
        own(*target_surface);
    }
    void resolve(const State& state) {
        TextureDescriptor from;
        std::copy_n(state.shader.begin() + shader::pixel_data, 8, from.w.begin());
        Part part;
        DXGI_FORMAT view{};
        Surface* const to = color(state, 0, part, view);
        Surface* source = nullptr;
        UINT index = 0;
        if (!to || !locate(from, source, index) || source->samples < 2) { report("resolve source", from.address()); return; }
        transition(*source, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        transition(*to, D3D12_RESOURCE_STATE_RESOLVE_DEST, to->subresource(part.level, part.layer), 1);
        record()->ResolveSubresource(to->image.Get(), to->subresource(part.level, part.layer), source->image.Get(), index, view);
        own(*to);
    }
    void generate_level(const State& state) {
        TextureDescriptor from, into;
        std::copy_n(state.shader.begin() + shader::pixel_data, 8, from.w.begin());
        const Word corner = state.context[reg::target_scissor + 1];
        into.w = {state.context[reg::color_base], 0, 0, 0, 0, 0, 0, 0};
        into.w[2] = (bits(corner, 0, 15) - 1) | ((bits(corner, 16, 15) - 1) << 14);
        Surface *source = nullptr, *to = nullptr;
        UINT from_index = 0, to_index = 0;
        if (!locate(from, source, from_index)) { UINT base = 0; source = texture(from, base); from_index = source ? source->subresource(base + from.first_level(), from.first_slice()) : 0; }
        const Word info = state.context[reg::color_base + reg::color_info];
        const Format drawn = format_of(bits(info, 2, 5), color_number(bits(info, 8, 3))), read = format_of(from.data_format(), from.number_format());
        if (!locate(into, to, to_index)) { Part part; DXGI_FORMAT view{}; to = color(state, 0, part, view); to_index = to ? to->subresource(part.level, part.layer) : 0; }
        if (!source || !to || !read.view || !drawn.view || (source == to && from_index == to_index)) { report("level generation", from.address()); return; }
        if (!source->gpu_owned && source->checked != frame) refresh(*source);
        if (!to->gpu_owned && to->checked != frame) refresh(*to);
        const DXGI_FORMAT write = to->swapped ? swapped(drawn).view : drawn.view;
        const auto [mipmap, first_use] = mipmaps.try_emplace(write);
        if (first_use && !check(mipmap->second.initialize(device.Get(), write), "level generation")) return;
        const UINT level = to_index % to->levels, layer = to_index / to->levels;
        const UINT view = take_views(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{source->swapped ? swapped(read).view : read.view, D3D12_SRV_DIMENSION_TEXTURE2DARRAY, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        desc.Texture2DArray = {from_index % source->levels, 1, from_index / source->levels, 1, 0, 0};
        device->CreateShaderResourceView(source->image.Get(), &desc, view_cpu(view));
        transition(*source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, from_index, 1);
        transition(*to, D3D12_RESOURCE_STATE_RENDER_TARGET, to_index, 1);
        check(mipmap->second.record(record(), views.Get(), view_gpu(view), target(*to, write, level, layer), (std::max)(1u, to->width >> level), (std::max)(1u, to->height >> level)), "level generation");
        restore();
        own(*to);
    }
    void restore() { ID3D12DescriptorHeap* heaps[]{views.Get(), samplers.Get()}; list->SetDescriptorHeaps(2, heaps); now = {}; }
    void copy_memory(UINT64 to, UINT64 from, Word bytes) {
        Memory source, target_memory;
        if (!memory(from, D3D12_RESOURCE_STATE_COPY_SOURCE, source)) return;
        const Scratch between = scratch(bytes, 16); // both ends may lie in one buffer
        if (!between.block) return;
        access(*between.block, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(between.block->buffer.Get(), between.offset, source.resource.Get(), source.offset, bytes);
        access(*between.block, D3D12_RESOURCE_STATE_COPY_SOURCE);
        written_by_gpu(to, bytes);
        if (memory(to, D3D12_RESOURCE_STATE_COPY_DEST, target_memory)) list->CopyBufferRegion(target_memory.resource.Get(), target_memory.offset, between.block->buffer.Get(), between.offset, bytes);
    }
    void fill_range(UINT64 to, Word value, Word bytes) {
        if (to != filled_end || value != filled_value) { filled_first = to; filled_value = value; filled_anew = false; } // large ranges come in pieces
        filled_end = to + bytes;
        // Titles clear the same memory every frame, and what Direct3D 12 draws stays out of it. Only what differs is written.
        constexpr SIZE_T step = 1024;
        auto* const words = reinterpret_cast<Word*>(to);
        if (!still_there([&] {
                for (SIZE_T i = 0, count = bytes / 4; i < count; i += step) {
                    const SIZE_T some = (std::min)(step, count - i);
                    if (words[i] == value && !std::memcmp(words + i, words + i + 1, (some - 1) * 4)) continue;
                    std::fill_n(words + i, some, value);
                    filled_anew = true;
                }
            })) { report("fill of released memory", to); return; }
        renewed(filled_first, filled_end, filled_anew);
    }
    UINT64 filled_first = 0, filled_end = 0;
    Word filled_value = 0;
    bool filled_anew = false;
    void move_range(UINT64 to, UINT64 from, Word bytes) {
        for (auto at = surfaces.lower_bound(from); at != surfaces.end() && at->first < from + bytes; ++at)
            for (auto& s : at->second) if (s->gpu_owned) report("copy from drawn memory", at->first);
        if (!still_there([&] { std::memmove(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(from), bytes); })) { report("copy of released memory", from); return; }
        renewed(to, to + bytes);
    }
    bool unpack(UINT64 to, UINT64 from, Word bytes) { // the engines' LZ streams
        std::vector<std::uint8_t> packed(bytes), out;
        if (!still_there([&] { std::memcpy(packed.data(), reinterpret_cast<const void*>(from), bytes); })) { report("copy of released memory", from); return false; }
        if (!check(decode_dma_lz(packed, out), "compressed data")) return false;
        if (!still_there([&] { std::memcpy(reinterpret_cast<void*>(to), out.data(), out.size()); })) { report("copy of released memory", to); return false; }
        renewed(to, to + out.size());
        return true;
    }
    void move_tiles(const TiledPart& to, const TiledPart& from, Word width, Word height, Word depth_) {
        Surface* source = nullptr;
        if (const auto here = surfaces.find(from.address); here != surfaces.end())
            for (auto& s : here->second) if (s->gpu_owned && s->format.bytes == from.bytes && s->width <= from.pitch * s->format.block) source = s.get();
        if (!source) { // both lie in memory
            const bool whole = !(from.x | from.y | from.z | to.x | to.y | to.z) && from.layout == to.layout && from.pitch == to.pitch && from.rows == to.rows;
            if (!whole) report("copy of part of a tiled texture", to.address);
            else move_range(to.address, from.address, from.pitch * from.rows * from.bytes * depth_);
            return;
        }
        if (from.z || to.z || depth_ != 1 || source->samples > 1) { report("copy of texture slices", to.address); return; }
        Surface want;
        want.address = to.address; want.width = source->width; want.height = source->height; want.format = source->format; want.tile_mode = source->tile_mode; want.swapped = source->swapped;
        if (source->depth_target) { want.format.typeless = DXGI_FORMAT_R32_TYPELESS; want.format.view = DXGI_FORMAT_R32_FLOAT; if (source->format.typeless != DXGI_FORMAT_R32_TYPELESS) { report("copy of a depth target", to.address); return; } }
        Surface* const target_surface = find(want, false);
        if (!target_surface) return;
        const Word block = source->format.block;
        const D3D12_BOX box{from.x * block, from.y * block, 0, (std::min)(source->width, (from.x + width) * block), (std::min)(source->height, (from.y + height) * block), 1};
        transition(*source, D3D12_RESOURCE_STATE_COPY_SOURCE, 0, 1);
        transition(*target_surface, D3D12_RESOURCE_STATE_COPY_DEST, 0, 1);
        record();
        const bool all = !(from.x | from.y | to.x | to.y) && box.right == source->width && box.bottom == source->height;
        copy_part(target_surface->image.Get(), 0, source->image.Get(), 0, to.x * block, to.y * block, all ? nullptr : &box);
        own(*target_surface);
    }
    // Direct3D 12 wants the counters far apart, so each word of the shared memory has a place of its own.
    static constexpr Word shared_bytes = 1024;
    bool shared(D3D12_RESOURCE_STATES use) {
        record();
        if (!counters) { counters = buffer(UINT64{shared_bytes / 4} * D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true, true); counters_state = D3D12_RESOURCE_STATE_COMMON; }
        if (!counters) return false;
        D3D12_RESOURCE_BARRIER barrier{};
        if (counters_state != use) barrier.Transition = {counters.Get(), 0, counters_state, use};
        else if (use != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return true;
        else { barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; barrier.UAV.pResource = counters.Get(); }
        list->ResourceBarrier(1, &barrier);
        counters_state = use;
        return true;
    }
    static UINT64 shared_place(Word at) { return UINT64{at / 4} * D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT; }
    void fill_shared(Word to, Word value, Word bytes) {
        if ((to | bytes) % 4 || to >= shared_bytes || bytes > shared_bytes - to) { report("shared memory", to); return; }
        if (!shared(D3D12_RESOURCE_STATE_COPY_DEST)) return;
        const auto from = upload(4, 4);
        std::memcpy(from.data, &value, 4);
        for (Word i = 0; i < bytes; i += 4) list->CopyBufferRegion(counters.Get(), shared_place(to + i), from.resource, from.offset, 4);
    }
    void copy_shared(UINT64 address, Word at, Word bytes, bool out) {
        Memory title;
        if ((at | bytes) % 4 || at >= shared_bytes || bytes > shared_bytes - at) { report("shared memory", at); return; }
        if (!memory(address, out ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE, title) || !shared(out ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST)) return;
        if (out) written_by_gpu(address, bytes);
        for (Word i = 0; i < bytes; i += 4)
            if (out) list->CopyBufferRegion(title.resource.Get(), title.offset + i, counters.Get(), shared_place(at + i), 4);
            else list->CopyBufferRegion(counters.Get(), shared_place(at + i), title.resource.Get(), title.offset + i, 4);
    }
    void fill_memory(UINT64 to, Word value, Word bytes) {
        const auto from = upload(bytes, 16);
        for (Word i = 0; i + 4 <= bytes; i += 4) std::memcpy(from.data + i, &value, 4);
        Memory target_memory;
        written_by_gpu(to, bytes);
        if (memory(to, D3D12_RESOURCE_STATE_COPY_DEST, target_memory)) list->CopyBufferRegion(target_memory.resource.Get(), target_memory.offset, from.resource, from.offset, bytes);
    }

    // ---- the screen
    void present(const Frame& shown) {
        ++frame; ++changes;
        Surface* source = nullptr;
        if (const auto here = surfaces.find(shown.address); here != surfaces.end())
            for (auto& s : here->second) if (s->gpu_owned && s->width == shown.width && s->height == shown.height) source = s.get();
        if (!source) { report("frame without a drawn target", shown.address); return; }
        if (!chain) {
            const HWND window = title_window();
            if (!window) { report("frame without a window", 0); return; }
            DXGI_SWAP_CHAIN_DESC1 desc{shown.width, shown.height, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, 3, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_UNSPECIFIED};
            ComPtr<IDXGIFactory2> factory;
            ComPtr<IDXGISwapChain1> made;
            if (!check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "display") || !check(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &made), "display") || !check(made.As(&chain), "display") ||
                !check(display.initialize(device.Get(), desc.Format), "display")) return;
            factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
            chain_width = shown.width; chain_height = shown.height;
        }
        ComPtr<ID3D12Resource> back;
        if (!check(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)), "display")) return;
        const UINT view = take_views(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC read{source->format.view, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        read.Format = source->format.view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM : source->format.view == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : source->format.view;
        read.Texture2D = {0, 1, 0, 0};
        device->CreateShaderResourceView(source->image.Get(), &read, view_cpu(view));
        auto handle = targets->GetCPUDescriptorHandleForHeapStart(); handle.ptr += SIZE_T{16383} * target_step; // kept for the screen
        device->CreateRenderTargetView(back.Get(), nullptr, handle);
        transition(*source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {back.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
        record()->ResourceBarrier(1, &barrier);
        check(display.record(list.Get(), views.Get(), view_gpu(view), handle, chain_width, chain_height, shown.srgb_to_709), "display");
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        restore();
        batch->kept.push_back(back);
        flush();
        check(clock.pace(shown.interval), "display");
        check(chain->Present(0, 0), "display");
    }
    bool read_target(UINT64 address, std::vector<std::uint8_t>& pixels, Word& row_bytes) {
        const auto here = surfaces.find(address);
        if (here == surfaces.end()) return false;
        Surface* source = nullptr;
        for (auto& s : here->second) if (s->gpu_owned && s->samples == 1) source = s.get();
        if (!source) return false;
        const auto desc = source->image->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT rows = 0; UINT64 row = 0, total = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row, &total);
        const auto back = buffer(total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!back) return false;
        transition(*source, D3D12_RESOURCE_STATE_COPY_SOURCE, 0, 1);
        D3D12_TEXTURE_COPY_LOCATION to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{source->image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.PlacedFootprint = footprint;
        record()->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        wait();
        void* data = nullptr;
        if (FAILED(back->Map(0, nullptr, &data))) return false;
        row_bytes = Word(row);
        pixels.resize(row * rows);
        for (UINT i = 0; i < rows; ++i) std::memcpy(pixels.data() + i * row, static_cast<std::uint8_t*>(data) + UINT64{i} * footprint.Footprint.RowPitch, row);
        back->Unmap(0, nullptr);
        return true;
    }
};

Renderer::Renderer() : device_(std::make_unique<Device>()) {}
Renderer::~Renderer() = default;
void Renderer::draw(const State& state, const Draw& call) { device_->draw(state, call); }
void Renderer::dispatch(const State& state, const Table* table, Word x, Word y, Word z, std::uint64_t arguments) { device_->dispatch(state, table, x, y, z, arguments); }
void Renderer::clear_color(const State& state, bool compressed) { device_->clear_color(state, compressed); }
void Renderer::clear_view(const State& state) { device_->clear_view(state); }
void Renderer::clear_depth(const State& state) { device_->clear_depth(state); }
void Renderer::finish_fast_clear(const State& state) { device_->finish_fast_clear(state); }
void Renderer::copy_texture(const TextureDescriptor& from, const TextureDescriptor& to, Word w, Word h, Word d) { device_->copy_texture(from, to, w, h, d); }
void Renderer::resolve(const State& state) { device_->resolve(state); }
void Renderer::generate_level(const State& state) { device_->generate_level(state); }
void Renderer::copy_memory(std::uint64_t to, std::uint64_t from, Word bytes) { device_->copy_memory(to, from, bytes); }
void Renderer::fill_shared(Word to, Word value, Word bytes) { device_->fill_shared(to, value, bytes); }
void Renderer::copy_shared(std::uint64_t memory, Word shared, Word bytes, bool out) { device_->copy_shared(memory, shared, bytes, out); }
void Renderer::fill_range(std::uint64_t to, Word value, Word bytes) { device_->fill_range(to, value, bytes); }
void Renderer::move_range(std::uint64_t to, std::uint64_t from, Word bytes) { device_->move_range(to, from, bytes); }
bool Renderer::unpack(std::uint64_t to, std::uint64_t from, Word bytes) { return device_->unpack(to, from, bytes); }
void Renderer::move_tiles(const TiledPart& to, const TiledPart& from, Word width, Word height, Word depth) { device_->move_tiles(to, from, width, height, depth); }
void Renderer::fill_memory(std::uint64_t to, Word value, Word bytes) { device_->fill_memory(to, value, bytes); }
void Renderer::write(const MemoryWrite& write, bool event) { if (!device_->batch) device_->take_batch(); device_->batch->writes.push_back(write); device_->signal(write.address) = {write, event ? device_->batch->serial : 0}; }
void Renderer::flush() { device_->flush(); }
void Renderer::wait() { device_->wait(); }
void Renderer::release(std::uintptr_t memory) { device_->release(memory); }
bool Renderer::ordered(std::uint64_t address, Word mask, Word& value) { return device_->ordered(address, mask, value); }
void Renderer::order() { device_->order(); }
void Renderer::settle(std::uint64_t address, std::uint64_t bytes) { device_->settle(address, bytes); }
void Renderer::look_again() { device_->look_again(); }
void Renderer::reached(std::uint64_t address) {
    address &= ~std::uint64_t{3};
    const auto& own = device_->signal(address);
    if (own.write.address != address || static_cast<Word>(own.write.value) != *reinterpret_cast<const volatile Word*>(address)) device_->look_again();
}
void Renderer::present(const Frame& frame) { device_->present(frame); }
bool Renderer::read_target(std::uint64_t address, std::vector<std::uint8_t>& pixels, Word& row_bytes) { return device_->read_target(address, pixels, row_bytes); }
bool Renderer::failed() const { return device_->broken; }
void Renderer::unsupported(const char* what, std::uint64_t detail) { device_->report(what, detail); }
} // namespace xboxone::era::graphics::original
