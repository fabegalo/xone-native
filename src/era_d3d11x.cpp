// SPDX-License-Identifier: BSD-3-Clause
// d3d11_x.dll: D3D11.X device objects with the title-visible Xbox layout,
// translated onto Direct3D 12. Layout facts (IGraphicsUnknown data and IIDs)
// follow WinDurango's public interface definitions; the implementation is ours.
//
// The original D3D11CreateDevice route describes combase 10.0.14393.2152
// up to (excluding) 10.0.19041.3453, where every object starts with
//   [vtable][ULONG DeviceIndex:3, PrivateDataPresent:1, Reserved:28][ULONG RefCount]
// Titles may touch RefCount inline, so it is a plain field, not hidden state.
// Every vtable slot not implemented yet traps and reports interface + slot.
// D3D11XCreateDeviceX additionally supports the explicitly bound 6.2.11295.0
// prefix (RefCount at +8); it never aliases the modern object prefix.
#include "xboxone_native/era_loader.h"
#include "era_winrt_classes.h"
#include "era_memory.h"
#include "era_display.h"
#include "era_graphics_stream.h"
#include "era_lz.h"
#include "file_path.h"
#include "sha256.h"
#include "era_graphics_capture.h"
#include "era_capture_file.h"

#define WIN32_LEAN_AND_MEAN
#include <bitset>
#include <windows.h>
#include <psapi.h>
#include <intrin.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <d3d11shader.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <array>
#include <bit>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <utility>
#include <type_traits>
#include "era_shader_translation.h"
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <timeapi.h>
#pragma comment(lib,"winmm.lib")
#include <memory>
#include <cstring>
#include <string>
#include <map>
#include <deque>
#include <tuple>
#include <cmath>
#include <sstream>

namespace xboxone::era {
UINT64 tmp_batch_request(UINT);
namespace {

constexpr GUID iid_graphics_unknown{0xACEEEA63, 0xE0A9, 0x4A1C, {0xBB, 0xEC, 0x71, 0xB2, 0xF4, 0x85, 0xF7, 0x58}};
constexpr GUID iid_unknown{0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID iid_device{0xDB6F6DDB, 0xAC77, 0x4E88, {0x82, 0x53, 0x81, 0x9D, 0xF9, 0xBB, 0xF1, 0x40}};
constexpr GUID iid_device_x{0x177700F9, 0x876A, 0x4436, {0xB3, 0x68, 0x36, 0xA6, 0x04, 0xF8, 0x2C, 0xEF}};
constexpr GUID iid_performance_device{0x88671610, 0x712E, 0x4F1E, {0x84, 0xAB, 0x01, 0xB5, 0x94, 0x8B, 0xD3, 0x73}};
constexpr GUID iid_context{0xC0BFA96C, 0xE089, 0x44FB, {0x8E, 0xAF, 0x26, 0xF8, 0x79, 0x61, 0x90, 0xDA}};
constexpr GUID iid_context1{0xBB2C6FAA,0xB5FB,0x4082,{0x8E,0x6B,0x38,0x8B,0x8C,0xFA,0x90,0xE1}};
constexpr GUID iid_context_x{0x48800095, 0x7134, 0x4BE7, {0x91, 0x86, 0xB8, 0x6B, 0xEC, 0xB2, 0x64, 0x77}};
constexpr GUID iid_performance_context{0x9458FE06, 0xC78D, 0x47F7, {0x96, 0xA0, 0xEC, 0x7B, 0x72, 0x7B, 0xE1, 0xE9}};
constexpr GUID iid_dma{0xA6332DDB, 0x8E02, 0x427D, {0xB0, 0xB7, 0x34, 0xA1, 0xE6, 0x1A, 0x64, 0x88}};
constexpr GUID iid_device_child{0x1841E5C8, 0x16B0, 0x489B, {0xBC, 0xC8, 0x44, 0xCF, 0xB0, 0xD5, 0xDE, 0xAE}};

// Xbox DXGI (ABI >= 6.2.13004): IDXGIObject 3 SetPrivateData, 4 SetPrivateDataInterface,
// 5 GetPrivateData, 6 GetParent; IDXGIDevice 7 GetAdapter (observed: the title queries
// IDXGIDevice1 from the device and calls slot 7).
constexpr GUID iid_dxgi_object{0xAEC22FB8, 0x76F3, 0x4639, {0x9B, 0xE0, 0x28, 0xEB, 0x43, 0xA6, 0x7A, 0x2E}};
constexpr GUID iid_dxgi_device{0x54EC77FA, 0x1377, 0x44E6, {0x8C, 0x32, 0x88, 0xFD, 0x5F, 0x44, 0xC8, 0x4C}};
constexpr GUID iid_dxgi_device1{0x77DB970F, 0x6276, 0x48BA, {0xBA, 0x28, 0x07, 0x01, 0x43, 0xB4, 0x39, 0x2C}};
// Xbox IDXGIFactory2 (title asks the adapter's parent for the desktop IID): 7 EnumAdapters,
// 8 MakeWindowAssociation, 9 GetWindowAssociation, 10 CreateSwapChain, 11 CreateSoftwareAdapter,
// 12 EnumAdapters1, 13 IsCurrent, 14 IsWindowedStereoEnabled, 15 CreateSwapChainForHwnd,
// 16 CreateSwapChainForCoreWindow.
constexpr GUID iid_dxgi_factory2{0x50C83A1C, 0xE072, 0x4C48, {0x87, 0xB0, 0x36, 0x30, 0xFA, 0x36, 0xA6, 0xD0}};
// Desktop IDXGISwapChain1 IID; replaced by the title's observed IID if it differs.
constexpr GUID iid_dxgi_swapchain1{0x790A45F7, 0x0D42, 0x4876, {0x98, 0x3A, 0x0A, 0x55, 0xCF, 0xE6, 0xF4, 0xAA}};
constexpr GUID iid_dxgi_adapter{0x2411E7E1, 0x12AC, 0x4CCF, {0xBD, 0x14, 0x97, 0x98, 0xE8, 0x53, 0x4D, 0xC0}};

constexpr std::size_t vtable_slots = 512; // Above any D3D11.X interface; extra slots only trap.

struct GraphicsObject {
    const void* const* vtable;
    ULONG flags;    // DeviceIndex:3, PrivateDataPresent:1, Reserved:28 (zero here).
    ULONG refcount; // Title-visible.
};
static_assert(offsetof(GraphicsObject, flags) == 8 && offsetof(GraphicsObject, refcount) == 12);

struct Context;
std::atomic<bool> graphics_capture_requested{false};
std::atomic<bool> graphics_frame_capture_requested{false};
extern thread_local bool inside_graphics_capture;
std::atomic<UINT64> graphics_capture_draws{0};
std::atomic<SIZE_T> graphics_capture_layout_bytes{0};
void capture_frame_marker(struct DxgiObject*,struct Texture*,UINT64,UINT64);
struct RecordedCommand;
struct QueuedDrawPool;
HRESULT capture_frame_immediate(Context*,std::shared_ptr<RecordedCommand>,std::function<HRESULT()>,bool);
void capture_frame_boundary(struct Device*);
void capture_frame_unrepresented(struct Device*,const char*);
void capture_frame_cpu_update(struct GraphicsObject*,const RecordedCommand&);
void capture_frame_cpu_update_end();
void capture_frame_operation(UINT,SIZE_T);
void capture_frame_constant_input(Context*,UINT,UINT,const D3D12_CONSTANT_BUFFER_VIEW_DESC&) noexcept;
void capture_frame_buffer_input(Context*,TitleGpuResource&) noexcept;
HRESULT capture_frame_publish_label(void*,UINT);
void capture_frame_present_input(struct DxgiObject*,struct Texture*);
void capture_frame_present_output(struct DxgiObject*,ID3D12Resource*);
struct DeferredBuffer {
    Microsoft::WRL::ComPtr<IUnknown> original,version;
    bool mapped = false;
};
struct DepthState;
struct Sampler;
struct BlendState;
struct RasterState;
struct BufferView;
struct Buffer;
struct ConstantPage;
struct QueuedBufferInput {
    Buffer* ia_source=nullptr; // Identity only, retained by the captured IA binding.
    std::shared_ptr<ConstantPage> ia_page;
    UINT64 ia_address=0;
    Microsoft::WRL::ComPtr<IUnknown> version;
    TitleGpuBufferToken proof;
    ~QueuedBufferInput(); // Offers the retired private version to its device's snapshot pool.
};
struct Shader;
struct InputLayout;
struct DmaEngine {
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::atomic<UINT64> issued{0}, submitted{0};
    Microsoft::WRL::ComPtr<ID3D12Fence> drain; // CPU-side packets wait for earlier queue operations here.
    UINT64 drained = 0;
    // Only the claimed DMA context mutates this queue. Device ownership
    // transfers the tail with the engine, including a trailing Wait.
    enum class Tail {unknown,signal,drain};
    Tail tail=Tail::unknown;
    bool claimed = false; // Device ownership mutex protects engine binding.
};
struct GraphicsCommands {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
};
// Draw tables are power-of-two ranges carved from a few large shader-visible heaps: a heap per
// in-flight draw reached the driver's per-device heap limit (E_OUTOFMEMORY) once deferred lists ran.
struct VisibleHeapPool {
    struct Range {UINT heap=0,offset=0;};
    struct Kind {
        std::vector<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> heaps;
        UINT used=0,step=0; // Carve cursor in heaps.back().
        std::array<std::vector<Range>,21> idle{}; // Free ranges per class: 16 << class descriptors.
    };
    std::mutex lock;
    std::array<Kind,2> kinds; // CBV_SRV_UAV, SAMPLER.
};
// Returns its range to the pool when destroyed, i.e. after the owning submission retired or completed synchronously.
struct VisibleHeap {
    ID3D12DescriptorHeap* heap=nullptr;
    std::shared_ptr<VisibleHeapPool> pool;
    UINT index=0,offset=0,size_class=0,step=0;bool sampler=false;
    VisibleHeap()=default;
    VisibleHeap(VisibleHeap&& other) noexcept {*this=std::move(other);}
    VisibleHeap& operator=(VisibleHeap&& other) noexcept {
        if(this!=&other) {
            recycle();heap=other.heap;pool=std::move(other.pool);index=other.index;offset=other.offset;
            size_class=other.size_class;step=other.step;sampler=other.sampler;other.heap=nullptr;
        }
        return *this;
    }
    ~VisibleHeap() {recycle();}
    void recycle() noexcept {
        if(heap && pool) {
            std::lock_guard guard(pool->lock);
            try {pool->kinds[sampler].idle[size_class].push_back({index,offset});} catch(...) {}
        }
        heap=nullptr;pool.reset();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu() const {auto handle=heap->GetCPUDescriptorHandleForHeapStart();handle.ptr+=SIZE_T(offset)*step;return handle;}
    D3D12_GPU_DESCRIPTOR_HANDLE gpu() const {auto handle=heap->GetGPUDescriptorHandleForHeapStart();handle.ptr+=UINT64(offset)*step;return handle;}
    ID3D12DescriptorHeap* Get() const {return heap;}
    explicit operator bool() const {return heap!=nullptr;}
};
HRESULT acquire_visible_heap(ID3D12Device* d3d12,const std::shared_ptr<VisibleHeapPool>& pool,D3D12_DESCRIPTOR_HEAP_TYPE type,UINT count,VisibleHeap& out) try {
    out=VisibleHeap{};
    const bool sampler=type==D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    const UINT capacity=sampler ? D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE : 1u<<16;
    UINT size_class=0;while((16u<<size_class)<count && size_class+1<pool->kinds[sampler].idle.size()) ++size_class;
    const UINT size=16u<<size_class;
    if(size<count || size>capacity) return E_INVALIDARG;
    std::lock_guard guard(pool->lock);
    auto& kind=pool->kinds[sampler];
    VisibleHeapPool::Range range{};
    if(!kind.idle[size_class].empty()) {range=kind.idle[size_class].back();kind.idle[size_class].pop_back();}
    else {
        if(kind.heaps.empty() || capacity-kind.used<size) {
            Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
            const D3D12_DESCRIPTOR_HEAP_DESC desc{type,capacity,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
            const HRESULT hr=d3d12->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap));if(FAILED(hr))return hr;
            kind.heaps.push_back(std::move(heap));kind.used=0;kind.step=d3d12->GetDescriptorHandleIncrementSize(type);
        }
        range={UINT(kind.heaps.size()-1),kind.used};kind.used+=size;
    }
    out.heap=kind.heaps[range.heap].Get();out.pool=pool;out.index=range.heap;out.offset=range.offset;
    out.size_class=size_class;out.step=kind.step;out.sampler=sampler;
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
// Reference 1401faf90 gathers CPU sources into one contiguous destination range.
// Split at a gap (for instance a directly written descriptor) or the source limit.
struct DescriptorCopies {
    ID3D12Device* device;
    UINT step;
    D3D12_CPU_DESCRIPTOR_HANDLE first{};
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE,128> sources;
    UINT count=0;
    DescriptorCopies(ID3D12Device* owner,UINT stride):device(owner),step(stride) {}
    void flush() {
        constexpr auto type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        if(count==1)device->CopyDescriptorsSimple(1,first,sources[0],type);
        else if(count)device->CopyDescriptors(1,&first,&count,count,sources.data(),nullptr,type);
        count=0;
    }
    void copy(D3D12_CPU_DESCRIPTOR_HANDLE destination,D3D12_CPU_DESCRIPTOR_HANDLE source) {
        if(count && (count==sources.size() || destination.ptr!=first.ptr+SIZE_T(count)*step))flush();
        if(!count)first=destination;
        sources[count++]=source;
    }
};
// The shader-visible slice is immutable. Cache eviction drops only the device's
// reference. Each command list pins the slice independently through its real fence.
struct SamplerTable {
    static constexpr UINT capacity=3*D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
    VisibleHeap heap;
    std::array<UINT64,capacity> identities{};
    UINT count=0;
};
std::atomic<UINT64> descriptor_materializations{0};
// Views share large CPU heaps: the NVIDIA 617 driver refuses a device's 4096th descriptor heap with E_OUTOFMEMORY.
struct CpuDescriptorPool {
    std::mutex lock;
    std::vector<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> heaps;
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> idle;
};
// One CPU descriptor slot, returned to its pool on destruction.
struct CpuDescriptor {
    D3D12_CPU_DESCRIPTOR_HANDLE handle{};
    std::shared_ptr<CpuDescriptorPool> pool;
    CpuDescriptor()=default;
    CpuDescriptor(CpuDescriptor&&)=default;
    CpuDescriptor& operator=(CpuDescriptor&& other) noexcept {
        if(this!=&other) {release();handle=other.handle;pool=std::move(other.pool);}
        return *this;
    }
    ~CpuDescriptor() {release();}
    void release() noexcept {
        if(pool) {std::lock_guard guard(pool->lock);try {pool->idle.push_back(handle);} catch(...) {}}
        pool.reset();handle={};
    }
    explicit operator bool() const {return pool!=nullptr;}
};
HRESULT allocate_cpu_descriptor(ID3D12Device* d3d12,const std::shared_ptr<CpuDescriptorPool>& pool,D3D12_DESCRIPTOR_HEAP_TYPE type,CpuDescriptor& out) try {
    out=CpuDescriptor{};
    std::lock_guard guard(pool->lock);
    if(pool->idle.empty()) {
        constexpr UINT chunk=1024;
        pool->heaps.reserve(pool->heaps.size()+1);pool->idle.reserve(pool->idle.size()+chunk);
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        const D3D12_DESCRIPTOR_HEAP_DESC desc{type,chunk,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        const HRESULT hr=d3d12->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap));if(FAILED(hr))return hr;
        const UINT step=d3d12->GetDescriptorHandleIncrementSize(type);auto first=heap->GetCPUDescriptorHandleForHeapStart();
        for(UINT i=chunk;i--;) pool->idle.push_back({first.ptr+SIZE_T(i)*step});
        pool->heaps.push_back(std::move(heap));
    }
    out.handle=pool->idle.back();pool->idle.pop_back();out.pool=pool;
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
// Constant window snapshots are carved from large mapped upload pages; a page is reused once no
// retained submission references it (a committed resource per window cost ~0.1 ms per draw slot).
// Reference 1401cdef0 and 1401ced10. CBVs and direct IA snapshots require
// 256-byte alignment. Four size classes per doubling follow the first KiB.
constexpr UINT upload_block_limit=4u<<20,upload_page_bytes=16u<<20,upload_classes=52;
struct UploadClass {UINT index,bytes;};
constexpr UploadClass upload_class(UINT bytes) {
    if(bytes>upload_block_limit)return {upload_classes,bytes};
    if(bytes<=1024) {
        const auto index=bytes ? (bytes-1)/256:0;
        return {index,(index+1)*256};
    }
    const UINT base=std::bit_floor(bytes-1),step=base/4,quarter=(bytes-1-base)/step;
    return {4u*(UINT(std::bit_width(base))-10u)+quarter,base+(quarter+1)*step};
}
static_assert(upload_class(256).index==0 && upload_class(1024).index==3 &&
    upload_class(1025).bytes==1280 && upload_class(2048).index==7 &&
    upload_class(65537).bytes==81920 && upload_class(upload_block_limit).index==51 &&
    upload_class(upload_block_limit+256).index==upload_classes);
struct ConstantPage {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    BYTE* mapped=nullptr;UINT64 address=0;
    UINT capacity=0,used=0,live=0;
    struct Slot {UINT offset,next;};
    std::vector<Slot> slots;
    std::array<UINT,upload_classes> free_heads{}; // One-based indices. Never read back from UPLOAD memory.
};
struct ConstantArena {
    std::mutex mutex;
    std::vector<std::unique_ptr<ConstantPage>> pages;
    ConstantPage* spare=nullptr;
};
// The shared_ptr carried by a snapshot aliases its page but owns this block.
// Captures, cached views, IA and submissions all keep exactly the same lease.
struct ConstantBlock {
    std::shared_ptr<ConstantArena> arena;
    ConstantPage* page=nullptr;
    UINT bucket=0,slot=0;
    ~ConstantBlock() {
        if(!page)return;
        std::unique_ptr<ConstantPage> retired;
        std::lock_guard lock(arena->mutex);
        if(--page->live) {
            // The slot was provisioned when carved. Returning it cannot allocate.
            auto& head=page->free_heads[bucket];
            page->slots[slot].next=head;head=slot+1;
        } else if(bucket<upload_classes && !arena->spare) {
            page->used=0;page->slots.clear();page->free_heads.fill(0);
            arena->spare=page;
        } else {
            auto& pages=arena->pages;
            auto found=std::find_if(pages.begin(),pages.end(),[&](const auto& p){return p.get()==page;});
            retired=std::move(*found);pages.erase(found);
        }
    }
};
struct ConstantCursor {std::shared_ptr<ConstantPage> page;UINT64 at=0,remaining=0;};
struct ConstantWindow {std::shared_ptr<ConstantPage> page;UINT64 size=0;};
struct GraphicsSubmission : GraphicsCommands {
    VisibleHeap resources;
    std::shared_ptr<const SamplerTable> samplers;
    std::vector<ConstantWindow> constant_windows;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 value=0;
    std::shared_ptr<void> memory;
    std::vector<GraphicsSubmission> recorded_draws; // Per-draw descriptors/snapshots retained by the batch fence.
};
// GPU-ordered 32-bit title memory writes (reference worker command 0x27), retired in issue order.
struct ValueWrites {
    std::mutex lock;
    std::deque<std::tuple<UINT64,volatile LONG*,LONG,std::shared_ptr<void>>> pending;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 issued=0;
};
struct Shader;
struct GraphicsRootKey {
    std::array<UINT64,3> shaders{};
    bool operator==(const GraphicsRootKey&) const=default;
};
struct GraphicsRootKeyHash {
    SIZE_T operator()(const GraphicsRootKey& k) const noexcept {
        UINT64 h=k.shaders[0]*0x9e3779b97f4a7c15ull;
        h^=(k.shaders[1]+0x517cc1b727220a95ull)+(h<<6)+(h>>2);
        h^=(k.shaders[2]+0x94d049bb133111ebull)+(h<<6)+(h>>2);
        return SIZE_T(h^(h>>33));
    }
};
struct PrecomputedShaderTable {
    std::vector<UINT> slots;
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
    std::vector<UINT> reflected_indices; // Index into Shader::bindings for SRV/UAV null views.
};
struct GraphicsRootEntry {
    struct Table {
        UINT stage=0,kind=0,offset=0;
        const PrecomputedShaderTable* source=nullptr;
    };
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    UINT table_count=0,resources=0,samplers=0;
    std::array<Table,12> tables{};
};
struct GraphicsPipelineKey {
    std::array<UINT64,3> shaders{};
    UINT64 input_layout=0,blend=0,raster=0,depth=0;
    UINT sample_mask=0,sample_count=0,sample_quality=0;
    UINT8 primitive=0,strip_cut=0,num_rtvs=0,dsv_flags=0;
    DXGI_FORMAT dsv_format=DXGI_FORMAT_UNKNOWN;
    std::array<DXGI_FORMAT,8> rtv_formats{};
    bool operator==(const GraphicsPipelineKey&) const=default;
};
struct GraphicsPipelineKeyHash {
    SIZE_T operator()(const GraphicsPipelineKey& k) const noexcept {
        const auto* bytes=reinterpret_cast<const BYTE*>(&k);
        UINT64 h=14695981039346656037ull;
        for(SIZE_T i=0;i<sizeof(k);++i){h^=bytes[i];h*=1099511628211ull;}
        return SIZE_T(h^(h>>33));
    }
};
struct ConstantCacheKey {
    Buffer* buffer=nullptr;
    UINT64 first=0,bytes=0;
    bool operator==(const ConstantCacheKey&) const=default;
};
struct ConstantCacheKeyHash {
    SIZE_T operator()(const ConstantCacheKey& k) const noexcept {
        UINT64 h=reinterpret_cast<std::uintptr_t>(k.buffer)*0x9e3779b97f4a7c15ull;
        h^=(k.first+0x517cc1b727220a95ull)+(h<<6)+(h>>2);
        h^=(k.bytes+0x94d049bb133111ebull)+(h<<6)+(h>>2);
        return SIZE_T(h^(h>>33));
    }
};
// Reference 1401a8cd0 ("Azimuth pipelines"): a bounded pool builds the PSOs a replayed command list will
// need while the worker records its draws in order, waiting only for the pipeline of its next draw.
class PipelineCompiler {
public:
    ~PipelineCompiler() {
        {std::lock_guard lock(mutex_);stopping_=true;}
        wake_.notify_all();for(auto& thread:threads_)thread.join();
    }
    void post(std::function<void()> task) {
        std::lock_guard lock(mutex_);
        if(threads_.empty())for(UINT i=0,count=std::clamp(std::thread::hardware_concurrency()/2,1u,8u);i<count;++i)
            threads_.emplace_back([this] {run();});
        tasks_.push_back(std::move(task));wake_.notify_one();
    }
private:
    void run() {
        for(;;) {
            std::function<void()> task;
            {std::unique_lock lock(mutex_);wake_.wait(lock,[this] {return stopping_ || !tasks_.empty();});if(stopping_)return;task=std::move(tasks_.front());tasks_.pop_front();}
            task();
        }
    }
    std::mutex mutex_;std::condition_variable wake_;std::deque<std::function<void()>> tasks_;std::vector<std::thread> threads_;bool stopping_=false;
};
struct Device : GraphicsObject {
    ID3D12Device* d3d12 = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    UINT creation_flags = 0;
    bool legacy = false;
    ID3D12Fence* retirement = nullptr;
    HANDLE retired = nullptr;
    std::mutex ownership;
    std::recursive_mutex list_execution;
    std::unique_ptr<GraphicsCallStream> call_stream;
    std::shared_ptr<QueuedDrawPool> queued_draw_pool;
    // Reference 1401c1410: immediate calls append without a context lock. Publish immutable worker identity once.
    std::atomic<GraphicsCallStream*> published_call_stream{nullptr};
    std::deque<GraphicsSubmission> submissions;
    std::shared_ptr<VisibleHeapPool> visible_heaps=std::make_shared<VisibleHeapPool>();
    // Native draw and dispatch both hold list_execution. Deferred recording does not touch these caches.
    std::array<std::shared_ptr<const SamplerTable>,32> sampler_tables{};
    std::map<std::array<UINT,5>,CpuDescriptor> null_descriptors;
    CpuDescriptor default_sampler;
    std::array<std::shared_ptr<CpuDescriptorPool>,D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> cpu_descriptors{
        std::make_shared<CpuDescriptorPool>(),std::make_shared<CpuDescriptorPool>(),std::make_shared<CpuDescriptorPool>(),std::make_shared<CpuDescriptorPool>()};
    std::shared_ptr<ValueWrites> value_writes; // Pending writes keep it alive past the device.
    std::array<GraphicsCommands,128> idle_commands;
    SIZE_T idle_command_count=0;
    std::shared_ptr<ConstantArena> constant_arena=std::make_shared<ConstantArena>();
    bool suspended = false; // One gate for all contexts and presentation on this device.
    std::atomic<UINT64> diagnostic_list_sequence{0};
    ULONG legacy_dependents = 0; // Keeps storage alive without altering the public device count.
    Context* immediate = nullptr; // Legacy context storage belongs to the device.
    std::array<std::shared_ptr<DmaEngine>, 3> dma; // Selectors 1 and 2 are DMA engines; 0 is the graphics queue fence.
    std::map<std::array<UINT32, 13>, DepthState*> depth_states; // Live immutable states, not extra references.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> sampler_heap;
    std::array<Sampler*, D3D11_REQ_SAMPLER_OBJECT_COUNT_PER_DEVICE> sampler_slots{};
    std::map<std::array<UINT32, 17>, Sampler*> samplers;
    struct IssuedSampler { D3D12_SAMPLER_DESC desc; std::array<UINT32,4> descriptor; };
    std::vector<IssuedSampler> issued_samplers;
    std::map<std::array<UINT32, 66>, BlendState*> blend_states;
    std::map<std::array<UINT32, 10>, RasterState*> raster_states;
    std::map<DXGI_FORMAT,std::unique_ptr<MipmapTransfer>> mip_transfers;
    struct GraphicsPipeline {
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    };
    std::unordered_map<GraphicsPipelineKey,GraphicsPipeline,GraphicsPipelineKeyHash> graphics_pipelines; // Immutable state, shared by contexts on this device.
    std::unordered_map<GraphicsRootKey,std::shared_ptr<GraphicsRootEntry>,GraphicsRootKeyHash> graphics_roots; // Precomputed root signature + tables by shader triple.
    std::map<std::vector<UINT>,Microsoft::WRL::ComPtr<ID3DBlob>> graphics_root_layouts; // Serialized by descriptor-table layout.
    // A pipeline a replayed command list requested from pipeline_compiler. Whichever thread claims it first builds
    // it, so the worker never waits for a build no pool thread has started.
    struct PrefetchedPipeline {
        std::atomic<bool> claimed{false};
        std::packaged_task<GraphicsPipeline()> build;
        std::shared_future<GraphicsPipeline> ready;
        GraphicsPipeline take() {if(!claimed.exchange(true))build();return ready.get();}
    };
    // Worker-only: prefetched pipelines not yet consumed by their draw.
    std::unordered_map<GraphicsPipelineKey,std::shared_ptr<PrefetchedPipeline>,GraphicsPipelineKeyHash> pending_pipelines;
    std::unique_ptr<PipelineCompiler> pipeline_compiler;
    struct ComputePipeline {
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        std::array<UINT,4> counts{};
    };
    std::map<std::vector<std::uint8_t>,ComputePipeline> compute_pipelines;
    std::array<Microsoft::WRL::ComPtr<ID3D12CommandSignature>,3> indirect_signatures;
    std::multimap<std::pair<std::uintptr_t,UINT>,Buffer*> constant_buffers; // Weak live aliases, protected by ownership.
    // Retired private queued-input versions keyed by ByteWidth; closed once the public device count reaches zero.
    std::mutex snapshot_pool_lock;std::multimap<UINT,Microsoft::WRL::ComPtr<IUnknown>> snapshot_pool;
    SIZE_T snapshot_pool_bytes=0;bool snapshot_pool_closed=false;
    struct TimingWindow {
        UINT64 draws=0;
        UINT64 replay_draws=0,batch_draws=0,batch_submissions=0,batch_single=0,constant_copies=0,constant_recording_copies=0,TMPCB_aligned=0,TMPCB_bytes=0;LONGLONG TMPCB_time=0;
        UINT64 empty_draws=0,batch_scope_draws=0,queueable_draws=0;
        UINT64 input_bytes=0,unused_vertex_bytes=0,oversize_draws=0;
        std::array<UINT64,3> buffer_input{},buffer_uploaded{},buffer_reused{}; // CB / IA / other bind flags.
        UINT batch_max=0;
        LONGLONG draw=0,refresh=0,prepare=0,pipeline=0,bindings=0,record=0,ingress=0,wait=0,canonical=0,present=0,compute=0,clear=0,copy=0;
        LONGLONG replay=0,batch=0,retirement=0;
        // Draw resource ingress by [buffer, texture] x [<0.1, <1, <5, >=5 ms].
        std::array<std::array<UINT64,4>,2> ingress_count{};std::array<std::array<LONGLONG,4>,2> ingress_time{};
    } timing;
};
struct alignas(64) Context : GraphicsObject {
    Device* device = nullptr; // Owns one device reference.
    void* private_data = nullptr;
    // 6.2.11294+ public data: TinyDevice (0x148), shader user data (0x228),
    // then 0x40 bytes of out-of-line dispatch flags/reserved state.
    std::array<std::uint8_t, 0x3b0> inline_state{};
    std::array<const void*, vtable_slots> functions{};
    bool deferred = false;
    bool automatic_gpu_flush = false;
    UINT creation_flags = 0;
    std::array<BufferView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> render_targets{};
    BufferView* depth_target = nullptr;
    std::array<D3D11_VIEWPORT,D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
    UINT viewport_count = 0;
    std::array<D3D11_RECT,D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
    UINT scissor_count = 0;
    RasterState* raster_state = nullptr;
    DepthState* depth_state = nullptr;
    BlendState* blend_state = nullptr;
    UINT stencil_reference = 0, sample_mask = UINT_MAX;
    std::array<FLOAT,4> blend_factor{1,1,1,1};
    std::array<Shader*,3> shaders{}; // PS, VS, GS.
    Shader* compute_shader = nullptr;
    std::array<Sampler*,D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> compute_samplers{};
    std::array<BufferView*,64> compute_uavs{}; // 11295 CS setter accepts 64 UAV slots.
    std::array<BufferView*,D3D11_PS_CS_UAV_REGISTER_COUNT> pixel_uavs{}; // OMSetRenderTargetsAndUnorderedAccessViews.
    // Deferred SRV inheritance remaps {dst stage, dst slot, src stage, src slot}: resolved from the executing context.
    std::vector<std::array<UINT,4>> srv_inheritance;
    std::vector<std::array<UINT,4>> constant_inheritance; // Internal PS/VS/GS/CS/HS/DS stage indices.
    InputLayout* input_layout = nullptr;
    std::array<Sampler*,D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> pixel_samplers{};
    std::array<Sampler*,D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> vertex_samplers{};
    std::array<Sampler*,D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> geometry_samplers{};
    std::array<std::array<BufferView*,D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>,6> shader_resources{}; // VS, HS, DS, GS, PS, CS.
    std::array<std::array<Buffer*,D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT>,6> constants{}; // PS, VS, GS, CS, HS, DS.
    struct ConstantRange {UINT first=0,count=0;}; // Sixteen-byte constants; zero count retains the Xbox whole-buffer profile.
    std::array<std::array<ConstantRange,D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT>,6> constant_ranges{};
    std::array<Buffer*,D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex_buffers{};
    std::array<UINT,D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex_strides{},vertex_offsets{};
    Buffer* index_buffer = nullptr;
    DXGI_FORMAT index_format = DXGI_FORMAT_UNKNOWN;
    UINT index_offset = 0;
    // Binding words (from render_targets) a deferred list set since it began. Native deferred
    // command buffers replay set calls only, so unset registers keep the executing context's state.
    std::bitset<2048> deferred_set;
    // Active non-null binding bitmasks so capture/inherit/clear touch only populated slots.
    std::array<std::array<UINT64,2>,6> srv_bound_mask{};
    std::array<UINT16,6> cb_bound_mask{};
    UINT32 vb_bound_mask = 0;
    UINT16 ps_sampler_mask = 0, vs_sampler_mask = 0, gs_sampler_mask = 0, cs_sampler_mask = 0;
    UINT64 cs_uav_mask = 0;
    UINT8 ps_uav_mask = 0, rtv_bound_mask = 0;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> command_allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list;
    Microsoft::WRL::ComPtr<ID3D12Fence> submission_fence;
    UINT64 submission_value = 0, completed_draws = 0;
    std::vector<std::shared_ptr<RecordedCommand>> recording;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> recorded_references;
    std::map<Buffer*,DeferredBuffer> buffer_versions;
    HRESULT recording_error = S_OK;
    bool replaying = false;
    bool immediate_snapshot = false;
    // Private copies for queued lists borrow CB bindings from the retained
    // command list, the inherited state and the execution's rename table.
    bool packet_constants = false;
    struct CapturedConstant {D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};ConstantWindow window;};
    struct ConstantBinding {UINT stage,slot;CapturedConstant image;};
    std::vector<ConstantBinding> captured_constants;
    std::vector<std::shared_ptr<QueuedBufferInput>> captured_buffer_inputs;
    std::unordered_map<BufferView*,UINT> captured_resident_mips;
    UINT64 captured_constant_copies=0,captured_recording_copies=0;
    struct DrawBatch {
        bool enabled=false,flushing=false;
        UINT draws=0,clears=0;
        UINT64 input_bytes=0; // At most 32 MiB of immutable input snapshots per native batch.
        std::atomic<bool> requested{false};
        std::vector<TitleGpuResource*> resources;
        std::unordered_set<TitleGpuResource*> resource_set;
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> owners; // Public handles until registry publication owns the native images.
        std::unordered_set<IUnknown*> owner_set;
        std::vector<GraphicsSubmission> bindings;
        // Reference 1401bdb60 transitions only on a state change. Textures and tracked read-only
        // buffers keep their state until a changed use or batch closure; UAV writes still end for their ordering barrier.
        struct OpenTexture {D3D12_RESOURCE_STATES state;UINT first_mip;};
        std::unordered_map<TitleGpuResource*,OpenTexture> open_textures;
        struct OpenBuffer {D3D12_RESOURCE_STATES state;TitleGpuBufferToken token;};
        std::unordered_map<TitleGpuResource*,OpenBuffer> open_buffers;
        // Per-replay-batch deduplication of copied constant windows (cleared on batch flush and list exit).
        struct CachedConstant {
            D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};std::shared_ptr<ConstantPage> page;
            TitleGpuBufferToken proof;
        };
        std::unordered_map<ConstantCacheKey,CachedConstant,ConstantCacheKeyHash> constant_cache;
        ConstantCursor constant_cursor;
        // Cached D3D12 command-list state to skip redundant Set* calls within an open batch.
        struct CommandState {
            bool valid=false;
            ID3D12PipelineState* pso=nullptr;
            ID3D12RootSignature* root=nullptr;
            ID3D12DescriptorHeap* heaps[2]{};
            UINT heap_count=0;
            std::array<UINT64,12> table_handles{};
            UINT rtv_count=0;
            std::array<D3D12_CPU_DESCRIPTOR_HANDLE,D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs{};
            D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
            bool has_dsv=false;
            UINT vp_count=0;
            std::array<D3D12_VIEWPORT,D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> vps{};
            UINT scissor_count=0;
            std::array<D3D12_RECT,D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
            std::array<FLOAT,4> blend_factor{};
            UINT stencil_ref=0;
            D3D_PRIMITIVE_TOPOLOGY topology=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
            UINT vb_count=0;
            std::array<D3D12_VERTEX_BUFFER_VIEW,D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vbs{};
            bool has_ib=false;
            D3D12_INDEX_BUFFER_VIEW ib{};
        } cmd_state;
    };
    std::unique_ptr<DrawBatch> draw_batch;
    ~Context();
};
static_assert(offsetof(Context, private_data) == 24 && offsetof(Context, functions) == 0x3d0);
static_assert((offsetof(Context,index_buffer)-offsetof(Context,render_targets))/sizeof(void*)<2048);
template<class T> std::size_t binding_word(const Context& self,const T* field) {
    return std::size_t(reinterpret_cast<const char*>(field)-reinterpret_cast<const char*>(&self.render_targets))/sizeof(void*);
}
template<class T> void mark_binding(Context* self,const T* first,std::size_t count=1) {
    for(std::size_t i=0;i<count;++i)self->deferred_set.set(binding_word(*self,first+i));
}
template<class T,std::size_t Offset> T context_state(Context* self);
template<class T,std::size_t Offset> void context_state(Context* self,T value);
struct ResourceCopyRegion {
    UINT destination_subresource=0,x=0,y=0,z=0,source_subresource=0;
    D3D11_BOX box{};
    bool has_box=false;
};
struct RecordedCommand {
    enum Kind { draw, draw_indexed, clear_color, clear_depth, dispatch, gpu_event, cache_flush, update, gpu_wait, clear_uav, generate_mips, copy_structure_count, copy_resource, resolve, min_lod, write_value, query_end, execute_list } kind;
    std::unique_ptr<Context> state;
    BufferView* view = nullptr;
    std::array<FLOAT,4> color{};
    FLOAT depth = 0;
    UINT clear_flags = D3D11_CLEAR_DEPTH;
    UINT8 stencil = 0;
    UINT count = 0, first = 0; // Draw count/first/base, Dispatch x/y/z, or GPU event value.
    UINT instances = 1, first_instance = 0;
    Microsoft::WRL::ComPtr<IUnknown> indirect_buffer;
    UINT indirect_offset = 0;
    INT base = 0;
    Microsoft::WRL::ComPtr<IUnknown> update_resource;
    Microsoft::WRL::ComPtr<IUnknown> copy_source;
    ResourceCopyRegion copy_region;
    bool partial_copy=false;
    std::vector<std::uint8_t> update_bytes;
    UINT update_subresource = 0, update_offset = 0, update_row_pitch = 0, update_slice_pitch = 0;
    std::array<UINT,4> clear_values{};
    bool uav_float=false;
    void* destination=nullptr; // write_value target; count holds the value.
    std::shared_ptr<void> destination_owner; // Opt-in replay/capture retains the canonical allocation through publication.
    ~RecordedCommand();
};
// Only the worker's private draw/dispatch copies belong here. Idle entries have
// no guest references, GPU inputs or device ownership. Keep at most 64 Contexts.
struct QueuedDrawPool {
    std::mutex lock;
    std::array<std::shared_ptr<RecordedCommand>,64> idle{};
    SIZE_T count=0;
};
struct CommandList : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    UINT context_flags = 0;
    std::vector<std::shared_ptr<RecordedCommand>> commands;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> references;
    bool queued_snapshot=false;
};
struct DmaOperation {
    ID3D12Fence* fence; UINT64 value; bool wait;
    TitleDmaFill fill; // CONSTANT_FILL when the destination is set.
    Microsoft::WRL::ComPtr<IUnknown> copy_destination, copy_source; // CopyResource when set; retained until executed.
    void* lz_destination = nullptr;
    const std::uint8_t* lz_source = nullptr;
    UINT lz_bytes = 0;
    HRESULT* status_destination = nullptr;
};
struct Shader : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    UINT native_flags = 0; // Original GS factory 180029ef0 clears public +0x20.
    UINT stage = 0;
    // D3D12 consumes the validated DXBC after reference compatibility rewrites.
    std::vector<std::uint8_t> code;
    std::vector<D3D11_SHADER_INPUT_BIND_DESC> bindings;
    std::array<PrecomputedShaderTable,4> precomputed_tables;
    bool bindings_valid = true;
    D3D11_SHADER_INPUT_BIND_DESC invalid_binding{};
    // Never reused: names the immutable code in pipeline keys instead of the whole bytecode.
    UINT64 identity = [] {static std::atomic<UINT64> next{0};return ++next;}();
};
static_assert(offsetof(Shader, device) == 16 && offsetof(Shader, private_data) == 24 && offsetof(Shader, native_flags) == 32);
struct InputLayout : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    std::vector<std::string> semantics;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::vector<std::uint8_t> signature;
    std::vector<std::uint8_t> capture_creation_code; // Opt-in replay must recreate validation from the actual creation shader.
    ~InputLayout(){if(!capture_creation_code.empty())graphics_capture_layout_bytes.fetch_sub(capture_creation_code.size(),std::memory_order_relaxed);}
    UINT64 identity = [] {static std::atomic<UINT64> next{0};return ++next;}();
};
struct DepthState : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    D3D12_DEPTH_STENCIL_DESC desc{};
    std::array<UINT32, 13> key{};
    UINT64 identity = [] {static std::atomic<UINT64> next{0};return ++next;}();
};
static_assert(sizeof(D3D12_DEPTH_STENCIL_DESC) == 52);
struct alignas(16) Sampler : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    std::array<UINT32, 4> descriptor{};
    D3D12_SAMPLER_DESC desc{};
    UINT slot = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE host{};
    std::array<UINT32, 17> key{};
    std::array<UINT32,4> extended_descriptor{};
    // A newly created sampler can reuse both a guest address and a CPU heap slot.
    UINT64 identity = [] {static std::atomic<UINT64> next{0};return ++next;}();
};
static_assert(offsetof(Sampler, descriptor) == 32 && offsetof(Sampler, desc) == 48);

// Reference 1401f9ea0 looks up a retained sampler table before copying new descriptors.
// Graphics stages and compute may share an identical sequence. Table offsets are
// applied by the caller when binding the current root signature.
HRESULT acquire_sampler_table(Device* device,std::span<Sampler* const> inputs,std::shared_ptr<const SamplerTable>& out) try {
    if(inputs.empty() || inputs.size()>SamplerTable::capacity)return E_INVALIDARG;
    UINT64 key=inputs.size();
    const auto identity=[](const Sampler* sampler)->UINT64 {return sampler ? sampler->identity:0;};
    for(const auto* sampler:inputs)key=(key^identity(sampler))*1099511628211ull;
    auto& cached=device->sampler_tables[(key^(key>>32))%device->sampler_tables.size()];
    const UINT count=UINT(inputs.size());
    if(cached && cached->count==count && std::equal(inputs.begin(),inputs.end(),cached->identities.begin(),
        [&](const Sampler* sampler,UINT64 id){return identity(sampler)==id;})) {
        out=cached;return S_OK;
    }
    auto table=std::make_shared<SamplerTable>();
    constexpr auto kind=D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    const auto hr=acquire_visible_heap(device->d3d12,device->visible_heaps,kind,count,table->heap);
    if(FAILED(hr))return hr;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE,SamplerTable::capacity> sources;
    for(UINT i=0;i<count;++i) {
        table->identities[i]=identity(inputs[i]);
        if(inputs[i]) {sources[i]=inputs[i]->host;continue;}
        // Reference 14047e300, constants 140721c60 and 140722050. A missing slot
        // selects the device's default sampler, including gaps in a compute range.
        if(!device->default_sampler) {
            const auto allocated=allocate_cpu_descriptor(device->d3d12,device->cpu_descriptors[kind],kind,device->default_sampler);
            if(FAILED(allocated))return allocated;
            constexpr auto clamp=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            const D3D12_SAMPLER_DESC desc{D3D12_FILTER_MIN_MAG_MIP_LINEAR,clamp,clamp,clamp,0,1,
                D3D12_COMPARISON_FUNC_NEVER,{1,1,1,1},-D3D11_FLOAT32_MAX,D3D11_FLOAT32_MAX};
            device->d3d12->CreateSampler(&desc,device->default_sampler.handle);
        }
        sources[i]=device->default_sampler.handle;
    }
    table->count=count;
    const auto first=table->heap.cpu();
    if(count==1)device->d3d12->CopyDescriptorsSimple(1,first,sources[0],kind);
    else device->d3d12->CopyDescriptors(1,&first,&count,count,sources.data(),nullptr,kind);
    descriptor_materializations.fetch_add(1,std::memory_order_relaxed);
    cached=std::move(table);out=cached;
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
struct BlendState : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    D3D11_BLEND_DESC desc{};
    D3D12_BLEND_DESC host{};
    std::array<UINT32, 66> key{};
    UINT64 identity = [] {static std::atomic<UINT64> next{0};return ++next;}();
};
static_assert(sizeof(D3D11_BLEND_DESC) == 264);
struct RasterState : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    D3D11_RASTERIZER_DESC desc{};
    D3D12_RASTERIZER_DESC host{};
    std::array<UINT32, 10> key{};
    UINT64 identity = [] {static std::atomic<UINT64> next{0};return ++next;}();
};
static_assert(sizeof(D3D11_RASTERIZER_DESC) == 40);
// Reference 14057faa0: CreateQuery serves EVENT, TIMESTAMP and TIMESTAMP_DISJOINT from queue fences and D3D12 timestamps.
struct Query : GraphicsObject {
    Device* device = nullptr;
    D3D11_QUERY_DESC desc{};
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap; // TIMESTAMP only.
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    UINT64 issued = 0; // Fence value of the latest End; zero before the first End.
};
struct LegacyBufferDesc {
    D3D11_BUFFER_DESC standard;
    UINT64 extension;
};
struct LegacyTexture2DDesc {
    D3D11_TEXTURE2D_DESC standard;
    std::array<UINT, 2> extension{};
};
struct LegacyTexture3DDesc {
    D3D11_TEXTURE3D_DESC standard;
    std::array<UINT, 2> extension{};
};
static_assert(sizeof(LegacyTexture3DDesc) == 44);
static_assert(sizeof(LegacyTexture2DDesc) == 52);
static_assert(sizeof(LegacyBufferDesc) == 32);
struct alignas(16) Buffer : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    std::array<UINT32, 4> descriptor{};
    void* allocation_start = nullptr;
    std::array<UINT32, 2> native_tags{0xffffffff, 0xffff};
    LegacyBufferDesc desc{};
    TitleGpuResource gpu;
    Microsoft::WRL::ComPtr<ID3D12Fence> creation_fence;
    void* esram_reservation = nullptr;
    bool borrowed = false;
    std::shared_ptr<void> allocation_owner;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> constant_aliases;
    std::atomic<std::weak_ptr<QueuedBufferInput>> queued_input;
    Context* renamed_by = nullptr; // Immediate context whose version table names this buffer (guarded by renamed_buffers).
    ~Buffer();
};
// Immediate-context version tables key buffers without owning them (reference 1401ec430); Release may run
// on any thread, so a dying buffer drops its entry under this lock.
std::mutex renamed_buffers;
static_assert(offsetof(Buffer, descriptor) == 32 && offsetof(Buffer, allocation_start) == 48);
struct alignas(16) Texture : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    std::array<UINT32, 4> buffer_only_descriptor{};
    void* buffer_only_allocation = nullptr;
    std::array<UINT32, 2> native_tags{0xffffffff, 0xffff};
    LegacyTexture2DDesc desc{};
    LegacyTexture3DDesc volume_desc{};
    bool volume = false;
    bool texture1d = false; // Reference 1401cb030 object type 0x10; desc mirrors it as a one-row 2D desc.
    D3D11_TEXTURE1D_DESC texture1d_desc{};
    UINT creation_misc_flags = 0;
    UINT64 allocation_attributes = 0; // Zero for borrowed placement storage.
    void* canonical = nullptr; // Borrowed placement memory; the registry pins its backing.
    void* esram_reservation = nullptr; // Owned virtual alias of the single physical ESRAM pool.
    std::array<UINT32, 8> descriptor{};
    TitleGpuResource gpu;
    TitleTextureLayout layout;
    std::vector<std::uint8_t> mapped_linear, mapped_tiled;
    void* mapped_canonical = nullptr;
    UINT mapped_row_pitch = 0, mapped_slice_pitch = 0;
    UINT mapped_subresource = 0;
    D3D11_MAP mapped_mode = D3D11_MAP_READ;
    UINT64 gpu_fence_value = 0;
    Microsoft::WRL::ComPtr<ID3D12Fence> creation_fence;
    std::shared_ptr<void> allocation_owner;
    ~Texture();
};
static_assert(offsetof(Texture, device) == 16 && offsetof(Texture, native_tags) == 56);
struct alignas(16) BufferView : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr;
    GraphicsObject* resource = nullptr;
    UINT view_type = 3, reserved = 0;
    std::array<UINT32, 8> descriptor{};
    void* allocation_start = nullptr;
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{}; // Same native view prefix, type 2.
    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{}; // Type 0 has no public SRD payload.
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc{};
    Texture* metadata_texture = nullptr; // Derived FMASK for the real expanded sample topology.
    Buffer* counter_buffer = nullptr;
    CpuDescriptor heap;
    D3D12_CPU_DESCRIPTOR_HANDLE host{};
    D3D12_SHADER_RESOURCE_VIEW_DESC native_srv{}; // Texture SRVs only; rewritten by SetShaderResourceViewMinLOD.
    FLOAT applied_min_lod=0;
    ~BufferView();
};
static_assert(offsetof(BufferView, resource) == 32 && offsetof(BufferView, view_type) == 40 &&
              offsetof(BufferView, descriptor) == 48 && offsetof(BufferView, allocation_start) == 80);
struct Dma : GraphicsObject {
    Device* device = nullptr;
    void* private_data = nullptr; // Old ID3D11DeviceChild prefix, at +24.
    std::shared_ptr<DmaEngine> engine;
    UINT selector = 0, ring_bytes = 0;
    std::mutex mutex;
    std::vector<DmaOperation> pending;
    HRESULT status = S_OK; // Last LZ result, read by ordered slot 19 (reference 1405768b0).
};
// DXGI objects of a device. private_data mirrors IDXGIObject's data member.
struct DxgiObject : GraphicsObject {
    void* private_data = nullptr;
    Device* device = nullptr; // Owns one device reference.
    IUnknown* host = nullptr; // Owned host DXGI object, if any (swapchain).
    std::unique_ptr<DisplayTransfer> display;
    GuideComposition guide;
    bool guide_presented = false;
    DXGI_SWAP_CHAIN_DESC1 requested_desc{}; // Includes consumed Xbox display flags.
    std::array<Texture*, 16> backbuffers{}; // Owned logical surfaces; host buffers are presentation targets.
    std::mutex swapchain_mutex;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> present_allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> present_list;
    Microsoft::WRL::ComPtr<ID3D12Fence> present_fence;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> present_source,present_target;
    Microsoft::WRL::Wrappers::Event present_complete;
    // One ordered transfer per chain. The final release retires it before destroying the host views.
    std::shared_ptr<void> present_memory;
    Microsoft::WRL::ComPtr<ID3D12Resource> present_output;
    UINT64 present_fence_value = 0, present_value = 0;
    UINT64 pending_present_cookie = 0, completed_present_cookie = 0;
    bool present_accepted = false;
    UINT64 queued_presents = 0;
    LONGLONG present_reuse_ticks = 0;
    LONGLONG present_frequency = 0, present_tick = 0;
    UINT present_fraction = 0;
    UINT64 diagnostic_list_sequence = 0;
    UINT diagnostic_present_budget = 32, diagnostic_present_count = 0;
    ULONGLONG capture_tick = 0;
    LONGLONG timing_tick = 0, previous_present_tick = 0;
    UINT64 timing_frame = 0;
    UINT timing_samples = 0;
    Microsoft::WRL::Wrappers::FileHandle present_timer;
};

std::atomic<D3D11XTrapHandler> trap_handler{nullptr};
std::atomic<bool> legacy_abi_bound{false};
std::atomic<bool> modern_display_abi_bound{false};
std::atomic<std::shared_ptr<Image>> xg_module;
std::atomic<bool> xg_initialized{false};
std::atomic<bool> xg_modern{false};
std::string xg_identity;
std::mutex xg_module_mutex;
std::atomic_flag diagnostic_gpu_stop = ATOMIC_FLAG_INIT;
std::atomic<bool> graphics_diagnostics{false};
std::atomic<bool> diagnostic_warp{false};
// Existing timing control: 1 profiles operations; fps counts only retired presents.
UINT frame_timing_level() {
    static const UINT level=[] {
        const DWORD error=GetLastError();wchar_t value[8]{};
        const DWORD count=GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,8);
        const UINT result=count==1 && value[0]==L'1' ? 2u:
            count==3 && value[0]==L'f' && value[1]==L'p' && value[2]==L's' ? 1u:0u;
        SetLastError(error);return result;
    }();
    return level;
}
bool frame_timing() {return frame_timing_level()==2;}
LONGLONG timing_tick() {LARGE_INTEGER value{};QueryPerformanceCounter(&value);return value.QuadPart;}
double timing_ms(LONGLONG delta) {
    static const auto frequency=[] {LARGE_INTEGER value{};QueryPerformanceFrequency(&value);return value.QuadPart;}();
    return double(delta)*1000/double(frequency);
}
struct OperationTiming {
    LONGLONG* total=nullptr;
    std::atomic<UINT64>* aggregate=nullptr;
    LONGLONG start;
    explicit OperationTiming(LONGLONG* value):total(value),start(value ? timing_tick():0) {}
    explicit OperationTiming(std::atomic<UINT64>* value):aggregate(value),start(value ? timing_tick():0) {}
    ~OperationTiming(){if(total)*total+=timing_tick()-start;else if(aggregate)*aggregate+=timing_tick()-start;}
};
struct DrawTiming {
    Device::TimingWindow* window;
    LONGLONG start;
    ~DrawTiming(){if(window){++window->draws;window->draw+=timing_tick()-start;}}
};
const std::array<const void*, vtable_slots>& shader_vtable();

[[noreturn]] void default_trap(const char* interface_name, unsigned slot) {
    char message[160];
    std::snprintf(message, sizeof message, "xone-era: D3D11.X %s vtable slot %u is not implemented\n",
                  interface_name, slot);
    OutputDebugStringA(message);
    std::fputs(message, stderr);
    std::fflush(stderr);
    if (stop_on_missing_service()) TerminateProcess(GetCurrentProcess(), 125);
    __fastfail(FAST_FAIL_FATAL_APP_EXIT); // Never continue with a fabricated result.
}

enum Kind : unsigned { kind_device, kind_context, kind_dxgi_device, kind_adapter, kind_factory, kind_swapchain, kind_dma, kind_shader, kind_buffer, kind_uav, kind_srv, kind_texture, kind_rtv, kind_command_list };
constexpr const char* kind_names[]{"ID3D11DeviceX", "ID3D11DeviceContextX", "IDXGIDevice1", "IDXGIAdapter", "IDXGIFactory", "IDXGISwapChain1", "ID3D11DmaEngineContextX", "ID3D11Shader", "ID3D11Buffer", "ID3D11UnorderedAccessView", "ID3D11ShaderResourceView", "ID3D11Texture2D", "ID3D11RenderTargetView", "ID3D11CommandList"};

void diagnose_shader(std::uintptr_t address, SIZE_T bytes, bool instructions = false) {
    if (!address || bytes < 32 || bytes > (16u << 20)) return;
    try {
        std::vector<std::uint8_t> code(bytes);
        SIZE_T read = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), code.data(), bytes, &read) || read != bytes)
            return;
        const HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!compiler) {
            std::fprintf(stderr, "xone-era: host shader validator unavailable, Win32 %lu\n", GetLastError());
            return;
        }
        const auto reflect = reinterpret_cast<decltype(&D3DReflect)>(GetProcAddress(compiler, "D3DReflect"));
        const auto disassemble = reinterpret_cast<decltype(&D3DDisassemble)>(GetProcAddress(compiler, "D3DDisassemble"));
        ID3D11ShaderReflection* reflection = nullptr;
        const HRESULT hr = reflect ? reflect(code.data(), code.size(), __uuidof(ID3D11ShaderReflection),
            reinterpret_cast<void**>(&reflection)) : E_NOINTERFACE;
        std::fprintf(stderr, "xone-era: native shader reflection 0x%08lX\n", hr);
        if (reflection) {
            D3D11_SHADER_DESC desc{};
            if (SUCCEEDED(reflection->GetDesc(&desc)))
                std::fprintf(stderr, "xone-era: native shader version 0x%X instructions %u resources %u inputs %u outputs %u\n",
                    desc.Version, desc.InstructionCount, desc.BoundResources, desc.InputParameters, desc.OutputParameters);
            reflection->Release();
        }
        ID3DBlob* text = nullptr;
        const HRESULT decoded = disassemble ? disassemble(code.data(), code.size(), 0, nullptr, &text) : E_NOINTERFACE;
        std::fprintf(stderr, "xone-era: native shader disassembly 0x%08lX (not saved)\n", decoded);
        if (text && instructions)
            std::fprintf(stderr, "xone-era: draw shader %zu bytes\n%.*s\n", bytes,
                static_cast<int>((std::min)(text->GetBufferSize(), SIZE_T(8192))), static_cast<const char*>(text->GetBufferPointer()));
        if (text) text->Release();
        FreeLibrary(compiler);
    } catch (const std::bad_alloc&) {
        std::fputs("xone-era: shader inspection allocation failed\n", stderr);
    }
}

template <unsigned K, unsigned Slot>
std::uintptr_t trap_slot(void* object, std::uintptr_t a = 0, std::uintptr_t b = 0, std::uintptr_t c = 0, std::uintptr_t d = 0) {
    if constexpr (K == kind_context) {
        auto* context = static_cast<Context*>(object);
        if (context && context->deferred) context->recording_error = E_NOTIMPL;
    }
    if (auto handler = trap_handler.load()) return handler(kind_names[K], Slot);
    { // Fatal path: name the caller so the missing method can be identified.
        const auto caller = reinterpret_cast<ULONG_PTR>(_ReturnAddress());
        MEMORY_BASIC_INFORMATION region{}; VirtualQuery(reinterpret_cast<void*>(caller), &region, sizeof region);
        std::fprintf(stderr, "xone-era: graphics stop caller=%p allocation+0x%llX slot=%u args 0x%llX 0x%llX 0x%llX 0x%llX\n", reinterpret_cast<void*>(caller),
            caller - reinterpret_cast<ULONG_PTR>(region.AllocationBase), Slot, UINT64(a), UINT64(b), UINT64(c), UINT64(d));
    }
    if (graphics_diagnostics.load()) {
        if constexpr (K == kind_context && Slot == 114)
            std::fprintf(stderr, "xone-era: FinishCommandList deferred=%u raw args 0x%llX 0x%llX\n", static_cast<Context*>(object)->deferred, UINT64(a), UINT64(b));
    }
    if constexpr (K == kind_context && Slot == 14) {
        const auto* self=static_cast<Context*>(object);
        void* vertex=nullptr;void* pixel=nullptr;UINT64 topology=0;
        std::memcpy(&vertex,self->inline_state.data()+0x180-32,sizeof vertex);
        std::memcpy(&pixel,self->inline_state.data()+0x188-32,sizeof pixel);
        std::memcpy(&topology,self->inline_state.data()+0x170-32,sizeof topology);
        std::fprintf(stderr,"xone-era: Draw caller %p args 0x%llX 0x%llX deferred %u flags 0x%X VS %p PS %p topology 0x%llX viewport_count %u RTV %p\n",
            _ReturnAddress(),static_cast<unsigned long long>(a),static_cast<unsigned long long>(b),self->deferred,self->creation_flags,
            vertex,pixel,static_cast<unsigned long long>(topology),self->viewport_count,self->render_targets[0]);
        for(auto* address : {pixel,vertex}) {
            const void* table=nullptr;SIZE_T read=0;
            if(address && ReadProcessMemory(GetCurrentProcess(),address,&table,sizeof table,&read) && read==sizeof table && table==shader_vtable().data()) {
                const auto* shader=static_cast<Shader*>(address);
                std::fprintf(stderr,"xone-era: Draw public shader stage %u DXBC bytes %llu same_device %u\n",shader->stage,
                    static_cast<unsigned long long>(shader->code.size()),shader->device==self->device);
            } else std::fputs("xone-era: Draw public shader is not a retained runtime shader\n",stderr);
        }
        if(auto* view=self->render_targets[0]) {
            const auto* texture=static_cast<Texture*>(view->resource);
            std::fprintf(stderr,"xone-era: Draw RTV format %u samples %u depth format %u input_layout %p\n",view->rtv_desc.Format,
                texture->desc.standard.SampleDesc.Count,self->depth_target ? self->depth_target->dsv_desc.Format : 0,self->input_layout);
        }
    }
    if constexpr (K == kind_context && Slot == 209) {
        std::fprintf(stderr,"xone-era: resource batch caller %p begin 0x%llX end 0x%llX\n",_ReturnAddress(),
            static_cast<unsigned long long>(a),static_cast<unsigned long long>(b));
        std::array<UINT32,64> words{}; SIZE_T read=0;
        const SIZE_T bytes=b>a ? (std::min)(SIZE_T(b-a),sizeof words) : 0;
        if(bytes && ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(a),words.data(),bytes,&read) && read==bytes)
            for(SIZE_T i=0;i<bytes/4;++i) std::fprintf(stderr,"xone-era: resource batch DWORD %llu = 0x%08X\n",
                static_cast<unsigned long long>(i),words[i]);
    }
    if (stop_on_missing_service()) {
        // Keep the first fatal GPU diagnostic intact when worker threads hit
        // missing methods together. The reporting thread terminates this process.
        if (diagnostic_gpu_stop.test_and_set()) Sleep(INFINITE);
        std::fprintf(stderr, "xone-era: graphics caller %p\n", _ReturnAddress());
        std::fprintf(stderr, "xone-era: raw graphics integer args 0x%llX 0x%llX 0x%llX 0x%llX\n",
                     static_cast<unsigned long long>(a), static_cast<unsigned long long>(b), static_cast<unsigned long long>(c),
                     static_cast<unsigned long long>(d));
        if constexpr (K == kind_device && (Slot == 5 || Slot == 64)) {
            std::array<UINT32, 13> desc{}; // 18002b460/18002d720 read the original 52-byte texture descriptor.
            SIZE_T read = 0;
            if (a && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a), desc.data(), sizeof desc, &read) && read == sizeof desc)
                std::fprintf(stderr, "xone-era: placement texture %ux%u mips %u array %u format %u samples %u quality %u usage %u bind 0x%X cpu 0x%X misc 0x%X extra 0x%X 0x%X; tile %llu flags 0x%llX base 0x%llX\n",
                    desc[0], desc[1], desc[2], desc[3], desc[4], desc[5], desc[6], desc[7], desc[8], desc[9], desc[10], desc[11], desc[12],
                    static_cast<unsigned long long>(b), static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
        }
        if constexpr (K == kind_device && (Slot == 3 || Slot == 62)) {
            D3D11_BUFFER_DESC desc{};
            SIZE_T read = 0;
            if (a && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a), &desc, sizeof desc, &read) && read == sizeof desc)
                std::fprintf(stderr, "xone-era: buffer bytes %u usage %u bind 0x%X cpu 0x%X misc 0x%X stride %u\n",
                    desc.ByteWidth, desc.Usage, desc.BindFlags, desc.CPUAccessFlags, desc.MiscFlags, desc.StructureByteStride);
            UINT64 tail = 0;
            if (a <= UINTPTR_MAX - 32 && a && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a + 24), &tail, sizeof tail, &read) && read == sizeof tail)
                std::fprintf(stderr, "xone-era: legacy buffer descriptor tail 0x%llX\n", static_cast<unsigned long long>(tail));
        }
        if constexpr (K == kind_device && (Slot == 6 || Slot == 65)) {
            D3D11_TEXTURE3D_DESC desc{};
            SIZE_T read = 0;
            if (a && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a), &desc, sizeof desc, &read) && read == sizeof desc)
                std::fprintf(stderr, "xone-era: texture3D %ux%ux%u mips %u format %u usage %u bind 0x%X cpu 0x%X misc 0x%X\n",
                    desc.Width, desc.Height, desc.Depth, desc.MipLevels, desc.Format, desc.Usage, desc.BindFlags, desc.CPUAccessFlags, desc.MiscFlags);
        }
        if constexpr (K == kind_swapchain && Slot == 10) {
            GUID iid{}; SIZE_T read = 0;
            if (b && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(b), &iid, sizeof iid, &read) && read == sizeof iid) {
                wchar_t value[40]{}; StringFromGUID2(iid, value, 40);
                std::fprintf(stderr, "xone-era: swapchain GetBuffer index %llu IID %ls\n", static_cast<unsigned long long>(a), value);
            }
        }
        if constexpr (K == kind_device && Slot == 8) {
            std::array<UINT32, 5> desc{};
            SIZE_T read = 0;
            if (b && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(b), desc.data(), sizeof desc, &read) && read == sizeof desc)
                std::fprintf(stderr, "xone-era: view format %u dimension %u union %u %u 0x%X\n", desc[0], desc[1], desc[2], desc[3], desc[4]);
        }
        if constexpr (K == kind_device && Slot == 7) {
            std::array<UINT32, 6> desc{};
            SIZE_T read = 0;
            if (b && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(b), desc.data(), sizeof desc, &read) && read == sizeof desc)
                std::fprintf(stderr, "xone-era: SRV format %u dimension %u union %u %u %u 0x%X\n", desc[0], desc[1], desc[2], desc[3], desc[4], desc[5]);
        }
        if constexpr (K == kind_device && (Slot == 11 || Slot == 12 || Slot == 13 || Slot == 15 || Slot == 18)) {
            const auto address = Slot == 11 ? c : a;
            const auto input_bytes = Slot == 11 ? d : b;
            std::array<DWORD, 8> header{};
            SIZE_T read = 0;
            if (input_bytes >= sizeof header && input_bytes <= (16u << 20) &&
                ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), header.data(), sizeof header, &read) &&
                read == sizeof header) {
                std::fprintf(stderr, "xone-era: shader/container header %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX\n",
                    header[0], header[1], header[2], header[3], header[4], header[5], header[6], header[7]);
                const SIZE_T bytes = header[6], count = header[7];
                std::array<DWORD, 16> offsets{};
                if (header[0] == 0x43425844 && count && count <= offsets.size() && bytes <= input_bytes &&
                    bytes >= 32 + 4 * count && address <= UINTPTR_MAX - bytes &&
                    ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address + 32), offsets.data(),
                                      count * sizeof(DWORD), &read) && read == count * sizeof(DWORD)) {
                    for (SIZE_T i = 0; i < count; ++i) {
                        std::array<DWORD, 2> part{};
                        const SIZE_T offset = offsets[i];
                        if (offset < 32 + 4 * count || offset > bytes - sizeof part ||
                            !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address + offset),
                                               part.data(), sizeof part, &read) || read != sizeof part ||
                            part[1] > bytes - offset - sizeof part) {
                            std::fprintf(stderr, "xone-era: shader/container part %llu is invalid or unreadable; inspection incomplete\n",
                                         static_cast<unsigned long long>(i));
                            break;
                        }
                        char id[5]{};
                        for (unsigned j = 0; j < 4; ++j) {
                            const auto ch = (part[0] >> (j * 8)) & 255;
                            id[j] = ch >= 32 && ch <= 126 ? static_cast<char>(ch) : '.';
                        }
                        std::fprintf(stderr, "xone-era: shader/container part %s bytes %lu\n", id, part[1]);
                    }
                }
                diagnose_shader(address, input_bytes);
            }
        }
    }
    default_trap(kind_names[K], Slot);
}

template <unsigned K, std::size_t... I>
std::array<const void*, vtable_slots> traps(std::index_sequence<I...>) {
    return {reinterpret_cast<const void*>(&trap_slot<K, static_cast<unsigned>(I)>)...};
}
template <unsigned K>
std::array<const void*, vtable_slots> traps() { return traps<K>(std::make_index_sequence<vtable_slots>{}); }

template<class T> volatile LONG* counter(T* self) {
    Device* device;
    if constexpr (std::is_same_v<T, Device>) device = self;
    else device = self->device;
    return reinterpret_cast<volatile LONG*>(device->legacy ? &self->flags : &self->refcount);
}
// A cache lookup can acquire a new reference under ownership. Only the final
// decrement needs that lock. Never dereference self after the successful CAS.
template<class T> ULONG release_nonfinal(T* self) {
    auto* refs=counter(self);
    LONG current=ReadNoFence(refs);
    while(current>1) {
        const LONG observed=InterlockedCompareExchange(refs,current-1,current);
        if(observed==current)return ULONG(current-1);
        current=observed;
    }
    return 0;
}
void retain_device(Device* device);
template<class T> ULONG add_ref(T* self) {
    const ULONG count = InterlockedIncrement(counter(self));
    if constexpr (std::is_same_v<T, Context>)
        if (self->device->legacy && !self->deferred && count == 1) retain_device(self->device);
    return count;
}

template<class T> HRESULT query(T* self, REFIID riid, void** out, std::initializer_list<GUID> accepted) {
    if (!out) return E_POINTER;
    *out = nullptr;
    for (const auto& iid : accepted)
        if (IsEqualGUID(riid, iid)) {
            add_ref(self);
            *out = self;
            return S_OK;
        }
    wchar_t requested[40] = L"?";
    StringFromGUID2(riid, requested, 40);
    std::fprintf(stderr, "xone-era: D3D11.X object has no interface %ls\n", requested); // Evidence for the next one.
    return E_NOINTERFACE;
}

const std::array<const void*, vtable_slots>& dxgi_device_vtable();
const std::array<const void*, vtable_slots>& adapter_vtable();
const std::array<const void*, vtable_slots>& factory_vtable();
const void* const* legacy_dxgi_vtable(const void* const* modern);
HRESULT new_dxgi(const void* const* vtable, Device* device, void** out);
HRESULT STDMETHODCALLTYPE device_query(Device* self, REFIID riid, void** out) {
    // The 6.2.11295 performance interface extends DeviceX without new slots/data.
    // Unsupported methods still stop at their exact DeviceX slot.
    if (self->legacy && IsEqualGUID(riid, iid_performance_device))
        return query(self, riid, out, {iid_performance_device});
    // The DXGI device is a separate object (its own IGraphicsUnknown) holding the device.
    if (out && (IsEqualGUID(riid, iid_dxgi_object) || IsEqualGUID(riid, iid_dxgi_device) || IsEqualGUID(riid, iid_dxgi_device1))) {
        *out = nullptr;
        return new_dxgi(dxgi_device_vtable().data(), self, out);
    }
    return query(self, riid, out, {iid_unknown, iid_graphics_unknown, iid_device, iid_device_x});
}
std::atomic<UINT64> graphics_calls{0},graphics_call_ticks{0},graphics_work_ticks{0};
enum class GraphicsWait {other,present,packet,list,clear,copy,update,map,barrier,event,fence,query,write,count};
std::array<std::atomic<UINT64>,SIZE_T(GraphicsWait::count)> graphics_wait_ticks{};
double log_graphics_waits() {
    constexpr const char* names[]{"other","present","packet","list","clear","copy","update","map","barrier","event","fence","query","write"};
    static_assert(std::size(names)==graphics_wait_ticks.size());
    LONGLONG total=0;
    std::fputs("xone-era: timing-stream-wait",stderr);
    for(SIZE_T i=0;i<graphics_wait_ticks.size();++i) {
        const auto ticks=LONGLONG(graphics_wait_ticks[i].exchange(0));
        total+=ticks;
        std::fprintf(stderr," %s=%.3f",names[i],timing_ms(ticks));
    }
    std::fputs(" ms\n",stderr);
    return timing_ms(total);
}
std::atomic<UINT64> graphics_queued_calls{0},graphics_guarded_sync{0};
std::atomic<UINT64> graphics_queued_lists{0},graphics_large_lists{0},graphics_complex_lists{0},graphics_large_commands{0};
std::atomic<UINT64> queued_prepare_ticks{0},queued_constant_ticks{0},queued_buffer_ticks{0},queued_reserve_ticks{0};
std::atomic<UINT64> queued_prepare_sync{0},queued_buffer_sync{0},queued_reserve_sync{0},queued_buffer_copies{0},queued_buffer_bytes{0};
std::atomic<UINT64> queued_ia_uploads{0},queued_ia_bytes{0};
std::atomic<UINT64> queued_draw_reuses{0};
std::atomic<UINT64> queued_buffer_reuses{0},queued_buffer_recycles{0},queued_snapshot_recycles{0},queued_placement_inputs{0},queued_placement_reads{0},queued_writable_inputs{0},queued_writable_reads{0};
std::array<std::atomic<UINT64>,SIZE_T(TitleGpuQueuedFallback::count)> queued_reserve_fallbacks{};
std::atomic<UINT64> queued_budget_sync{0},queued_layout_sync{0},queued_alias_sync{0},queued_busy_sync{0};
// Budget refusals by first cause: packet state, constant windows, then the first oversized buffer kind.
std::array<std::atomic<UINT64>,6> queued_budget_causes{};
template<class F> auto graphics_call(Device* device,F&& operation,bool preserve_batch=false,GraphicsWait reason=GraphicsWait::other) -> std::invoke_result_t<F> {
    using Result=std::invoke_result_t<F>;
    HRESULT failure=E_OUTOFMEMORY;
    try {
        auto* stream=device->published_call_stream.load(std::memory_order_acquire);
        if(!stream) {
            std::lock_guard lock(device->ownership);
            if(!device->call_stream) {
                device->queued_draw_pool=std::make_shared<QueuedDrawPool>();
                device->call_stream=std::make_unique<GraphicsCallStream>([] {drain_title_gpu_batch();});
                device->published_call_stream.store(device->call_stream.get(),std::memory_order_release);
                if(GetEnvironmentVariableW(L"XONE_ERA_DIAG_GPU_WAIT",nullptr,0))
                    std::fprintf(stderr,"xone-era: graphics worker_thread=%lu\n",GetThreadId(device->call_stream->native_handle()));
            }
            stream=device->call_stream.get();
        }
        const bool measure=frame_timing() && !stream->on_worker();
        if(measure)++graphics_calls;
        OperationTiming caller(measure ? &graphics_call_ticks:nullptr);
        auto call=[&]() -> Result {
            OperationTiming worker(measure ? &graphics_work_ticks:nullptr);
            if(!preserve_batch) {
                if(graphics_frame_capture_requested.load(std::memory_order_relaxed))capture_frame_boundary(device);
                drain_title_gpu_batch();
            }
            return std::forward<F>(operation)();
        };
        std::optional<OperationTiming> waiting;
        return stream->invoke(call,[&]() noexcept {if(measure)waiting.emplace(&graphics_wait_ticks[SIZE_T(reason)]);});
    } catch(const std::bad_alloc&) {
    } catch(const std::system_error& error) {
        std::fprintf(stderr,"xone-era: graphics worker failed: %s\n",error.what());failure=E_FAIL;
    }
    if constexpr(std::is_same_v<Result,HRESULT>)return failure;
    else default_trap("graphics call stream",0);
}

bool graphics_worker(Device* device) {
    const auto* stream=device->published_call_stream.load(std::memory_order_acquire);
    return stream && stream->on_worker();
}
bool graphics_producer(Device* device) {
    const auto* stream=device->published_call_stream.load(std::memory_order_acquire);
    return stream && !stream->on_worker();
}
// Diagnostic for E_OUTOFMEMORY: GPU budgets, device state and process commit/handles.
void log_memory_pressure(Device* device) {
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{},shared{};
    if(SUCCEEDED(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(device->d3d12->GetAdapterLuid(),IID_PPV_ARGS(&adapter))) &&
        SUCCEEDED(adapter->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&local)) &&
        SUCCEEDED(adapter->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL,&shared)))
        std::fprintf(stderr,"xone-era: video memory local %llu/%llu MiB shared %llu/%llu MiB\n",local.CurrentUsage>>20,local.Budget>>20,shared.CurrentUsage>>20,shared.Budget>>20);
    PROCESS_MEMORY_COUNTERS_EX counters{};counters.cb=sizeof counters;DWORD handles=0;GetProcessHandleCount(GetCurrentProcess(),&handles);
    K32GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),sizeof counters);
    MEMORYSTATUSEX status{sizeof status};GlobalMemoryStatusEx(&status);
    std::fprintf(stderr,"xone-era: device removed 0x%08lX process commit %llu MiB handles %lu system commit %llu/%llu MiB\n",
        device->d3d12->GetDeviceRemovedReason(),UINT64(counters.PrivateUsage)>>20,handles,
        (status.ullTotalPageFile-status.ullAvailPageFile)>>20,status.ullTotalPageFile>>20);
}
// Bound on queued immediate submissions (41f72e3); reaching it waits for the oldest, not a full drain.
constexpr std::size_t graphics_submission_depth=64;
// keep: stop waiting once at most this many submissions remain in flight (0 drains the queue).
void retire_graphics_submissions(Device* device,bool wait,std::size_t keep=0) {
    OperationTiming timing(frame_timing() ? &device->timing.retirement:nullptr);
    while(!device->submissions.empty()) {
        const auto& first=device->submissions.front();
        const auto completed=first.fence->GetCompletedValue();
        if(completed==UINT64_MAX)default_trap("graphics stream device removal",0);
        if(completed<first.value) {
            if(!wait || device->submissions.size()<=keep)return;
            Microsoft::WRL::Wrappers::Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));
            if(!event.IsValid() || FAILED(first.fence->SetEventOnCompletion(first.value,event.Get())) ||
                WaitForSingleObject(event.Get(),5000)!=WAIT_OBJECT_0)default_trap("graphics stream retirement",0);
        }
        auto retired=std::move(device->submissions.front());
        device->submissions.pop_front();
        // A presentation fence participates in WaitUntilIdle. Its command storage belongs to the swap chain.
        if(retired.allocator && retired.list && device->idle_command_count<device->idle_commands.size()) {
            auto& idle=device->idle_commands[device->idle_command_count++];
            idle.allocator=std::move(retired.allocator);idle.list=std::move(retired.list);
        }
    }
}
void reuse_graphics_commands(Context* self) {
    if(!self->command_allocator && !self->command_list && self->device->idle_command_count) {
        auto& idle=self->device->idle_commands[--self->device->idle_command_count];
        self->command_allocator.Swap(idle.allocator);self->command_list.Swap(idle.list);
    }
}
HRESULT prepare_graphics_submission(Context* self,std::span<TitleGpuResource* const> resources,ID3D12Fence* fence,GraphicsSubmission& retained) try {
    const auto hr=prepare_title_gpu_submission(resources,retained.memory);if(hr!=S_OK)return hr;
    retained.allocator=self->command_allocator;retained.list=self->command_list;retained.fence=fence;
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
void publish_graphics_submission(Context* self,GraphicsSubmission&& retained,UINT64 value) {
    retained.value=value;
    if(FAILED(publish_title_gpu_submission(retained.memory,self->device->queue,retained.fence.Get(),value)))
        default_trap("graphics queued resource publication",14);
    self->device->submissions.push_back(std::move(retained));
    self->command_allocator.Reset();self->command_list.Reset();
}
std::array<std::atomic<UINT64>,12> TMPFIN{};
std::atomic<UINT64> fast_binding_calls{0},fast_binding_ticks{0};
std::atomic<UINT64> snapshot_calls{0},snapshot_ticks{0},state_release_ticks{0},dma_ticks{0};
std::atomic<UINT64> list_release_ticks{0},buffer_release_ticks{0},cached_release_ticks{0};
std::atomic<UINT64> dma_ordered_ops{0},dma_cpu_drains{0},dma_overwrites{0},dma_overwrite_bytes{0};
void finish_draw_batch(Context* self) {
    OperationTiming timing(frame_timing() ? &self->device->timing.batch:nullptr);
    if(self->draw_batch && self->draw_batch->draws)++TMPFIN[0];
    if(!self->draw_batch) {set_title_gpu_batch_drain(nullptr,nullptr);return;}
    auto& batch=*self->draw_batch;
    if(batch.flushing)return;
    batch.constant_cursor={}; // Submitted windows keep their own leases through the fence.
    if(!batch.draws) {batch.constant_cache.clear();batch.cmd_state.valid=false;set_title_gpu_batch_drain(nullptr,nullptr);return;}
    batch.flushing=true;
    for(const auto& [gpu,open]:batch.open_textures)
        if(FAILED(end_title_gpu_texture(*gpu,self->command_list.Get())))default_trap("GPU batch texture end",58);
    batch.open_textures.clear();
    for(const auto& [gpu,open]:batch.open_buffers)
        if(FAILED(end_title_gpu_buffer(*gpu,self->command_list.Get())))default_trap("GPU batch buffer end",58);
    batch.open_buffers.clear();
    auto hr=self->command_list->Close();GraphicsSubmission retained;
    if(SUCCEEDED(hr))hr=prepare_graphics_submission(self,batch.resources,self->submission_fence.Get(),retained);
    if(hr!=S_OK)default_trap("GPU batch retention",58);
    retained.recorded_draws=std::move(batch.bindings);
    ID3D12CommandList* lists[]{self->command_list.Get()};self->device->queue->ExecuteCommandLists(1,lists);
    const auto value=++self->submission_value;
    hr=self->device->queue->Signal(self->submission_fence.Get(),value);
    if(FAILED(hr))default_trap("GPU batch submission",58);
    publish_graphics_submission(self,std::move(retained),value);
    if(frame_timing()) {
        auto& t=self->device->timing;++t.batch_submissions;t.batch_draws+=batch.draws;
        t.batch_single+=batch.draws==1;t.batch_max=(std::max)(t.batch_max,batch.draws);
    }
    static std::atomic<UINT> observations{0};
    if(frame_timing() && batch.draws>1 && observations.fetch_add(1)<16)
        std::fprintf(stderr,"xone-era: GPU batch draws=%u resources=%zu fence=%llu\n",batch.draws,batch.resources.size(),value);
    batch.resources.clear();batch.resource_set.clear();batch.draws=0;batch.clears=0;batch.input_bytes=0;batch.requested=false;
    batch.owners.clear();batch.owner_set.clear();batch.constant_cache.clear();batch.cmd_state.valid=false;batch.flushing=false;
    set_title_gpu_batch_drain(nullptr,nullptr);
}
ULONG STDMETHODCALLTYPE device_add_ref(Device* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE device_release(Device* self) {
    if(*counter(self)==1 && graphics_producer(self))graphics_call(self,[] {});
    std::unique_lock lock(self->ownership);
    const ULONG left = InterlockedDecrement(counter(self));
    const bool destroy = left == 0 && self->legacy_dependents == 0;
    lock.unlock();
    if(!left && !destroy) {
        // Pooled snapshots are legacy dependents; releasing them may destroy this device, so touch nothing after.
        decltype(self->snapshot_pool) pooled;
        {std::lock_guard pool(self->snapshot_pool_lock);self->snapshot_pool_closed=true;pooled.swap(self->snapshot_pool);self->snapshot_pool_bytes=0;}
        return 0;
    }
    if (destroy) {
        self->call_stream.reset(); // Drain calls before native fences, contexts or devices are destroyed.
        self->published_call_stream.store(nullptr,std::memory_order_release);
        self->pipeline_compiler.reset();self->pending_pipelines.clear();
        retire_graphics_submissions(self,true);
        // 6.2.11295 creation bit 26 disables the deferred-deletion worker.
        // Do not release GPU ownership until the queue has retired synchronously.
        if (self->retirement) {
            HRESULT hr = self->queue->Signal(self->retirement, 1);
            if (SUCCEEDED(hr)) hr = self->retirement->SetEventOnCompletion(1, self->retired);
            if (FAILED(hr) || WaitForSingleObject(self->retired, 5000) != WAIT_OBJECT_0)
                default_trap("synchronous GPU retirement", 0);
            self->retirement->Release();
            CloseHandle(self->retired);
        }
        for (auto& engine : self->dma) engine.reset();
        if (self->queue) self->queue->Release();
        if (self->d3d12) {forget_title_gpu_pools(self->d3d12);self->d3d12->Release();}
        delete self->immediate;
        delete self;
    }
    return left;
}
void retain_device(Device* device) {
    if (!device->legacy) { add_ref(device); return; }
    std::lock_guard lock(device->ownership);
    ++device->legacy_dependents;
}
void release_device(Device* device) {
    if (!device->legacy) { device_release(device); return; }
    std::unique_lock lock(device->ownership);
    const bool last = --device->legacy_dependents == 0 && *counter(device) == 0;
    // Transfer the final dependency to an API reference so destruction uses
    // the same synchronous retirement path; inline public counts remain visible.
    if (last) InterlockedIncrement(counter(device));
    lock.unlock();
    if (last) device_release(device);
}

constexpr GUID shader_iids[]{
    {0xEA82E40D,0x51DC,0x4F33,{0x93,0xD4,0xDB,0x7C,0x91,0x25,0xAE,0x8C}}, // Pixel
    {0x3B301D64,0xD678,0x4289,{0x88,0x97,0x22,0xF8,0x92,0x8B,0x72,0xF3}}, // Vertex
    __uuidof(ID3D11GeometryShader), {}, {},
    {0x4F5B196E,0xC2BD,0x495E,{0xBD,0x01,0x1F,0xDE,0xD3,0x8E,0x49,0x69}} // Compute
};
HRESULT STDMETHODCALLTYPE shader_query(Shader* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, shader_iids[self->stage]});
}
ULONG STDMETHODCALLTYPE shader_add_ref(Shader* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE shader_release(Shader* self) {
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) { release_device(self->device); delete self; }
    return left;
}
void STDMETHODCALLTYPE shader_get_device(Shader* self, void** out) {
    if (!out) return;
    add_ref(self->device);
    *out = self->device;
}
const std::array<const void*, vtable_slots>& shader_vtable() {
    static const auto table = [] {
        auto t = traps<kind_shader>();
        t[0] = reinterpret_cast<const void*>(&shader_query);
        t[1] = reinterpret_cast<const void*>(&shader_add_ref);
        t[2] = reinterpret_cast<const void*>(&shader_release);
        t[3] = reinterpret_cast<const void*>(&shader_get_device);
        return t;
    }();
    return table;
}

struct ValidatedShader {
    HMODULE compiler = nullptr;
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
    D3D11_SHADER_DESC desc{};
    std::vector<std::uint8_t> code;
    ~ValidatedShader() { reflection.Reset(); if (compiler) FreeLibrary(compiler); }
    HRESULT load(const void* bytecode, SIZE_T bytes, UINT stage) {
        if (!bytecode || bytes < 32 || bytes > (16u << 20)) return E_INVALIDARG;
        code.resize(bytes);
        SIZE_T read = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), bytecode, code.data(), bytes, &read) || read != bytes)
            return E_INVALIDARG;
        compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!compiler) return HRESULT_FROM_WIN32(GetLastError());
        const auto reflect = reinterpret_cast<decltype(&D3DReflect)>(GetProcAddress(compiler, "D3DReflect"));
        const auto disassemble = reinterpret_cast<decltype(&D3DDisassemble)>(GetProcAddress(compiler, "D3DDisassemble"));
        HRESULT hr = reflect ? reflect(code.data(), bytes, IID_PPV_ARGS(&reflection)) : E_NOINTERFACE;
        if (SUCCEEDED(hr)) hr = reflection->GetDesc(&desc);
        const UINT model=desc.Version&0xffff;
        if (SUCCEEDED(hr) && ((desc.Version >> 16) != stage ||
            (model!=0x50 && !(stage!=5 && (model==0x40 || model==0x41)))))
            hr = E_INVALIDARG;
        ID3DBlob* decoded = nullptr;
        if (SUCCEEDED(hr)) hr = disassemble ? disassemble(code.data(), bytes, 0, nullptr, &decoded) : E_NOINTERFACE;
        if (decoded) decoded->Release();
        if (FAILED(hr) && stop_on_missing_service())
            std::fprintf(stderr, "xone-era: shader validation failed stage %u bytes %zu HRESULT 0x%08lX\n", stage, bytes, hr);
        return hr;
    }
};
HRESULT validate_native_compute(Device* device, const ValidatedShader& shader,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>* root_out=nullptr,
        Microsoft::WRL::ComPtr<ID3D12PipelineState>* pipeline_out=nullptr,std::array<UINT,4>* counts_out=nullptr) {
    std::array<UINT, 4> counts{}; // SRV, UAV, CBV, sampler register ranges.
    for (UINT i = 0; i < shader.desc.BoundResources; ++i) {
        D3D11_SHADER_INPUT_BIND_DESC binding{};
        HRESULT hr = shader.reflection->GetResourceBindingDesc(i, &binding);
        if (FAILED(hr)) return hr;
        UINT table = 0;
        switch (binding.Type) {
        case D3D_SIT_CBUFFER: table = 2; break;
        case D3D_SIT_SAMPLER: table = 3; break;
        case D3D_SIT_TBUFFER: case D3D_SIT_TEXTURE: case D3D_SIT_STRUCTURED: case D3D_SIT_BYTEADDRESS: break;
        case D3D_SIT_UAV_RWTYPED: case D3D_SIT_UAV_RWSTRUCTURED: case D3D_SIT_UAV_RWBYTEADDRESS:
        case D3D_SIT_UAV_APPEND_STRUCTURED: case D3D_SIT_UAV_CONSUME_STRUCTURED: case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER:
            table = 1; break;
        default: return DXGI_ERROR_UNSUPPORTED;
        }
        if (!binding.BindCount || binding.BindPoint > 4096 || binding.BindCount > 4096 - binding.BindPoint)
            return DXGI_ERROR_UNSUPPORTED;
        counts[table] = (std::max)(counts[table], binding.BindPoint + binding.BindCount);
    }
    std::array<D3D12_DESCRIPTOR_RANGE, 4> ranges{};
    std::array<D3D12_ROOT_PARAMETER, 4> parameters{};
    UINT count = 0;
    for (UINT i = 0; i < counts.size(); ++i) if (counts[i]) {
        ranges[count] = {static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(i), counts[i], 0, 0, 0};
        parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[count].DescriptorTable = {1, &ranges[count]};
        parameters[count].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        ++count;
    }
    const D3D12_ROOT_SIGNATURE_DESC desc{count, parameters.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3DBlob> serialized;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr);
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    if (SUCCEEDED(hr)) hr = device->d3d12->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&root));
    if (FAILED(hr)) return hr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root.Get(); pipeline.CS = {shader.code.data(), shader.code.size()};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> compiled;
    hr=device->d3d12->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&compiled));
    if(SUCCEEDED(hr)) {
        if(root_out) *root_out=std::move(root);
        if(pipeline_out) *pipeline_out=std::move(compiled);
        if(counts_out) *counts_out=counts;
    }
    return hr;
}
// Native 18001f6a0 clears null bindings. A typed D3D12 null descriptor keeps D3D11 zero reads and
// dropped writes; a register the shader does not declare gets any null buffer view.
bool write_null_view(Device* device,const D3D11_SHADER_INPUT_BIND_DESC* binding,bool uav,D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    const auto input=binding ? binding->Type : uav ? D3D_SIT_UAV_RWTYPED : D3D_SIT_TEXTURE;
    const auto type=binding ? binding->ReturnType : D3D_RETURN_TYPE_UINT;
    const auto dimension=binding ? binding->Dimension : D3D_SRV_DIMENSION_BUFFER;
    const bool structured=input==D3D_SIT_STRUCTURED || input==D3D_SIT_UAV_RWSTRUCTURED || input==D3D_SIT_UAV_APPEND_STRUCTURED ||
        input==D3D_SIT_UAV_CONSUME_STRUCTURED || input==D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER;
    const bool raw=input==D3D_SIT_BYTEADDRESS || input==D3D_SIT_UAV_RWBYTEADDRESS;
    // For structured buffers reflection reports the element stride in NumSamples.
    if(structured && !binding->NumSamples) return false;
    DXGI_FORMAT format=structured ? DXGI_FORMAT_UNKNOWN : raw ? DXGI_FORMAT_R32_TYPELESS :
        type==D3D_RETURN_TYPE_FLOAT || type==D3D_RETURN_TYPE_UNORM || type==D3D_RETURN_TYPE_SNORM ? (uav ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT) :
        type==D3D_RETURN_TYPE_UINT ? (uav ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32G32B32A32_UINT) :
        type==D3D_RETURN_TYPE_SINT ? (uav ? DXGI_FORMAT_R32_SINT : DXGI_FORMAT_R32G32B32A32_SINT) : DXGI_FORMAT_UNKNOWN;
    if(format==DXGI_FORMAT_UNKNOWN && !structured) return false;
    const bool buffer=structured || raw || dimension==D3D_SRV_DIMENSION_BUFFER;
    if(uav) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};desc.Format=format;
        if(buffer) {
            desc.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;desc.Buffer.NumElements=1;
            if(structured) desc.Buffer.StructureByteStride=binding->NumSamples;
            if(raw) desc.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_RAW;
        } else if(dimension==D3D_SRV_DIMENSION_TEXTURE2D) desc.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        else if(dimension==D3D_SRV_DIMENSION_TEXTURE2DARRAY) {desc.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2DARRAY;desc.Texture2DArray.ArraySize=1;}
        else if(dimension==D3D_SRV_DIMENSION_TEXTURE3D) {desc.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE3D;desc.Texture3D.WSize=1;}
        else return false;
        device->d3d12->CreateUnorderedAccessView(nullptr,nullptr,&desc,handle);
        return true;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};desc.Format=format;desc.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if(buffer) {
        desc.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;desc.Buffer.NumElements=1;
        if(structured) desc.Buffer.StructureByteStride=binding->NumSamples;
        if(raw) desc.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
    } else if(dimension==D3D_SRV_DIMENSION_TEXTURE2D) {desc.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;desc.Texture2D.MipLevels=1;}
    else if(dimension==D3D_SRV_DIMENSION_TEXTURE2DMS) desc.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DMS;
    else if(dimension==D3D_SRV_DIMENSION_TEXTURE2DARRAY) {desc.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;desc.Texture2DArray.MipLevels=1;desc.Texture2DArray.ArraySize=1;}
    else if(dimension==D3D_SRV_DIMENSION_TEXTURE3D) {desc.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE3D;desc.Texture3D.MipLevels=1;}
    else if(dimension==D3D_SRV_DIMENSION_TEXTURECUBE) {desc.ViewDimension=D3D12_SRV_DIMENSION_TEXTURECUBE;desc.TextureCube.MipLevels=1;}
    else return false;
    device->d3d12->CreateShaderResourceView(nullptr,&desc,handle);
    return true;
}

// Reference 1401faf90 / 1401fb220 source missing SRVs and UAVs from the device.
// Include the reflected stride for structured views. Unusual or excessive layouts
// can still use the original direct write without growing the cache indefinitely.
bool queue_null_view(Device* device,const D3D11_SHADER_INPUT_BIND_DESC* binding,bool uav,
                     D3D12_CPU_DESCRIPTOR_HANDLE destination,DescriptorCopies& copies) {
    const std::array<UINT,5> key{UINT(uav),binding ? UINT(binding->Type):UINT_MAX,
        binding ? UINT(binding->Dimension):0,binding ? UINT(binding->ReturnType):0,binding ? binding->NumSamples:0};
    auto& cache=device->null_descriptors;
    const auto hit=cache.find(key);
    if(hit!=cache.end()) {
        copies.copy(destination,hit->second.handle);
        return true;
    }
    constexpr auto kind=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    CpuDescriptor source;
    if(cache.size()>=256 || FAILED(allocate_cpu_descriptor(device->d3d12,device->cpu_descriptors[kind],kind,source)))
        return write_null_view(device,binding,uav,destination);
    if(!write_null_view(device,binding,uav,source.handle))return false;
    try {
        const auto inserted=cache.emplace(key,std::move(source));
        copies.copy(destination,inserted.first->second.handle);
        descriptor_materializations.fetch_add(1,std::memory_order_relaxed);
    } catch(const std::bad_alloc&) {return write_null_view(device,binding,uav,destination);}
    return true;
}
template<UINT Stage>
HRESULT STDMETHODCALLTYPE device_create_shader(Device* self, const void* bytecode, SIZE_T bytes, void* linkage, void** out) {
    if (out) *out = nullptr;
    if (linkage) return DXGI_ERROR_UNSUPPORTED;
    try {
        ValidatedShader validated;
        const HRESULT hr = validated.load(bytecode, bytes, Stage);
        if (FAILED(hr)) {
            static std::atomic<UINT> failures{0};if(failures.fetch_add(1)<32) {
                std::fprintf(stderr,"xone-era: CreateShader failed stage=%u bytes=%zu HRESULT=0x%08lX\n",Stage,bytes,hr);
            }
            return hr;
        }
        if(self->legacy) {
            const HRESULT translated=translate_reference_shader(validated.code,validated.desc.Creator);
            if(FAILED(translated)) {
                std::fprintf(stderr,"xone-era: reference shader translation failed stage=%u bytes=%zu HRESULT=0x%08lX\n",Stage,bytes,translated);
                return translated;
            }
        }
        if (!out) return S_FALSE;
        if constexpr (Stage == 5) {
            static std::atomic<UINT> diagnostic_checks{0};
            if (stop_on_missing_service() && diagnostic_checks.fetch_add(1) < 4) {
                const HRESULT compiled = validate_native_compute(self, validated);
                std::fprintf(stderr, "xone-era: original CS native D3D12 pipeline check 0x%08lX bytes %zu resources %u instructions %u\n",
                    compiled, validated.code.size(), validated.desc.BoundResources, validated.desc.InstructionCount);
                if (FAILED(compiled)) return static_cast<HRESULT>(trap_slot<kind_device, 18>(self,
                    reinterpret_cast<std::uintptr_t>(bytecode), bytes, reinterpret_cast<std::uintptr_t>(linkage), reinterpret_cast<std::uintptr_t>(out)));
            }
        }
        auto shader = std::make_unique<Shader>();
        shader->bindings.resize(validated.desc.BoundResources);
        for(UINT i=0;i<validated.desc.BoundResources;++i) {
            const HRESULT bound=validated.reflection->GetResourceBindingDesc(i,&shader->bindings[i]);
            if(FAILED(bound))return bound;
            shader->bindings[i].Name=nullptr; // Reflection-owned; draw uses only the value fields.
        }
        // Titles may strip RDEF; the native root signature must still cover declared registers.
        const HRESULT declared=add_declared_bindings(validated.code,shader->bindings);
        if(FAILED(declared)) {
            std::fprintf(stderr,"xone-era: shader declarations unreadable stage=%u bytes=%zu HRESULT=0x%08lX\n",Stage,bytes,declared);
            return declared;
        }
        shader->code = std::move(validated.code);
        shader->vtable = shader_vtable().data();
        shader->flags = self->legacy ? 1 : 0; shader->refcount = self->legacy ? 0 : 1;
        shader->device = self; shader->stage = Stage;
        if constexpr (Stage < 3) {
            constexpr D3D12_DESCRIPTOR_RANGE_TYPE types[]{D3D12_DESCRIPTOR_RANGE_TYPE_CBV,D3D12_DESCRIPTOR_RANGE_TYPE_SRV,D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,D3D12_DESCRIPTOR_RANGE_TYPE_UAV};
            UINT counts[4]{};
            std::array<std::array<bool,D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>,4> used{};
            std::array<std::array<UINT,D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>,4> indices{};
            for(UINT bi=0;bi<shader->bindings.size();++bi) {
                const auto& binding=shader->bindings[bi];
                UINT kind=0,limit=D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
                if(binding.Type==D3D_SIT_TEXTURE || binding.Type==D3D_SIT_STRUCTURED || binding.Type==D3D_SIT_BYTEADDRESS) {kind=1;limit=D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;}
                else if(binding.Type==D3D_SIT_SAMPLER) {kind=2;limit=D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;}
                else if(binding.Type==D3D_SIT_UAV_RWTYPED || binding.Type==D3D_SIT_UAV_RWSTRUCTURED || binding.Type==D3D_SIT_UAV_RWBYTEADDRESS ||
                    binding.Type==D3D_SIT_UAV_APPEND_STRUCTURED || binding.Type==D3D_SIT_UAV_CONSUME_STRUCTURED || binding.Type==D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER) {
                    if constexpr(Stage==0) {kind=3;limit=D3D11_PS_CS_UAV_REGISTER_COUNT;}
                    else {shader->bindings_valid=false;shader->invalid_binding=binding;break;}
                } else if(binding.Type!=D3D_SIT_CBUFFER) {
                    shader->bindings_valid=false;shader->invalid_binding=binding;break;
                }
                if(!binding.BindCount || binding.BindPoint>=limit || binding.BindCount>limit-binding.BindPoint) {
                    shader->bindings_valid=false;shader->invalid_binding=binding;break;
                }
                counts[kind]=(std::max)(counts[kind],binding.BindPoint+binding.BindCount);
                for(UINT slot=binding.BindPoint;slot<binding.BindPoint+binding.BindCount;++slot) {
                    used[kind][slot]=true;indices[kind][slot]=bi;
                }
            }
            if(shader->bindings_valid) for(UINT kind=0;kind<4;++kind) if(counts[kind]) {
                auto& table=shader->precomputed_tables[kind];
                for(UINT slot=0;slot<counts[kind];++slot) if(used[kind][slot]) {
                    if(!table.ranges.empty() && table.ranges.back().BaseShaderRegister+table.ranges.back().NumDescriptors==slot) ++table.ranges.back().NumDescriptors;
                    else table.ranges.push_back({types[kind],1,slot,0,UINT(table.slots.size())});
                    table.slots.push_back(slot);
                    table.reflected_indices.push_back(indices[kind][slot]);
                }
            }
        }
        retain_device(self);
        *out = shader.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

constexpr GUID iid_input_layout{0xE4819DDC,0x4CF0,0x4025,{0xBD,0x26,0x5D,0xE8,0x2A,0x3E,0x07,0xB7}};
HRESULT STDMETHODCALLTYPE input_layout_query(InputLayout* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_input_layout});
}
ULONG STDMETHODCALLTYPE input_layout_add_ref(InputLayout* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE input_layout_release(InputLayout* self) {
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) { release_device(self->device); delete self; }
    return left;
}
void STDMETHODCALLTYPE input_layout_get_device(InputLayout* self, void** out) {
    if (!out) return;
    add_ref(self->device); *out = self->device;
}
const std::array<const void*, vtable_slots>& input_layout_vtable() {
    static const auto table = [] {
        auto t = traps<kind_shader>();
        t[0] = reinterpret_cast<const void*>(&input_layout_query);
        t[1] = reinterpret_cast<const void*>(&input_layout_add_ref);
        t[2] = reinterpret_cast<const void*>(&input_layout_release);
        t[3] = reinterpret_cast<const void*>(&input_layout_get_device);
        return t;
    }();
    return table;
}
HRESULT STDMETHODCALLTYPE device_create_input_layout(Device* self, const D3D12_INPUT_ELEMENT_DESC* elements,
        UINT count, const void* bytecode, SIZE_T bytes, void** out) {
    if (out) *out = nullptr;
    if (count > 32 || (count && !elements)) return E_INVALIDARG;
    try {
        ValidatedShader shader;
        HRESULT hr = shader.load(bytecode, bytes, 1);
        if (FAILED(hr)) return hr;
        auto layout = std::make_unique<InputLayout>();
        layout->elements.resize(count); layout->semantics.resize(count);
        SIZE_T read = 0;
        if (count && (!ReadProcessMemory(GetCurrentProcess(), elements, layout->elements.data(), count * sizeof(*elements), &read) ||
                      read != count * sizeof(*elements))) return E_INVALIDARG;
        for (UINT i = 0; i < count; ++i) {
            auto& e = layout->elements[i];
            if (!e.SemanticName || e.InputSlot >= 32 ||
                (e.InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA && e.InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA) ||
                (e.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA && e.InstanceDataStepRate) ||
                (e.AlignedByteOffset != D3D12_APPEND_ALIGNED_ELEMENT && e.AlignedByteOffset > 2047)) return E_INVALIDARG;
            for (UINT n = 0; n != 256; ++n) {
                char ch = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), e.SemanticName + n, &ch, 1, &read) || read != 1) return E_INVALIDARG;
                if (!ch) break;
                layout->semantics[i].push_back(ch);
            }
            if (layout->semantics[i].empty() || layout->semantics[i].size() == 256) return E_INVALIDARG;
            e.SemanticName = layout->semantics[i].c_str();
            D3D12_FEATURE_DATA_FORMAT_SUPPORT format{e.Format};
            hr = self->d3d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof format);
            if (FAILED(hr)) return hr;
            if (!(format.Support1 & D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER)) return E_INVALIDARG;
            for (UINT j = 0; j < i; ++j) {
                const auto& other = layout->elements[j];
                if (e.SemanticIndex == other.SemanticIndex && !_stricmp(e.SemanticName, other.SemanticName)) return E_INVALIDARG;
                if (e.InputSlot == other.InputSlot && (e.InputSlotClass != other.InputSlotClass ||
                    e.InstanceDataStepRate != other.InstanceDataStepRate)) return E_INVALIDARG;
            }
        }
        for (UINT i = 0; i < shader.desc.InputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC parameter{};
            hr = shader.reflection->GetInputParameterDesc(i, &parameter);
            if (FAILED(hr)) return hr;
            if (parameter.SystemValueType == D3D_NAME_VERTEX_ID || parameter.SystemValueType == D3D_NAME_INSTANCE_ID) continue;
            bool found = false;
            for (const auto& e : layout->elements)
                if (e.SemanticIndex == parameter.SemanticIndex && !_stricmp(e.SemanticName, parameter.SemanticName)) found = true;
            if (!found) return E_INVALIDARG;
        }
        const auto signature = reinterpret_cast<decltype(&D3DGetInputSignatureBlob)>(GetProcAddress(shader.compiler, "D3DGetInputSignatureBlob"));
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        hr = signature ? signature(shader.code.data(), bytes, &blob) : E_NOINTERFACE;
        if (FAILED(hr)) return hr;
        const auto* data = static_cast<const std::uint8_t*>(blob->GetBufferPointer());
        layout->signature.assign(data, data + blob->GetBufferSize());
        if(graphics_capture_requested.load(std::memory_order_relaxed)) {
            const auto prior=graphics_capture_layout_bytes.fetch_add(shader.code.size(),std::memory_order_relaxed);
            if(prior>(32u<<20) || shader.code.size()>(32u<<20)-prior)graphics_capture_layout_bytes.fetch_sub(shader.code.size(),std::memory_order_relaxed);
            else try {layout->capture_creation_code=shader.code;}catch(...){graphics_capture_layout_bytes.fetch_sub(shader.code.size(),std::memory_order_relaxed);throw;}
        }
        if (!out) return S_FALSE;
        layout->vtable = input_layout_vtable().data();
        layout->flags = self->legacy ? 1 : 0; layout->refcount = self->legacy ? 0 : 1; layout->device = self;
        retain_device(self); *out = layout.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

constexpr GUID iid_depth_state{0x03823EFB,0x8D8F,0x4E1C,{0x9A,0xA2,0xF6,0x4B,0xB2,0xCB,0xFD,0xF1}};
HRESULT STDMETHODCALLTYPE depth_state_query(DepthState* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_depth_state});
}
ULONG STDMETHODCALLTYPE depth_state_add_ref(DepthState* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE depth_state_release(DepthState* self) {
    OperationTiming timing(frame_timing() ? &cached_release_ticks:nullptr);
    if(const auto left=release_nonfinal(self))return left;
    auto* device = self->device;
    std::unique_lock lock(device->ownership);
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) device->depth_states.erase(self->key);
    lock.unlock();
    if (!left) { release_device(device); delete self; }
    return left;
}
void STDMETHODCALLTYPE depth_state_get_device(DepthState* self, void** out) {
    if (!out) return;
    add_ref(self->device); *out = self->device;
}
void STDMETHODCALLTYPE depth_state_get_desc(DepthState* self, D3D12_DEPTH_STENCIL_DESC* out) {
    if (out) *out = self->desc;
}
const std::array<const void*, vtable_slots>& depth_state_vtable() {
    static const auto table = [] {
        auto t = traps<kind_shader>();
        t[0] = reinterpret_cast<const void*>(&depth_state_query);
        t[1] = reinterpret_cast<const void*>(&depth_state_add_ref);
        t[2] = reinterpret_cast<const void*>(&depth_state_release);
        t[3] = reinterpret_cast<const void*>(&depth_state_get_device);
        t[8] = reinterpret_cast<const void*>(&depth_state_get_desc);
        return t;
    }();
    return table;
}
HRESULT STDMETHODCALLTYPE device_create_depth_state(Device* self, const D3D12_DEPTH_STENCIL_DESC* input, void** out) {
    if (out) *out = nullptr;
    D3D12_DEPTH_STENCIL_DESC desc{};
    SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc) return E_INVALIDARG;
    const auto valid_face = [](const D3D12_DEPTH_STENCILOP_DESC& face) {
        return face.StencilFailOp >= D3D12_STENCIL_OP_KEEP && face.StencilFailOp <= D3D12_STENCIL_OP_DECR &&
            face.StencilDepthFailOp >= D3D12_STENCIL_OP_KEEP && face.StencilDepthFailOp <= D3D12_STENCIL_OP_DECR &&
            face.StencilPassOp >= D3D12_STENCIL_OP_KEEP && face.StencilPassOp <= D3D12_STENCIL_OP_DECR &&
            face.StencilFunc >= D3D12_COMPARISON_FUNC_NEVER && face.StencilFunc <= D3D12_COMPARISON_FUNC_ALWAYS;
    };
    if ((desc.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO && desc.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ALL) ||
        desc.DepthFunc < D3D12_COMPARISON_FUNC_NEVER || desc.DepthFunc > D3D12_COMPARISON_FUNC_ALWAYS ||
        !valid_face(desc.FrontFace) || !valid_face(desc.BackFace)) return E_INVALIDARG;
    if (!out) return S_FALSE;
    try {
        desc.DepthEnable = desc.DepthEnable != FALSE; desc.StencilEnable = desc.StencilEnable != FALSE;
        std::array<UINT32, 13> key;
        std::memcpy(key.data(), &desc, sizeof desc);
        key[4] &= 0xffff; // Padding is not part of state identity.
        std::unique_lock lock(self->ownership);
        if (const auto existing = self->depth_states.find(key); existing != self->depth_states.end()) {
            add_ref(existing->second); *out = existing->second; return S_OK;
        }
        if (self->depth_states.size() == 4096) return D3D11_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS;
        auto state = std::make_unique<DepthState>();
        state->vtable = depth_state_vtable().data(); state->flags = self->legacy ? 1 : 0; state->refcount = self->legacy ? 0 : 1;
        state->device = self; state->desc = desc; state->key = key;
        self->depth_states.emplace(key, state.get());
        if (self->legacy) ++self->legacy_dependents; else add_ref(self);
        *out = state.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

constexpr GUID iid_sampler{0xDA6FEA51,0x564C,0x4487,{0x98,0x10,0xF0,0xD0,0xF9,0xB4,0xE3,0xA5}};
HRESULT STDMETHODCALLTYPE sampler_query(Sampler* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_sampler});
}
ULONG STDMETHODCALLTYPE sampler_add_ref(Sampler* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE sampler_release(Sampler* self) {
    OperationTiming timing(frame_timing() ? &cached_release_ticks:nullptr);
    if(const auto left=release_nonfinal(self))return left;
    auto* device = self->device;
    std::unique_lock lock(device->ownership);
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) { device->samplers.erase(self->key); device->sampler_slots[self->slot] = nullptr; }
    lock.unlock();
    if (!left) { release_device(device); delete self; }
    return left;
}
void STDMETHODCALLTYPE sampler_get_device(Sampler* self, void** out) {
    if (!out) return;
    add_ref(self->device); *out = self->device;
}
void STDMETHODCALLTYPE sampler_get_desc(Sampler* self, D3D12_SAMPLER_DESC* out) { if (out) *out = self->desc; }
void STDMETHODCALLTYPE sampler_get_desc_x(Sampler* self, UINT32* out) {
    if(!self->device->legacy){if(out)std::memcpy(out,self->descriptor.data(),sizeof self->descriptor);return;}
    if(!out){(void)trap_slot<kind_shader,9>(self);return;}
    if(self->extended_descriptor[3]){std::memcpy(out,self->extended_descriptor.data(),16);return;}
    try {
        std::lock_guard lock(self->device->ownership);
        auto& issued=self->device->issued_samplers;
        for(const auto& entry:issued)if(!std::memcmp(&entry.desc,&self->desc,sizeof self->desc)) {
            std::memcpy(out,entry.descriptor.data(),16);return;
        }
        if(issued.size()>=0x3fffffffu){(void)trap_slot<kind_shader,9>(self);return;}
        auto descriptor=self->descriptor;
        // Reference 140066a70/140063b40: low 30 bits identify a device-owned issued descriptor.
        descriptor[3]=(descriptor[3]&0xc0000000u)|UINT(issued.size()+1);
        issued.push_back({self->desc,descriptor});std::memcpy(out,descriptor.data(),16);
    }catch(const std::bad_alloc&){(void)trap_slot<kind_shader,9>(self);}
}
const std::array<const void*, vtable_slots>& sampler_vtable() {
    static const auto table = [] {
        auto t = traps<kind_shader>();
        t[0] = reinterpret_cast<const void*>(&sampler_query);
        t[1] = reinterpret_cast<const void*>(&sampler_add_ref);
        t[2] = reinterpret_cast<const void*>(&sampler_release);
        t[3] = reinterpret_cast<const void*>(&sampler_get_device);
        t[8] = reinterpret_cast<const void*>(&sampler_get_desc);
        t[9] = reinterpret_cast<const void*>(&sampler_get_desc_x);
        return t;
    }();
    return table;
}
HRESULT create_sampler(Device* self, const D3D12_SAMPLER_DESC* input, void** out,const std::array<UINT32,4>* extended=nullptr) {
    if (out) *out = nullptr;
    D3D12_SAMPLER_DESC desc{};
    SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc) return E_INVALIDARG;
    const UINT filter = static_cast<UINT>(desc.Filter), base = filter & ~0x180u;
    if (base != 0 && base != 1 && base != 4 && base != 5 && base != 0x10 && base != 0x11 && base != 0x14 && base != 0x15 && base != 0x55)
        return E_INVALIDARG;
    const auto address_valid = [](D3D12_TEXTURE_ADDRESS_MODE mode) {
        return mode >= D3D12_TEXTURE_ADDRESS_MODE_WRAP && mode <= D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    };
    if (!address_valid(desc.AddressU) || !address_valid(desc.AddressV) || !address_valid(desc.AddressW) ||
        !std::isfinite(desc.MipLODBias) || desc.MipLODBias < D3D12_MIP_LOD_BIAS_MIN || desc.MipLODBias > D3D12_MIP_LOD_BIAS_MAX ||
        !std::isfinite(desc.MinLOD) || !std::isfinite(desc.MaxLOD) || desc.MinLOD > desc.MaxLOD || desc.MaxAnisotropy > 16 ||
        (base == 0x55 && !desc.MaxAnisotropy) ||
        (filter == (base | 0x80) && (desc.ComparisonFunc < D3D12_COMPARISON_FUNC_NEVER || desc.ComparisonFunc > D3D12_COMPARISON_FUNC_ALWAYS)) ||
        static_cast<UINT>(desc.ComparisonFunc) > 8) return E_INVALIDARG;
    // D3D11X_SAMPLER_DESC word 3 has a two-bit standard border type.
    // Indexed custom palettes still require their own console contract.
    constexpr float borders[3][4]{{0,0,0,0},{0,0,0,1},{1,1,1,1}};
    UINT border = 0;
    while (border < 3 && !std::equal(std::begin(desc.BorderColor),std::end(desc.BorderColor),borders[border])) ++border;
    if (border == 3) {
        if (stop_on_missing_service()) std::fprintf(stderr, "xone-era: unsupported sampler border {%g,%g,%g,%g}\n",
            desc.BorderColor[0],desc.BorderColor[1],desc.BorderColor[2],desc.BorderColor[3]);
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!out) return S_FALSE;
    try {
        auto sampler = std::make_unique<Sampler>();
        sampler->vtable = sampler_vtable().data(); sampler->flags = self->legacy ? 1 : 0; sampler->refcount = self->legacy ? 0 : 1;
        sampler->device = self; sampler->desc = desc;
        std::memcpy(sampler->key.data(), &desc, sizeof desc);
        if(extended){sampler->extended_descriptor=*extended;std::copy(extended->begin(),extended->end(),sampler->key.begin()+13);}
        // 6.2.11295 sampler SRD fields verified at 1800b1e70/18009ef70.
        constexpr UINT clamp[]{0, 0, 1, 2, 6, 3};
        UINT ratio = 0;
        if (base == 0x55) for (UINT n = desc.MaxAnisotropy; n > 1; n >>= 1) ++ratio;
        const UINT compare = (static_cast<UINT>(desc.ComparisonFunc) - 1) & 7;
        const UINT reduction = filter >> 7;
        sampler->descriptor[0] = clamp[desc.AddressU] | (clamp[desc.AddressV] << 3) | (clamp[desc.AddressW] << 6) |
            (ratio << 9) | (compare << 12) | ((reduction >= 2 ? reduction - 1 : 0) << 29);
        const auto lod = [](float value) -> UINT { return value <= 0 ? 0 : value >= 4095.f / 256 ? 4095 : static_cast<UINT>(value * 256); };
        const UINT minimum = lod(desc.MinLOD), maximum = lod(desc.MaxLOD);
        sampler->descriptor[1] = minimum | (maximum << 12);
        const auto bias = static_cast<INT>(desc.MipLODBias * 256);
        const UINT xy_min = base == 0x55 ? 3 : (base >> 4) & 1;
        const UINT xy_mag = base == 0x55 ? 3 : (base >> 2) & 1;
        const UINT mip = base == 0x55 ? 2 : (base & 1) + 1;
        sampler->descriptor[2] = (static_cast<UINT>(bias) & 0x3fff) | (xy_mag << 20) | (xy_min << 22) | (mip << 26) | 0x70000000;
        sampler->descriptor[3] = border << 30;
        // Host sampling uses the effective quantized console values, while
        // GetDesc preserves the original request and GetDescX exposes the SRD.
        D3D12_SAMPLER_DESC host = desc;
        host.MipLODBias = bias / 256.f; host.MinLOD = minimum / 256.f; host.MaxLOD = maximum / 256.f;
        host.MaxAnisotropy = 1u << ratio;
        host.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(compare + 1);
        std::unique_lock lock(self->ownership);
        if (const auto existing = self->samplers.find(sampler->key); existing != self->samplers.end()) {
            add_ref(existing->second); *out = existing->second; return S_OK;
        }
        UINT slot = 0;
        while (slot < self->sampler_slots.size() && self->sampler_slots[slot]) ++slot;
        if (slot == self->sampler_slots.size()) return D3D11_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS;
        if (!self->sampler_heap) {
            const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, D3D11_REQ_SAMPLER_OBJECT_COUNT_PER_DEVICE, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            const HRESULT hr = self->d3d12->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&self->sampler_heap));
            if (FAILED(hr)) return hr;
        }
        sampler->slot = slot;
        sampler->host = self->sampler_heap->GetCPUDescriptorHandleForHeapStart();
        sampler->host.ptr += SIZE_T(slot) * self->d3d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        self->samplers.emplace(sampler->key, sampler.get());
        self->d3d12->CreateSampler(&host, sampler->host);
        self->sampler_slots[slot] = sampler.get();
        if (self->legacy) ++self->legacy_dependents; else add_ref(self);
        *out = sampler.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT STDMETHODCALLTYPE device_create_sampler(Device* self,const D3D12_SAMPLER_DESC* input,void** out) {
    return create_sampler(self,input,out);
}
HRESULT STDMETHODCALLTYPE device_create_sampler_x(Device* self,const UINT32* input,void** out) {
    if(out)*out=nullptr;
    std::array<UINT32,4> descriptor{};SIZE_T read=0;
    if(!input || !ReadProcessMemory(GetCurrentProcess(),input,descriptor.data(),sizeof descriptor,&read) || read!=sizeof descriptor)return E_INVALIDARG;
    D3D12_SAMPLER_DESC desc{};
    const UINT index=descriptor[3]&0x3fffffffu;
    bool valid=false;
    {
        std::lock_guard lock(self->ownership);
        if(index && index<=self->issued_samplers.size()) {
            const auto& entry=self->issued_samplers[index-1];
            valid=std::equal(descriptor.begin(),descriptor.begin()+3,entry.descriptor.begin());
            if(valid)desc=entry.desc;
        }
    }
    if(!valid)return HRESULT(trap_slot<kind_device,67>(self));
    // Reference 140066cb0/140063e20 accepts only the original issued words plus a new border type.
    const UINT border=descriptor[3]>>30;
    constexpr FLOAT colors[3][4]{{0,0,0,0},{0,0,0,1},{1,1,1,1}};
    if(border<3)std::copy(std::begin(colors[border]),std::end(colors[border]),desc.BorderColor);
    return create_sampler(self,&desc,out,&descriptor);
}

constexpr GUID iid_blend_state{0x75B68FAA,0x347D,0x4159,{0x8F,0x45,0xA0,0x64,0x0F,0x01,0xCD,0x9A}};
HRESULT STDMETHODCALLTYPE blend_state_query(BlendState* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_blend_state});
}
ULONG STDMETHODCALLTYPE blend_state_add_ref(BlendState* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE blend_state_release(BlendState* self) {
    OperationTiming timing(frame_timing() ? &cached_release_ticks:nullptr);
    if(const auto left=release_nonfinal(self))return left;
    auto* device = self->device;
    std::unique_lock lock(device->ownership);
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) device->blend_states.erase(self->key);
    lock.unlock();
    if (!left) { release_device(device); delete self; }
    return left;
}
void STDMETHODCALLTYPE blend_state_get_device(BlendState* self, void** out) {
    if (!out) return;
    add_ref(self->device); *out = self->device;
}
void STDMETHODCALLTYPE blend_state_get_desc(BlendState* self, D3D11_BLEND_DESC* out) { if (out) *out = self->desc; }
const std::array<const void*, vtable_slots>& blend_state_vtable() {
    static const auto table = [] {
        auto t = traps<kind_shader>();
        t[0] = reinterpret_cast<const void*>(&blend_state_query);
        t[1] = reinterpret_cast<const void*>(&blend_state_add_ref);
        t[2] = reinterpret_cast<const void*>(&blend_state_release);
        t[3] = reinterpret_cast<const void*>(&blend_state_get_device);
        t[8] = reinterpret_cast<const void*>(&blend_state_get_desc);
        return t;
    }();
    return table;
}
HRESULT STDMETHODCALLTYPE device_create_blend_state(Device* self, const D3D11_BLEND_DESC* input, void** out) {
    if (out) *out = nullptr;
    D3D11_BLEND_DESC desc{};
    SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc) return E_INVALIDARG;
    const auto valid_blend = [](D3D11_BLEND value) { return (value >= D3D11_BLEND_ZERO && value <= D3D11_BLEND_SRC_ALPHA_SAT) ||
        (value >= D3D11_BLEND_BLEND_FACTOR && value <= D3D11_BLEND_INV_SRC1_ALPHA); };
    const auto valid_op = [](D3D11_BLEND_OP value) { return value >= D3D11_BLEND_OP_ADD && value <= D3D11_BLEND_OP_MAX; };
    const auto valid_alpha = [&](D3D11_BLEND value) { return valid_blend(value) && value != D3D11_BLEND_SRC_COLOR &&
        value != D3D11_BLEND_INV_SRC_COLOR && value != D3D11_BLEND_DEST_COLOR && value != D3D11_BLEND_INV_DEST_COLOR &&
        value != D3D11_BLEND_SRC1_COLOR && value != D3D11_BLEND_INV_SRC1_COLOR; };
    D3D12_BLEND_DESC host{};
    host.AlphaToCoverageEnable = desc.AlphaToCoverageEnable != FALSE;
    host.IndependentBlendEnable = desc.IndependentBlendEnable != FALSE;
    for (UINT i = 0; i < 8; ++i) {
        const auto& source = desc.RenderTarget[host.IndependentBlendEnable ? i : 0];
        if ((source.RenderTargetWriteMask & ~D3D11_COLOR_WRITE_ENABLE_ALL) || (source.BlendEnable &&
            (!valid_blend(source.SrcBlend) || !valid_blend(source.DestBlend) || !valid_alpha(source.SrcBlendAlpha) ||
             !valid_alpha(source.DestBlendAlpha) || !valid_op(source.BlendOp) || !valid_op(source.BlendOpAlpha)))) return E_INVALIDARG;
        auto& target = host.RenderTarget[i];
        target.BlendEnable = source.BlendEnable != FALSE;
        target.LogicOpEnable = FALSE; target.LogicOp = D3D12_LOGIC_OP_NOOP;
        target.RenderTargetWriteMask = source.RenderTargetWriteMask;
        // Disabled blending ignores factors/operations; provide valid host
        // values without changing the guest description or write mask.
        target.SrcBlend = target.BlendEnable ? static_cast<D3D12_BLEND>(source.SrcBlend) : D3D12_BLEND_ONE;
        target.DestBlend = target.BlendEnable ? static_cast<D3D12_BLEND>(source.DestBlend) : D3D12_BLEND_ZERO;
        target.BlendOp = target.BlendEnable ? static_cast<D3D12_BLEND_OP>(source.BlendOp) : D3D12_BLEND_OP_ADD;
        target.SrcBlendAlpha = target.BlendEnable ? static_cast<D3D12_BLEND>(source.SrcBlendAlpha) : D3D12_BLEND_ONE;
        target.DestBlendAlpha = target.BlendEnable ? static_cast<D3D12_BLEND>(source.DestBlendAlpha) : D3D12_BLEND_ZERO;
        target.BlendOpAlpha = target.BlendEnable ? static_cast<D3D12_BLEND_OP>(source.BlendOpAlpha) : D3D12_BLEND_OP_ADD;
    }
    if (!out) return S_FALSE;
    try {
        auto state = std::make_unique<BlendState>();
        state->vtable = blend_state_vtable().data(); state->flags = self->legacy ? 1 : 0; state->refcount = self->legacy ? 0 : 1;
        state->device = self; state->desc = desc; state->host = host;
        state->key[0] = host.AlphaToCoverageEnable; state->key[1] = host.IndependentBlendEnable;
        for (UINT i = 0; i < 8; ++i) {
            const auto& r = desc.RenderTarget[i];
            const UINT32 values[]{r.BlendEnable != FALSE, static_cast<UINT32>(r.SrcBlend), static_cast<UINT32>(r.DestBlend),
                static_cast<UINT32>(r.BlendOp), static_cast<UINT32>(r.SrcBlendAlpha), static_cast<UINT32>(r.DestBlendAlpha),
                static_cast<UINT32>(r.BlendOpAlpha), r.RenderTargetWriteMask};
            std::memcpy(state->key.data() + 2 + i * 8, values, sizeof values);
        }
        std::unique_lock lock(self->ownership);
        if (const auto existing = self->blend_states.find(state->key); existing != self->blend_states.end()) {
            add_ref(existing->second); *out = existing->second; return S_OK;
        }
        if (self->blend_states.size() == 4096) return D3D11_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS;
        self->blend_states.emplace(state->key, state.get()); if (self->legacy) ++self->legacy_dependents; else add_ref(self);
        *out = state.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

constexpr GUID iid_raster_state{0x9BB4AB81,0xAB1A,0x4D8F,{0xB5,0x06,0xFC,0x04,0x20,0x0B,0x6E,0xE7}};
HRESULT STDMETHODCALLTYPE raster_state_query(RasterState* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_raster_state});
}
ULONG STDMETHODCALLTYPE raster_state_add_ref(RasterState* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE raster_state_release(RasterState* self) {
    OperationTiming timing(frame_timing() ? &cached_release_ticks:nullptr);
    if(const auto left=release_nonfinal(self))return left;
    auto* device = self->device;
    std::unique_lock lock(device->ownership);
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) device->raster_states.erase(self->key);
    lock.unlock();
    if (!left) { release_device(device); delete self; }
    return left;
}
void STDMETHODCALLTYPE raster_state_get_device(RasterState* self, void** out) {
    if (!out) return;
    add_ref(self->device); *out = self->device;
}
void STDMETHODCALLTYPE raster_state_get_desc(RasterState* self, D3D11_RASTERIZER_DESC* out) { if (out) *out = self->desc; }
const std::array<const void*, vtable_slots>& raster_state_vtable() {
    static const auto table = [] {
        auto t = traps<kind_shader>();
        t[0] = reinterpret_cast<const void*>(&raster_state_query);
        t[1] = reinterpret_cast<const void*>(&raster_state_add_ref);
        t[2] = reinterpret_cast<const void*>(&raster_state_release);
        t[3] = reinterpret_cast<const void*>(&raster_state_get_device);
        t[8] = reinterpret_cast<const void*>(&raster_state_get_desc);
        return t;
    }();
    return table;
}
HRESULT STDMETHODCALLTYPE device_create_raster_state(Device* self, const D3D11_RASTERIZER_DESC* input, void** out) {
    if (out) *out = nullptr;
    D3D11_RASTERIZER_DESC desc{};
    SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc) return E_INVALIDARG;
    if ((desc.FillMode != D3D11_FILL_WIREFRAME && desc.FillMode != D3D11_FILL_SOLID) ||
        desc.CullMode < D3D11_CULL_NONE || desc.CullMode > D3D11_CULL_BACK ||
        !std::isfinite(desc.DepthBiasClamp) || !std::isfinite(desc.SlopeScaledDepthBias)) return E_INVALIDARG;
    if (!out) return S_FALSE;
    try {
        auto state = std::make_unique<RasterState>();
        state->vtable = raster_state_vtable().data(); state->flags = self->legacy ? 1 : 0; state->refcount = self->legacy ? 0 : 1; state->device = self;
        desc.FrontCounterClockwise = desc.FrontCounterClockwise != FALSE; desc.DepthClipEnable = desc.DepthClipEnable != FALSE;
        desc.ScissorEnable = desc.ScissorEnable != FALSE; desc.MultisampleEnable = desc.MultisampleEnable != FALSE;
        desc.AntialiasedLineEnable = desc.AntialiasedLineEnable != FALSE;
        state->desc = desc;
        std::memcpy(state->key.data(), &desc, sizeof desc);
        state->host.FillMode = static_cast<D3D12_FILL_MODE>(desc.FillMode);
        state->host.CullMode = static_cast<D3D12_CULL_MODE>(desc.CullMode);
        state->host.FrontCounterClockwise = desc.FrontCounterClockwise;
        state->host.DepthBias = desc.DepthBias; state->host.DepthBiasClamp = desc.DepthBiasClamp;
        state->host.SlopeScaledDepthBias = desc.SlopeScaledDepthBias; state->host.DepthClipEnable = desc.DepthClipEnable;
        state->host.MultisampleEnable = desc.MultisampleEnable; state->host.AntialiasedLineEnable = desc.AntialiasedLineEnable;
        state->host.ForcedSampleCount = 0; state->host.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        std::unique_lock lock(self->ownership);
        if (const auto existing = self->raster_states.find(state->key); existing != self->raster_states.end()) {
            add_ref(existing->second); *out = existing->second; return S_OK;
        }
        if (self->raster_states.size() == 4096) return D3D11_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS;
        self->raster_states.emplace(state->key, state.get()); if (self->legacy) ++self->legacy_dependents; else add_ref(self);
        *out = state.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

constexpr GUID iid_asynchronous{0x4B35D0CD,0x1E15,0x4258,{0x9C,0x98,0x1B,0x13,0x33,0xF6,0xDD,0x3B}};
constexpr GUID iid_query{0xD6C00747,0x87B7,0x425E,{0xB8,0x4D,0x44,0xD1,0x08,0x56,0x0A,0xFD}};
UINT query_data_size(const Query* self) {
    return self->desc.Query==D3D11_QUERY_EVENT ? sizeof(BOOL) : self->desc.Query==D3D11_QUERY_TIMESTAMP ? sizeof(UINT64) :
        sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT);
}
HRESULT STDMETHODCALLTYPE query_query(Query* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_asynchronous, iid_query});
}
ULONG STDMETHODCALLTYPE query_add_ref(Query* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE query_release(Query* self) {
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) {
        // A pending End still owns the query's command allocator and readback.
        if (self->issued && self->fence->GetCompletedValue() < self->issued) {
            Microsoft::WRL::Wrappers::Event done(CreateEventW(nullptr,FALSE,FALSE,nullptr));
            if (!done.IsValid() || FAILED(self->fence->SetEventOnCompletion(self->issued,done.Get())) ||
                WaitForSingleObject(done.Get(),5000)!=WAIT_OBJECT_0) default_trap("query retirement",2);
        }
        auto* device = self->device; delete self; release_device(device);
    }
    return left;
}
void STDMETHODCALLTYPE query_get_device(Query* self, void** out) {
    if (!out) return;
    add_ref(self->device); *out = self->device;
}
UINT STDMETHODCALLTYPE query_get_data_size(Query* self) { return query_data_size(self); }
void STDMETHODCALLTYPE query_get_desc(Query* self, D3D11_QUERY_DESC* out) { if (out) *out = self->desc; }
const std::array<const void*, vtable_slots>& query_vtable() {
    static const auto table = [] {
        auto t = traps<kind_shader>();
        t[0] = reinterpret_cast<const void*>(&query_query);
        t[1] = reinterpret_cast<const void*>(&query_add_ref);
        t[2] = reinterpret_cast<const void*>(&query_release);
        t[3] = reinterpret_cast<const void*>(&query_get_device);
        t[7] = reinterpret_cast<const void*>(&query_get_data_size);
        t[8] = reinterpret_cast<const void*>(&query_get_desc);
        return t;
    }();
    return table;
}
HRESULT STDMETHODCALLTYPE device_create_query(Device* self, const D3D11_QUERY_DESC* input, void** out) {
    if (out) *out = nullptr;
    D3D11_QUERY_DESC desc{};
    SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc) return E_INVALIDARG;
    if (desc.MiscFlags || (desc.Query!=D3D11_QUERY_EVENT && desc.Query!=D3D11_QUERY_TIMESTAMP && desc.Query!=D3D11_QUERY_TIMESTAMP_DISJOINT)) {
        // shortcut: OCCLUSION and PIPELINE_STATISTICS (reference types 1 and 4) need D3D12 query pools; add them when a title asks.
        std::fprintf(stderr,"xone-era: CreateQuery type=%u flags=0x%X unsupported\n",desc.Query,desc.MiscFlags);
        return static_cast<HRESULT>(trap_slot<kind_device,24>(self,desc.Query,desc.MiscFlags));
    }
    if (!out) return S_FALSE;
    try {
        auto query = std::make_unique<Query>();
        query->vtable = query_vtable().data(); query->flags = self->legacy ? 1 : 0; query->refcount = self->legacy ? 0 : 1;
        query->device = self; query->desc = desc;
        HRESULT hr = self->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&query->fence));
        if (SUCCEEDED(hr) && desc.Query==D3D11_QUERY_TIMESTAMP) {
            const D3D12_QUERY_HEAP_DESC heap{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,1,0};
            const D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
            const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER,0,sizeof(UINT64),1,1,1,DXGI_FORMAT_UNKNOWN,{1,0},D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
            hr = self->d3d12->CreateQueryHeap(&heap,IID_PPV_ARGS(&query->heap));
            if (SUCCEEDED(hr)) hr = self->d3d12->CreateCommittedResource(&readback,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&query->readback));
            if (SUCCEEDED(hr)) hr = self->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&query->allocator));
            if (SUCCEEDED(hr)) hr = self->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,query->allocator.Get(),nullptr,IID_PPV_ARGS(&query->list));
            if (SUCCEEDED(hr)) hr = query->list->Close();
        }
        if (FAILED(hr)) return hr;
        std::unique_lock lock(self->ownership);
        if (self->legacy) ++self->legacy_dependents; else add_ref(self);
        *out = query.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

// The native graphics allocator (1800c3930/1800c53f4) marks internal
// allocations with system ID 0x80. App ID 3 can prepend a guest heap header.
constexpr UINT64 buffer_graphics_attributes = 0x64804000;
// 180031570/180051fc0 suppress an auxiliary decompression bit for this
// creation flag; expanded samples need no such step. 180053f20 consumes it.
constexpr UINT legacy_expanded_auxiliary = 0x40000;
using AllocateBufferMemory = void* (WINAPI*)(SIZE_T, UINT64);
using FreeBufferMemory = void (WINAPI*)(void*, UINT64);
std::shared_ptr<void> own_graphics_allocation(void* address,UINT64 attributes,bool private_input=false) {
    return std::shared_ptr<void>(address,[attributes,private_input](void* allocation) {
        if(!private_input){release_title_gpu_allocation(allocation,attributes,GraphicsCallStream::on_any_worker());return;}
        const auto release=reinterpret_cast<FreeBufferMemory>(resolve_kernelx({"kernelx.dll",private_input ? "XMemFreeDefault":"XMemFree",0}));
        if(!release)default_trap("graphics memory service",2);
        release(allocation,attributes);
    });
}
HRESULT reserve_esram_alias(UINT offset, SIZE_T bytes, void*& reservation, void*& canonical) {
    constexpr UINT page_bytes=65536, pool_bytes=512*page_bytes;
    if (!bytes || offset>=pool_bytes || bytes>pool_bytes-offset) return E_INVALIDARG;
    using Reserve=void*(WINAPI*)(void*,SIZE_T,DWORD,DWORD);
    const auto reserve=reinterpret_cast<Reserve>(resolve_kernelx({"kernelx.dll","VirtualAlloc",0}));
    if (!reserve) return E_NOINTERFACE;
    const UINT inside=offset%page_bytes;
    const SIZE_T pages=(bytes+inside+page_bytes-1)/page_bytes;
    reservation=reserve(nullptr,pages*page_bytes,0x30002000,PAGE_READWRITE);
    if (!reservation) return HRESULT_FROM_WIN32(GetLastError());
    std::vector<UINT> physical(pages);
    for (UINT page=0;page<pages;++page) physical[page]=offset/page_bytes+page;
    const HRESULT hr=map_title_esram(1,reservation,UINT(pages),physical.data());
    if (SUCCEEDED(hr)) canonical=static_cast<unsigned char*>(reservation)+inside;
    return hr;
}
void release_esram_alias(void* reservation) {
    using Release=BOOL(WINAPI*)(void*,SIZE_T,DWORD);
    const auto release=reinterpret_cast<Release>(resolve_kernelx({"kernelx.dll","VirtualFree",0}));
    if (!release || !release(reservation,0,MEM_RELEASE)) default_trap("resource ESRAM alias retirement",2);
}
Buffer::~Buffer() {
    if(renamed_by) {
        std::map<Buffer*,DeferredBuffer>::node_type entry; // Its version is released after the lock.
        {std::lock_guard lock(renamed_buffers);entry=renamed_by->buffer_versions.extract(this);}
    }
    constant_aliases.clear();
    // Queued native uses retain both the registry pin and its allocation callback.
    if ((gpu.resource || gpu.representation) && FAILED(release_title_gpu_resource(gpu, creation_fence.Get(), 0,true)))
        default_trap("buffer allocation retirement", 2);
    if (esram_reservation) release_esram_alias(esram_reservation);
    allocation_owner.reset();
}
constexpr GUID iid_buffer{0x48570B85,0xD1EE,0x4FCD,{0xA2,0x50,0xEB,0x35,0x07,0x22,0xB0,0x37}};
constexpr GUID iid_resource{0xDC8E63F3,0xD12B,0x4952,{0xB4,0x7B,0x5E,0x45,0x02,0x6A,0x86,0x2D}};
HRESULT STDMETHODCALLTYPE buffer_query(Buffer* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_resource, iid_buffer});
}
ULONG STDMETHODCALLTYPE buffer_add_ref(Buffer* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE buffer_release(Buffer* self) {
    OperationTiming timing(frame_timing() ? &buffer_release_ticks:nullptr);
    if(const auto left=release_nonfinal(self))return left;
    // Only the last release can invalidate a placement-constant lookup under ownership.
    auto* device=self->device;
    std::unique_lock lock(device->ownership);
    const ULONG left = InterlockedDecrement(counter(self));
    if(!left && (self->desc.standard.BindFlags&D3D11_BIND_CONSTANT_BUFFER)) {
        const auto range=device->constant_buffers.equal_range({reinterpret_cast<std::uintptr_t>(self->allocation_start),self->desc.standard.ByteWidth});
        for(auto it=range.first;it!=range.second;++it)if(it->second==self){device->constant_buffers.erase(it);break;}
    }
    lock.unlock();
    if (!left) { delete self; release_device(device); }
    return left;
}
void STDMETHODCALLTYPE buffer_get_device(Buffer* self, void** out) {
    if (!out) return;
    add_ref(self->device); *out = self->device;
}
void STDMETHODCALLTYPE buffer_get_type(Buffer*, D3D11_RESOURCE_DIMENSION* out) { if (out) *out = D3D11_RESOURCE_DIMENSION_BUFFER; }
void STDMETHODCALLTYPE buffer_get_descriptor(Buffer* self, void** out) { if (out) *out = self; } // Native descriptor is a resource reference.
void STDMETHODCALLTYPE buffer_get_desc(Buffer* self, LegacyBufferDesc* out) {
    if (out) std::memcpy(out,&self->desc,self->device->legacy ? sizeof self->desc : sizeof self->desc.standard);
}
const std::array<const void*, vtable_slots>& buffer_vtable() {
    static const auto table = [] {
        auto t = traps<kind_buffer>();
        t[0] = reinterpret_cast<const void*>(&buffer_query);
        t[1] = reinterpret_cast<const void*>(&buffer_add_ref);
        t[2] = reinterpret_cast<const void*>(&buffer_release);
        t[3] = reinterpret_cast<const void*>(&buffer_get_device);
        t[8] = reinterpret_cast<const void*>(&buffer_get_type);
        t[11] = reinterpret_cast<const void*>(&buffer_get_descriptor);
        t[12] = reinterpret_cast<const void*>(&buffer_get_desc);
        return t;
    }();
    return table;
}
HRESULT create_buffer(Device* self, const LegacyBufferDesc* input, const D3D11_SUBRESOURCE_DATA* initial, void** out, void* placement=nullptr,bool private_input=false,bool captured_placement=false) {
    if (out) *out = nullptr;
    if (!self->legacy && !modern_display_abi_bound) return DXGI_ERROR_UNSUPPORTED;
    LegacyBufferDesc desc{};
    D3D11_SUBRESOURCE_DATA data{};
    const auto rejected=[&](const char* stage,HRESULT hr,const void* destination=nullptr) {
        const auto error=GetLastError();static std::atomic<UINT> reports{0};
        if(reports.fetch_add(1)<16) {
            MEMORY_BASIC_INFORMATION source{},target{},metadata{};
            if(data.pSysMem)VirtualQuery(data.pSysMem,&source,sizeof source);
            if(destination)VirtualQuery(destination,&target,sizeof target);
            if(initial)VirtualQuery(initial,&metadata,sizeof metadata);
            std::fprintf(stderr,"xone-era: buffer rejection stage=%s hr=0x%08lX last_win32=%lu bytes=%u source=%p source_protect=0x%lX target=%p target_protect=0x%lX initial=%p initial_protect=0x%lX thread=%lu\n",
                stage,hr,error,desc.standard.ByteWidth,data.pSysMem,source.Protect,destination,target.Protect,initial,metadata.Protect,GetCurrentThreadId());
        }
        SetLastError(error);return hr;
    };
    const SIZE_T descriptor_bytes = self->legacy ? sizeof desc : sizeof desc.standard;
    if (!input || FAILED(copy_title_cpu_memory(&desc,input,descriptor_bytes))) return rejected("descriptor",E_INVALIDARG);
    const auto& d = desc.standard;
    if (!d.ByteWidth || static_cast<UINT>(d.Usage) > D3D11_USAGE_STAGING) return E_INVALIDARG;
    const bool structured = (d.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) != 0;
    const bool dynamic = d.Usage == D3D11_USAGE_DYNAMIC;
    const bool staging = d.Usage == D3D11_USAGE_STAGING;
    const bool esram=self->legacy && (d.MiscFlags&0x20000);
    const UINT esram_offset=UINT(desc.extension), esram_bytes=UINT(desc.extension>>32);
    if (structured && ((d.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) || (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER))) return E_INVALIDARG;
    if (structured && (!d.StructureByteStride || d.StructureByteStride > D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
                       d.ByteWidth % d.StructureByteStride)) return E_INVALIDARG;
    constexpr UINT supported_misc = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    if ((!esram && desc.extension) ||
        (placement && !captured_placement && (!self->legacy || d.Usage>D3D11_USAGE_IMMUTABLE || d.ByteWidth>0x4000000 ||
            (d.BindFlags!=D3D11_BIND_CONSTANT_BUFFER && d.BindFlags!=D3D11_BIND_SHADER_RESOURCE) || esram ||
            reinterpret_cast<std::uintptr_t>(placement)>0x10000000000ull-d.ByteWidth)) ||
        (esram && (initial || d.Usage!=D3D11_USAGE_DEFAULT ||
            esram_offset>=0x2000000 || d.ByteWidth>0x2000000-esram_offset || (esram_bytes && esram_bytes<d.ByteWidth))) ||
        (dynamic ? d.CPUAccessFlags != D3D11_CPU_ACCESS_WRITE ||
            (d.MiscFlags & ~D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) || (d.BindFlags & D3D11_BIND_UNORDERED_ACCESS) :
         staging ? !d.CPUAccessFlags || (d.CPUAccessFlags & ~(D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE)) || d.BindFlags ||
            (d.MiscFlags & ~D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) : d.CPUAccessFlags != 0) ||
        (d.MiscFlags & ~(supported_misc | (esram ? 0x20000u : 0u))) ||
        (d.BindFlags & ~(D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS))) {
        if (stop_on_missing_service()) {
            if (placement) return static_cast<HRESULT>(trap_slot<kind_device,62>(self,
                reinterpret_cast<std::uintptr_t>(input),reinterpret_cast<std::uintptr_t>(placement),reinterpret_cast<std::uintptr_t>(out)));
            return static_cast<HRESULT>(trap_slot<kind_device,3>(self,
                reinterpret_cast<std::uintptr_t>(input),reinterpret_cast<std::uintptr_t>(initial),reinterpret_cast<std::uintptr_t>(out)));
        }
        return DXGI_ERROR_UNSUPPORTED;
    }
    if ((d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) && (d.BindFlags != D3D11_BIND_CONSTANT_BUFFER || (d.ByteWidth & 15) || d.ByteWidth > 65536))
        return E_INVALIDARG;
    if (initial && (FAILED(copy_title_cpu_memory(&data,initial,sizeof data)) || !data.pSysMem))
        return rejected("initial-descriptor",E_INVALIDARG);
    if (d.Usage == D3D11_USAGE_IMMUTABLE && !initial && !placement) return E_INVALIDARG;
    if (!out) return S_FALSE;
    try {
        auto buffer = std::make_unique<Buffer>();
        buffer->vtable = buffer_vtable().data(); buffer->flags = self->legacy ? 1 : 0; buffer->refcount = self->legacy ? 0 : 1;
        buffer->device = self; buffer->desc = desc;
        // Buffer initialization is CPU-only; actual queued uses already retain their submission fence.
        buffer->creation_fence=self->retirement;
        HRESULT hr=S_OK;
        if (placement) {
            buffer->borrowed=true; buffer->allocation_start=placement;
        } else if (esram) {
            hr=reserve_esram_alias(esram_offset,d.ByteWidth,buffer->esram_reservation,buffer->allocation_start);
            if(buffer->esram_reservation)buffer->allocation_owner=std::shared_ptr<void>(std::exchange(buffer->esram_reservation,nullptr),release_esram_alias);
            if (FAILED(hr)) return hr;
        } else {
            const auto allocate = private_input ? &allocate_title_gpu_input_storage :
                reinterpret_cast<AllocateBufferMemory>(resolve_kernelx({"kernelx.dll", "XMemAlloc", 0}));
            if (!allocate) return E_NOINTERFACE;
            buffer->allocation_start = allocate(d.ByteWidth, buffer_graphics_attributes);
            if (!buffer->allocation_start) return E_OUTOFMEMORY;
            buffer->allocation_owner=own_graphics_allocation(buffer->allocation_start,buffer_graphics_attributes,private_input);
        }
        if (initial) {
            hr=prepare_title_cpu_access(data.pSysMem,d.ByteWidth,false);if(FAILED(hr))return rejected("prepare-source",hr,buffer->allocation_start);
            hr=prepare_title_cpu_access(buffer->allocation_start,d.ByteWidth,true);if(FAILED(hr))return rejected("prepare-target",hr,buffer->allocation_start);
            hr=copy_title_cpu_memory(buffer->allocation_start,data.pSysMem,d.ByteWidth);
            if(FAILED(hr))return rejected("initial-copy",hr,buffer->allocation_start);
        }
        hr = acquire_title_gpu_buffer(buffer->allocation_start, d.ByteWidth, self->d3d12, buffer->gpu,
            d.BindFlags & D3D11_BIND_UNORDERED_ACCESS ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE, true,
            placement && d.BindFlags==D3D11_BIND_CONSTANT_BUFFER);
        if (FAILED(hr)) return rejected("native-binding",hr,buffer->allocation_start);
        buffer->gpu.allocation_owner=buffer->allocation_owner;
        const UINT64 address = reinterpret_cast<std::uintptr_t>(buffer->allocation_start);
        if (address > 0xffffffffffull) return DXGI_ERROR_UNSUPPORTED;
        const bool constant = (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
        // Nonstructured stride hints survive GetDesc; IA uses the stride bound on the context.
        const UINT stride = structured ? d.StructureByteStride : constant ? 16 : 0;
        buffer->descriptor = {static_cast<UINT32>(address), static_cast<UINT32>(address >> 32) | (stride << 16),
            stride ? d.ByteWidth / stride : d.ByteWidth, 0x24fac}; // Native 1800af450/1800536d0 SRD.
        if(constant) {
            std::lock_guard lock(self->ownership);
            self->constant_buffers.emplace(std::make_pair(std::uintptr_t(address),d.ByteWidth),buffer.get());
        }
        retain_device(self); *out = buffer.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
HRESULT STDMETHODCALLTYPE device_create_buffer(Device* self,const LegacyBufferDesc* input,const D3D11_SUBRESOURCE_DATA* initial,void** out) {
    const auto hr=create_buffer(self,input,initial,out);
    static std::atomic<UINT> failures{0};
    if(FAILED(hr) && failures.fetch_add(1)<32) {
        LegacyBufferDesc desc{};SIZE_T read=0;
        if(input && ReadProcessMemory(GetCurrentProcess(),input,&desc,sizeof desc,&read) && read==sizeof desc)
            std::fprintf(stderr,"xone-era: CreateBuffer failed 0x%08lX bytes=%u usage=%u bind=0x%X cpu=0x%X misc=0x%X stride=%u extension=0x%llX caller=%p\n",hr,desc.standard.ByteWidth,desc.standard.Usage,desc.standard.BindFlags,desc.standard.CPUAccessFlags,desc.standard.MiscFlags,desc.standard.StructureByteStride,static_cast<unsigned long long>(desc.extension),_ReturnAddress());
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE device_create_placement_buffer(Device* self,const LegacyBufferDesc* input,void* base,void** out) {
    if (out) *out=nullptr;
    if (!base) return E_INVALIDARG;
    const HRESULT hr=create_buffer(self,input,nullptr,out,base);
    if (FAILED(hr) && stop_on_missing_service()) {
        std::fprintf(stderr,"xone-era: placement buffer binding failed 0x%08lX at %p\n",hr,base);
        return static_cast<HRESULT>(trap_slot<kind_device,62>(self,reinterpret_cast<std::uintptr_t>(input),
            reinterpret_cast<std::uintptr_t>(base),reinterpret_cast<std::uintptr_t>(out)));
    }
    return hr;
}

Texture::~Texture() {
    if (gpu.resource && FAILED(release_title_gpu_resource(gpu, creation_fence.Get(), gpu_fence_value,true)))
        default_trap("native texture retirement", 2);
    if(esram_reservation)release_esram_alias(esram_reservation);
    allocation_owner.reset();
}

HRESULT STDMETHODCALLTYPE texture_query(Texture* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_resource,
        self->volume ? __uuidof(ID3D11Texture3D) : self->texture1d ? __uuidof(ID3D11Texture1D) : __uuidof(ID3D11Texture2D)});
}
ULONG STDMETHODCALLTYPE texture_add_ref(Texture* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE texture_release(Texture* self) {
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) { auto* device = self->device; delete self; release_device(device); }
    return left;
}
void STDMETHODCALLTYPE texture_get_device(Texture* self, void** out) { if (out) { add_ref(self->device); *out = self->device; } }
void STDMETHODCALLTYPE texture_get_type(Texture* self, D3D11_RESOURCE_DIMENSION* out) {
    if (out) *out = self->volume ? D3D11_RESOURCE_DIMENSION_TEXTURE3D : self->texture1d ? D3D11_RESOURCE_DIMENSION_TEXTURE1D : D3D11_RESOURCE_DIMENSION_TEXTURE2D;
}
void STDMETHODCALLTYPE texture_get_descriptor(Texture* self, void** out) { if (out) *out = self; }
void STDMETHODCALLTYPE texture_get_desc(Texture* self, void* out) {
    if (out) {
        if (self->volume) std::memcpy(out, &self->volume_desc, sizeof self->volume_desc); // Original 180054230.
        else if (self->texture1d) std::memcpy(out, &self->texture1d_desc, sizeof self->texture1d_desc); // Reference +0xe0..0xff.
        else std::memcpy(out, &self->desc, sizeof self->desc);
    }
}
const std::array<const void*, vtable_slots>& texture_vtable() {
    static const auto table = [] {
        auto t = traps<kind_texture>();
        t[0] = reinterpret_cast<const void*>(&texture_query);
        t[1] = reinterpret_cast<const void*>(&texture_add_ref);
        t[2] = reinterpret_cast<const void*>(&texture_release);
        t[3] = reinterpret_cast<const void*>(&texture_get_device);
        t[8] = reinterpret_cast<const void*>(&texture_get_type);
        t[11] = reinterpret_cast<const void*>(&texture_get_descriptor);
        t[12] = reinterpret_cast<const void*>(&texture_get_desc); // Original 180054130 writes 52 bytes.
        return t;
    }();
    return table;
}
HRESULT initialize_texture(Device* self,const TitleTextureLayout& layout,const D3D11_SUBRESOURCE_DATA* initial,void* canonical) {
    const auto& d=layout.resource_desc;
    const UINT count=d.MipLevels*(d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize);
    std::vector<D3D11_SUBRESOURCE_DATA> inputs(count); SIZE_T read=0;
    if (!ReadProcessMemory(GetCurrentProcess(),initial,inputs.data(),inputs.size()*sizeof inputs[0],&read) || read!=inputs.size()*sizeof inputs[0]) return E_INVALIDARG;
    for (UINT subresource=0;subresource<count;++subresource) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{}; UINT rows=0; UINT64 row_bytes=0;
        self->d3d12->GetCopyableFootprints(&d,subresource,1,0,&footprint,&rows,&row_bytes,nullptr);
        const auto& source=inputs[subresource];
        const UINT depth=footprint.Footprint.Depth;
        const UINT64 slice=row_bytes*rows,total=slice*depth;
        const UINT64 source_span=UINT64(depth ? depth-1 : 0)*source.SysMemSlicePitch+UINT64(rows ? rows-1 : 0)*source.SysMemPitch+row_bytes;
        if (!source.pSysMem || !row_bytes || !rows || !depth || row_bytes>UINT_MAX || slice>UINT_MAX || total>layout.bytes ||
            source.SysMemPitch<row_bytes || (depth>1 && source.SysMemSlicePitch<UINT64(source.SysMemPitch)*rows) ||
            source_span>UINTPTR_MAX-reinterpret_cast<std::uintptr_t>(source.pSysMem)) return E_INVALIDARG;
        std::vector<unsigned char> linear(static_cast<SIZE_T>(total));
        for (UINT z=0;z<depth;++z) for (UINT row=0;row<rows;++row) {
            const auto* address=static_cast<const unsigned char*>(source.pSysMem)+SIZE_T(z)*source.SysMemSlicePitch+SIZE_T(row)*source.SysMemPitch;
            if (!ReadProcessMemory(GetCurrentProcess(),address,linear.data()+SIZE_T(z)*SIZE_T(slice)+SIZE_T(row)*SIZE_T(row_bytes),SIZE_T(row_bytes),&read) || read!=row_bytes) return E_INVALIDARG;
        }
        const HRESULT hr=layout.copy(layout.context.get(),true,linear.data(),canonical,subresource,UINT(row_bytes),UINT(slice),nullptr);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}
HRESULT make_texture2d(Device* self, const LegacyTexture2DDesc& desc, const TitleTextureLayout& layout, void* base, void** out,
                       UINT esram_offset = UINT_MAX, const D3D11_SUBRESOURCE_DATA* initial = nullptr) {
    if (!out) return S_FALSE;
    try {
        auto texture = std::make_unique<Texture>();
        texture->vtable = texture_vtable().data(); texture->flags = self->legacy ? 1 : 0; texture->refcount = self->legacy ? 0 : 1;
        texture->device = self; texture->desc = desc; texture->desc.standard.MipLevels = layout.resource_desc.MipLevels;
        texture->creation_misc_flags = desc.standard.MiscFlags;
        texture->layout = layout;
        texture->desc.standard.MiscFlags &= ~legacy_expanded_auxiliary;
        HRESULT hr = self->d3d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&texture->creation_fence));
        if (FAILED(hr)) return hr;
        texture->canonical = base;
        if (esram_offset!=UINT_MAX) {
            // ESRAM-only storage owns a virtual view, never another physical
            // allocation. It remains stable if the title remaps its own alias.
            hr=reserve_esram_alias(esram_offset,layout.bytes,texture->esram_reservation,texture->canonical);
            if(texture->esram_reservation)texture->allocation_owner=std::shared_ptr<void>(std::exchange(texture->esram_reservation,nullptr),release_esram_alias);
            if (FAILED(hr)) return hr;
        }
        if (!base && esram_offset==UINT_MAX) {
            const auto allocate = reinterpret_cast<AllocateBufferMemory>(resolve_kernelx({"kernelx.dll", "XMemAlloc", 0}));
            if (!allocate) return E_NOINTERFACE;
            texture->allocation_attributes = (buffer_graphics_attributes & ~(31ull << 24)) |
                (UINT64(std::countr_zero(layout.alignment)) << 24);
            texture->canonical = allocate(layout.bytes, texture->allocation_attributes);
            if (!texture->canonical) return E_OUTOFMEMORY;
            texture->allocation_owner=own_graphics_allocation(texture->canonical,texture->allocation_attributes);
        }
        if (reinterpret_cast<std::uintptr_t>(texture->canonical) % layout.alignment ||
            reinterpret_cast<std::uintptr_t>(texture->canonical) > 0xffffffffffull) return DXGI_ERROR_UNSUPPORTED;
        if (initial) {
            hr=initialize_texture(self,layout,initial,texture->canonical);
            if (FAILED(hr)) return hr;
        }
        hr = acquire_title_gpu_texture(texture->canonical, layout, self->d3d12, texture->gpu);
        if (FAILED(hr)) return hr;
        texture->gpu.allocation_owner=texture->allocation_owner;
        // 11295 18009de20 zero-initializes DB_STENCIL_CLEAR/DB_DEPTH_CLEAR (words 5/6).
        if(self->legacy && (desc.standard.BindFlags&D3D11_BIND_DEPTH_STENCIL)) texture->gpu.clear={0,0,3};
        texture->descriptor = layout.guest_descriptor;
        texture->descriptor[0] += static_cast<UINT32>(reinterpret_cast<std::uintptr_t>(texture->canonical) >> 8);
        retain_device(self); *out = texture.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
// Reference 1401cb030 keeps 1D textures in native storage only (no XG layout or title-visible
// memory). Residency tracking here needs canonical bytes, so they live in a private packed
// linear image the title never receives; CPU-mapped usages are refused as in the reference.
struct Linear1DLayout { std::vector<std::pair<SIZE_T,UINT>> subresources; };
HRESULT copy_linear_1d(void* opaque,bool into_tiled,void* linear,void* tiled,UINT subresource,UINT row_pitch,UINT,const TitleGpuClearState*) {
    const auto* layout=static_cast<const Linear1DLayout*>(opaque);
    if(!layout || !linear || !tiled || subresource>=layout->subresources.size())return E_INVALIDARG;
    const auto [offset,bytes]=layout->subresources[subresource];
    if(row_pitch<bytes)return E_INVALIDARG;
    auto* image=static_cast<unsigned char*>(tiled)+offset;
    std::memcpy(into_tiled ? image : linear,into_tiled ? linear : image,bytes);
    return S_OK;
}
HRESULT create_texture1d(Device* self,const D3D11_TEXTURE1D_DESC* input,const D3D11_SUBRESOURCE_DATA* initial,void** out,void* placement=nullptr) {
    if(out)*out=nullptr;
    D3D11_TEXTURE1D_DESC d{};SIZE_T read=0;
    if(!input || !ReadProcessMemory(GetCurrentProcess(),input,&d,sizeof d,&read) || read!=sizeof d || !d.Width || !d.ArraySize)return E_INVALIDARG;
    const auto unsupported=[&]() -> HRESULT {
        std::fprintf(stderr,"xone-era: CreateTexture1D unsupported width=%u mips=%u array=%u format=%u usage=%u bind=0x%X misc=0x%X\n",
            d.Width,d.MipLevels,d.ArraySize,d.Format,d.Usage,d.BindFlags,d.MiscFlags);
        if(stop_on_missing_service())return static_cast<HRESULT>(trap_slot<kind_device,4>(self,
            reinterpret_cast<std::uintptr_t>(input),reinterpret_cast<std::uintptr_t>(initial),reinterpret_cast<std::uintptr_t>(out)));
        return DXGI_ERROR_UNSUPPORTED;
    };
    if((d.MiscFlags&0xfff9ff7eu) || d.Usage==D3D11_USAGE_DYNAMIC || d.Usage==D3D11_USAGE_STAGING)return unsupported();
    if(!out)return S_FALSE;
    if(!d.MipLevels)d.MipLevels=std::bit_width(d.Width);
    if(d.MipLevels>UINT(std::bit_width(d.Width)) || d.ArraySize>D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION)return E_INVALIDARG;
    try {
        TitleTextureLayout layout;
        auto& r=layout.resource_desc;
        r.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE1D;r.Width=d.Width;r.Height=1;r.DepthOrArraySize=UINT16(d.ArraySize);
        r.MipLevels=UINT16(d.MipLevels);r.Format=d.Format;r.SampleDesc={1,0};
        if(d.BindFlags&D3D11_BIND_RENDER_TARGET)r.Flags|=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if(d.BindFlags&D3D11_BIND_DEPTH_STENCIL) {
            r.Flags|=D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            if(!(d.BindFlags&D3D11_BIND_SHADER_RESOURCE))r.Flags|=D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        }
        if(d.BindFlags&D3D11_BIND_UNORDERED_ACCESS)r.Flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        auto linear=std::make_shared<Linear1DLayout>();
        const UINT count=d.MipLevels*d.ArraySize;
        for(UINT subresource=0;subresource<count;++subresource) {
            UINT rows=0;UINT64 row_bytes=0;
            self->d3d12->GetCopyableFootprints(&r,subresource,1,0,nullptr,&rows,&row_bytes,nullptr);
            if(rows!=1 || !row_bytes || row_bytes>UINT_MAX)return E_INVALIDARG;
            linear->subresources.emplace_back(layout.bytes,UINT(row_bytes));layout.bytes+=SIZE_T(row_bytes);
        }
        layout.alignment=4096;layout.demand_coherence=true;layout.copy=&copy_linear_1d;layout.context=linear;
        auto texture=std::make_unique<Texture>();
        texture->vtable=texture_vtable().data();texture->flags=self->legacy ? 1 : 0;texture->refcount=self->legacy ? 0 : 1;
        texture->device=self;texture->texture1d=true;texture->texture1d_desc=d;texture->creation_misc_flags=d.MiscFlags;
        texture->desc.standard={d.Width,1,d.MipLevels,d.ArraySize,d.Format,{1,0},d.Usage,d.BindFlags,d.CPUAccessFlags,d.MiscFlags};
        HRESULT hr=self->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&texture->creation_fence));
        if(FAILED(hr))return hr;
        const auto allocate=reinterpret_cast<AllocateBufferMemory>(resolve_kernelx({"kernelx.dll","XMemAlloc",0}));
        if(!allocate)return E_NOINTERFACE;
        texture->allocation_attributes=(buffer_graphics_attributes&~(31ull<<24))|(UINT64(std::countr_zero(layout.alignment))<<24);
        texture->canonical=placement ? placement:allocate(layout.bytes,texture->allocation_attributes);
        if(!texture->canonical)return E_OUTOFMEMORY;
        if(!placement)texture->allocation_owner=own_graphics_allocation(texture->canonical,texture->allocation_attributes);
        if(initial) {hr=initialize_texture(self,layout,initial,texture->canonical);if(FAILED(hr))return hr;}
        hr=acquire_title_gpu_texture(texture->canonical,layout,self->d3d12,texture->gpu);
        if(FAILED(hr))return hr;
        texture->gpu.allocation_owner=texture->allocation_owner;
        texture->layout=std::move(layout);
        retain_device(self);*out=texture.release();
        return S_OK;
    } catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
}
HRESULT STDMETHODCALLTYPE device_create_texture1d(Device* self,const D3D11_TEXTURE1D_DESC* input,const D3D11_SUBRESOURCE_DATA* initial,void** out) {
    return create_texture1d(self,input,initial,out);
}
HRESULT create_texture2d(Device* self, const LegacyTexture2DDesc* input,
        const D3D11_SUBRESOURCE_DATA* initial, void** out) {
    if (out) *out = nullptr;
    LegacyTexture2DDesc desc{}; SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc) return E_INVALIDARG;
    const auto unsupported = [&]() -> HRESULT {
        if (stop_on_missing_service()) return static_cast<HRESULT>(trap_slot<kind_device, 5>(self,
            reinterpret_cast<std::uintptr_t>(input), reinterpret_cast<std::uintptr_t>(initial), reinterpret_cast<std::uintptr_t>(out)));
        return DXGI_ERROR_UNSUPPORTED;
    };
    const auto& d = desc.standard;
    if (!d.Width || !d.Height || !d.ArraySize) return E_INVALIDARG;
    const bool multisample = d.SampleDesc.Count > 1;
    const bool cube=(d.MiscFlags&D3D11_RESOURCE_MISC_TEXTURECUBE)!=0;
    if (cube && (d.Width!=d.Height || d.ArraySize%6 || multisample)) return E_INVALIDARG;
    const bool esram_request=self->legacy && (d.MiscFlags&0x20000);
    const bool dynamic = !self->legacy && d.Usage == D3D11_USAGE_DYNAMIC &&
        (d.Format == DXGI_FORMAT_B5G6R5_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
    const bool immutable=d.Usage==D3D11_USAGE_IMMUTABLE;
    // Reference 1401ca160 -> 1401c69a0 accepts single-plane staging textures.
    const bool staging=self->legacy && d.Usage==D3D11_USAGE_STAGING && !d.BindFlags && !d.MiscFlags &&
        d.SampleDesc.Count==1 && !(d.CPUAccessFlags&~(D3D11_CPU_ACCESS_READ|D3D11_CPU_ACCESS_WRITE));
    if(immutable && (!initial || d.BindFlags!=D3D11_BIND_SHADER_RESOURCE || esram_request || multisample))return E_INVALIDARG;
    if (!d.SampleDesc.Count || d.SampleDesc.Count > 8 || (d.SampleDesc.Count & (d.SampleDesc.Count - 1))) return E_INVALIDARG;
    if ((!self->legacy && !modern_display_abi_bound) || (cube && d.ArraySize!=6) || (initial && (esram_request || multisample || dynamic || (d.BindFlags&D3D11_BIND_DEPTH_STENCIL))) || (!esram_request && (desc.extension[0] || desc.extension[1])) || (!dynamic && !immutable && !staging && d.Usage != D3D11_USAGE_DEFAULT) ||
        (dynamic && (d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1 || d.BindFlags != D3D11_BIND_SHADER_RESOURCE || d.MiscFlags)) ||
        d.SampleDesc.Quality || (!staging && d.CPUAccessFlags) || (d.MiscFlags & ~(legacy_expanded_auxiliary | D3D11_RESOURCE_MISC_GENERATE_MIPS | D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_RESOURCE_CLAMP | (esram_request ? 0x20000u : 0u))) || (!staging && !d.BindFlags) ||
        ((d.MiscFlags & legacy_expanded_auxiliary) && (!multisample || !(d.BindFlags & (D3D11_BIND_RENDER_TARGET|D3D11_BIND_DEPTH_STENCIL)))) ||
        (multisample && (d.ArraySize != 1 || d.MipLevels != 1 || !(d.BindFlags & (D3D11_BIND_RENDER_TARGET|D3D11_BIND_DEPTH_STENCIL)) || (d.BindFlags & D3D11_BIND_UNORDERED_ACCESS))) ||
        ((d.BindFlags & D3D11_BIND_DEPTH_STENCIL) && d.Format != DXGI_FORMAT_D32_FLOAT &&
            !(self->legacy && (d.Format==DXGI_FORMAT_R32_TYPELESS || (d.Format==DXGI_FORMAT_R16_TYPELESS && !multisample) ||
                ((d.Format==DXGI_FORMAT_R32G8X24_TYPELESS || d.Format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT) && (d.SampleDesc.Count==4 || !multisample))))) ||
        (d.BindFlags & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_DEPTH_STENCIL))) return unsupported();
    TitleTextureLayout layout;
    HRESULT hr = create_xg_texture_layout(d.Width, d.Height, d.MipLevels, d.ArraySize, d.Format, UINT_MAX, layout, d.BindFlags, d.SampleDesc.Count);
    if (hr == DXGI_ERROR_UNSUPPORTED || hr == E_UNEXPECTED) return unsupported();
    if (FAILED(hr)) return hr;
    if (esram_request) {
        const UINT offset=desc.extension[0], requested=desc.extension[1];
        if (offset>=(32u<<20) || offset%layout.alignment) return E_INVALIDARG;
        const SIZE_T available=(std::min)(SIZE_T((32u<<20)-offset),requested ? SIZE_T(requested) : SIZE_T(32u<<20));
        if (layout.bytes>available) return unsupported(); // A partial DDR tail needs coherent backing before acceptance.
        return make_texture2d(self,desc,layout,nullptr,out,offset);
    }
    return make_texture2d(self, desc, layout, nullptr, out,UINT_MAX,initial);
}
HRESULT STDMETHODCALLTYPE device_create_texture2d(Device* self,const LegacyTexture2DDesc* input,const D3D11_SUBRESOURCE_DATA* initial,void** out) {
    const HRESULT hr=create_texture2d(self,input,initial,out);
    if(FAILED(hr)) {
        static std::atomic<UINT> failures{0};LegacyTexture2DDesc desc{};SIZE_T read=0;
        if(failures.fetch_add(1)<32 && input && ReadProcessMemory(GetCurrentProcess(),input,&desc,sizeof desc,&read) && read==sizeof desc)
            std::fprintf(stderr,"xone-era: CreateTexture2D failed 0x%08lX caller=%p %ux%u mips=%u array=%u format=%u samples=%u usage=%u bind=0x%X initial=%u misc=0x%X\n",
                hr,_ReturnAddress(),desc.standard.Width,desc.standard.Height,desc.standard.MipLevels,desc.standard.ArraySize,
                desc.standard.Format,desc.standard.SampleDesc.Count,desc.standard.Usage,desc.standard.BindFlags,initial!=nullptr,desc.standard.MiscFlags);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE device_create_placement_texture2d(Device* self, const LegacyTexture2DDesc* input,
        UINT tile_mode, UINT flags, void* base, void** out) {
    if (out) *out = nullptr;
    LegacyTexture2DDesc desc{};
    SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc) return E_INVALIDARG;
    const auto refused = [&](HRESULT hr) {
        static std::atomic<UINT> refusals{0};
        if (refusals.fetch_add(1)<16) {
            const auto& r=desc.standard;
            std::fprintf(stderr,"xone-era: CreatePlacementTexture2D refused 0x%08lX %ux%u mips=%u array=%u format=%u samples=%u usage=%u bind=0x%X cpu=0x%X misc=0x%X tile=%u flags=0x%X base=%p\n",
                hr,r.Width,r.Height,r.MipLevels,r.ArraySize,r.Format,r.SampleDesc.Count,r.Usage,r.BindFlags,r.CPUAccessFlags,r.MiscFlags,tile_mode,flags,base);
        }
        return hr;
    };
    const auto unsupported = [&]() -> HRESULT {
        refused(DXGI_ERROR_UNSUPPORTED);
        if (stop_on_missing_service()) return static_cast<HRESULT>(trap_slot<kind_device, 64>(self,
            reinterpret_cast<std::uintptr_t>(input), tile_mode, flags, reinterpret_cast<std::uintptr_t>(base)));
        return DXGI_ERROR_UNSUPPORTED;
    };
    const auto& d = desc.standard;
    if (!d.Width || !d.Height || !d.ArraySize) return E_INVALIDARG;
    const bool depth_stencil=d.Format==DXGI_FORMAT_R32G8X24_TYPELESS && d.SampleDesc.Count==4 &&
        d.MipLevels==1 && d.ArraySize==1 && d.BindFlags==(D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE) &&
        d.MiscFlags==legacy_expanded_auxiliary && tile_mode==1;
    // Single-sample depth placement (FH2 R32_TYPELESS DS|SRV, tile 0): the owned-texture depth formats; XG validates the planes.
    const bool depth=d.SampleDesc.Count==1 && d.MipLevels==1 && d.ArraySize==1 && !d.MiscFlags &&
        (d.BindFlags&D3D11_BIND_DEPTH_STENCIL) && !(d.BindFlags&~(D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE)) &&
        (d.Format==DXGI_FORMAT_R32_TYPELESS || d.Format==DXGI_FORMAT_D32_FLOAT || d.Format==DXGI_FORMAT_R16_TYPELESS ||
         d.Format==DXGI_FORMAT_R32G8X24_TYPELESS || d.Format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
    const bool color=d.BindFlags && !(d.BindFlags & ~(D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET|D3D11_BIND_UNORDERED_ACCESS));
    if (!self->legacy || flags || desc.extension[0] || desc.extension[1] || !base ||
        d.Usage != D3D11_USAGE_DEFAULT || (!depth_stencil && !depth && !color) || d.CPUAccessFlags ||
        (!depth_stencil && d.SampleDesc.Count != 1) || d.SampleDesc.Quality ||
        // RESOURCE_CLAMP only enables SetResourceMinLOD, which stays a visible trap; cubes are six-slice arrays.
        (!depth_stencil && ((d.MiscFlags & ~(D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_RESOURCE_CLAMP)) ||
            ((d.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) && (d.ArraySize != 6 || !color)))) ||
        reinterpret_cast<std::uintptr_t>(base) > 0xffffffffffull) return unsupported();
    try {
        TitleTextureLayout layout;
        HRESULT hr = create_xg_texture_layout(d.Width, d.Height, d.MipLevels, d.ArraySize, d.Format, tile_mode, layout,d.BindFlags,d.SampleDesc.Count);
        if (hr == DXGI_ERROR_UNSUPPORTED || hr == E_UNEXPECTED) return unsupported();
        if (FAILED(hr)) return refused(hr);
        layout.streaming=d.BindFlags==D3D11_BIND_SHADER_RESOURCE && d.SampleDesc.Count==1 && layout.resource_desc.MipLevels>1;
        hr = make_texture2d(self, desc, layout, base, out);
        if (FAILED(hr)) {
            if (stop_on_missing_service()) {
                std::fprintf(stderr, "xone-era: placement texture canonical binding failed 0x%08lX; span %zu alignment %zu\n", hr, layout.bytes, layout.alignment);
                return unsupported();
            }
            MEMORY_BASIC_INFORMATION region{};VirtualQuery(base,&region,sizeof region);
            static std::atomic<UINT> details{0};
            if(details.fetch_add(1)<8) std::fprintf(stderr,"xone-era: placement layout bytes=%zu alignment=%zu region=%p+%zu state=0x%lX protect=0x%lX\n",
                layout.bytes,layout.alignment,region.BaseAddress,region.RegionSize,region.State,region.Protect);
            return refused(hr);
        }
        return hr;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

template<unsigned Slot>
HRESULT create_texture3d(Device* self, const LegacyTexture3DDesc* input,
        const D3D11_SUBRESOURCE_DATA* initial, UINT tile_mode, UINT flags, void* base, void** out) {
    if (out) *out = nullptr;
    LegacyTexture3DDesc desc{};
    SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc)
        return E_INVALIDARG;
    const auto unsupported = [&](UINT line) -> HRESULT {
        static std::atomic<UINT> observations{0};
        if (observations.fetch_add(1) < 8) std::fprintf(stderr,
            "xone-era: texture3d slot %u unsupported at line %u %ux%ux%u mips=%u format=%u usage=%u bind=0x%X cpu=0x%X misc=0x%X ext=0x%X/0x%X tile=%u flags=0x%X base=%p\n",
            Slot,line,desc.standard.Width,desc.standard.Height,desc.standard.Depth,desc.standard.MipLevels,desc.standard.Format,desc.standard.Usage,
            desc.standard.BindFlags,desc.standard.CPUAccessFlags,desc.standard.MiscFlags,desc.extension[0],desc.extension[1],tile_mode,flags,base);
        if (stop_on_missing_service()) {
            if constexpr (Slot == 6) return static_cast<HRESULT>(trap_slot<kind_device, Slot>(self,
                reinterpret_cast<std::uintptr_t>(input), reinterpret_cast<std::uintptr_t>(initial), reinterpret_cast<std::uintptr_t>(out)));
            else return static_cast<HRESULT>(trap_slot<kind_device, Slot>(self,
                reinterpret_cast<std::uintptr_t>(input), tile_mode, flags, reinterpret_cast<std::uintptr_t>(base)));
        }
        return DXGI_ERROR_UNSUPPORTED;
    };
    const auto& d = desc.standard;
    if (!d.Width || !d.Height || !d.Depth) return E_INVALIDARG;
    // Owned volumes may live in ESRAM like owned 2D textures: extension = {offset, size}, a virtual alias of the pool.
    const bool esram_request = Slot == 6 && self->legacy && d.MiscFlags == 0x20000;
    if (!self->legacy || flags || (Slot == 65 && !base) || (!esram_request && (desc.extension[0] || desc.extension[1])) || d.Usage != D3D11_USAGE_DEFAULT ||
        // Reference 1401f11e0 accepts only the 0x10000 CPU hint on placement volumes; title memory stays CPU-visible.
        (d.CPUAccessFlags & ~(Slot == 65 ? 0x10000u : 0u)) || (d.MiscFlags && !esram_request) || (esram_request && initial) || !d.BindFlags ||
        (d.BindFlags & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS))) return unsupported(__LINE__);
    TitleTextureLayout layout;
    HRESULT hr = create_xg_texture3d_layout(d.Width, d.Height, d.Depth, d.MipLevels, d.Format, d.BindFlags, layout, tile_mode);
    if (hr == DXGI_ERROR_UNSUPPORTED) return unsupported(__LINE__);
    if (FAILED(hr)) return hr;
    if (base && (reinterpret_cast<std::uintptr_t>(base) % layout.alignment ||
        reinterpret_cast<std::uintptr_t>(base) > 0xffffffffffull)) return unsupported(__LINE__);
    if (esram_request) {
        const UINT offset=desc.extension[0], requested=desc.extension[1];
        if (offset>=(32u<<20) || offset%layout.alignment) return E_INVALIDARG;
        const SIZE_T available=(std::min)(SIZE_T((32u<<20)-offset),requested ? SIZE_T(requested) : SIZE_T(32u<<20));
        if (layout.bytes>available) return unsupported(__LINE__); // As 2D: a partial DDR tail needs coherent backing first.
    }
    if (!out) return S_FALSE;
    try {
        auto texture = std::make_unique<Texture>();
        texture->vtable = texture_vtable().data(); texture->flags = 1; texture->refcount = 0;
        texture->device = self; texture->volume = true; texture->volume_desc = desc;
        texture->volume_desc.standard.MipLevels = layout.resource_desc.MipLevels;
        hr = self->d3d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&texture->creation_fence));
        if (FAILED(hr)) return hr;
        texture->canonical = base;
        if (esram_request) {
            hr=reserve_esram_alias(desc.extension[0],layout.bytes,texture->esram_reservation,texture->canonical);
            if(texture->esram_reservation)texture->allocation_owner=std::shared_ptr<void>(std::exchange(texture->esram_reservation,nullptr),release_esram_alias);
            if (FAILED(hr)) return hr;
        } else if (!base) {
            const auto allocate = reinterpret_cast<AllocateBufferMemory>(resolve_kernelx({"kernelx.dll", "XMemAlloc", 0}));
            if (!allocate) return E_NOINTERFACE;
            texture->allocation_attributes = (buffer_graphics_attributes & ~(31ull << 24)) |
                (UINT64(std::countr_zero(layout.alignment)) << 24);
            texture->canonical = allocate(layout.bytes, texture->allocation_attributes);
            if (!texture->canonical) return E_OUTOFMEMORY;
            texture->allocation_owner=own_graphics_allocation(texture->canonical,texture->allocation_attributes);
        }
        if (reinterpret_cast<std::uintptr_t>(texture->canonical) % layout.alignment ||
            reinterpret_cast<std::uintptr_t>(texture->canonical) > 0xffffffffffull) return unsupported(__LINE__);
        if (initial) {
            hr=initialize_texture(self,layout,initial,texture->canonical);
            if (FAILED(hr)) return hr;
        }
        texture->descriptor = layout.guest_descriptor;
        texture->descriptor[0] = static_cast<UINT32>(reinterpret_cast<std::uintptr_t>(texture->canonical) >> 8);
        hr = acquire_title_gpu_texture(texture->canonical, layout, self->d3d12, texture->gpu);
        if (FAILED(hr)) return hr;
        texture->gpu.allocation_owner=texture->allocation_owner;
        texture->layout=std::move(layout);
        retain_device(self); *out = texture.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
HRESULT STDMETHODCALLTYPE device_create_texture3d(Device* self, const LegacyTexture3DDesc* input,
        const D3D11_SUBRESOURCE_DATA* initial, void** out) {
    const HRESULT hr=create_texture3d<6>(self, input, initial, UINT_MAX, 0, nullptr, out);
    static std::atomic<UINT> failures{0};LegacyTexture3DDesc desc{};SIZE_T read=0;
    if(FAILED(hr) && failures.fetch_add(1)<16 && input && ReadProcessMemory(GetCurrentProcess(),input,&desc,sizeof desc,&read) && read==sizeof desc) {
        const auto& d=desc.standard;
        std::fprintf(stderr,"xone-era: CreateTexture3D failed 0x%08lX %ux%ux%u mips=%u format=%u usage=%u bind=0x%X cpu=0x%X misc=0x%X initial=%u\n",
            hr,d.Width,d.Height,d.Depth,d.MipLevels,d.Format,d.Usage,d.BindFlags,d.CPUAccessFlags,d.MiscFlags,initial!=nullptr);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE device_create_placement_texture3d(Device* self, const LegacyTexture3DDesc* input,
        UINT tile_mode, UINT flags, void* base, void** out) {
    return create_texture3d<65>(self, input, nullptr, tile_mode, flags, base, out);
}

BufferView::~BufferView() {
    if (metadata_texture) texture_release(metadata_texture);
    if (counter_buffer) buffer_release(counter_buffer);
    if (resource) reinterpret_cast<ULONG (STDMETHODCALLTYPE*)(GraphicsObject*)>(resource->vtable[2])(resource);
}
HRESULT STDMETHODCALLTYPE view_query(BufferView* self, REFIID iid, void** out) {
    if (self->view_type == 0)
        return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child,
            __uuidof(ID3D11View), __uuidof(ID3D11RenderTargetView)});
    if (self->view_type == 2)
        return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child,
            __uuidof(ID3D11View), __uuidof(ID3D11ShaderResourceView)});
    if (self->view_type == 1)
        return query(self,iid,out,{iid_unknown,iid_graphics_unknown,iid_device_child,
            __uuidof(ID3D11View),__uuidof(ID3D11DepthStencilView)});
    // The standard UAV IID is present in the original QI table at 1801192c8.
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child,
        __uuidof(ID3D11View), __uuidof(ID3D11UnorderedAccessView)});
}
ULONG STDMETHODCALLTYPE view_add_ref(BufferView* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE view_release(BufferView* self) {
    const ULONG left = InterlockedDecrement(counter(self));
    if (!left) { auto* device = self->device; delete self; release_device(device); }
    return left;
}
void STDMETHODCALLTYPE view_get_device(BufferView* self, void** out) {
    if (!out) return;
    add_ref(self->device); *out = self->device;
}
void STDMETHODCALLTYPE view_get_resource(BufferView* self, void** out) {
    if (!out) return;
    reinterpret_cast<ULONG (STDMETHODCALLTYPE*)(GraphicsObject*)>(self->resource->vtable[1])(self->resource); *out = self->resource;
}
void STDMETHODCALLTYPE uav_get_desc(BufferView* self, D3D11_UNORDERED_ACCESS_VIEW_DESC* out) { if (out) *out = self->desc; }
void STDMETHODCALLTYPE srv_get_desc(BufferView* self, D3D11_SHADER_RESOURCE_VIEW_DESC* out) { if (out) *out = self->srv_desc; }
void STDMETHODCALLTYPE rtv_get_desc(BufferView* self, D3D11_RENDER_TARGET_VIEW_DESC* out) { if (out) *out = self->rtv_desc; }
void STDMETHODCALLTYPE dsv_get_desc(BufferView* self, D3D11_DEPTH_STENCIL_VIEW_DESC* out) { if (out) *out = self->dsv_desc; }
const std::array<const void*, vtable_slots>& rtv_vtable();
HRESULT STDMETHODCALLTYPE device_create_dsv(Device* self, GraphicsObject* resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* input, void** out) {
    if (out) *out = nullptr;
    if (!resource || resource->vtable != texture_vtable().data()) return E_INVALIDARG;
    auto* texture = static_cast<Texture*>(resource);
    if (texture->device != self) return E_INVALIDARG;
    const auto& d = texture->desc.standard;
    const bool depth_stencil=(d.Format==DXGI_FORMAT_R32G8X24_TYPELESS || d.Format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT) &&
        (d.SampleDesc.Count==4 || d.SampleDesc.Count==1);
    const bool typeless_depth=d.Format==DXGI_FORMAT_R32_TYPELESS || (d.Format==DXGI_FORMAT_R16_TYPELESS && d.SampleDesc.Count==1);
    const bool multisample=d.SampleDesc.Count>1;
    if (texture->volume || texture->texture1d || (!depth_stencil && !typeless_depth && d.Format != DXGI_FORMAT_D32_FLOAT) || d.ArraySize != 1 ||
        !(d.BindFlags & D3D11_BIND_DEPTH_STENCIL)) return DXGI_ERROR_UNSUPPORTED;
    D3D11_DEPTH_STENCIL_VIEW_DESC desc{}; SIZE_T read = 0;
    if (input && (!ReadProcessMemory(GetCurrentProcess(),input,&desc,sizeof desc,&read) || read != sizeof desc)) return E_INVALIDARG;
    const auto format=depth_stencil ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT :
        d.Format==DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_D16_UNORM : typeless_depth ? DXGI_FORMAT_D32_FLOAT : d.Format;
    const auto dimension=multisample ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
    if (!input) { desc.Format = format; desc.ViewDimension = dimension; }
    if (desc.Format == DXGI_FORMAT_UNKNOWN) desc.Format = format;
    if (desc.Format != format || desc.ViewDimension != dimension ||
        (desc.Flags & ~(D3D11_DSV_READ_ONLY_DEPTH | (depth_stencil ? D3D11_DSV_READ_ONLY_STENCIL : 0)))) return DXGI_ERROR_UNSUPPORTED;
    if (!multisample && desc.Texture2D.MipSlice >= d.MipLevels) return E_INVALIDARG;
    if (!out) return S_FALSE;
    try {
        static const auto table = [] {
            auto t = rtv_vtable(); t[9] = reinterpret_cast<const void*>(&dsv_get_desc); return t;
        }();
        auto view = std::make_unique<BufferView>();
        view->vtable = table.data(); view->flags = self->legacy ? 1 : 0; view->refcount = self->legacy ? 0 : 1;
        view->device = self; view->view_type = 1; view->dsv_desc = desc; // Original 180026b40 public type.
        const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_DSV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        const HRESULT hr = allocate_cpu_descriptor(self->d3d12,self->cpu_descriptors[heap.Type],heap.Type,view->heap);
        if (FAILED(hr)) return hr;
        view->host = view->heap.handle;
        D3D12_DEPTH_STENCIL_VIEW_DESC native{};
        native.Format = desc.Format; native.ViewDimension = multisample ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
        native.Flags = static_cast<D3D12_DSV_FLAGS>(desc.Flags);
        if (!multisample) native.Texture2D.MipSlice = desc.Texture2D.MipSlice;
        self->d3d12->CreateDepthStencilView(texture->gpu.resource,&native,view->host);
        texture_add_ref(texture); view->resource = resource; retain_device(self); *out = view.release(); return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
const std::array<const void*, vtable_slots>& rtv_vtable() {
    static const auto table = [] {
        auto t = traps<kind_rtv>();
        t[0] = reinterpret_cast<const void*>(&view_query);
        t[1] = reinterpret_cast<const void*>(&view_add_ref);
        t[2] = reinterpret_cast<const void*>(&view_release);
        t[3] = reinterpret_cast<const void*>(&view_get_device);
        t[8] = reinterpret_cast<const void*>(&view_get_resource);
        t[9] = reinterpret_cast<const void*>(&rtv_get_desc);
        return t;
    }();
    return table;
}
bool typeless_color(DXGI_FORMAT format) {
    return format==DXGI_FORMAT_R8_TYPELESS || format==DXGI_FORMAT_R10G10B10A2_TYPELESS || format==DXGI_FORMAT_R8G8B8A8_TYPELESS;
}
bool typed_color_view(DXGI_FORMAT resource, DXGI_FORMAT view) {
    return (resource==DXGI_FORMAT_R8_TYPELESS && (view==DXGI_FORMAT_R8_UINT || view==DXGI_FORMAT_R8_UNORM || view==DXGI_FORMAT_R8_SNORM)) ||
        (resource==DXGI_FORMAT_R10G10B10A2_TYPELESS && (view==DXGI_FORMAT_R10G10B10A2_UNORM || view==DXGI_FORMAT_R10G10B10A2_UINT)) ||
        (resource==DXGI_FORMAT_R8G8B8A8_TYPELESS && (view==DXGI_FORMAT_R8G8B8A8_UNORM || view==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
            view==DXGI_FORMAT_R8G8B8A8_UINT || view==DXGI_FORMAT_R8G8B8A8_SNORM));
}
HRESULT texture_view_descriptor(Texture* texture, DXGI_FORMAT format, std::array<UINT32,8>& descriptor, bool packed_uav=false) {
    const auto& d=texture->desc.standard;
    const auto& v=texture->volume_desc.standard;
    const auto source_format=texture->volume ? v.Format:d.Format;
    if (format==source_format) { descriptor=texture->descriptor; return S_OK; }
    const bool packed=packed_uav && source_format==DXGI_FORMAT_R10G10B10A2_TYPELESS && format==DXGI_FORMAT_R32_UINT;
    if ((!typed_color_view(source_format,format) && !packed) || texture->layout.tile_mode==UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
    TitleTextureLayout typed;
    HRESULT hr=texture->volume ? create_xg_texture3d_layout(v.Width,v.Height,v.Depth,v.MipLevels,format,v.BindFlags,typed,texture->layout.tile_mode):
        create_xg_texture_layout(d.Width,d.Height,d.MipLevels,d.ArraySize,format,texture->layout.tile_mode,typed,d.BindFlags,d.SampleDesc.Count);
    if (FAILED(hr)) return hr;
    if (typed.bytes!=texture->layout.bytes || typed.alignment!=texture->layout.alignment) return DXGI_ERROR_UNSUPPORTED;
    descriptor=typed.guest_descriptor;
    descriptor[0]+=static_cast<UINT32>(reinterpret_cast<std::uintptr_t>(texture->canonical)>>8);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE device_create_rtv(Device* self, GraphicsObject* resource, const D3D11_RENDER_TARGET_VIEW_DESC* input, void** out) {
    if (out) *out = nullptr;
    if (!resource || resource->vtable != texture_vtable().data()) return E_INVALIDARG;
    auto* texture = static_cast<Texture*>(resource);
    if (texture->device != self) return E_INVALIDARG;
    const auto unsupported = [&]() -> HRESULT {
        if (stop_on_missing_service()) return static_cast<HRESULT>(trap_slot<kind_device, 9>(self,
            reinterpret_cast<std::uintptr_t>(resource), reinterpret_cast<std::uintptr_t>(input), reinterpret_cast<std::uintptr_t>(out)));
        return DXGI_ERROR_UNSUPPORTED;
    };
    const auto& d = texture->desc.standard;
    if (texture->volume || texture->texture1d || !(d.BindFlags & D3D11_BIND_RENDER_TARGET)) return unsupported();
    const bool multisample = d.SampleDesc.Count > 1;
    const bool array=d.ArraySize>1;
    const auto dimension = multisample ? (array ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:D3D11_RTV_DIMENSION_TEXTURE2DMS) : (array ? D3D11_RTV_DIMENSION_TEXTURE2DARRAY:D3D11_RTV_DIMENSION_TEXTURE2D);
    D3D11_RENDER_TARGET_VIEW_DESC desc{}; SIZE_T read = 0;
    if (input && (!ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc)) return E_INVALIDARG;
    if (!input) {
        desc.Format=d.Format;desc.ViewDimension=dimension;
        if(array){if(multisample)desc.Texture2DMSArray.ArraySize=d.ArraySize;else desc.Texture2DArray.ArraySize=d.ArraySize;}
    }
    if (desc.Format == DXGI_FORMAT_UNKNOWN) desc.Format = d.Format;
    if ((desc.Format != d.Format && !typed_color_view(d.Format,desc.Format)) || typeless_color(desc.Format) || desc.ViewDimension != dimension) return unsupported();
    if (!multisample && !self->legacy && desc.Texture2D.MipSlice>=d.MipLevels)return E_INVALIDARG;
    const UINT mip=multisample ? 0:(std::min)(desc.Texture2D.MipSlice,d.MipLevels-1);
    UINT first=0,count=1;
    if(array) {
        const UINT requested_first=multisample ? desc.Texture2DMSArray.FirstArraySlice:desc.Texture2DArray.FirstArraySlice;
        const UINT requested_count=multisample ? desc.Texture2DMSArray.ArraySize:desc.Texture2DArray.ArraySize;
        if(!requested_count || (!self->legacy && requested_first>=d.ArraySize))return E_INVALIDARG;
        first=(std::min)(requested_first,d.ArraySize-1);
        count=(std::min)(requested_count,d.ArraySize-first);
    }
    if (!out) return S_FALSE;
    try {
        auto view = std::make_unique<BufferView>();
        view->vtable = rtv_vtable().data(); view->flags = self->legacy ? 1 : 0; view->refcount = self->legacy ? 0 : 1;
        view->device = self; view->view_type = 0;
        view->rtv_desc=desc;
        const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        const HRESULT hr = allocate_cpu_descriptor(self->d3d12,self->cpu_descriptors[heap.Type],heap.Type,view->heap);
        if (FAILED(hr)) return hr;
        view->host = view->heap.handle;
        D3D12_RENDER_TARGET_VIEW_DESC native{};
        native.Format = desc.Format;
        native.ViewDimension = multisample ? (array ? D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:D3D12_RTV_DIMENSION_TEXTURE2DMS) : (array ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY:D3D12_RTV_DIMENSION_TEXTURE2D);
        if(array) {
            if(multisample){native.Texture2DMSArray.FirstArraySlice=first;native.Texture2DMSArray.ArraySize=count;}
            else {native.Texture2DArray.MipSlice=mip;native.Texture2DArray.FirstArraySlice=first;native.Texture2DArray.ArraySize=count;}
        }else if(!multisample)native.Texture2D.MipSlice=mip;
        self->d3d12->CreateRenderTargetView(texture->gpu.resource, &native, view->host);
        texture_add_ref(texture); view->resource = texture;
        retain_device(self); *out = view.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
const std::array<const void*, vtable_slots>& srv_vtable() {
    static const auto table = [] {
        auto t = traps<kind_srv>();
        t[0] = reinterpret_cast<const void*>(&view_query);
        t[1] = reinterpret_cast<const void*>(&view_add_ref);
        t[2] = reinterpret_cast<const void*>(&view_release);
        t[3] = reinterpret_cast<const void*>(&view_get_device);
        t[8] = reinterpret_cast<const void*>(&view_get_resource);
        t[9] = reinterpret_cast<const void*>(&srv_get_desc);
        return t;
    }();
    return table;
}
const std::array<const void*, vtable_slots>& uav_vtable() {
    static const auto table = [] {
        auto t = traps<kind_uav>();
        t[0] = reinterpret_cast<const void*>(&view_query);
        t[1] = reinterpret_cast<const void*>(&view_add_ref);
        t[2] = reinterpret_cast<const void*>(&view_release);
        t[3] = reinterpret_cast<const void*>(&view_get_device);
        t[8] = reinterpret_cast<const void*>(&view_get_resource);
        t[9] = reinterpret_cast<const void*>(&uav_get_desc);
        return t;
    }();
    return table;
}
HRESULT rebase_texture_uav_descriptor(Texture*,UINT,UINT,UINT,std::array<UINT32,8>&);
HRESULT create_texture_uav(Device* self, Texture* texture, const D3D11_UNORDERED_ACCESS_VIEW_DESC* input, void** out) {
    if (texture->device!=self) return E_INVALIDARG;
    const auto unsupported=[&]() -> HRESULT {
        if (stop_on_missing_service()) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC view{}; SIZE_T bytes=0;
            if (input) ReadProcessMemory(GetCurrentProcess(),input,&view,sizeof view,&bytes);
            const auto& source=texture->desc.standard;
            const auto& volume=texture->volume_desc.standard;
            std::fprintf(stderr,"xone-era: texture UAV unsupported: resource format %u %ux%u mips %u array %u samples %u volume %u; view format %u dimension %u mip %u\n",
                texture->volume ? volume.Format : source.Format,texture->volume ? volume.Width : source.Width,
                texture->volume ? volume.Height : source.Height,texture->volume ? volume.MipLevels : source.MipLevels,
                texture->volume ? 1u : source.ArraySize,texture->volume ? 1u : source.SampleDesc.Count,
                texture->volume ? 1u : 0u,view.Format,view.ViewDimension,view.Texture2D.MipSlice);
        }
        if (stop_on_missing_service()) return static_cast<HRESULT>(trap_slot<kind_device,8>(self,
            reinterpret_cast<std::uintptr_t>(texture),reinterpret_cast<std::uintptr_t>(input),reinterpret_cast<std::uintptr_t>(out)));
        return DXGI_ERROR_UNSUPPORTED;
    };
    const auto& d=texture->desc.standard;
    const auto& v=texture->volume_desc.standard;
    if (texture->texture1d) return unsupported(); // 1D UAV views are not ported yet.
    const auto format=texture->volume ? v.Format : d.Format;
    const bool array=!texture->volume && d.ArraySize>1;
    const auto dimension=texture->volume ? D3D11_UAV_DIMENSION_TEXTURE3D :
        array ? D3D11_UAV_DIMENSION_TEXTURE2DARRAY : D3D11_UAV_DIMENSION_TEXTURE2D;
    if (!((texture->volume ? v.BindFlags : d.BindFlags)&D3D11_BIND_UNORDERED_ACCESS)) return E_INVALIDARG;
    if (!texture->volume && d.SampleDesc.Count!=1) return unsupported();
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc{}; SIZE_T read=0;
    if (input && (!ReadProcessMemory(GetCurrentProcess(),input,&desc,sizeof desc,&read) || read!=sizeof desc)) return E_INVALIDARG;
    if (!input) {
        desc.Format=format; desc.ViewDimension=dimension;
        if (texture->volume) desc.Texture3D.WSize=UINT_MAX;
        else if (array) desc.Texture2DArray.ArraySize=d.ArraySize;
    }
    if (desc.Format==DXGI_FORMAT_UNKNOWN) desc.Format=format;
    const bool packed=!texture->volume && format==DXGI_FORMAT_R10G10B10A2_TYPELESS && desc.Format==DXGI_FORMAT_R32_UINT;
    if (typeless_color(desc.Format) || (desc.Format!=format && !typed_color_view(format,desc.Format) && !packed) ||
        desc.ViewDimension!=dimension) return unsupported();
    const UINT mip=desc.Texture2D.MipSlice;
    if (mip>=(texture->volume ? v.MipLevels:d.MipLevels)) return E_INVALIDARG;
    UINT first=0,count=1;
    if (array) {
        first=desc.Texture2DArray.FirstArraySlice;
        if (first>=d.ArraySize || !desc.Texture2DArray.ArraySize) return E_INVALIDARG;
        count=desc.Texture2DArray.ArraySize==UINT_MAX ? d.ArraySize-first:desc.Texture2DArray.ArraySize;
        if (count>d.ArraySize-first) return E_INVALIDARG;
    }
    if (texture->volume) {
        const UINT depth=(std::max)(1u,v.Depth>>mip);
        if (desc.Texture3D.FirstWSlice>=depth || !desc.Texture3D.WSize ||
            (desc.Texture3D.WSize!=UINT_MAX && desc.Texture3D.WSize>depth-desc.Texture3D.FirstWSlice)) return E_INVALIDARG;
        first=desc.Texture3D.FirstWSlice;
        count=desc.Texture3D.WSize==UINT_MAX ? depth-first:desc.Texture3D.WSize;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc.Format};
    HRESULT hr=self->d3d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support);
    if (FAILED(hr)) return hr;
    if (!(support.Support1&D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) || !(support.Support2&D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) return unsupported();
    if (!out) return S_FALSE;
    try {
        auto view=std::make_unique<BufferView>();
        view->vtable=uav_vtable().data(); view->flags=self->legacy ? 1 : 0; view->refcount=self->legacy ? 0 : 1;
        view->device=self; view->view_type=3; view->desc=desc; view->allocation_start=texture->canonical;
        hr=texture_view_descriptor(texture,desc.Format,view->descriptor,packed);
        if (FAILED(hr)) return hr;
        hr=rebase_texture_uav_descriptor(texture,mip,first,count,view->descriptor);
        if (FAILED(hr)) return hr;
        const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        hr=allocate_cpu_descriptor(self->d3d12,self->cpu_descriptors[heap.Type],heap.Type,view->heap);
        if (FAILED(hr)) return hr;
        view->host=view->heap.handle;
        D3D12_UNORDERED_ACCESS_VIEW_DESC native{};
        native.Format=desc.Format;
        native.ViewDimension=texture->volume ? D3D12_UAV_DIMENSION_TEXTURE3D :
            array ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
        if (texture->volume) {native.Texture3D.MipSlice=mip;native.Texture3D.FirstWSlice=first;native.Texture3D.WSize=count;}
        else if (array) {native.Texture2DArray.MipSlice=mip;native.Texture2DArray.FirstArraySlice=first;native.Texture2DArray.ArraySize=count;}
        else native.Texture2D.MipSlice=mip;
        self->d3d12->CreateUnorderedAccessView(texture->gpu.resource,nullptr,&native,view->host);
        texture_add_ref(texture); view->resource=texture;
        retain_device(self); *out=view.release(); return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
HRESULT typed_buffer_format(DXGI_FORMAT format,UINT& element,UINT& encoding);
HRESULT create_uav(Device* self, GraphicsObject* input_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC* input, void** out,Buffer* counter=nullptr) {
    if (out) *out = nullptr;
    if(counter && (counter->device!=self || counter->desc.standard.ByteWidth!=4 || counter->desc.standard.Usage!=D3D11_USAGE_DEFAULT ||
        counter->desc.standard.BindFlags!=D3D11_BIND_UNORDERED_ACCESS || counter->desc.standard.CPUAccessFlags || counter->desc.standard.MiscFlags ||
        counter->desc.standard.StructureByteStride || !counter->gpu.resource || counter->gpu.size!=4 || counter->gpu.offset%D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT ||
        !input_resource || input_resource->vtable!=buffer_vtable().data()))return E_INVALIDARG;
    if (input_resource && input_resource->vtable==texture_vtable().data()) return create_texture_uav(self,static_cast<Texture*>(input_resource),input,out);
    if (!input_resource || input_resource->vtable!=buffer_vtable().data()) return E_INVALIDARG;
    auto* resource=static_cast<Buffer*>(input_resource);
    if (resource->device != self ||
        !(resource->desc.standard.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) return E_INVALIDARG;
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    SIZE_T read = 0;
    const auto& source = resource->desc.standard;
    const bool structured = (source.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) != 0;
    if (input && (!ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc)) return E_INVALIDARG;
    if(input && desc.ViewDimension!=D3D11_UAV_DIMENSION_BUFFER)return E_INVALIDARG;
    const auto unsupported = [&](const char* reason) -> HRESULT {
        if (stop_on_missing_service()) {
            std::fprintf(stderr, "xone-era: UAV unsupported: %s; shared offset 0x%llX stride %u\n", reason,
                static_cast<unsigned long long>(resource->gpu.offset), source.StructureByteStride);
            return static_cast<HRESULT>(trap_slot<kind_device, 8>(self,
                reinterpret_cast<std::uintptr_t>(resource), reinterpret_cast<std::uintptr_t>(input), reinterpret_cast<std::uintptr_t>(out)));
        }
        return DXGI_ERROR_UNSUPPORTED;
    };
    const bool raw = input && (desc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW);
    if (raw) {
        if (structured || !(source.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) ||
            desc.Format != DXGI_FORMAT_R32_TYPELESS || desc.Buffer.Flags != D3D11_BUFFER_UAV_FLAG_RAW)
            return E_INVALIDARG;
    }
    UINT element=raw ? 4:source.StructureByteStride,encoding=0;
    if(!raw && !structured) {
        if(!input || desc.Buffer.Flags || desc.Format==DXGI_FORMAT_UNKNOWN)return E_INVALIDARG; // Reference 14047db00 requires an explicit typed description.
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc.Format};
        auto hr=self->d3d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support);if(FAILED(hr))return hr;
        if(!(support.Support1&D3D12_FORMAT_SUPPORT1_BUFFER) || !(support.Support1&D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) ||
            !(support.Support2&D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))return unsupported("typed buffer format");
        hr=typed_buffer_format(desc.Format,element,encoding);if(FAILED(hr))return hr;
    }
    const UINT records = source.ByteWidth / element;
    if (!input) { desc.Format = DXGI_FORMAT_UNKNOWN; desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; desc.Buffer.NumElements = records; }
    if (desc.ViewDimension != D3D11_UAV_DIMENSION_BUFFER) return E_INVALIDARG;
    if (structured && (desc.Format != DXGI_FORMAT_UNKNOWN || (desc.Buffer.Flags & ~(D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER)))) return unsupported("format or flags");
    if (desc.Buffer.Flags == (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER)) return E_INVALIDARG;
    if(counter && !(desc.Buffer.Flags&(D3D11_BUFFER_UAV_FLAG_APPEND|D3D11_BUFFER_UAV_FLAG_COUNTER)))return E_INVALIDARG;
    const UINT count = structured && !desc.Buffer.FirstElement && !desc.Buffer.NumElements ? records : desc.Buffer.NumElements;
    if (!count || desc.Buffer.FirstElement >= records || count > records - desc.Buffer.FirstElement) return E_INVALIDARG;
    if (raw ? (resource->gpu.offset + UINT64(desc.Buffer.FirstElement) * element) % 16 != 0 : resource->gpu.offset % element != 0)
        return unsupported("suballocation offset is not aligned to the view");
    if (!out) return S_FALSE;
    try {
        auto view = std::make_unique<BufferView>();
        view->vtable = uav_vtable().data(); view->flags = self->legacy ? 1:0; view->refcount = self->legacy ? 0:1;
        view->device = self; view->desc = desc; view->allocation_start = resource->allocation_start;
        const UINT64 address = reinterpret_cast<std::uintptr_t>(resource->allocation_start) + UINT64(desc.Buffer.FirstElement) * element;
        if (address > 0xffffffffffull) return unsupported("GPU address exceeds native descriptor range");
        std::copy(resource->descriptor.begin(), resource->descriptor.end(), view->descriptor.begin());
        view->descriptor[0] = static_cast<UINT32>(address);
        view->descriptor[1] = (view->descriptor[1] & 0xffffff00) | static_cast<UINT32>(address >> 32);
        view->descriptor[2] = raw ? count * 4 : count;
        // Native 1800af700 routes raw UAVs through the same 1800997b0 byte descriptor as raw SRVs.
        if (raw) { view->descriptor[1] &= 255; view->descriptor[3] = 0x24fac; }
        else if(!structured) {
            // Native 1800af700 uses 180099860 for typed UAVs, with the same format/selectors as SRVs.
            view->descriptor[1]=(view->descriptor[1]&~0x3fff0000u)|(element<<16);
            view->descriptor[3]=(view->descriptor[3]&0xfff80000u)|encoding;
        }
        HRESULT hr = S_OK;
        if (desc.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER)) {
            if(counter){buffer_add_ref(counter);view->counter_buffer=counter;}
            else {
                const UINT zero = 0;
                const D3D11_SUBRESOURCE_DATA initial{&zero, 0, 0};
                const LegacyBufferDesc counter_desc{{4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0}, 0};
                void* counter_object = nullptr;
                hr = device_create_buffer(self, &counter_desc, &initial, &counter_object);
                if (FAILED(hr)) return hr;
                view->counter_buffer = static_cast<Buffer*>(counter_object);
            }
            if (view->counter_buffer->gpu.offset % D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT) return unsupported("counter suballocation alignment");
        }
        const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        hr = allocate_cpu_descriptor(self->d3d12,self->cpu_descriptors[heap.Type],heap.Type,view->heap);
        if (FAILED(hr)) return hr;
        view->host = view->heap.handle;
        D3D12_UNORDERED_ACCESS_VIEW_DESC native{};
        native.Format = raw ? DXGI_FORMAT_R32_TYPELESS : structured ? DXGI_FORMAT_UNKNOWN:desc.Format; native.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        native.Buffer.FirstElement = resource->gpu.offset / element + desc.Buffer.FirstElement;
        native.Buffer.NumElements = count; native.Buffer.StructureByteStride = structured ? element:0;
        native.Buffer.Flags = raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
        if (view->counter_buffer) native.Buffer.CounterOffsetInBytes = view->counter_buffer->gpu.offset;
        self->d3d12->CreateUnorderedAccessView(resource->gpu.resource,
            view->counter_buffer ? view->counter_buffer->gpu.resource : nullptr, &native, view->host);
        if(!structured && !raw && graphics_diagnostics.load()) {
            static std::atomic<UINT> observations{0};
            if(observations.fetch_add(1)<8)std::fprintf(stderr,"xone-era: typed buffer UAV format=%u first=%u elements=%u element_bytes=%u\n",desc.Format,desc.Buffer.FirstElement,count,element);
        }
        buffer_add_ref(resource); view->resource = resource;
        retain_device(self); *out = view.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT STDMETHODCALLTYPE device_create_uav(Device* self,GraphicsObject* resource,const D3D11_UNORDERED_ACCESS_VIEW_DESC* input,void** out) {
    return create_uav(self,resource,input,out);
}
HRESULT STDMETHODCALLTYPE device_create_buffer_srv(Device* self, Buffer* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* input, void** out) {
    if (out) *out = nullptr;
    if (!resource || resource->vtable != buffer_vtable().data() || resource->device != self ||
        !(resource->desc.standard.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return E_INVALIDARG;
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    SIZE_T read = 0;
    const auto& source = resource->desc.standard;
    if (input && (!ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc)) return E_INVALIDARG;
    const auto unsupported = [&]() -> HRESULT {
        if (stop_on_missing_service()) return static_cast<HRESULT>(trap_slot<kind_device, 7>(self,
            reinterpret_cast<std::uintptr_t>(resource), reinterpret_cast<std::uintptr_t>(input), reinterpret_cast<std::uintptr_t>(out)));
        return DXGI_ERROR_UNSUPPORTED;
    };
    const bool structured=(source.MiscFlags&D3D11_RESOURCE_MISC_BUFFER_STRUCTURED)!=0;
    const bool raw=input && desc.ViewDimension==D3D11_SRV_DIMENSION_BUFFEREX && (desc.BufferEx.Flags&D3D11_BUFFEREX_SRV_FLAG_RAW);
    UINT element=structured ? source.StructureByteStride:4,encoding=0;
    if(!input && !structured)return E_INVALIDARG; // Reference 14047c5b0 requires a description for unstructured buffers.
    if(raw) {
        if(structured || !(source.MiscFlags&D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) ||
            desc.Format!=DXGI_FORMAT_R32_TYPELESS || desc.BufferEx.Flags!=D3D11_BUFFEREX_SRV_FLAG_RAW)return unsupported();
    } else if(structured) {
        // Reference 14047c5b0 handles BUFFER and BUFFEREX together; no RAW means structured stride.
        if(input && (desc.Format!=DXGI_FORMAT_UNKNOWN ||
            (desc.ViewDimension!=D3D11_SRV_DIMENSION_BUFFER && desc.ViewDimension!=D3D11_SRV_DIMENSION_BUFFEREX) ||
            (desc.ViewDimension==D3D11_SRV_DIMENSION_BUFFEREX && desc.BufferEx.Flags)))return unsupported();
    } else {
        if((desc.ViewDimension!=D3D11_SRV_DIMENSION_BUFFER && desc.ViewDimension!=D3D11_SRV_DIMENSION_BUFFEREX) ||
            (desc.ViewDimension==D3D11_SRV_DIMENSION_BUFFEREX && desc.BufferEx.Flags))return E_INVALIDARG;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc.Format};
        HRESULT hr=self->d3d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support);
        if(FAILED(hr))return hr;
        if(!(support.Support1&D3D12_FORMAT_SUPPORT1_BUFFER) || !(support.Support1&D3D12_FORMAT_SUPPORT1_SHADER_LOAD))return DXGI_ERROR_UNSUPPORTED;
        hr=typed_buffer_format(desc.Format,element,encoding);if(FAILED(hr))return hr;
    }
    const UINT records = source.ByteWidth / element;
    if (!input) { desc.Format = DXGI_FORMAT_UNKNOWN; desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; desc.Buffer.NumElements = records; }
    const UINT count = structured && !desc.Buffer.FirstElement && !desc.Buffer.NumElements ? records : desc.Buffer.NumElements;
    if (!count || desc.Buffer.FirstElement >= records || count > records - desc.Buffer.FirstElement) return E_INVALIDARG;
    if (raw ? ((resource->gpu.offset+UINT64(desc.Buffer.FirstElement)*4)%16)!=0 : resource->gpu.offset%element!=0) return unsupported();
    if (!out) return S_FALSE;
    try {
        auto view = std::make_unique<BufferView>();
        view->vtable = srv_vtable().data(); view->flags = 1; view->refcount = 0;
        view->view_type = 2; view->device = self; view->allocation_start = resource->allocation_start;
        view->srv_desc=desc;
        const UINT64 address = reinterpret_cast<std::uintptr_t>(resource->allocation_start) + UINT64(desc.Buffer.FirstElement) * element;
        if (address > 0xffffffffffull) return unsupported();
        std::copy(resource->descriptor.begin(), resource->descriptor.end(), view->descriptor.begin());
        view->descriptor[0] = static_cast<UINT32>(address);
        view->descriptor[1] = (view->descriptor[1] & 0xffffff00) | static_cast<UINT32>(address >> 32);
        view->descriptor[2] = raw ? count*4 : count; // Original 1800997b0 counts raw bytes.
        if (raw) { view->descriptor[1]&=255; view->descriptor[3]=0x24fac; }
        else if(!structured) {
            view->descriptor[1]=(view->descriptor[1]&~0x3fff0000u)|(element<<16);
            view->descriptor[3]=(view->descriptor[3]&0xfff80000u)|encoding;
        }
        const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        const HRESULT hr = allocate_cpu_descriptor(self->d3d12,self->cpu_descriptors[heap.Type],heap.Type,view->heap);
        if (FAILED(hr)) return hr;
        view->host = view->heap.handle;
        D3D12_SHADER_RESOURCE_VIEW_DESC native{};
        native.Format = raw ? DXGI_FORMAT_R32_TYPELESS : structured ? DXGI_FORMAT_UNKNOWN : desc.Format; native.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        native.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        native.Buffer.FirstElement = resource->gpu.offset / element + desc.Buffer.FirstElement;
        native.Buffer.NumElements = count; native.Buffer.StructureByteStride = structured ? element : 0;
        native.Buffer.Flags=raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
        self->d3d12->CreateShaderResourceView(resource->gpu.resource, &native, view->host);
        buffer_add_ref(resource); view->resource = resource;
        retain_device(self); *out = view.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT create_srv(Device* self, GraphicsObject* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* input, void** out) {
    if (out) *out = nullptr;
    if (resource && resource->vtable == buffer_vtable().data())
        return device_create_buffer_srv(self, static_cast<Buffer*>(resource), input, out);
    if (resource && resource->vtable == texture_vtable().data()) {
        auto* texture = static_cast<Texture*>(resource);
        if (texture->device != self) return E_INVALIDARG;
        if(texture->desc.standard.Usage==D3D11_USAGE_STAGING)return E_INVALIDARG;
        const auto unsupported = [&]() -> HRESULT {
            if (stop_on_missing_service()) {
                std::fprintf(stderr, "xone-era: SRV source %s %ux%u format %u mips %u samples %u\n", texture->volume ? "3D" : "2D",
                    texture->volume ? texture->volume_desc.standard.Width : texture->desc.standard.Width,
                    texture->volume ? texture->volume_desc.standard.Height : texture->desc.standard.Height,
                    texture->volume ? texture->volume_desc.standard.Format : texture->desc.standard.Format,
                    texture->volume ? texture->volume_desc.standard.MipLevels : texture->desc.standard.MipLevels,
                    texture->volume ? 1 : texture->desc.standard.SampleDesc.Count);
                return static_cast<HRESULT>(trap_slot<kind_device, 7>(self,
                    reinterpret_cast<std::uintptr_t>(resource), reinterpret_cast<std::uintptr_t>(input), reinterpret_cast<std::uintptr_t>(out)));
            }
            return DXGI_ERROR_UNSUPPORTED;
        };
        const auto format = texture->volume ? texture->volume_desc.standard.Format : texture->desc.standard.Format;
        const UINT mips = texture->volume ? texture->volume_desc.standard.MipLevels : texture->desc.standard.MipLevels;
        const UINT binds = texture->volume ? texture->volume_desc.standard.BindFlags : texture->desc.standard.BindFlags;
        const bool multisample = !texture->volume && texture->desc.standard.SampleDesc.Count > 1;
        bool cube=!texture->volume && (texture->desc.standard.MiscFlags&D3D11_RESOURCE_MISC_TEXTURECUBE) && texture->desc.standard.ArraySize==6;
        const bool array1d=texture->texture1d && texture->desc.standard.ArraySize>1;
        bool array2d=!texture->volume && !texture->texture1d && !cube && !multisample && texture->desc.standard.ArraySize>1;
        auto dimension = texture->volume ? D3D11_SRV_DIMENSION_TEXTURE3D :
            texture->texture1d ? (array1d ? D3D11_SRV_DIMENSION_TEXTURE1DARRAY : D3D11_SRV_DIMENSION_TEXTURE1D) : cube ? D3D11_SRV_DIMENSION_TEXTURECUBE : array2d ? D3D11_SRV_DIMENSION_TEXTURE2DARRAY : multisample ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
        if (!(binds & D3D11_BIND_SHADER_RESOURCE) || (!texture->volume && !cube && !array2d && !texture->texture1d && texture->desc.standard.ArraySize != 1) ||
            format == DXGI_FORMAT_BC1_TYPELESS || format == DXGI_FORMAT_BC2_TYPELESS || format == DXGI_FORMAT_BC3_TYPELESS ||
            format == DXGI_FORMAT_BC4_TYPELESS || format == DXGI_FORMAT_BC5_TYPELESS || format == DXGI_FORMAT_BC7_TYPELESS) return unsupported();
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        SIZE_T read = 0;
        if (input && (!ReadProcessMemory(GetCurrentProcess(), input, &desc, sizeof desc, &read) || read != sizeof desc)) return E_INVALIDARG;
        // Reference 14047c5b0 case 5: array views also select cube faces or a single 2D slice.
        if(input && !texture->volume && !texture->texture1d && !multisample && desc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
            cube=false;array2d=true;dimension=D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        }
        if (!input) { desc.Format = format; desc.ViewDimension = dimension; if (!multisample) desc.Texture2D.MipLevels = mips;
            if (array1d) desc.Texture1DArray.ArraySize = texture->desc.standard.ArraySize;
            if (array2d) desc.Texture2DArray.ArraySize = texture->desc.standard.ArraySize; }
        if (array1d && desc.ViewDimension==dimension && (!desc.Texture1DArray.ArraySize || desc.Texture1DArray.FirstArraySlice>=texture->desc.standard.ArraySize ||
            desc.Texture1DArray.ArraySize>texture->desc.standard.ArraySize-desc.Texture1DArray.FirstArraySlice)) return E_INVALIDARG;
        if(array2d && desc.ViewDimension==dimension) {
            auto& range=desc.Texture2DArray;
            if(range.FirstArraySlice>=texture->desc.standard.ArraySize)return E_INVALIDARG;
            if(range.ArraySize==UINT_MAX)range.ArraySize=texture->desc.standard.ArraySize-range.FirstArraySlice;
            if(!range.ArraySize || range.ArraySize>texture->desc.standard.ArraySize-range.FirstArraySlice)return E_INVALIDARG;
        }
        if (desc.Format == DXGI_FORMAT_UNKNOWN) desc.Format = format;
        if (multisample && desc.Format == DXGI_FORMAT_R8_UINT && desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
            const auto& d = texture->desc.standard;
            if (d.SampleDesc.Count > 4 || d.SampleDesc.Quality || desc.Texture2D.MostDetailedMip ||
                (desc.Texture2D.MipLevels != 1 && desc.Texture2D.MipLevels != UINT_MAX)) return unsupported();
            if (!out) return S_FALSE;
            try {
                LegacyTexture2DDesc meta{};
                meta.standard = {d.Width, d.Height, 1, 1, DXGI_FORMAT_R8_UINT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
                TitleTextureLayout layout;
                HRESULT hr = create_xg_texture_layout(d.Width, d.Height, 1, 1, meta.standard.Format, UINT_MAX, layout, meta.standard.BindFlags);
                if (FAILED(hr)) return hr;
                void* object = nullptr;
                hr = make_texture2d(self, meta, layout, nullptr, &object);
                if (FAILED(hr)) return hr;
                std::unique_ptr<Texture, decltype(&texture_release)> metadata(static_cast<Texture*>(object), &texture_release);
                // Every fragment exists independently in our expanded MSAA resource.
                // FMASK therefore maps sample i to fragment i; quality/EQAA cases above are explicit.
                const UINT bits = std::bit_width(d.SampleDesc.Count - 1);
                UINT identity = 0;
                for (UINT sample = 0; sample < d.SampleDesc.Count; ++sample) identity |= sample << (bits * sample);
                std::vector<unsigned char> linear(SIZE_T(d.Width) * d.Height, static_cast<unsigned char>(identity));
                void* canonical = nullptr;
                hr = map_title_gpu_resource(metadata->gpu, &canonical,true);
                if (FAILED(hr)) return hr;
                hr = layout.copy(layout.context.get(), true, linear.data(), canonical, 0, d.Width, d.Width * d.Height,nullptr);
                const HRESULT unmapped = unmap_title_gpu_resource(metadata->gpu);
                if (FAILED(hr)) return hr;
                if (FAILED(unmapped)) return unmapped;
                auto view = std::make_unique<BufferView>();
                view->vtable = srv_vtable().data(); view->flags = 1; view->refcount = 0;
                view->device = self; view->view_type = 2;
                view->srv_desc.Format = desc.Format; view->srv_desc.ViewDimension = desc.ViewDimension; view->srv_desc.Texture2D.MipLevels = 1;
                view->descriptor = metadata->descriptor; view->allocation_start = metadata->canonical;
                const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                hr = allocate_cpu_descriptor(self->d3d12,self->cpu_descriptors[heap.Type],heap.Type,view->heap);
                if (FAILED(hr)) return hr;
                view->host = view->heap.handle;
                D3D12_SHADER_RESOURCE_VIEW_DESC native{};
                native.Format = DXGI_FORMAT_R8_UINT; native.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                native.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; native.Texture2D.MipLevels = 1;
                self->d3d12->CreateShaderResourceView(metadata->gpu.resource, &native, view->host);
                view->metadata_texture = metadata.release();
                texture_add_ref(texture); view->resource = texture;
                retain_device(self); *out = view.release();
                return S_OK;
            } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        }
        const bool depth_plane = (format==DXGI_FORMAT_R32G8X24_TYPELESS && multisample &&
            (desc.Format==DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || desc.Format==DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)) ||
            (format==DXGI_FORMAT_R32_TYPELESS && desc.Format==DXGI_FORMAT_R32_FLOAT) ||
            (format==DXGI_FORMAT_R16_TYPELESS && !multisample && desc.Format==DXGI_FORMAT_R16_UNORM);
        const bool stencil_plane=depth_plane && desc.Format==DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        const bool color_plane=typed_color_view(format,desc.Format);
        if ((format==DXGI_FORMAT_R32_TYPELESS || format==DXGI_FORMAT_R16_TYPELESS || format==DXGI_FORMAT_R32G8X24_TYPELESS) && !depth_plane) return unsupported();
        if (desc.ViewDimension != dimension || typeless_color(desc.Format) || (!depth_plane && !color_plane && desc.Format != format)) return unsupported();
        // Texture2D/Texture3D share the same two-UINT mip range in this ABI.
        if (!multisample) {
            if (desc.Texture2D.MostDetailedMip >= mips) return E_INVALIDARG;
            if (desc.Texture2D.MipLevels == UINT_MAX) desc.Texture2D.MipLevels = mips - desc.Texture2D.MostDetailedMip;
            if (!desc.Texture2D.MipLevels || desc.Texture2D.MipLevels > mips - desc.Texture2D.MostDetailedMip) return E_INVALIDARG;
        }
        if (!out) return S_FALSE;
        try {
            auto view = std::make_unique<BufferView>();
            view->vtable = srv_vtable().data(); view->flags = self->legacy ? 1 : 0; view->refcount = self->legacy ? 0 : 1;
            view->view_type = 2; view->device = self;
            view->srv_desc.Format = desc.Format; view->srv_desc.ViewDimension = desc.ViewDimension;
            if (!multisample) view->srv_desc.Texture2D = desc.Texture2D;
            if (array1d) view->srv_desc.Texture1DArray = desc.Texture1DArray;
            if (array2d) view->srv_desc.Texture2DArray = desc.Texture2DArray;
            view->allocation_start = texture->canonical; view->descriptor = texture->descriptor;
            // A native-only 1D texture has no guest SRD (reference 1401cb030); keep the descriptor empty.
            if (!texture->texture1d) {
            if (color_plane) {
                const HRESULT hr=texture_view_descriptor(texture,desc.Format,view->descriptor);
                if (FAILED(hr)) return hr;
            }
            if (stencil_plane) {
                view->descriptor=texture->layout.stencil_descriptor;
                if (!view->descriptor[3]) return DXGI_ERROR_UNSUPPORTED;
                view->descriptor[0]+=static_cast<UINT32>(reinterpret_cast<std::uintptr_t>(texture->canonical)>>8);
            }
            // 18009b0c0: base/last mip in word 3; first/last array slice in word 5.
            if (multisample) view->descriptor[3] &= ~0xf000u; // Preserve native log2(samples) at bits 16..19.
            else view->descriptor[3] = (view->descriptor[3] & ~0xff000u) | (desc.Texture2D.MostDetailedMip<<12) | ((desc.Texture2D.MostDetailedMip+desc.Texture2D.MipLevels-1)<<16);
            if (!texture->volume) view->descriptor[5] &= ~0x3ffffffu;
            // Reference 14047c5b0 case 5 / original 18009b0c0: first/last array slice.
            if(array2d)view->descriptor[5]|=desc.Texture2DArray.FirstArraySlice|((desc.Texture2DArray.FirstArraySlice+desc.Texture2DArray.ArraySize-1)<<13);
            if (cube) {
                if ((view->descriptor[3]>>28)!=13) return DXGI_ERROR_UNSUPPORTED;
                // Original 1800b0320 -> 18009af70 keeps faces 0..5 and encodes
                // the last cube (last face / 6) in word 4.
                view->descriptor[5]|=5u<<13;
                view->descriptor[3]=(view->descriptor[3]&0x0fffffffu)|0xb0000000u;
                view->descriptor[4]&=~0x1fffu;
            }
            }
            const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            const HRESULT hr = allocate_cpu_descriptor(self->d3d12,self->cpu_descriptors[heap.Type],heap.Type,view->heap);
            if (FAILED(hr)) return hr;
            view->host = view->heap.handle;
            D3D12_SHADER_RESOURCE_VIEW_DESC native{};
            native.Format = desc.Format;
            native.ViewDimension = texture->volume ? D3D12_SRV_DIMENSION_TEXTURE3D :
                texture->texture1d ? (array1d ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D) : cube ? D3D12_SRV_DIMENSION_TEXTURECUBE : array2d ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : multisample ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
            native.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            // Xbox exposes the physical R8 stencil plane as X. D3D12's typed
            // X32_G8 view supplies stencil in G; retain native zero/one channels.
            if (stencil_plane) native.Shader4ComponentMapping=D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
                D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
                D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
            if (texture->volume) {native.Texture3D.MostDetailedMip=desc.Texture3D.MostDetailedMip;native.Texture3D.MipLevels=desc.Texture3D.MipLevels;}
            else if (array1d) {native.Texture1DArray.MostDetailedMip=desc.Texture1DArray.MostDetailedMip;native.Texture1DArray.MipLevels=desc.Texture1DArray.MipLevels;
                native.Texture1DArray.FirstArraySlice=desc.Texture1DArray.FirstArraySlice;native.Texture1DArray.ArraySize=desc.Texture1DArray.ArraySize;}
            else if (texture->texture1d) {native.Texture1D.MostDetailedMip=desc.Texture1D.MostDetailedMip;native.Texture1D.MipLevels=desc.Texture1D.MipLevels;}
            else if (cube) {native.TextureCube.MostDetailedMip=desc.TextureCube.MostDetailedMip;native.TextureCube.MipLevels=desc.TextureCube.MipLevels;}
            else if (array2d) {native.Texture2DArray.MostDetailedMip=desc.Texture2DArray.MostDetailedMip;native.Texture2DArray.MipLevels=desc.Texture2DArray.MipLevels;
                native.Texture2DArray.FirstArraySlice=desc.Texture2DArray.FirstArraySlice;native.Texture2DArray.ArraySize=desc.Texture2DArray.ArraySize;}
            else if (!multisample) {native.Texture2D.MostDetailedMip=desc.Texture2D.MostDetailedMip;native.Texture2D.MipLevels=desc.Texture2D.MipLevels;}
            self->d3d12->CreateShaderResourceView(texture->gpu.resource, &native, view->host);
            view->native_srv = native;
            texture_add_ref(texture); view->resource = texture;
            retain_device(self); *out = view.release();
            return S_OK;
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    }
    return E_INVALIDARG;
}

HRESULT STDMETHODCALLTYPE device_create_srv(Device* self,GraphicsObject* resource,const D3D11_SHADER_RESOURCE_VIEW_DESC* input,void** out) {
    const HRESULT hr=create_srv(self,resource,input,out);
    if(FAILED(hr)) {
        static std::atomic<UINT> failures{0};D3D11_SHADER_RESOURCE_VIEW_DESC desc{};SIZE_T read=0;
        if(failures.fetch_add(1)<32) {
            const bool readable=input && ReadProcessMemory(GetCurrentProcess(),input,&desc,sizeof desc,&read) && read==sizeof desc;
            std::fprintf(stderr,"xone-era: CreateShaderResourceView failed 0x%08lX caller=%p resource=%p descriptor=%u format=%u dimension=%u\n",
                hr,_ReturnAddress(),resource,readable,desc.Format,desc.ViewDimension);
        }
    }
    return hr;
}
constexpr UINT64 dma_sequence_mask = (UINT64{1} << 48) - 1;
std::shared_ptr<DmaEngine> dma_fence_engine(Device* device, UINT64 token, UINT64& value) {
    const UINT64 selector = token >> 48;
    value = token & dma_sequence_mask;
    std::lock_guard lock(device->ownership);
    if (selector >= device->dma.size() || !value || !device->dma[selector] ||
        value > device->dma[selector]->issued.load()) default_trap("invalid DMA fence", 60);
    return device->dma[selector];
}
HRESULT copy_resource(Context*,GraphicsObject*,GraphicsObject*,const ResourceCopyRegion*);
HRESULT execute_insert_fence(Context*,UINT,UINT64&);
HRESULT dma_cpu_access(const void* address,SIZE_T bytes,bool write) {
    const auto start=reinterpret_cast<UINT64>(address);
    if(!start || start>=(UINT64{1}<<40) || bytes>(UINT64{1}<<40)-start)return E_INVALIDARG;
    const auto hr=prepare_title_cpu_access(address,bytes,write);if(FAILED(hr))return hr;
    for(UINT64 cursor=start;cursor<start+bytes;) {
        MEMORY_BASIC_INFORMATION region{};
        if(!VirtualQuery(reinterpret_cast<void*>(cursor),&region,sizeof region) || region.State!=MEM_COMMIT ||
           (region.Protect&(PAGE_GUARD|PAGE_NOACCESS)) ||
           !(region.Protect&(write ? PAGE_READWRITE|PAGE_WRITECOPY|PAGE_EXECUTE_READWRITE|PAGE_EXECUTE_WRITECOPY :
               PAGE_READONLY|PAGE_READWRITE|PAGE_WRITECOPY|PAGE_EXECUTE_READ|PAGE_EXECUTE_READWRITE|PAGE_EXECUTE_WRITECOPY)))return E_INVALIDARG;
        cursor=reinterpret_cast<UINT64>(region.BaseAddress)+region.RegionSize;
    }
    return S_OK;
}
HRESULT dma_decompress(const DmaOperation& operation) try {
    auto hr=dma_cpu_access(operation.lz_source,operation.lz_bytes,false);if(FAILED(hr))return hr;
    std::vector<std::uint8_t> source(operation.lz_bytes),decoded;
    SIZE_T read=0;
    if(!ReadProcessMemory(GetCurrentProcess(),operation.lz_source,source.data(),source.size(),&read) || read!=source.size())return E_INVALIDARG;
    hr=decode_dma_lz(source,decoded);if(FAILED(hr))return hr;
    hr=dma_cpu_access(operation.lz_destination,decoded.size(),true);if(FAILED(hr))return hr;
    if(!decoded.empty())std::memcpy(operation.lz_destination,decoded.data(),decoded.size());
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
// Reference 140575a60 checks for pending work before a CPU fill. A signal
// at the very end of this copy queue already orders all preceding operations.
HRESULT wait_dma_prefix(Device* device,DmaEngine& engine) {
    using Tail=DmaEngine::Tail;
    if(engine.tail==Tail::unknown) {
        if(!engine.drain) {
            const auto hr=device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&engine.drain));
            if(FAILED(hr))return hr;
        }
        if(engine.drained>=UINT64_MAX-1)return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        const auto hr=engine.queue->Signal(engine.drain.Get(),engine.drained+1);
        if(FAILED(hr))return hr;
        ++engine.drained;engine.tail=Tail::drain;
        if(frame_timing())++dma_cpu_drains;
    }
    const bool own=engine.tail==Tail::signal;
    auto* fence=own ? engine.fence.Get():engine.drain.Get();
    const UINT64 value=own ? engine.submitted.load():engine.drained;
    auto completed=fence->GetCompletedValue();
    if(completed<value) {
        Microsoft::WRL::Wrappers::Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if(!event.IsValid())return HRESULT_FROM_WIN32(GetLastError());
        const auto hr=fence->SetEventOnCompletion(value,event.Get());if(FAILED(hr))return hr;
        if(WaitForSingleObject(event.Get(),5000)!=WAIT_OBJECT_0)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        completed=fence->GetCompletedValue();
    }
    if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
    return completed>=value ? S_OK:E_FAIL;
}
HRESULT dma_submit_locked(Dma* self) {
    OperationTiming timing(frame_timing() ? &dma_ticks:nullptr);
    std::size_t completed = 0;
    HRESULT hr = S_OK;
    bool queue_drained=false; // One claimed context owns this engine; self->mutex serializes its submissions.
    while(completed<self->pending.size()) {
        const auto& operation=self->pending[completed];
        if (operation.fill.destination || operation.copy_destination || operation.lz_source || operation.status_destination) {
            // CPU-side packets run once every earlier wait/signal on this queue retired; tracked GPU
            // mappings publish or retire through the normal CPU-access guards.
            auto& engine = *self->engine;
            if(frame_timing())++dma_ordered_ops;
            if(!queue_drained) {
                hr=wait_dma_prefix(self->device,engine);
                if(FAILED(hr))break;
                queue_drained=true;
            }
            if(operation.lz_source) self->status=dma_decompress(operation);
            else if(operation.status_destination) {
                hr=dma_cpu_access(operation.status_destination,sizeof(HRESULT),true);
                if(FAILED(hr))break;
                *operation.status_destination=self->status;
            }
            else if (operation.fill.destination) {
                const auto& fill=operation.fill;
                const auto next=completed+1<self->pending.size() ? self->pending[completed+1].fill : TitleDmaFill{};
                UINT consumed=0;
                hr=try_fill_title_gpu_texture(fill,next,consumed);
                completed+=consumed;
                if(FAILED(hr))break;
                if(hr==S_OK) {
                    if(frame_timing()) {
                        dma_ordered_ops+=consumed-1;
                        ++dma_overwrites;dma_overwrite_bytes+=(fill.dwords+next.dwords)*sizeof(UINT);
                    }
                    continue;
                }
                hr=dma_cpu_access(fill.destination,fill.dwords*sizeof(UINT),true);
                if(FAILED(hr))break;
                std::fill_n(fill.destination,fill.dwords,fill.pattern);
            }
            else {
                // Reference 140574100 runs DMA CopyResource through the graphics copy; later packets of this
                // queue wait for a graphics fence signaled after it.
                UINT64 token = 0;
                hr = copy_resource(self->device->immediate, reinterpret_cast<GraphicsObject*>(operation.copy_destination.Get()),
                                   reinterpret_cast<GraphicsObject*>(operation.copy_source.Get()), nullptr);
                if (SUCCEEDED(hr)) hr = execute_insert_fence(self->device->immediate, 0, token);
                if(SUCCEEDED(hr)) {
                    engine.tail=DmaEngine::Tail::unknown;
                    hr=engine.queue->Wait(self->device->dma[0]->fence.Get(),token);
                }
                if (FAILED(hr)) break;
                queue_drained=false;
            }
            ++completed; continue;
        }
        auto& engine=*self->engine;
        // Only InsertFence issues these signals. Wait tokens may name other
        // queues or older values and can never serve as completion markers.
        if(!operation.wait && (operation.fence!=engine.fence.Get() ||
           operation.value<=engine.submitted.load() || operation.value>dma_sequence_mask)) {
            hr=E_UNEXPECTED;break;
        }
        engine.tail=DmaEngine::Tail::unknown;
        hr=operation.wait ? engine.queue->Wait(operation.fence,operation.value) :
                            engine.queue->Signal(operation.fence,operation.value);
        if(FAILED(hr))break;
        queue_drained=false;
        if(!operation.wait) {
            engine.submitted=operation.value;
            engine.tail=DmaEngine::Tail::signal;
        }
        ++completed;
    }
    self->pending.erase(self->pending.begin(), self->pending.begin() + completed);
    return hr;
}
[[noreturn]] void dma_error(unsigned slot, HRESULT hr) {
    std::fprintf(stderr, "xone-era: DMA operation failed 0x%08lX\n", hr);
    default_trap("ID3D11DmaEngineContextX", slot);
}
void dma_append_locked(Dma* self, DmaOperation&& operation, unsigned slot) {
    // Bound pending fence/wait records by the supplied ring budget. GPU work
    // is never dropped when that budget fills: submit before appending.
    if (self->pending.size() == self->ring_bytes / sizeof(DmaOperation)) {
        const HRESULT hr = dma_submit_locked(self);
        if (FAILED(hr)) dma_error(slot, hr);
    }
    self->pending.push_back(std::move(operation)); // Creation reserved the entire bounded capacity.
}
HRESULT STDMETHODCALLTYPE dma_query(Dma* self, REFIID iid, void** out) {
    return query(self, iid, out, {iid_unknown, iid_graphics_unknown, iid_device_child, iid_dma});
}
ULONG STDMETHODCALLTYPE dma_add_ref(Dma* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE dma_release(Dma* self) {
    const ULONG left = InterlockedDecrement(counter(self));
    if (left) return left;
    {
        std::lock_guard lock(self->mutex);
        const HRESULT hr = dma_submit_locked(self);
        if (FAILED(hr)) dma_error(2, hr);
    }
    const UINT64 last = self->engine->submitted.load();
    const UINT64 completed = self->engine->fence->GetCompletedValue();
    if (completed == UINT64_MAX) dma_error(2, DXGI_ERROR_DEVICE_REMOVED);
    if (completed < last) {
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) dma_error(2, HRESULT_FROM_WIN32(GetLastError()));
        const HRESULT hr = self->engine->fence->SetEventOnCompletion(last, event);
        const DWORD wait = SUCCEEDED(hr) ? WaitForSingleObject(event, 5000) : WAIT_FAILED;
        CloseHandle(event);
        if (FAILED(hr) || wait != WAIT_OBJECT_0) dma_error(2, FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_TIMEOUT));
    }
    Device* device = self->device;
    { std::lock_guard lock(device->ownership); self->engine->claimed = false; }
    delete self;
    release_device(device);
    return 0;
}
void STDMETHODCALLTYPE dma_get_device(Dma* self, void** out) {
    if (out) { add_ref(self->device); *out = self->device; }
}
UINT STDMETHODCALLTYPE dma_get_type(Dma*) { return 2; } // Original 6.2.11295 slot 8.
UINT64 STDMETHODCALLTYPE dma_insert_fence(Dma* self, UINT flags) {
    if (flags & ~1u) dma_error(16, DXGI_ERROR_UNSUPPORTED);
    std::lock_guard lock(self->mutex);
    const UINT64 value = self->engine->issued.fetch_add(1) + 1;
    if (value > dma_sequence_mask) dma_error(16, HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW));
    dma_append_locked(self, {self->engine->fence.Get(), value, false}, 16);
    if (!(flags & 1)) { // Original bit 0 defers submission.
        const HRESULT hr = dma_submit_locked(self);
        if (FAILED(hr)) dma_error(16, hr);
    }
    return (UINT64{self->selector} << 48) | value;
}
void STDMETHODCALLTYPE dma_wait_fence(Dma* self, UINT flags, UINT64 token) {
    if (flags) dma_error(17, DXGI_ERROR_UNSUPPORTED);
    if (!token) return;
    UINT64 value = 0;
    auto producer = dma_fence_engine(self->device, token, value);
    std::lock_guard lock(self->mutex);
    dma_append_locked(self, {producer->fence.Get(), value, true}, 17);
}
void STDMETHODCALLTYPE dma_fill(Dma* self, UINT64 address, UINT64 bytes, UINT pattern) {
    // 11295 18008fa80 -> 1800b44f0: SDMA CONSTANT_FILL of bytes/4 dwords; out-of-range or empty requests are no-ops.
    const std::size_t dwords = std::size_t(bytes >> 2);
    if (address >= (UINT64{1} << 40) || !dwords) return;
    if (address & 3) dma_error(22, E_INVALIDARG);
    for (UINT64 cursor = address; cursor < address + dwords * 4;) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<void*>(cursor), &region, sizeof region) || region.State != MEM_COMMIT)
            dma_error(22, E_INVALIDARG);
        cursor = reinterpret_cast<UINT64>(region.BaseAddress) + region.RegionSize;
    }
    std::lock_guard lock(self->mutex);
    DmaOperation operation{nullptr, 0, false};
    operation.fill={reinterpret_cast<UINT*>(address),dwords,pattern};
    dma_append_locked(self, std::move(operation), 22);
}
void STDMETHODCALLTYPE dma_copy_resource(Dma* self, GraphicsObject* destination, GraphicsObject* source, UINT flags) {
    // 11295 18008f6a0 -> 18008e520; reference 140574100 accepts flags 0 only.
    if (flags || !destination || !source) dma_error(9, flags ? DXGI_ERROR_UNSUPPORTED : E_INVALIDARG);
    std::lock_guard lock(self->mutex);
    DmaOperation operation{nullptr, 0, false};
    operation.copy_destination = reinterpret_cast<IUnknown*>(destination);
    operation.copy_source = reinterpret_cast<IUnknown*>(source);
    dma_append_locked(self, std::move(operation), 9);
}
HRESULT STDMETHODCALLTYPE dma_submit(Dma* self) {
    std::lock_guard lock(self->mutex);
    return dma_submit_locked(self);
}
HRESULT STDMETHODCALLTYPE dma_lz_decompress(Dma* self,UINT64 destination,UINT64 source,UINT bytes) {
    // 11295 18008fae0/18008f4d0: four arguments, compressed size < 0x3fffe1. Reference 140576430 queues zlib.
    if(!bytes || bytes>=0x3fffe1 || !destination || !source || destination>=(UINT64{1}<<40) ||
       source>=(UINT64{1}<<40) || bytes>(UINT64{1}<<40)-source)return E_INVALIDARG;
    std::lock_guard lock(self->mutex);
    DmaOperation operation{nullptr,0,false};
    operation.lz_destination=reinterpret_cast<void*>(destination);
    operation.lz_source=reinterpret_cast<const std::uint8_t*>(source);operation.lz_bytes=bytes;
    dma_append_locked(self,std::move(operation),24);
    return S_OK;
}
void STDMETHODCALLTYPE dma_write_status(Dma* self,UINT64 destination) {
    // Reference 1405767d0/1405768b0: ordered write of the last decompression HRESULT, without resetting it.
    if(!destination || destination>=(UINT64{1}<<40) || (destination&3))dma_error(19,E_INVALIDARG);
    std::lock_guard lock(self->mutex);
    DmaOperation operation{nullptr,0,false};operation.status_destination=reinterpret_cast<HRESULT*>(destination);
    dma_append_locked(self,std::move(operation),19);
}
const std::array<const void*, vtable_slots>& dma_vtable() {
    static const auto table = [] {
        auto t = traps<kind_dma>();
        t[0] = reinterpret_cast<const void*>(&dma_query);
        t[1] = reinterpret_cast<const void*>(&dma_add_ref);
        t[2] = reinterpret_cast<const void*>(&dma_release);
        t[3] = reinterpret_cast<const void*>(&dma_get_device);
        t[8] = reinterpret_cast<const void*>(&dma_get_type);
        t[9] = reinterpret_cast<const void*>(&dma_copy_resource); // 11295 18008f6a0.
        t[16] = reinterpret_cast<const void*>(&dma_insert_fence);
        t[17] = reinterpret_cast<const void*>(&dma_wait_fence);
        t[18] = reinterpret_cast<const void*>(&dma_submit);
        t[19] = reinterpret_cast<const void*>(&dma_write_status);
        t[22] = reinterpret_cast<const void*>(&dma_fill); // 11295 18008fa80.
        t[24] = reinterpret_cast<const void*>(&dma_lz_decompress);
        return t;
    }();
    return table;
}
struct DmaDescription { UINT flags, ring_bytes, segment_bytes; };
HRESULT STDMETHODCALLTYPE device_create_dma(Device* self, const DmaDescription* description, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!description) return E_INVALIDARG;
    const auto desc = *description;
    if (!self->legacy || (desc.flags != 1 && desc.flags != 2) || desc.segment_bytes ||
        (desc.ring_bytes != 0 && desc.ring_bytes != 65536)) return DXGI_ERROR_UNSUPPORTED;
    try {
        auto object = std::make_unique<Dma>();
        object->ring_bytes = desc.ring_bytes ? desc.ring_bytes : 0x80000; // Original default.
        object->pending.reserve(object->ring_bytes / sizeof(DmaOperation));
        std::lock_guard lock(self->ownership);
        auto engine = self->dma[desc.flags];
        if (engine && engine->claimed) return DXGI_ERROR_INVALID_CALL;
        if (!engine) {
            engine = std::make_shared<DmaEngine>();
            D3D12_COMMAND_QUEUE_DESC q{D3D12_COMMAND_LIST_TYPE_COPY};
            HRESULT hr = self->d3d12->CreateCommandQueue(&q, IID_PPV_ARGS(&engine->queue));
            if (SUCCEEDED(hr)) hr = self->d3d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&engine->fence));
            if (FAILED(hr)) return hr;
            self->dma[desc.flags] = engine;
        }
        object->vtable = dma_vtable().data();
        object->flags = 1; object->refcount = 0;
        object->device = self; object->engine = engine; object->selector = desc.flags;
        engine->claimed = true;
        ++self->legacy_dependents;
        *out = object.release();
        std::fprintf(stderr, "xone-era: DMA engine %u created on a separate D3D12 copy queue\n", desc.flags);
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
BOOL STDMETHODCALLTYPE device_fence_pending(Device* self, UINT64 token) {
    if (!token) return FALSE;
    UINT64 value = 0;
    auto engine = dma_fence_engine(self, token, value);
    const UINT64 completed = engine->fence->GetCompletedValue();
    if (completed == UINT64_MAX) dma_error(60, DXGI_ERROR_DEVICE_REMOVED);
    return completed < value;
}

// The registry lease waits on the real transfer fence before dropping the source and its upload.
// Keep the flip buffer and the swap chain's allocator, descriptors and Guide state alive until then.
void retire_present_transfer(DxgiObject* self,bool wait) {
    if(!self->present_memory)return;
    if(!wait && self->present_fence->GetCompletedValue()<self->present_fence_value)return;
    self->present_memory.reset();
    self->present_output.Reset();
    if(self->present_accepted)self->completed_present_cookie=self->pending_present_cookie;
    self->present_accepted=false;
}
ULONG STDMETHODCALLTYPE dxgi_add_ref(DxgiObject* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE dxgi_release(DxgiObject* self) {
    const ULONG left = InterlockedDecrement(counter(self));
    if (left == 0) {
        retire_present_transfer(self,true);
        for (auto* texture : self->backbuffers) if (texture) texture_release(texture);
        if (self->host) self->host->Release();
        release_device(self->device);
        delete self;
    }
    return left;
}
HRESULT new_dxgi(const void* const* vtable, Device* device, void** out) {
    auto* object = new (std::nothrow) DxgiObject;
    if (!object) return E_OUTOFMEMORY;
    object->vtable = device->legacy ? legacy_dxgi_vtable(vtable) : vtable;
    object->flags = device->legacy ? 1 : 0;
    object->refcount = device->legacy ? 0 : 1;
    object->device = device;
    retain_device(device);
    *out = object;
    return S_OK;
}
const std::array<const void*, vtable_slots>& dxgi_device_vtable();
const std::array<const void*, vtable_slots>& adapter_vtable();

HRESULT STDMETHODCALLTYPE dxgi_device_query(DxgiObject* self, REFIID riid, void** out) {
    return query(self, riid, out, {iid_unknown, iid_graphics_unknown, iid_dxgi_object, iid_dxgi_device, iid_dxgi_device1});
}
HRESULT STDMETHODCALLTYPE dxgi_device_get_adapter(DxgiObject* self, void** adapter) {
    if (!adapter) return E_INVALIDARG;
    *adapter = nullptr;
    return new_dxgi(adapter_vtable().data(), self->device, adapter);
}
HRESULT STDMETHODCALLTYPE adapter_query(DxgiObject* self, REFIID riid, void** out) {
    return query(self, riid, out, {iid_unknown, iid_graphics_unknown, iid_dxgi_object, iid_dxgi_adapter});
}
const std::array<const void*, vtable_slots>& factory_vtable();
HRESULT STDMETHODCALLTYPE factory_query(DxgiObject* self, REFIID riid, void** out) {
    return query(self, riid, out, {iid_unknown, iid_graphics_unknown, iid_dxgi_object, iid_dxgi_factory2});
}
HRESULT STDMETHODCALLTYPE adapter_get_parent(DxgiObject* self, REFIID riid, void** parent) {
    if (!parent) return E_INVALIDARG;
    *parent = nullptr;
    if (IsEqualGUID(riid, iid_dxgi_factory2)) return new_dxgi(factory_vtable().data(), self->device, parent);
    wchar_t requested[40] = L"?";
    StringFromGUID2(riid, requested, 40);
    std::fprintf(stderr, "xone-era: IDXGIAdapter::GetParent %ls is not implemented\n", requested);
    return E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE adapter_enum_outputs(DxgiObject* self, UINT index, IDXGIOutput** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->EnumAdapterByLuid(self->device->d3d12->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
    // IDXGIOutput retains the standard COM contract in this ABI.
    if (SUCCEEDED(hr)) hr = adapter->EnumOutputs(index, out);
    if (adapter) adapter->Release();
    if (factory) factory->Release();
    return hr;
}

const std::array<const void*, vtable_slots>& dxgi_device_vtable() {
    static const auto table = [] {
        auto t = traps<kind_dxgi_device>();
        t[0] = reinterpret_cast<const void*>(&dxgi_device_query);
        t[1] = reinterpret_cast<const void*>(&dxgi_add_ref);
        t[2] = reinterpret_cast<const void*>(&dxgi_release);
        t[7] = reinterpret_cast<const void*>(&dxgi_device_get_adapter);
        return t;
    }();
    return table;
}
const std::array<const void*, vtable_slots>& swapchain_vtable();
HRESULT STDMETHODCALLTYPE swapchain_query(DxgiObject* self, REFIID riid, void** out) {
    return query(self, riid, out, {iid_unknown, iid_graphics_unknown, iid_dxgi_object, iid_dxgi_swapchain1});
}
HRESULT STDMETHODCALLTYPE swapchain_get_buffer(DxgiObject* self, UINT index, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!self->host || index >= self->requested_desc.BufferCount || index >= self->backbuffers.size()) return DXGI_ERROR_INVALID_CALL;
    std::lock_guard lock(self->swapchain_mutex);
    auto*& texture = self->backbuffers[index];
    if (!texture) {
        Microsoft::WRL::ComPtr<ID3D12Resource> native;
        HRESULT hr = static_cast<IDXGISwapChain1*>(self->host)->GetBuffer(index, IID_PPV_ARGS(&native));
        if (FAILED(hr)) return hr;
        const auto d = native->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width > 16384 || d.Height > 16384 ||
            d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1) return DXGI_ERROR_UNSUPPORTED;
        LegacyTexture2DDesc desc{};
        desc.standard = {UINT(d.Width), d.Height, 1, 1, self->requested_desc.Format, {1, 0}, D3D11_USAGE_DEFAULT,
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        TitleTextureLayout layout;
        hr = create_xg_texture_layout(desc.standard.Width, desc.standard.Height, 1, 1, desc.standard.Format,
            UINT_MAX, layout, desc.standard.BindFlags);
        if (FAILED(hr)) return hr;
        void* object = nullptr;
        hr = make_texture2d(self->device, desc, layout, nullptr, &object);
        if (FAILED(hr)) return hr;
        texture = static_cast<Texture*>(object);
    }
    return texture_query(texture, iid, out);
}

// The swapchain presents straight onto the CoreWindow's HWND through a D3D12
// flip-model swapchain on the device queue (maintainer decision: no Presenter copy).
DXGI_FORMAT strip_srgb(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}
HRESULT STDMETHODCALLTYPE factory_create_for_core_window(DxgiObject* self, void* device, IUnknown* window,
                                                         const DXGI_SWAP_CHAIN_DESC1* desc, void* restrict_output,
                                                         void** out) {
    if (!out) return DXGI_ERROR_INVALID_CALL;
    *out = nullptr;
    if (!desc || !device) return DXGI_ERROR_INVALID_CALL;
    std::fprintf(stderr, "xone-era: CreateSwapChainForCoreWindow %ux%u format %d buffers %u effect %d scaling %d alpha %d "
                 "usage 0x%X flags 0x%X samples %u\n", desc->Width, desc->Height, static_cast<int>(desc->Format),
                 desc->BufferCount, static_cast<int>(desc->SwapEffect), static_cast<int>(desc->Scaling),
                 static_cast<int>(desc->AlphaMode), desc->BufferUsage, desc->Flags, desc->SampleDesc.Count);
    if (device != self->device || restrict_output) {
        if (stop_on_missing_service()) std::fprintf(stderr,"xone-era: swapchain binding refused device %p expected %p restrict %p\n",device,self->device,restrict_output);
        return DXGI_ERROR_INVALID_CALL;
    }
    if ((self->device->legacy || modern_display_abi_bound) && (desc->Flags & 0x100000)) {
        if (stop_on_missing_service()) {
            std::fputs("xone-era: Xbox swapchain display flag 0x100000 remains unsupported\n", stderr);
            return static_cast<HRESULT>(trap_slot<kind_factory, 17>(self,
                reinterpret_cast<std::uintptr_t>(device), reinterpret_cast<std::uintptr_t>(window), reinterpret_cast<std::uintptr_t>(desc)));
        }
        return DXGI_ERROR_UNSUPPORTED;
    }
    HWND hwnd = core_window_hwnd(window);
    if (!hwnd) {
        if (stop_on_missing_service()) std::fprintf(stderr,"xone-era: swapchain window identity refused %p\n",window);
        return DXGI_ERROR_INVALID_CALL;
    }
    std::unique_ptr<DisplayTransfer> display;
    if ((self->device->legacy || modern_display_abi_bound) && (desc->Flags & 0x200000)) {
        display.reset(new (std::nothrow) DisplayTransfer);
        if (!display) return E_OUTOFMEMORY;
        const HRESULT hr = display->initialize(self->device->d3d12, strip_srgb(desc->Format));
        if (FAILED(hr)) return hr;
    }
    DXGI_SWAP_CHAIN_DESC1 host = *desc;
    if (display) host.Flags &= ~0x200000u; // Consumed by the retained GPU transfer, not forwarded to desktop DXGI.
    host.Format = strip_srgb(desc->Format); // Flip-model buffers cannot be sRGB; views keep the title's format.
    if (host.BufferCount < 2) host.BufferCount = 2;
    if (host.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD) host.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    if (host.Scaling == DXGI_SCALING_ASPECT_RATIO_STRETCH) host.Scaling = DXGI_SCALING_STRETCH; // HWND swapchains reject it.
    host.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    IDXGIFactory2* factory = nullptr;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    IDXGISwapChain1* chain = nullptr;
    if (SUCCEEDED(hr)) hr = factory->CreateSwapChainForHwnd(self->device->queue, hwnd, &host, nullptr, nullptr, &chain);
    if (SUCCEEDED(hr)) factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (factory) factory->Release();
    if (FAILED(hr)) {
        std::fprintf(stderr, "xone-era: host CreateSwapChainForHwnd -> 0x%08lX\n", static_cast<unsigned long>(hr));
        return hr;
    }
    hr = new_dxgi(swapchain_vtable().data(), self->device, out);
    if (FAILED(hr)) { chain->Release(); return hr; }
    static_cast<DxgiObject*>(*out)->host = chain;
    static_cast<DxgiObject*>(*out)->display = std::move(display);
    static_cast<DxgiObject*>(*out)->requested_desc = *desc;
    if (stop_on_missing_service()) std::fprintf(stderr,"xone-era: native swapchain created %p\n",*out);
    if (static_cast<DxgiObject*>(*out)->display)
        std::fputs("xone-era: Xbox swapchain 0x200000 prepared with native sRGB-to-BT.709 transfer\n", stderr);
    return S_OK;
}

HRESULT pace_console_present(DxgiObject* self,UINT interval) {
    if(!interval) {self->present_tick=0;self->present_fraction=0;return S_OK;}
    LARGE_INTEGER now{},frequency{};
    if(!QueryPerformanceCounter(&now)) return HRESULT_FROM_WIN32(GetLastError());
    if(!self->present_frequency) {
        if(!QueryPerformanceFrequency(&frequency)) return HRESULT_FROM_WIN32(GetLastError());
        if(frequency.QuadPart<60 || frequency.QuadPart>(LLONG_MAX-59)/4) return E_INVALIDARG;
        self->present_frequency=frequency.QuadPart;
    }
    if(!self->present_tick) {self->present_tick=now.QuadPart;return S_OK;}
    // Reference 14004cae0 uses 60 Hz. Sonic 16299 140210bf0 advances its clock
    // by 100/60 each frame; 140214850 requests Present(1,0), also at 60 Hz.
    const auto numerator=self->present_frequency*interval+self->present_fraction;
    const auto period=numerator/60;
    if(self->present_tick>LLONG_MAX-period) return E_INVALIDARG;
    auto deadline=self->present_tick+period;
    if(now.QuadPart>deadline && now.QuadPart-deadline>period) deadline=now.QuadPart;
    while(now.QuadPart<deadline) {
        const auto remaining=deadline-now.QuadPart;
        if(remaining>LLONG_MAX/10000000) return E_INVALIDARG;
        const auto scaled=remaining*10000000;
        LARGE_INTEGER due{};
        due.QuadPart=-(scaled/self->present_frequency+(scaled%self->present_frequency ? 1 : 0));
        if(!self->present_timer.IsValid()) {
            self->present_timer.Attach(CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS));
            if(!self->present_timer.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
        }
        if(!SetWaitableTimer(self->present_timer.Get(),&due,0,nullptr,nullptr,FALSE)) return HRESULT_FROM_WIN32(GetLastError());
        const DWORD waited=WaitForSingleObject(self->present_timer.Get(),5000);
        if(waited!=WAIT_OBJECT_0) return HRESULT_FROM_WIN32(waited==WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
        if(!QueryPerformanceCounter(&now)) return HRESULT_FROM_WIN32(GetLastError());
    }
    self->present_tick=deadline;self->present_fraction=UINT(numerator%60);
    return S_OK;
}
void diagnose_presented_pixels(Texture* source,UINT64 frame,const char* boundary="presented title",const wchar_t* capture=nullptr) {
    if((!graphics_diagnostics.load() && !capture) || !frame) return;
    const auto& desc=source->desc.standard;
    const bool packed10=desc.Format==DXGI_FORMAT_R10G10B10A2_UNORM || desc.Format==DXGI_FORMAT_R10G10B10A2_TYPELESS;
    const bool packed11=desc.Format==DXGI_FORMAT_R11G11B10_FLOAT;
    if((!packed10 && !packed11 && desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format!=DXGI_FORMAT_B8G8R8A8_UNORM) ||
        UINT64(desc.Width)*desc.Height*desc.SampleDesc.Count>8u*1024*1024) return;
    try {
        std::vector<UINT32> pixels(SIZE_T(desc.Width)*desc.Height*desc.SampleDesc.Count);
        void* canonical=nullptr;
        HRESULT hr=map_title_gpu_resource(source->gpu,&canonical,true,false);
        if(SUCCEEDED(hr)) {
            hr=source->layout.copy(source->layout.context.get(),false,pixels.data(),canonical,0,desc.Width*desc.SampleDesc.Count*4,UINT(pixels.size()*4),nullptr);
            const HRESULT closed=unmap_title_gpu_resource(source->gpu);
            if(SUCCEEDED(hr)) hr=closed;
        }
        if(FAILED(hr)) {std::fprintf(stderr,"xone-era: frame pixel verification failed 0x%08lX\n",hr);return;}
        if(capture) {
            std::vector<BYTE> rgb;
            if(!packed11 && desc.SampleDesc.Count==1)rgb.resize(SIZE_T(desc.Width)*desc.Height*3);
            // Bounded diagnostic preview of the title's actual present source, before the local Guide.
            // Packed floating-point targets retain hash diagnostics; their display conversion is not approximated.
            if(packed11 || desc.SampleDesc.Count!=1)std::fputs("xone-era: frame capture requires a normalized single-sample present source\n",stderr);
            else if(auto* file=_wfopen(capture,L"wb")) {
                for(SIZE_T i=0;i<pixels.size();++i)for(UINT channel=0;channel<3;++channel) {
                    const UINT shift=packed10 ? channel*10:desc.Format==DXGI_FORMAT_B8G8R8A8_UNORM ? (2-channel)*8:channel*8;
                    rgb[i*3+channel]=BYTE(packed10 ? (((pixels[i]>>shift)&1023)*255+511)/1023:(pixels[i]>>shift)&255);
                }
                const bool header=std::fprintf(file,"P6\n%u %u\n255\n",desc.Width,desc.Height)>0;
                const bool written=std::fwrite(rgb.data(),1,rgb.size(),file)==rgb.size();
                const bool closed=std::fclose(file)==0;
                std::fprintf(stderr,"xone-era: title frame capture sequence=%llu status=%s\n",frame,header && written && closed ? "complete":"incomplete");
            } else std::fputs("xone-era: title frame capture open failed\n",stderr);
        }
        const UINT mask=packed11 ? UINT_MAX : packed10 ? 0x3fffffff : 0x00ffffff;
        const auto nonblack=std::count_if(pixels.begin(),pixels.end(),[&](UINT value){return (value&mask)!=0;});
        if(desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format==DXGI_FORMAT_B8G8R8A8_UNORM) {
            const auto transparent=std::count_if(pixels.begin(),pixels.end(),[](UINT value){return (value>>24)==0;});
            const auto opaque=std::count_if(pixels.begin(),pixels.end(),[](UINT value){return (value>>24)==255;});
            std::fprintf(stderr,"xone-era: %s alpha zero=%llu full=%llu first=0x%08X\n",boundary,UINT64(transparent),UINT64(opaque),pixels[0]);
        }
        detail::Sha256 hash;
        hash.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pixels.data()),pixels.size()*4));
        std::fprintf(stderr,"xone-era: %s pixels %ux%u format %u sequence=%llu samples=%u nonblack %llu/%llu SHA256 %s resource=%p backing=%p thread=%lu\n",boundary,desc.Width,desc.Height,desc.Format,frame,desc.SampleDesc.Count,
            static_cast<unsigned long long>(nonblack),static_cast<unsigned long long>(pixels.size()),hash.finish().c_str(),source,source->canonical,GetCurrentThreadId());
    } catch(const std::bad_alloc&) {std::fputs("xone-era: frame pixel verification allocation failed\n",stderr);}
}
HRESULT transfer_present_image(DxgiObject* self,Texture* source,ID3D12Resource* output,bool include_guide,bool ordered=false) {
    // 14004dae0 / 14004d4f0: the previous frame owns the recording storage until its transfer retires.
    // The existing graphics queue also drives this swap chain, so its order covers both the source and the flip.
    const auto before=frame_timing() && self->present_memory ? timing_tick():0;
    retire_present_transfer(self,true);
    if(before)self->present_reuse_ticks+=timing_tick()-before;
    if(ordered)retire_graphics_submissions(self->device,true,graphics_submission_depth-1);
    const auto desc=output->GetDesc();HRESULT hr=S_OK;
    if(!self->present_fence) hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&self->present_fence));
    if(SUCCEEDED(hr) && !self->present_allocator) hr=self->device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&self->present_allocator));
    if(SUCCEEDED(hr) && self->display && !self->present_source) {
        const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        hr=self->device->d3d12->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&self->present_source));
    }
    if(SUCCEEDED(hr) && self->display && !self->present_target) {
        const D3D12_DESCRIPTOR_HEAP_DESC target{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        hr=self->device->d3d12->CreateDescriptorHeap(&target,IID_PPV_ARGS(&self->present_target));
    }
    if(SUCCEEDED(hr) && !self->present_complete.IsValid()) {
        self->present_complete.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if(!self->present_complete.IsValid())return HRESULT_FROM_WIN32(GetLastError());
    }
    if(SUCCEEDED(hr)) {
        if(!self->present_list) hr=self->device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,self->present_allocator.Get(),nullptr,IID_PPV_ARGS(&self->present_list));
        else {hr=self->present_allocator->Reset();if(SUCCEEDED(hr)) hr=self->present_list->Reset(self->present_allocator.Get(),nullptr);}
    }
    if(FAILED(hr)) return hr;
    const auto target_state=self->display ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_COPY_DEST;
    hr=begin_title_gpu_texture(source->gpu,self->present_list.Get(),self->display ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE,
        false,nullptr,true,ordered ? self->device->queue:nullptr);
    if(FAILED(hr)) {self->present_list.Reset();return hr;}
    D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition={output,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_PRESENT,target_state};
    self->present_list->ResourceBarrier(1,&barrier);
    if(self->display) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=strip_srgb(source->desc.standard.Format);srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2D.MipLevels=1;
        self->device->d3d12->CreateShaderResourceView(source->gpu.resource,&srv,self->present_source->GetCPUDescriptorHandleForHeapStart());
        self->device->d3d12->CreateRenderTargetView(output,nullptr,self->present_target->GetCPUDescriptorHandleForHeapStart());
        hr=self->display->record(self->present_list.Get(),self->present_source.Get(),self->present_source->GetGPUDescriptorHandleForHeapStart(),
            self->present_target->GetCPUDescriptorHandleForHeapStart(),UINT(desc.Width),desc.Height,true);
    } else self->present_list->CopyResource(output,source->gpu.resource);
    if(SUCCEEDED(hr) && include_guide) {
        // System UI shares the host presentation. It never modifies the title's backing texture.
        D3D12_RESOURCE_BARRIER guide_target=barrier;
        guide_target.Transition.StateBefore=target_state;
        guide_target.Transition.StateAfter=D3D12_RESOURCE_STATE_RENDER_TARGET;
        if(target_state!=D3D12_RESOURCE_STATE_RENDER_TARGET)self->present_list->ResourceBarrier(1,&guide_target);
        barrier.Transition.StateAfter=D3D12_RESOURCE_STATE_RENDER_TARGET;
        try {hr=self->guide.record(self->device->d3d12,self->present_list.Get(),output);}
        catch(const std::bad_alloc&) {hr=E_OUTOFMEMORY;}
    }
    // A failed composition still owns a source read. Finish it synchronously and return the original error.
    const HRESULT composed=hr;
    std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
    self->present_list->ResourceBarrier(1,&barrier);
    hr=end_title_gpu_texture(source->gpu,self->present_list.Get());
    if(SUCCEEDED(hr))hr=self->present_list->Close();
    if(FAILED(hr))return hr;
    const UINT64 value=++self->present_fence_value;
    std::shared_ptr<void> memory;
    if(ordered && SUCCEEDED(composed) && !self->guide.active()) {
        TitleGpuResource* resources[]{&source->gpu};
        // Reserve before submitting. If retention is unavailable the synchronous path owns this read.
        if(prepare_title_gpu_submission(resources,memory)==S_OK) {
            try {
                auto& marker=self->device->submissions.emplace_back();
                marker.fence=self->present_fence;marker.value=value;
            } catch(const std::bad_alloc&) {memory.reset();}
        }
    }
    ID3D12CommandList* lists[]{self->present_list.Get()};
    self->device->queue->ExecuteCommandLists(1,lists);
    hr=self->device->queue->Signal(self->present_fence.Get(),value);
    if(FAILED(hr))default_trap("presentation submission",22);
    if(memory) {
        if(FAILED(publish_title_gpu_submission(memory,self->device->queue,self->present_fence.Get(),value)))
            default_trap("presentation resource publication",22);
        self->present_memory=std::move(memory);
        self->present_output=output;
        if(frame_timing())++self->queued_presents;
    } else {
        hr=self->present_fence->SetEventOnCompletion(value,self->present_complete.Get());
        if(FAILED(hr) || WaitForSingleObject(self->present_complete.Get(),5000)!=WAIT_OBJECT_0)
            default_trap("presentation retirement",22);
        hr=complete_title_gpu_resource(source->gpu,self->present_fence.Get(),value);
        if(FAILED(hr))return hr;
    }
    retire_graphics_submissions(self->device,false);
    if(FAILED(composed))return composed;
    ++self->present_value;
    return S_OK;
}

HRESULT present_frame(DxgiObject* self,UINT interval,UINT flags,const DXGI_PRESENT_PARAMETERS* input,bool legacy,UINT64 cookie=0) {
    if(!graphics_worker(self->device))return graphics_call(self->device,[=] {return present_frame(self,interval,flags,input,legacy,cookie);},false,GraphicsWait::present);
    std::lock_guard submission(self->device->list_execution);
    const auto present_started=frame_timing() ? timing_tick():0;
    if(self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    if(!self->host || self->device->legacy!=legacy || interval>4) return DXGI_ERROR_UNSUPPORTED;
    DXGI_PRESENT_PARAMETERS parameters{};SIZE_T read=0;
    if(input && (!ReadProcessMemory(GetCurrentProcess(),input,&parameters,sizeof parameters,&read) || read!=sizeof parameters)) return E_INVALIDARG;
    if(flags || parameters.DirtyRectsCount || parameters.pScrollRect || parameters.pScrollOffset) return DXGI_ERROR_UNSUPPORTED;
    std::lock_guard lock(self->swapchain_mutex);
    auto* source=self->backbuffers[0];
    if(!source) return DXGI_ERROR_INVALID_CALL;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> chain;
    HRESULT hr=self->host->QueryInterface(IID_PPV_ARGS(&chain));
    if(FAILED(hr))return hr;
    const UINT flip_index=chain->GetCurrentBackBufferIndex();
    Microsoft::WRL::ComPtr<ID3D12Resource> output;
    hr=chain->GetBuffer(flip_index,IID_PPV_ARGS(&output));
    if(FAILED(hr))return hr;
    const auto desc=output->GetDesc();
    if(desc.Width!=source->desc.standard.Width || desc.Height!=source->desc.standard.Height || desc.SampleDesc.Count!=1) return DXGI_ERROR_UNSUPPORTED;
    static const std::wstring capture_prefix=[] {
        wchar_t value[32768]{};const DWORD length=GetEnvironmentVariableW(L"XONE_ERA_CAPTURE_PREFIX",value,32768);
        return length && length<32768 ? std::wstring(value,length):std::wstring{};
    }();
    // 0x33 retains the two images. Keep capture, diagnostic readback and replay synchronous.
    const bool capture=graphics_frame_capture_requested.load(std::memory_order_relaxed);
    const bool ordered=legacy && !capture && !graphics_capture_requested.load(std::memory_order_relaxed) &&
        !graphics_diagnostics.load() && capture_prefix.empty();
    if(capture)capture_frame_present_input(self,source);
    hr=transfer_present_image(self,source,output.Get(),true,ordered);if(FAILED(hr))return hr;
    const auto value=self->present_value;
    if(capture)capture_frame_present_output(self,output.Get());
    hr=pace_console_present(self,interval);
    // Reference 14004d4f0 verifies the buffer selected during recording immediately before the OS flip.
    if(SUCCEEDED(hr) && chain->GetCurrentBackBufferIndex()!=flip_index)hr=DXGI_ERROR_INVALID_CALL;
    if(SUCCEEDED(hr))hr=chain->Present(0,0);
    if(hr!=S_OK && graphics_frame_capture_requested.load(std::memory_order_relaxed))capture_frame_unrepresented(self->device,"Present failed");
    if(hr==S_OK && self->guide.active() && !self->guide_presented) {
        self->guide_presented=true;
        std::fprintf(stderr,"xone-era: local_recreation Guide composited on title output at frame %llu\n",value);
        std::fflush(stderr);
    }
    // The opaque +0x28 cookie belongs only to a successful OS flip whose transfer fence has retired.
    if(self->present_memory) {
        self->pending_present_cookie=cookie;
        self->present_accepted=hr==S_OK;
        retire_present_transfer(self,hr!=S_OK);
    } else if(hr==S_OK)self->completed_present_cookie=cookie;
    if(hr==S_OK && graphics_capture_requested.load(std::memory_order_relaxed))capture_frame_marker(self,source,value,graphics_capture_draws.exchange(0));
    if(present_started)self->device->timing.present+=timing_tick()-present_started;
    if(hr==S_OK && frame_timing_level() && self->timing_samples<512) {
        const auto now=timing_tick();
        if(frame_timing()) {
            if(self->previous_present_tick)
                std::fprintf(stderr,"xone-era: timing-interval frame=%llu ms=%.3f\n",value,timing_ms(now-self->previous_present_tick));
            self->previous_present_tick=now;
        }
        if(self->timing_tick && (value%(value<=1800 ? 30 : 300)==0 || timing_ms(now-self->timing_tick)>=5000)) {
            std::fprintf(stderr,"xone-era: timing frame=%llu fps=%.2f interval=%u\n",value,
                double(value-self->timing_frame)*1000/timing_ms(now-self->timing_tick),interval);
            if(frame_timing()) {
            const auto& t=self->device->timing;
            log_memory_pressure(self->device);
            std::fprintf(stderr,"xone-era: timing-executor replay=%.3f batch=%.3f retirement=%.3f ms (inclusive)\n",timing_ms(t.replay),timing_ms(t.batch),timing_ms(t.retirement));
            std::fprintf(stderr,"xone-era: timing-present queued=%llu reuse=%.3f ms\n",self->queued_presents,timing_ms(self->present_reuse_ticks));
            self->queued_presents=0;self->present_reuse_ticks=0;
            const auto wait_ms=log_graphics_waits();
            std::fprintf(stderr,"xone-era: timing-stream calls=%llu producer=%.3f worker=%.3f future_get=%.3f ms (inclusive) queued=%llu guarded_sync=%llu lists=%llu large=%llu complex=%llu large_commands=%llu\n",graphics_calls.exchange(0),
                timing_ms(LONGLONG(graphics_call_ticks.exchange(0))),timing_ms(LONGLONG(graphics_work_ticks.exchange(0))),
                wait_ms,
                graphics_queued_calls.exchange(0),graphics_guarded_sync.exchange(0),graphics_queued_lists.exchange(0),
                graphics_large_lists.exchange(0),graphics_complex_lists.exchange(0),graphics_large_commands.exchange(0));
            std::fprintf(stderr,"xone-era: timing-fast-bind packets=%llu aggregate_ms=%.3f\n",fast_binding_calls.exchange(0),timing_ms(LONGLONG(fast_binding_ticks.exchange(0))));
            std::fprintf(stderr,"xone-era: timing-host snapshots=%llu capture=%.3f release=%.3f dma=%.3f ms context_bytes=%zu\n",snapshot_calls.exchange(0),timing_ms(LONGLONG(snapshot_ticks.exchange(0))),timing_ms(LONGLONG(state_release_ticks.exchange(0))),timing_ms(LONGLONG(dma_ticks.exchange(0))),sizeof(Context));
            std::fprintf(stderr,"xone-era: timing-queued-input prepare=%.3f constants=%.3f buffers=%.3f reserve=%.3f ms (inclusive) copies=%llu bytes=%llu sync_prepare=%llu sync_buffers=%llu sync_reserve=%llu reused=%llu recycled=%llu placement=%llu writable=%llu ia_bytes=%llu\n",
                timing_ms(LONGLONG(queued_prepare_ticks.exchange(0))),timing_ms(LONGLONG(queued_constant_ticks.exchange(0))),
                timing_ms(LONGLONG(queued_buffer_ticks.exchange(0))),timing_ms(LONGLONG(queued_reserve_ticks.exchange(0))),
                queued_buffer_copies.exchange(0),queued_buffer_bytes.exchange(0),queued_prepare_sync.exchange(0),queued_buffer_sync.exchange(0),queued_reserve_sync.exchange(0),queued_buffer_reuses.exchange(0),queued_buffer_recycles.exchange(0),queued_placement_reads.exchange(0),queued_writable_reads.exchange(0),queued_ia_bytes.exchange(0));
            std::fprintf(stderr,"xone-era: timing-queued-fallback budget=%llu layout=%llu buffer_alias=%llu buffer_busy=%llu\n",
                queued_budget_sync.exchange(0),queued_layout_sync.exchange(0),queued_alias_sync.exchange(0),queued_busy_sync.exchange(0));
            std::fprintf(stderr,"xone-era: timing-queued-budget state=%llu constants=%llu placement=%llu dynamic=%llu writable=%llu other=%llu\n",
                queued_budget_causes[0].exchange(0),queued_budget_causes[1].exchange(0),queued_budget_causes[2].exchange(0),
                queued_budget_causes[3].exchange(0),queued_budget_causes[4].exchange(0),queued_budget_causes[5].exchange(0));
            std::fputs("xone-era: timing-queued-reserve",stderr);
            constexpr const char* reasons[]{"none","source_unavailable","cpu_owner","texture_coherence","allocator_callback",
                "active_buffer","streaming","page_budget","worker_mismatch","tracking_busy","mixed_alias","placement_remapped"};
            static_assert(std::size(reasons)==queued_reserve_fallbacks.size());
            for(SIZE_T i=0;i<std::size(reasons);++i)std::fprintf(stderr," %s=%llu",reasons[i],queued_reserve_fallbacks[i].exchange(0));
            std::fputc('\n',stderr);
            std::fprintf(stderr,"xone-era: timing-dma ordered_ops=%llu cpu_drains=%llu overwrites=%llu overwrite_bytes=%llu\n",
                dma_ordered_ops.exchange(0),dma_cpu_drains.exchange(0),dma_overwrites.exchange(0),dma_overwrite_bytes.exchange(0));
            std::fprintf(stderr,"xone-era: timing-release lists=%.3f buffers=%.3f cached_states=%.3f ms (inclusive)\n",timing_ms(LONGLONG(list_release_ticks.exchange(0))),timing_ms(LONGLONG(buffer_release_ticks.exchange(0))),timing_ms(LONGLONG(cached_release_ticks.exchange(0))));
            std::fprintf(stderr,"xone-era: timing-memory dirty_handler=%llu/%.3f gpu_handler=%llu/%.3f flush=%llu/%.3f cpu_access=%llu/%.3f calls/ms\n",tmp_batch_request(22),double(tmp_batch_request(23))/1e6,tmp_batch_request(24),double(tmp_batch_request(25))/1e6,tmp_batch_request(26),double(tmp_batch_request(27))/1e6,tmp_batch_request(28),double(tmp_batch_request(29))/1e6);
            std::fprintf(stderr,"xone-era: timing-coherence retire=%llu/%.3f read=%llu/%.3f write=%llu/%.3f alias=%llu/%.3f clear=%llu/%.3f calls/ms\n",
                tmp_batch_request(30),double(tmp_batch_request(31))/1e6,tmp_batch_request(32),double(tmp_batch_request(33))/1e6,
                tmp_batch_request(34),double(tmp_batch_request(35))/1e6,tmp_batch_request(36),double(tmp_batch_request(37))/1e6,
                tmp_batch_request(38),double(tmp_batch_request(39))/1e6);
            std::fprintf(stderr,"xone-era: timing-publication unmap=%llu/%.3f fence=%llu/%.3f texture=%llu/%.3f buffer=%llu/%.3f calls/ms (inclusive)\n",
                tmp_batch_request(56),double(tmp_batch_request(57))/1e6,tmp_batch_request(58),double(tmp_batch_request(59))/1e6,
                tmp_batch_request(60),double(tmp_batch_request(61))/1e6,tmp_batch_request(62),double(tmp_batch_request(63))/1e6);
            std::fprintf(stderr,"xone-era: timing-esram unmapped_views=%llu pending_images=%llu\n",tmp_batch_request(54),tmp_batch_request(55));
            std::fprintf(stderr,"xone-era: timing-buffer-readback copies=%llu bytes=%llu\n",tmp_batch_request(40),tmp_batch_request(41));
            std::fprintf(stderr,"xone-era: timing-buffer-transport gpu_copies=%llu bytes=%llu\n",tmp_batch_request(49),tmp_batch_request(50));
            std::fprintf(stderr,"xone-era: timing-native-buffer-pool hits=%llu busy=%llu empty=%llu\n",tmp_batch_request(51),tmp_batch_request(52),tmp_batch_request(53));
            std::fprintf(stderr,"xone-era: timing-texture-ingress lock=%.3f claim=%.3f track=%.3f wait=%.3f mirror=%.3f upload=%.3f ms calls=%llu\n",
                double(tmp_batch_request(42))/1e6,double(tmp_batch_request(43))/1e6,double(tmp_batch_request(44))/1e6,
                double(tmp_batch_request(45))/1e6,double(tmp_batch_request(46))/1e6,double(tmp_batch_request(47))/1e6,tmp_batch_request(48));
            std::fprintf(stderr,"xone-era: timing-batches replay=%llu empty=%llu scope=%llu queueable=%llu draws=%llu submissions=%llu single=%llu max=%u constant_copies=%llu recording_copies=%llu\n",
                t.replay_draws,t.empty_draws,t.batch_scope_draws,t.queueable_draws,t.batch_draws,t.batch_submissions,t.batch_single,t.batch_max,t.constant_copies,t.constant_recording_copies);
            std::fprintf(stderr,"xone-era: TMPCB aligned=%llu bytes=%llu ms=%.1f\n",t.TMPCB_aligned,t.TMPCB_bytes,timing_ms(t.TMPCB_time));
            std::fprintf(stderr,"xone-era: TMPFIN total=%llu cbmap=%llu unbatched=%llu size=%llu canbegin=%llu cap=%llu input=%llu requested=%llu command=%llu\n",
                TMPFIN[0].exchange(0),TMPFIN[1].exchange(0),TMPFIN[2].exchange(0),TMPFIN[3].exchange(0),TMPFIN[4].exchange(0),TMPFIN[5].exchange(0),TMPFIN[6].exchange(0),TMPFIN[7].exchange(0),TMPFIN[8].exchange(0));
            std::fprintf(stderr,"xone-era: TMPREQ watched-range=%llu esram=%llu cpu-access=%llu fault=%llu drain=%llu cbcopy=%llu map=%llu\n",tmp_batch_request(1),tmp_batch_request(2),tmp_batch_request(3),tmp_batch_request(4),tmp_batch_request(5),tmp_batch_request(6),tmp_batch_request(7));
            std::fprintf(stderr,"xone-era: TMPING proof=%llu noproof=%llu cmpbytes=%llu hit=%llu full=%llu fullbytes=%llu capture=%llu pages=%llu pagebytes=%llu\n",tmp_batch_request(8),tmp_batch_request(9),tmp_batch_request(10),tmp_batch_request(11),tmp_batch_request(12),tmp_batch_request(13),tmp_batch_request(14),tmp_batch_request(15),tmp_batch_request(16));
            std::fprintf(stderr,"xone-era: TMPINGMS lock=%.0f claim=%.0f compare=%.0f prepare=%.0f total=%.0f\n",tmp_batch_request(17)/1e6,tmp_batch_request(18)/1e6,tmp_batch_request(19)/1e6,tmp_batch_request(20)/1e6,tmp_batch_request(21)/1e6);
            std::fprintf(stderr,"xone-era: timing-input bytes=%llu unused_vertex_bytes=%llu oversize_draws=%llu\n",t.input_bytes,t.unused_vertex_bytes,t.oversize_draws);
            for(UINT kind=0;kind<3;++kind)std::fprintf(stderr,"xone-era: timing-buffer %s input_bytes=%llu uploaded_bytes=%llu reused=%llu\n",
                kind==0 ? "constant":kind==1 ? "vertex-index":"other",t.buffer_input[kind],t.buffer_uploaded[kind],t.buffer_reused[kind]);
            const auto stages=t.refresh+t.prepare+t.pipeline+t.bindings+t.record+t.wait+t.canonical;
            std::fprintf(stderr,"xone-era: timing-window frame=%llu frames=%llu wall=%.3f draws=%llu draw=%.3f refresh=%.3f prepare=%.3f pipeline=%.3f bindings=%.3f record_ingress=%.3f resource_ingress=%.3f fence_wait=%.3f canonical=%.3f draw_cleanup=%.3f present=%.3f compute=%.3f clear=%.3f copy_resolve=%.3f outside=%.3f ms\n",
                value,value-self->timing_frame,timing_ms(now-self->timing_tick),t.draws,timing_ms(t.draw),timing_ms(t.refresh),timing_ms(t.prepare),timing_ms(t.pipeline),timing_ms(t.bindings),timing_ms(t.record),timing_ms(t.ingress),timing_ms(t.wait),timing_ms(t.canonical),timing_ms(t.draw-stages),timing_ms(t.present),timing_ms(t.compute),timing_ms(t.clear),timing_ms(t.copy),timing_ms(now-self->timing_tick-t.draw-t.present-t.compute-t.clear-t.copy));
            for(UINT kind=0;kind<2;++kind)
                std::fprintf(stderr,"xone-era: timing-ingress %s count=%llu/%llu/%llu/%llu ms=%.1f/%.1f/%.1f/%.1f\n",kind ? "texture":"buffer",
                    t.ingress_count[kind][0],t.ingress_count[kind][1],t.ingress_count[kind][2],t.ingress_count[kind][3],
                    timing_ms(t.ingress_time[kind][0]),timing_ms(t.ingress_time[kind][1]),timing_ms(t.ingress_time[kind][2]),timing_ms(t.ingress_time[kind][3]));
            self->device->timing={};
            }
            self->timing_tick=now;self->timing_frame=value;
            ++self->timing_samples;
        } else if(!self->timing_tick) {self->timing_tick=now;self->timing_frame=value;self->device->timing={};}
    }
    if((stop_on_missing_service() || graphics_diagnostics.load()) && value<=3)
        std::fprintf(stderr,"xone-era: native frame %llu presented, host HRESULT 0x%08lX interval %u cookie 0x%llX\n",value,hr,interval,cookie);
    if(hr==S_OK && graphics_diagnostics.load()) {
        const auto sequence=self->device->diagnostic_list_sequence.load();
        if(sequence!=self->diagnostic_list_sequence) {
            self->diagnostic_list_sequence=sequence;self->diagnostic_present_budget=8;
        }
        // Bounded consecutive samples after nonempty replay, plus occasional later frames.
        if(self->diagnostic_present_count<128 && (self->diagnostic_present_budget || value%30==0)) {
            if(self->diagnostic_present_budget) --self->diagnostic_present_budget;
            ++self->diagnostic_present_count;diagnose_presented_pixels(source,value);
        }
    }
    static std::atomic<UINT> capture_count{0};
    if(hr==S_OK && !capture_prefix.empty() && capture_count.load()<8) {
        const auto now=GetTickCount64();
        if(!self->capture_tick)self->capture_tick=now;
        else if(now-self->capture_tick>=60000) {
            self->capture_tick=now;const UINT index=capture_count.fetch_add(1);
            if(index<8) {
                const auto path=capture_prefix+L"-"+std::to_wstring(index+1)+L".ppm";
                diagnose_presented_pixels(source,value,"captured title",path.c_str());
            }
        }
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE swapchain_present(DxgiObject* self,UINT interval,UINT flags,const DXGI_PRESENT_PARAMETERS* input) {
    return present_frame(self,interval,flags,input,false);
}
const std::array<const void*, vtable_slots>& swapchain_vtable() {
    static const auto table = [] {
        auto t = traps<kind_swapchain>();
        t[0] = reinterpret_cast<const void*>(&swapchain_query);
        t[1] = reinterpret_cast<const void*>(&dxgi_add_ref);
        t[2] = reinterpret_cast<const void*>(&dxgi_release);
        t[9] = reinterpret_cast<const void*>(&swapchain_get_buffer);
        t[22] = reinterpret_cast<const void*>(&swapchain_present);
        return t;
    }();
    return table;
}
const std::array<const void*, vtable_slots>& factory_vtable() {
    static const auto table = [] {
        auto t = traps<kind_factory>();
        t[0] = reinterpret_cast<const void*>(&factory_query);
        t[1] = reinterpret_cast<const void*>(&dxgi_add_ref);
        t[2] = reinterpret_cast<const void*>(&dxgi_release);
        t[16] = reinterpret_cast<const void*>(&factory_create_for_core_window);
        return t;
    }();
    return table;
}
const std::array<const void*, vtable_slots>& adapter_vtable() {
    static const auto table = [] {
        auto t = traps<kind_adapter>();
        t[0] = reinterpret_cast<const void*>(&adapter_query);
        t[1] = reinterpret_cast<const void*>(&dxgi_add_ref);
        t[2] = reinterpret_cast<const void*>(&dxgi_release);
        t[6] = reinterpret_cast<const void*>(&adapter_get_parent);
        return t;
    }();
    return table;
}

const void* const* legacy_dxgi_vtable(const void* const* modern) {
    // Before 6.2.13004, SetPrivateDataInterfaceGraphics occupies slot 5.
    // Keep every other unsupported slot fatal instead of shifting modern traps.
    static const auto device = [] {
        auto t = traps<kind_dxgi_device>();
        t[0] = reinterpret_cast<const void*>(&dxgi_device_query);
        t[1] = reinterpret_cast<const void*>(&dxgi_add_ref);
        t[2] = reinterpret_cast<const void*>(&dxgi_release);
        t[8] = reinterpret_cast<const void*>(&dxgi_device_get_adapter);
        return t;
    }();
    static const auto adapter = [] {
        auto t = traps<kind_adapter>();
        t[0] = reinterpret_cast<const void*>(&adapter_query);
        t[1] = reinterpret_cast<const void*>(&dxgi_add_ref);
        t[2] = reinterpret_cast<const void*>(&dxgi_release);
        t[7] = reinterpret_cast<const void*>(&adapter_get_parent);
        t[8] = reinterpret_cast<const void*>(&adapter_enum_outputs);
        return t;
    }();
    static const auto factory = [] {
        auto t = traps<kind_factory>();
        t[0] = reinterpret_cast<const void*>(&factory_query);
        t[1] = reinterpret_cast<const void*>(&dxgi_add_ref);
        t[2] = reinterpret_cast<const void*>(&dxgi_release);
        t[17] = reinterpret_cast<const void*>(&factory_create_for_core_window);
        return t;
    }();
    static const auto swapchain = [] {
        auto t = traps<kind_swapchain>();
        t[0] = reinterpret_cast<const void*>(&swapchain_query);
        t[1] = reinterpret_cast<const void*>(&dxgi_add_ref);
        t[2] = reinterpret_cast<const void*>(&dxgi_release);
        t[10] = reinterpret_cast<const void*>(&swapchain_get_buffer);
        return t;
    }();
    if (modern == dxgi_device_vtable().data()) return device.data();
    if (modern == adapter_vtable().data()) return adapter.data();
    if (modern == factory_vtable().data()) return factory.data();
    if (modern == swapchain_vtable().data()) return swapchain.data();
    default_trap("unbound legacy DXGI object", 0);
}
struct LegacyPresentParameters {
    UINT reserved[2];
    RECT source;
    POINT destination;
    FLOAT scale[2];
    UINT64 cookie;
    UINT flags,reserved_tail;
};
static_assert(sizeof(LegacyPresentParameters)==56 && offsetof(LegacyPresentParameters,cookie)==40);
HRESULT WINAPI era_DXGIXPresentArray(UINT interval,UINT threshold,UINT flags,UINT count,DxgiObject* const* input,const LegacyPresentParameters* parameters) {
    const auto fail=[&](HRESULT hr,const char* stage) {
        if(graphics_diagnostics.load()) std::fprintf(stderr,"xone-era: PresentArray %s failed 0x%08lX interval %u threshold %u flags 0x%X count %u\n",stage,hr,interval,threshold,flags,count);
        return hr;
    };
    if(!legacy_abi_bound || interval>4 || !count || !input) return fail(E_INVALIDARG,"arguments");
    if((threshold && threshold!=20) || flags || count!=1) return fail(DXGI_ERROR_UNSUPPORTED,"profile");
    LegacyPresentParameters p{};p.scale[0]=p.scale[1]=1;
    SIZE_T read=0;
    if(parameters && (!ReadProcessMemory(GetCurrentProcess(),parameters,&p,sizeof p,&read) || read!=sizeof p)) return fail(E_INVALIDARG,"parameter read");
    // 14004e450 accepts zero (default) and one (identity) independently on each axis.
    const auto identity=[](FLOAT scale){return scale==0.0f || scale==1.0f;};
    if(p.reserved[0] || p.reserved[1] || p.destination.x || p.destination.y || !identity(p.scale[0]) || !identity(p.scale[1]) || p.flags || p.reserved_tail) {
        static std::atomic<UINT> observations{0};
        if(graphics_diagnostics.load() && observations.fetch_add(1)<4)
            std::fprintf(stderr,"xone-era: PresentArray parameters reserved=%X/%X source=%ld,%ld,%ld,%ld destination=%ld,%ld scale=%g,%g cookie=%llX flags=%X tail=%X\n",
                p.reserved[0],p.reserved[1],p.source.left,p.source.top,p.source.right,p.source.bottom,p.destination.x,p.destination.y,
                p.scale[0],p.scale[1],p.cookie,p.flags,p.reserved_tail);
        return fail(DXGI_ERROR_UNSUPPORTED,"composition");
    }
    DxgiObject* chain=nullptr;
    if(!ReadProcessMemory(GetCurrentProcess(),input,&chain,sizeof chain,&read) || read!=sizeof chain || !chain) return fail(E_INVALIDARG,"chain read");
    struct Prefix {const void* table;UINT refs,flags;void* private_data;Device* device;IUnknown* host;} prefix{};
    static_assert(sizeof prefix==offsetof(DxgiObject,display));
    if(!ReadProcessMemory(GetCurrentProcess(),chain,&prefix,sizeof prefix,&read) || read!=sizeof prefix ||
        prefix.table!=legacy_dxgi_vtable(swapchain_vtable().data()) || !prefix.device || !prefix.host) return fail(E_INVALIDARG,"chain identity");
    const RECT full{0,0,LONG(chain->requested_desc.Width),LONG(chain->requested_desc.Height)};
    const RECT empty{};
    if(std::memcmp(&p.source,&full,sizeof full) && std::memcmp(&p.source,&empty,sizeof empty)) return fail(DXGI_ERROR_UNSUPPORTED,"source rectangle");
    const HRESULT hr=present_frame(chain,interval,0,nullptr,true,p.cookie);
    return FAILED(hr) ? fail(hr,"native transport") : hr;
}

HRESULT STDMETHODCALLTYPE context_query(Context* self, REFIID riid, void** out) {
    // Reference 1401b82d0: Context1 shares the same Xbox public context and identity.
    if(self->device->legacy && IsEqualGUID(riid,iid_context1))return query(self,riid,out,{iid_context1});
    if (self->device->legacy && IsEqualGUID(riid, iid_performance_context))
        return query(self, riid, out, {iid_performance_context});
    return query(self, riid, out, {iid_unknown, iid_graphics_unknown, iid_context, iid_context_x});
}
ULONG STDMETHODCALLTYPE context_add_ref(Context* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE context_release(Context* self) {
    if(!self->deferred && *counter(self)==1 && graphics_producer(self->device))graphics_call(self->device,[] {});
    const ULONG left = InterlockedDecrement(counter(self));
    if (left == 0) {
        if (self->device->legacy && !self->deferred) release_device(self->device);
        else { release_device(self->device); delete self; }
    }
    return left;
}
void STDMETHODCALLTYPE context_get_device(Context* self, void** out) {
    if (!out) return;
    add_ref(self->device);
    *out = self->device;
}
void STDMETHODCALLTYPE device_get_context(Device* self, void** out) {
    if (!out) return;
    context_add_ref(self->immediate);
    *out = self->immediate;
}
const std::array<const void*, vtable_slots>& legacy_context_vtable();
void initialize_legacy_context(Context* context) {
    context->functions = legacy_context_vtable();
    context->vtable = context->functions.data();
    // Reference 11295 profile: resource and shader/layout dispatch both go through the retained HLE state.
    context->inline_state[0x370] = 3; // Absolute public offset 0x390, verified on the reference context.
}
HRESULT STDMETHODCALLTYPE device_create_deferred(Device* self, UINT flags, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!self->legacy || (flags && flags!=0x60000 && flags!=0xa0000)) {
        if (stop_on_missing_service()) return static_cast<HRESULT>(trap_slot<kind_device,27>(self,flags,reinterpret_cast<std::uintptr_t>(out)));
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto* context = new (std::nothrow) Context;
    if (!context) return E_OUTOFMEMORY;
    context->device = self;
    context->flags = 1; context->refcount = 0; context->deferred = true; context->creation_flags=flags;
    initialize_legacy_context(context);
    retain_device(self);
    *out = context;
    return S_OK;
}

// ID3D11DeviceX slot 85 (layout from 55: GetImmediateContextX ... 85 SetGpuMemoryPriority).
// shortcut: priority has no host effect, the title's memory does not compete with a
// system partition here; upgrade when D3D12 residency management (MakeResident/Evict) exists.
HRESULT STDMETHODCALLTYPE device_set_gpu_memory_priority(Device*, UINT) { return S_OK; }

// Diagnostic only: bounded creation-failure log for device slots without their own; caller is the title site.
template<UINT Slot,auto Create> struct LoggedCreate;
template<UINT Slot,class... A,HRESULT(STDMETHODCALLTYPE* Create)(Device*,A...)> struct LoggedCreate<Slot,Create> {
    static HRESULT STDMETHODCALLTYPE call(Device* self,A... arguments) {
        const HRESULT hr=Create(self,arguments...);
        static std::atomic<UINT> failures{0};
        if(FAILED(hr) && failures.fetch_add(1)<16) std::fprintf(stderr,"xone-era: device slot %u failed 0x%08lX caller=%p\n",Slot,hr,_ReturnAddress());
        return hr;
    }
};
const std::array<const void*, vtable_slots>& device_vtable() {
    static const auto table = [] {
        auto t = traps<kind_device>();
        t[0] = reinterpret_cast<const void*>(&device_query);
        t[1] = reinterpret_cast<const void*>(&device_add_ref);
        t[2] = reinterpret_cast<const void*>(&device_release);
        t[3] = reinterpret_cast<const void*>(&device_create_buffer);
        t[11] = reinterpret_cast<const void*>(&device_create_input_layout);
        t[12] = reinterpret_cast<const void*>(&device_create_shader<1>);
        t[13] = reinterpret_cast<const void*>(&device_create_shader<2>);
        t[15] = reinterpret_cast<const void*>(&device_create_shader<0>);
        t[20] = reinterpret_cast<const void*>(&device_create_blend_state);
        t[21] = reinterpret_cast<const void*>(&device_create_depth_state);
        t[22] = reinterpret_cast<const void*>(&device_create_raster_state);
        t[23] = reinterpret_cast<const void*>(&device_create_sampler);
        t[9] = reinterpret_cast<const void*>(&device_create_rtv);
        t[4] = reinterpret_cast<const void*>(&LoggedCreate<4,&device_create_texture1d>::call);
        t[5] = reinterpret_cast<const void*>(&device_create_texture2d);
        t[7] = reinterpret_cast<const void*>(&device_create_srv);
        t[10] = reinterpret_cast<const void*>(&device_create_dsv);
        t[85] = reinterpret_cast<const void*>(&device_set_gpu_memory_priority);
        return t;
    }();
    return table;
}
UINT STDMETHODCALLTYPE device_creation_flags(Device* self) { return self->creation_flags; }
D3D_FEATURE_LEVEL STDMETHODCALLTYPE device_feature_level(Device* self) { return self->level; }
HRESULT STDMETHODCALLTYPE device_removed_reason(Device* self) { return self->d3d12->GetDeviceRemovedReason(); }
void STDMETHODCALLTYPE device_garbage_collect(Device* self,UINT flags) {
    if(flags || !self->legacy || self->creation_flags!=0x04000000) {
        (void)trap_slot<kind_device,69>(self,flags);return;
    }
    // Bit 26 selects synchronous destruction; translated releases leave no deferred garbage queue.
}
const std::array<const void*, vtable_slots>& legacy_device_vtable() {
    static const auto table = [] {
        auto t = traps<kind_device>();
        t[0] = reinterpret_cast<const void*>(&device_query);
        t[1] = reinterpret_cast<const void*>(&device_add_ref);
        t[2] = reinterpret_cast<const void*>(&device_release);
        t[3] = reinterpret_cast<const void*>(&device_create_buffer);
        t[4] = reinterpret_cast<const void*>(&LoggedCreate<4,&device_create_texture1d>::call);
        t[5] = reinterpret_cast<const void*>(&device_create_texture2d);
        t[6] = reinterpret_cast<const void*>(&LoggedCreate<6,&device_create_texture3d>::call);
        t[7] = reinterpret_cast<const void*>(&device_create_srv);
        t[10] = reinterpret_cast<const void*>(&device_create_dsv);
        t[64] = reinterpret_cast<const void*>(&LoggedCreate<64,&device_create_placement_texture2d>::call);
        t[65] = reinterpret_cast<const void*>(&LoggedCreate<65,&device_create_placement_texture3d>::call);
        t[62] = reinterpret_cast<const void*>(&LoggedCreate<62,&device_create_placement_buffer>::call); // Original 11295 18002b340.
        t[8] = reinterpret_cast<const void*>(&device_create_uav);
        t[9] = reinterpret_cast<const void*>(&device_create_rtv);
        t[12] = reinterpret_cast<const void*>(&device_create_shader<1>);
        t[13] = reinterpret_cast<const void*>(&device_create_shader<2>);
        t[11] = reinterpret_cast<const void*>(&device_create_input_layout);
        t[15] = reinterpret_cast<const void*>(&device_create_shader<0>);
        t[18] = reinterpret_cast<const void*>(&device_create_shader<5>);
        t[20] = reinterpret_cast<const void*>(&device_create_blend_state);
        t[21] = reinterpret_cast<const void*>(&device_create_depth_state);
        t[22] = reinterpret_cast<const void*>(&device_create_raster_state);
        t[23] = reinterpret_cast<const void*>(&device_create_sampler);
        t[27] = reinterpret_cast<const void*>(&device_create_deferred);
        t[24] = reinterpret_cast<const void*>(&device_create_query); // Reference 14057faa0.
        t[38] = reinterpret_cast<const void*>(&device_feature_level);
        t[39] = reinterpret_cast<const void*>(&device_creation_flags);
        t[40] = reinterpret_cast<const void*>(&device_removed_reason);
        t[41] = reinterpret_cast<const void*>(&device_get_context);
        t[44] = reinterpret_cast<const void*>(&device_get_context);
        t[45] = reinterpret_cast<const void*>(&device_create_deferred);
        t[51] = reinterpret_cast<const void*>(&device_get_context);
        t[52] = reinterpret_cast<const void*>(&device_create_deferred);
        t[55] = reinterpret_cast<const void*>(&device_get_context);
        t[59] = reinterpret_cast<const void*>(&device_create_dma);
        t[60] = reinterpret_cast<const void*>(&device_fence_pending);
        t[67] = reinterpret_cast<const void*>(&device_create_sampler_x); // 11295 18002b540 -> 180027b60; reference 140066cb0.
        t[68] = reinterpret_cast<const void*>(&device_create_deferred);
        t[69] = reinterpret_cast<const void*>(&device_garbage_collect); // 11295 18002b560; reference 140058bb0.
        return t;
    }();
    return table;
}
template<class Mask> void set_mask_bit(Mask& mask,UINT slot,bool non_null) {
    const Mask bit=Mask{1}<<slot;
    if(non_null)mask|=bit;else mask&=~bit;
}
void set_srv_mask_bit(std::array<UINT64,2>& mask,UINT slot,bool non_null) {
    set_mask_bit(mask[slot>>6],slot&63,non_null);
}
template<class T,std::size_t N>
void update_context_slot_mask(Context* self,const std::array<T*,N>& current,UINT slot,bool non_null) {
    if constexpr(std::is_same_v<T,BufferView> && N==D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) {
        for(UINT s=0;s<self->shader_resources.size();++s)if(&current==&self->shader_resources[s]){set_srv_mask_bit(self->srv_bound_mask[s],slot,non_null);return;}
    } else if constexpr(std::is_same_v<T,Buffer> && N==D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT) {
        for(UINT s=0;s<self->constants.size();++s)if(&current==&self->constants[s]){set_mask_bit(self->cb_bound_mask[s],slot,non_null);return;}
    } else if constexpr(std::is_same_v<T,Buffer> && N==D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
        if(&current==&self->vertex_buffers)set_mask_bit(self->vb_bound_mask,slot,non_null);
    } else if constexpr(std::is_same_v<T,Sampler> && N==D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT) {
        if(&current==&self->pixel_samplers)set_mask_bit(self->ps_sampler_mask,slot,non_null);
        else if(&current==&self->vertex_samplers)set_mask_bit(self->vs_sampler_mask,slot,non_null);
        else if(&current==&self->geometry_samplers)set_mask_bit(self->gs_sampler_mask,slot,non_null);
        else if(&current==&self->compute_samplers)set_mask_bit(self->cs_sampler_mask,slot,non_null);
    } else if constexpr(std::is_same_v<T,BufferView> && N==64) {
        if(&current==&self->compute_uavs)set_mask_bit(self->cs_uav_mask,slot,non_null);
    } else if constexpr(std::is_same_v<T,BufferView> && N==D3D11_PS_CS_UAV_REGISTER_COUNT) {
        if(&current==&self->pixel_uavs)set_mask_bit(self->ps_uav_mask,slot,non_null);
    }
}
template<class T,std::size_t N,class Mask,class Release>
void release_masked_slots(std::array<T*,N>& slots,Mask& mask,Release release) {
    for(Mask m=mask;m;m&=m-1) {
        const UINT i=UINT(std::countr_zero(m));
        if(slots[i]){release(slots[i]);slots[i]=nullptr;}
    }
    mask=0;
}
void clear_context_bindings(Context* self,bool preserve_layout=false) {
    release_masked_slots(self->render_targets,self->rtv_bound_mask,view_release);
    if (self->depth_target) view_release(self->depth_target); self->depth_target=nullptr;
    if (self->raster_state) raster_state_release(self->raster_state); self->raster_state=nullptr;
    if (self->depth_state) depth_state_release(self->depth_state); self->depth_state=nullptr;
    if (self->blend_state) blend_state_release(self->blend_state); self->blend_state=nullptr;
    for (auto*& shader:self->shaders) { if (shader) shader_release(shader); shader=nullptr; }
    if(self->compute_shader) shader_release(self->compute_shader);self->compute_shader=nullptr;
    release_masked_slots(self->compute_samplers,self->cs_sampler_mask,sampler_release);
    release_masked_slots(self->compute_uavs,self->cs_uav_mask,view_release);
    release_masked_slots(self->pixel_uavs,self->ps_uav_mask,view_release);
    if (!preserve_layout) { if (self->input_layout) input_layout_release(self->input_layout); self->input_layout=nullptr; }
    release_masked_slots(self->pixel_samplers,self->ps_sampler_mask,sampler_release);
    release_masked_slots(self->vertex_samplers,self->vs_sampler_mask,sampler_release);
    release_masked_slots(self->geometry_samplers,self->gs_sampler_mask,sampler_release);
    for (UINT s=0;s<self->shader_resources.size();++s) {
        for(UINT half=0;half<2;++half) {
            for(UINT64 m=self->srv_bound_mask[s][half];m;m&=m-1) {
                const UINT i=half*64+UINT(std::countr_zero(m));
                if(self->shader_resources[s][i]){view_release(self->shader_resources[s][i]);self->shader_resources[s][i]=nullptr;}
            }
            self->srv_bound_mask[s][half]=0;
        }
    }
    self->srv_inheritance.clear();
    self->constant_inheritance.clear();
    self->constant_ranges={};
    if(self->packet_constants) {
        self->constants={};self->cb_bound_mask={};self->packet_constants=false;
    } else for (UINT s=0;s<self->constants.size();++s)
        release_masked_slots(self->constants[s],self->cb_bound_mask[s],buffer_release);
    release_masked_slots(self->vertex_buffers,self->vb_bound_mask,buffer_release);
    if (self->index_buffer) buffer_release(self->index_buffer); self->index_buffer=nullptr;
}
Context::~Context() {
    OperationTiming timing(frame_timing() ? &state_release_ticks:nullptr);
    for(auto& [buffer,version]:buffer_versions) if(version.mapped &&
        FAILED(unmap_title_gpu_resource(reinterpret_cast<Buffer*>(version.version.Get())->gpu)))
        default_trap("deferred map retirement",16);
    clear_context_bindings(this);
}
RecordedCommand::~RecordedCommand() { if (view) view_release(view); }
void retain_recorded_binding(Context* self,GraphicsObject* object) {
    if(!self->deferred || !object) return;
    try {self->recorded_references.emplace_back(reinterpret_cast<IUnknown*>(object));}
    catch(const std::bad_alloc&) {self->recording_error=E_OUTOFMEMORY;}
}
template<class T,std::size_t N,class Valid,class Release>
bool bind_range(Context* self,std::array<T*,N>& current,UINT start,UINT count,T* const* input,Valid valid,Release release,bool staged=false) {
    if(start>N || count>N-start) return false;
    std::array<T*,N> next{}; SIZE_T read=0;
    if(input && count) {
        if(staged)std::copy_n(input,count,next.begin()); // Private parser staging already passed the guest-memory boundary.
        else if(!ReadProcessMemory(GetCurrentProcess(),input,next.data(),count*sizeof(T*),&read) || read!=count*sizeof(T*))return false;
    }
    for(UINT i=0;i<count;++i) if(next[i] && !valid(next[i])) return false;
    for(UINT i=0;i<count;++i) if(next[i]) {retain_recorded_binding(self,next[i]);add_ref(next[i]);}
    for(UINT i=0;i<count;++i) {
        if(current[start+i]) release(current[start+i]);
        current[start+i]=next[i];
        update_context_slot_mask(self,current,start+i,next[i]!=nullptr);
    }
    mark_binding(self,current.data()+start,count);
    if constexpr(std::is_same_v<T,BufferView> && N==D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) {
        // An explicit binding replaces any inheritance of the same slots.
        std::erase_if(self->srv_inheritance,[&](const auto& remap){
            return &current==&self->shader_resources[remap[0]] && remap[1]>=start && remap[1]-start<count;});
        if(graphics_diagnostics.load() && &current==&self->shader_resources[4]) {
            static std::atomic<UINT> observations{0};
            if(observations.fetch_add(1)<96)std::fprintf(stderr,"xone-era: PS bind context=%p deferred=%u start=%u count=%u t0=%p t1=%p\n",
                self,self->deferred,start,count,current[0],current[1]);
        }
    }
    if constexpr(std::is_same_v<T,Buffer> && N==D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT) {
        std::erase_if(self->constant_inheritance,[&](const auto& remap){
            return &current==&self->constants[remap[0]] && remap[1]>=start && remap[1]-start<count;});
        for(UINT stage=0;stage<self->constants.size();++stage)if(&current==&self->constants[stage])
            for(UINT i=0;i<count;++i)self->constant_ranges[stage][start+i]={};
    }
    return true;
}
void STDMETHODCALLTYPE context_pixel_samplers(Context* self,UINT start,UINT count,Sampler* const* input) {
    if(!bind_range(self,self->pixel_samplers,start,count,input,[&](Sampler* s){return s->vtable==sampler_vtable().data() && s->device==self->device;},sampler_release))
        default_trap("ID3D11DeviceContextX",self->device->legacy ? 11 : 12);
}
void STDMETHODCALLTYPE context_pixel_resources(Context* self,BufferView* const* input,UINT,UINT packet) {
    // Reference 140220240: PS SRDs start at 0x6b40, 32 registers per slot;
    // count minus one occupies the header above bit 18.
    const UINT address=packet&0xffff, count=(packet>>19)+1, start=(address-0x6b40)>>5;
    if(address<0x6b40 || ((address-0x6b40)&31) || ((packet>>16)&7)!=7 ||
        !bind_range(self,self->shader_resources[4],start,count,input,[&](BufferView* v){return v->vtable==srv_vtable().data() && v->device==self->device && v->view_type==2;},view_release))
        default_trap("ID3D11DeviceContextX",10);
}
template<UINT Stage,UINT Slot> void STDMETHODCALLTYPE context_resources(Context* self,UINT start,UINT count,BufferView* const* input) {
    auto& resources=self->shader_resources[Stage];
    if(!bind_range(self,resources,start,count,input,[&](BufferView* v){
        return v->vtable==srv_vtable().data() && v->device==self->device && v->view_type==2;
    },view_release)) default_trap("ID3D11DeviceContextX",Slot);
}
HRESULT resolve_offset_constants(Buffer* parent,UINT64 offset,Buffer*& out) {
    // Reference 1401f0930 / 1401f0380: retain a matching live placement buffer or create an alias over the same bytes.
    if(!offset){out=parent;return S_OK;}
    const auto base=reinterpret_cast<std::uintptr_t>(parent->allocation_start);
    if(offset>UINTPTR_MAX-base)return E_INVALIDARG;
    const auto key=std::make_pair(base+std::uintptr_t(offset),parent->desc.standard.ByteWidth);
    auto* device=parent->device;
    const auto remember=[&](Buffer* buffer) {
        if(!buffer->allocation_owner)buffer->allocation_owner=parent->allocation_owner;
        buffer->gpu.allocation_owner=buffer->allocation_owner;
        if(std::none_of(parent->constant_aliases.begin(),parent->constant_aliases.end(),
            [&](const auto& alias){return alias.Get()==reinterpret_cast<IUnknown*>(buffer);}))
            parent->constant_aliases.emplace_back(reinterpret_cast<IUnknown*>(buffer));
        out=buffer;
    };
    {
        std::lock_guard lock(device->ownership);
        const auto found=device->constant_buffers.find(key);
        if(found!=device->constant_buffers.end()){remember(found->second);return S_OK;}
    }
    LegacyBufferDesc desc{};desc.standard.ByteWidth=parent->desc.standard.ByteWidth;desc.standard.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    void* raw=nullptr;const HRESULT hr=create_buffer(device,&desc,nullptr,&raw,reinterpret_cast<void*>(key.first));
    if(FAILED(hr))return hr;
    Microsoft::WRL::ComPtr<IUnknown> created;created.Attach(reinterpret_cast<IUnknown*>(raw));
    {
        std::lock_guard lock(device->ownership);
        const auto found=device->constant_buffers.find(key);
        if(found==device->constant_buffers.end())return E_UNEXPECTED;
        remember(found->second);
    }
    return S_OK;
}
HRESULT bind_fast_resources(Context* self,const void* begin,const void* end) {
    struct BindingTiming {
        LONGLONG start=frame_timing() ? timing_tick():0;
        ~BindingTiming(){if(start){++fast_binding_calls;fast_binding_ticks+=timing_tick()-start;}}
    } timing;
    auto cursor=reinterpret_cast<std::uintptr_t>(begin);
    const auto limit=reinterpret_cast<std::uintptr_t>(end);
    if(cursor>limit || (cursor&3) || (limit&3))return E_INVALIDARG;
    // One maximum-sized packet fits on the stack; larger streams retain the bounded per-packet path.
    std::array<UINT32,129> snapshot;
    const bool local=limit-cursor<=sizeof snapshot;
    if(local && cursor!=limit) {
        SIZE_T read=0;const SIZE_T bytes=limit-cursor;
        if(!ReadProcessMemory(GetCurrentProcess(),begin,snapshot.data(),bytes,&read) || read!=bytes)return E_INVALIDARG;
    }
    const auto read_packet=[&](void* destination,SIZE_T bytes) {
        if(local){std::memcpy(destination,reinterpret_cast<const BYTE*>(snapshot.data())+(cursor-reinterpret_cast<std::uintptr_t>(begin)),bytes);return true;}
        SIZE_T read=0;return ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(cursor),destination,bytes,&read) && read==bytes;
    };
    auto resources=self->shader_resources;
    std::array samplers{self->pixel_samplers,self->vertex_samplers,self->geometry_samplers,self->compute_samplers};
    auto constants=self->constants;auto vertices=self->vertex_buffers;
    auto strides=self->vertex_strides,offsets=self->vertex_offsets;
    struct Range {UINT first=UINT_MAX,last=0;void include(UINT start,UINT count){first=(std::min)(first,start);last=(std::max)(last,start+count);}};
    std::array<Range,6> resource_ranges{},constant_ranges{};std::array<Range,4> sampler_ranges{};Range vertex_range;
    std::array<UINT,6> constant_slots{};
    const auto index=[](UINT stage){constexpr UINT stages[]{1,4,5,2,0,3};return stages[stage];};
    // Reference 1401db480: signed objects, shader-stage ranges and packed vertex stride/offset.
    while(cursor<limit) {
        UINT header=0;SIZE_T read=0;
        if(limit-cursor<4 || !read_packet(&header,4))return E_INVALIDARG;
        cursor+=4;
        const UINT count=header&255,start=(header>>8)&255,stage=(header>>16)&15,kind=(header>>28)&7;
        const bool vertex=kind==1 && (header&0x0fff0000)==0x01060000;
        const bool placement=kind==1 && (header&0x0ff00000)==0x01000000 && stage<6;
        if(!(header&0x80000000u) || (!vertex && !placement && ((header&0x0ff00000) || stage>5 || kind>2)))return DXGI_ERROR_UNSUPPORTED;
        if(!count || count>32 || count>(limit-cursor)/16)return E_INVALIDARG;
        const UINT slot_index=vertex ? 0:index(stage);
        if(!vertex && kind==2 && slot_index>=4)return DXGI_ERROR_UNSUPPORTED; // HS/DS samplers remain unimplemented.
        const SIZE_T slots=vertex?vertices.size():kind==0?resources[stage].size():kind==1?constants[slot_index].size():samplers[slot_index].size();
        if(start>=slots || count>slots-start)return E_INVALIDARG;
        // Reference 1401db480 consumes contiguous packet entries; snapshot their bounded span once.
        std::array<std::array<UINT64,2>,32> entries;
        const SIZE_T bytes=SIZE_T(count)*sizeof entries[0];
        if(!read_packet(entries.data(),bytes))return E_INVALIDARG;
        for(UINT i=0;i<count;++i,cursor+=16) {
            const auto& entry=entries[i];
            if(vertex) {if((entry[1]&0xffffffffffffull)>UINT_MAX)return E_INVALIDARG;}
            else if(!placement && entry[1])return DXGI_ERROR_UNSUPPORTED;
            auto* object=reinterpret_cast<GraphicsObject*>(entry[0]);
            if(object) {
                struct Prefix {const void* table;UINT refs,flags;Device* device;void* private_data;GraphicsObject* resource;UINT type,reserved;} prefix{};
                static_assert(sizeof prefix==offsetof(BufferView,descriptor));
                const auto table=vertex || kind==1 ? buffer_vtable().data():kind==0?srv_vtable().data():sampler_vtable().data();
                if(!ReadProcessMemory(GetCurrentProcess(),object,&prefix,sizeof prefix,&read) || read!=sizeof prefix || prefix.table!=table || prefix.device!=self->device ||
                    (!vertex && kind==0 && prefix.type!=2))return E_INVALIDARG;
                if(vertex || kind==1) {
                    const auto& desc=static_cast<Buffer*>(object)->desc.standard;
                    if(!(desc.BindFlags&(vertex?D3D11_BIND_VERTEX_BUFFER:D3D11_BIND_CONSTANT_BUFFER)) || (vertex && UINT(entry[1])>desc.ByteWidth))return E_INVALIDARG;
                }
            }
            if(placement && object) {
                auto* parent=static_cast<Buffer*>(object);
                if(const auto version=self->buffer_versions.find(parent);version!=self->buffer_versions.end())
                    parent=reinterpret_cast<Buffer*>(version->second.version.Get());
                Buffer* resolved=nullptr;const HRESULT hr=resolve_offset_constants(parent,entry[1],resolved);
                if(FAILED(hr))return hr;
                object=resolved;
            }
            if(vertex){vertices[start+i]=static_cast<Buffer*>(object);strides[start+i]=UINT(entry[1]>>48);offsets[start+i]=UINT(entry[1]);}
            else if(kind==0)resources[stage][start+i]=static_cast<BufferView*>(object);
            else if(kind==1){constants[slot_index][start+i]=static_cast<Buffer*>(object);constant_slots[slot_index]|=1u<<(start+i);}
            else samplers[slot_index][start+i]=static_cast<Sampler*>(object);
        }
        if(vertex)vertex_range.include(start,count);
        else if(kind==0)resource_ranges[stage].include(start,count);
        else if(kind==1)constant_ranges[slot_index].include(start,count);
        else sampler_ranges[slot_index].include(start,count);
    }
    // Keep all staged objects alive before any old stage drops its last binding.
    constexpr SIZE_T capacity=6*D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT+4*D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT+
        6*D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT+D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
    struct Pins {
        std::array<IUnknown*,capacity> objects;SIZE_T count=0;
        void add(IUnknown* object){object->AddRef();objects[count++]=object;}
        ~Pins(){while(count)objects[--count]->Release();}
    } pins; // Retain/destroy populated slots only; the unused bounded capacity contains no COM objects.
    const auto pin=[&](const auto& next,const Range& range){for(UINT i=range.first;i<range.last;++i)if(next[i])pins.add(reinterpret_cast<IUnknown*>(next[i]));};
    for(UINT stage=0;stage<6;++stage)pin(resources[stage],resource_ranges[stage]);
    for(UINT stage=0;stage<4;++stage)pin(samplers[stage],sampler_ranges[stage]);
    for(UINT stage=0;stage<6;++stage)pin(constants[stage],constant_ranges[stage]);
    pin(vertices,vertex_range);
    const auto apply=[&](auto& current,const auto& next,const Range& range,auto valid,auto release) {
        return range.first==UINT_MAX || bind_range(self,current,range.first,range.last-range.first,next.data()+range.first,valid,release,true);
    };
    for(UINT stage=0;stage<6;++stage)if(!apply(self->shader_resources[stage],resources[stage],resource_ranges[stage],
        [&](BufferView* v){return v->vtable==srv_vtable().data() && v->device==self->device && v->view_type==2;},view_release))return E_INVALIDARG;
    std::array current_samplers{&self->pixel_samplers,&self->vertex_samplers,&self->geometry_samplers,&self->compute_samplers};
    for(UINT stage=0;stage<4;++stage) {
        if(!apply(*current_samplers[stage],samplers[stage],sampler_ranges[stage],
            [&](Sampler* v){return v->vtable==sampler_vtable().data() && v->device==self->device;},sampler_release))return E_INVALIDARG;
    }
    // Gaps between packets keep their windows/inheritance; only explicitly written slots reset them.
    for(UINT stage=0;stage<6;++stage)for(UINT slot=0;slot<constants[stage].size();++slot)if((constant_slots[stage]>>slot)&1)
        if(!bind_range(self,self->constants[stage],slot,1,constants[stage].data()+slot,
            [&](Buffer* v){return v->vtable==buffer_vtable().data() && v->device==self->device && (v->desc.standard.BindFlags&D3D11_BIND_CONSTANT_BUFFER);},buffer_release,true))return E_INVALIDARG;
    if(!apply(self->vertex_buffers,vertices,vertex_range,
        [&](Buffer* v){return v->vtable==buffer_vtable().data() && v->device==self->device && (v->desc.standard.BindFlags&D3D11_BIND_VERTEX_BUFFER);},buffer_release))return E_INVALIDARG;
    for(UINT i=vertex_range.first;i<vertex_range.last;++i){self->vertex_strides[i]=strides[i];self->vertex_offsets[i]=offsets[i];}
    return S_OK;
}
void STDMETHODCALLTYPE context_fast_resources(Context* self,const void* begin,const void* end) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=bind_fast_resources(self,begin,end);}catch(const std::bad_alloc&) {}
    if(FAILED(hr)) {
        std::fprintf(stderr,"xone-era: SetFastResources refused 0x%08lX\n",hr);
        (void)trap_slot<kind_context,209>(self,reinterpret_cast<std::uintptr_t>(begin),reinterpret_cast<std::uintptr_t>(end));
    }
}
template<UINT Stage,UINT Slot> void STDMETHODCALLTYPE context_constants(Context* self,UINT start,UINT count,Buffer* const* input) {
    if(!bind_range(self,self->constants[Stage],start,count,input,[&](Buffer* b){return b->vtable==buffer_vtable().data() && b->device==self->device &&
        (b->desc.standard.BindFlags&D3D11_BIND_CONSTANT_BUFFER);},buffer_release)) default_trap("ID3D11DeviceContextX",Slot);
}
template<UINT Stage,UINT Slot> void STDMETHODCALLTYPE context_constants1(Context* self,UINT start,UINT count,Buffer* const* input,const UINT* first,const UINT* sizes) {
    // Reference 14021e800..14021f190 / 1401d9610: the two arrays are recorded with the buffer, not discarded.
    constexpr UINT slots=D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
    std::array<UINT,slots> offsets{},lengths{};SIZE_T read=0;
    bool valid=start<=slots && count<=slots-start;
    if(valid && first && count)valid=ReadProcessMemory(GetCurrentProcess(),first,offsets.data(),count*4,&read) && read==count*4;
    if(valid && sizes && count)valid=ReadProcessMemory(GetCurrentProcess(),sizes,lengths.data(),count*4,&read) && read==count*4;
    for(UINT i=0;valid && i<count;++i)valid=lengths[i]<=4096;
    if(valid)valid=bind_range(self,self->constants[Stage],start,count,input,[&](Buffer* b){return b->vtable==buffer_vtable().data() && b->device==self->device &&
        (b->desc.standard.BindFlags&D3D11_BIND_CONSTANT_BUFFER);},buffer_release);
    if(!valid){(void)trap_slot<kind_context,Slot>(self,start,count,offsets[0],lengths[0]);return;}
    for(UINT i=0;i<count;++i)self->constant_ranges[Stage][start+i]={offsets[i],lengths[i]};
}
HRESULT allocate_upload_window(Device* device,UINT64 aligned,std::shared_ptr<ConstantPage>& retained,UINT64& offset) try {
    if(!aligned || aligned>UINT_MAX || (aligned&255))return E_INVALIDARG;
    const auto size=upload_class(UINT(aligned));
    auto lease=std::make_shared<ConstantBlock>();
    lease->arena=device->constant_arena;
    auto& arena=*lease->arena;
    std::unique_ptr<ConstantPage> fresh;
    std::unique_lock lock(arena.mutex);
    // Reference 1401ce9c0. Reuse a retired block of this class even while
    // adjacent blocks are still in flight. Otherwise carve a contiguous tail.
    const auto select=[&]() -> ConstantPage* {
        if(size.index==upload_classes)return nullptr;
        ConstantPage* tail=nullptr;
        for(const auto& page:arena.pages) {
            if(page->free_heads[size.index])return page.get();
            if(!tail && page->live && size.bytes<=page->capacity-page->used)tail=page.get();
        }
        return tail ? tail:arena.spare;
    };
    auto* page=select();
    if(!page) {
        // Reference 1401cfd60/1401ce5b0. Map outside the allocator lock,
        // then retry the free lists in case a submission retired meanwhile.
        lock.unlock();
        fresh=std::make_unique<ConstantPage>();
        fresh->capacity=size.index==upload_classes ? size.bytes:upload_page_bytes;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_UPLOAD;heap.CreationNodeMask=heap.VisibleNodeMask=1;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=fresh->capacity;
        desc.Height=1;desc.DepthOrArraySize=1;desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr=device->d3d12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&fresh->resource));
        const D3D12_RANGE empty{};void* mapped=nullptr;
        if(SUCCEEDED(hr))hr=fresh->resource->Map(0,&empty,&mapped);
        if(FAILED(hr))return hr;
        fresh->mapped=static_cast<BYTE*>(mapped);fresh->address=fresh->resource->GetGPUVirtualAddress();
        fresh->slots.reserve(1);
        lock.lock();
        page=select();
        if(!page) {
            page=fresh.get();
            arena.pages.push_back(std::move(fresh));
        }
    }
    if(size.index<upload_classes && page->free_heads[size.index]) {
        lease->slot=page->free_heads[size.index]-1;
        page->free_heads[size.index]=page->slots[lease->slot].next;
    } else {
        lease->slot=UINT(page->slots.size());
        page->slots.push_back({page->used,0});
        page->used+=size.bytes;
    }
    if(arena.spare==page)arena.spare=nullptr;
    ++page->live;
    lease->bucket=size.index;lease->page=page;
    offset=page->slots[lease->slot].offset;
    lock.unlock();
    retained=std::shared_ptr<ConstantPage>(std::move(lease),page);
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
HRESULT constant_view(Context* self,UINT stage,UINT slot,D3D12_CONSTANT_BUFFER_VIEW_DESC& out,
                      std::vector<ConstantWindow>& windows,
                      std::vector<std::pair<ConstantCacheKey,D3D12_CONSTANT_BUFFER_VIEW_DESC>>* draw_cache=nullptr,
                      bool* did_copy=nullptr,ConstantCursor* packet=nullptr) {
    out={};if(did_copy)*did_copy=false;
    struct CaptureInput {
        Context* self;UINT stage,slot;const D3D12_CONSTANT_BUFFER_VIEW_DESC& out;
        ~CaptureInput(){if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && out.BufferLocation && out.SizeInBytes)capture_frame_constant_input(self,stage,slot,out);}
    } capture_input{self,stage,slot,out};
    if(!packet)for(const auto& captured:self->captured_constants)if(captured.stage==stage && captured.slot==slot) {
        out=captured.image.desc;
        windows.push_back(captured.image.window); // A zero-size marker also covers a range outside the buffer.
        return S_OK;
    }
    auto* buffer=self->constants[stage][slot];if(!buffer)return S_OK;
    const auto range=self->constant_ranges[stage][slot];const UINT64 first=UINT64(range.first)*16;
    const UINT64 width=buffer->desc.standard.ByteWidth;
    if(first>=width)return S_OK; // The window has no overlap: reads zero.
    const UINT64 bytes=(std::min)(width-first,range.count ? UINT64(range.count)*16:UINT64(65536));
    const UINT aligned=UINT((bytes+255)&~UINT64{255});
    if(!self->immediate_snapshot && !buffer->borrowed && !first && bytes==width && !(width&255) && !(buffer->gpu.offset&255)) {
        const auto hr=realize_title_gpu_buffer(buffer->gpu);if(FAILED(hr))return hr;
        if(buffer->gpu.offset+first+aligned>buffer->gpu.resource->GetDesc().Width)return E_INVALIDARG;
        out={buffer->gpu.resource->GetGPUVirtualAddress()+buffer->gpu.offset+first,aligned};return S_OK;
    }
    const ConstantCacheKey key{buffer,first,bytes};
    if(draw_cache) {
        for(const auto& [cached_key,cached_desc]:*draw_cache) if(cached_key==key) {
            out=cached_desc;
            // Push a zero-size marker so caller knows a snapshot owns this input (page is already in windows).
            windows.push_back({nullptr,0});
            return S_OK;
        }
    }
    const bool use_batch_cache=!packet && self->replaying && self->draw_batch && self->draw_batch->enabled;
    if(use_batch_cache) {
        const auto found=self->draw_batch->constant_cache.find(key);
        if(found!=self->draw_batch->constant_cache.end() && (!self->immediate_snapshot || found->second.proof.unchanged())) {
            out=found->second.desc;
            windows.push_back({found->second.page,0});
            if(draw_cache)draw_cache->emplace_back(key,out);
            return S_OK;
        }
    }
    // Snapshot placement constants and partial windows (e.g. 168/7), so tiny aliases
    // share upload pages instead of each materializing a 64-KiB native allocation.
    // Zero only native CBV tail padding and retire prior GPU writes before a canonical map.
    std::shared_ptr<ConstantPage> page;UINT64 at=0;
    HRESULT hr=S_OK;
    auto* cursor=packet ? packet:(use_batch_cache ? &self->draw_batch->constant_cursor:nullptr);
    if(cursor) {
        if(aligned>cursor->remaining) {
            if(packet)return E_UNEXPECTED;
            // A replay batch can append small CBVs without locking the arena per slot.
            constexpr UINT chunk=D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT*16;
            if(aligned>chunk)return E_INVALIDARG;
            hr=allocate_upload_window(self->device,chunk,cursor->page,cursor->at);if(FAILED(hr))return hr;
            cursor->remaining=chunk;
        }
        page=cursor->page;at=cursor->at;cursor->at+=aligned;cursor->remaining-=aligned;
    } else {
        hr=allocate_upload_window(self->device,aligned,page,at);if(FAILED(hr))return hr;
    }
    void* destination=page->mapped+at;
    if(aligned>bytes)std::memset(static_cast<BYTE*>(destination)+bytes,0,SIZE_T(aligned-bytes));
    TitleGpuBufferToken proof;
    hr=copy_title_gpu_batch_input(buffer->gpu,SIZE_T(first),SIZE_T(bytes),destination,use_batch_cache && self->immediate_snapshot ? &proof:nullptr);
    if(FAILED(hr))std::fprintf(stderr,"xone-era: TMPCB batch input failed 0x%08lX bytes=%llu width=%llu\n",hr,bytes,width);
    if(frame_timing()) {
        if(graphics_worker(self->device)) {++self->device->timing.constant_copies;self->device->timing.constant_recording_copies+=hr==S_OK;}
        else {++self->captured_constant_copies;self->captured_recording_copies+=hr==S_OK;}
    }
    if(hr==S_FALSE) {
        if(self->draw_batch && self->draw_batch->draws)++TMPFIN[1];finish_draw_batch(self);
        void* source=nullptr;hr=map_title_gpu_resource(buffer->gpu,&source,true,false);
        if(SUCCEEDED(hr)) {
            std::memcpy(destination,static_cast<const BYTE*>(source)+first,SIZE_T(bytes));
            hr=unmap_title_gpu_resource(buffer->gpu);
        }
        if(FAILED(hr))std::fprintf(stderr,"xone-era: TMPCB map path failed 0x%08lX source=%p bytes=%llu width=%llu\n",hr,source,bytes,width);
    }
    if(FAILED(hr))return hr;
    if(did_copy)*did_copy=true;
    out={page->address+at,UINT(aligned)};
    if(use_batch_cache)self->draw_batch->constant_cache.insert_or_assign(key,Context::DrawBatch::CachedConstant{out,page,std::move(proof)});
    if(draw_cache)draw_cache->emplace_back(key,out);
    windows.push_back({std::move(page),aligned});return S_OK;
}
template<UINT Stage,UINT Slot> void STDMETHODCALLTYPE context_shader(Context* self,Shader* shader) {
    if(shader && (shader->vtable!=shader_vtable().data() || shader->device!=self->device || shader->stage!=Stage)) {default_trap("ID3D11DeviceContextX",Slot);return;}
    retain_recorded_binding(self,shader);
    if(shader) add_ref(shader);
    if(self->shaders[Stage]) shader_release(self->shaders[Stage]);
    self->shaders[Stage]=shader;mark_binding(self,&self->shaders[Stage]);
    constexpr UINT offset=Stage==0 ? 0x188 : Stage==1 ? 0x180 : 0x1d0;
    if(!self->device->legacy || !(self->inline_state[0x370]&2))
        std::memcpy(self->inline_state.data()+offset-32,&shader,sizeof shader);
}
void STDMETHODCALLTYPE context_input_layout(Context* self,InputLayout* layout) {
    if(layout && (layout->vtable!=input_layout_vtable().data() || layout->device!=self->device)) {default_trap("ID3D11DeviceContextX",self->device->legacy ? 18 : 19);return;}
    retain_recorded_binding(self,layout);
    if(layout) add_ref(layout);
    if(self->input_layout) input_layout_release(self->input_layout);
    self->input_layout=layout;mark_binding(self,&self->input_layout);
    if(!self->device->legacy || !(self->inline_state[0x370]&2))
        std::memcpy(self->inline_state.data()+0x178-32,&layout,sizeof layout);
}
void STDMETHODCALLTYPE context_compute_shader(Context* self,Shader* shader) {
    if(shader && (shader->vtable!=shader_vtable().data() || shader->device!=self->device || shader->stage!=5)) {
        default_trap("ID3D11DeviceContextX",69);return;
    }
    retain_recorded_binding(self,shader);
    if(shader) add_ref(shader);
    if(self->compute_shader) shader_release(self->compute_shader);
    self->compute_shader=shader;mark_binding(self,&self->compute_shader);
    if(self->device->legacy && (self->inline_state[0x370]&2))return;
    auto flags=context_state<UINT8,0x1f8>(self);
    if(!(flags&1) && context_state<Shader*,0x1f0>(self)!=shader) flags|=1;
    context_state<UINT8,0x1f8>(self,flags);
    context_state<Shader*,0x1f0>(self,shader);
    context_state<UINT64,0x218>(self,context_state<UINT64,0x218>(self)|0x20);
}
void STDMETHODCALLTYPE context_compute_samplers(Context* self,UINT start,UINT count,Sampler* const* input) {
    if(!bind_range(self,self->compute_samplers,start,count,input,[&](Sampler* sampler) {
        return sampler->vtable==sampler_vtable().data() && sampler->device==self->device;
    },sampler_release)) default_trap("ID3D11DeviceContextX",70);
}
void STDMETHODCALLTYPE context_geometry_samplers(Context* self,UINT start,UINT count,Sampler* const* input) {
    if(!bind_range(self,self->geometry_samplers,start,count,input,[&](Sampler* sampler) {
        return sampler->vtable==sampler_vtable().data() && sampler->device==self->device;
    },sampler_release)) default_trap("ID3D11DeviceContextX",32);
}
void STDMETHODCALLTYPE context_vertex_samplers(Context* self,UINT start,UINT count,Sampler* const* input) {
    // Reference 14021e850 / 1401e9250: stage 0 owns a separate sampler range.
    if(!bind_range(self,self->vertex_samplers,start,count,input,[&](Sampler* sampler) {
        return sampler->vtable==sampler_vtable().data() && sampler->device==self->device;
    },sampler_release)) default_trap("ID3D11DeviceContextX",26);
}
HRESULT execute_update(const RecordedCommand& command);
HRESULT reset_uav_counters(Context* self,std::span<BufferView* const> views,std::span<const UINT> initial) try {
    if(initial.empty())return S_OK;
    if(views.size()!=initial.size())return E_INVALIDARG;
    std::vector<std::shared_ptr<RecordedCommand>> resets;
    for(SIZE_T i=0;i<views.size();++i)if(auto* view=views[i];view && view->counter_buffer && initial[i]!=UINT_MAX) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::update;
        command->update_resource=reinterpret_cast<IUnknown*>(view->counter_buffer);command->update_bytes.resize(4);
        std::memcpy(command->update_bytes.data(),&initial[i],4);resets.push_back(std::move(command));
    }
    if(self->deferred)self->recording.insert(self->recording.end(),resets.begin(),resets.end());
    else for(const auto& command:resets) {const auto hr=execute_update(*command);if(FAILED(hr))return hr;}
    return S_OK;
} catch(const std::bad_alloc&) {if(self->deferred)self->recording_error=E_OUTOFMEMORY;return E_OUTOFMEMORY;}
void STDMETHODCALLTYPE context_compute_uavs(Context* self,UINT start,UINT count,BufferView* const* input,const UINT* initial) {
    // Reference 14057b490/1401e9dd0 records the public fifth argument; 11295's four-argument UMD bind is internal.
    std::array<BufferView*,64> next{};std::array<UINT,64> counters{};SIZE_T read=0;
    bool valid=start<=next.size() && count<=next.size()-start &&
        (!input || !count || (ReadProcessMemory(GetCurrentProcess(),input,next.data(),count*sizeof(void*),&read) && read==count*sizeof(void*))) &&
        (!initial || !count || (ReadProcessMemory(GetCurrentProcess(),initial,counters.data(),count*sizeof(UINT),&read) && read==count*sizeof(UINT)));
    for(UINT i=0;valid && i<count;++i)if(auto* view=next[i])
        valid=view->vtable==uav_vtable().data() && view->device==self->device && view->view_type==3 && view->heap;
    if(valid) {
        const auto hr=reset_uav_counters(self,{next.data(),count},{counters.data(),initial ? count:0});
        if(FAILED(hr)){std::fprintf(stderr,"xone-era: CS UAV counter reset failed 0x%08lX\n",hr);valid=false;}
    }
    if(!valid || !bind_range(self,self->compute_uavs,start,count,next.data(),[&](BufferView* view) {
        return view->vtable==uav_vtable().data() && view->device==self->device && view->view_type==3 && view->heap;
    },view_release)) (void)trap_slot<kind_context,68>(self,start,count,reinterpret_cast<std::uintptr_t>(input));
}
void STDMETHODCALLTYPE context_vertices(Context* self,UINT start,UINT count,Buffer* const* input,const UINT* strides,const UINT* offsets) {
    decltype(self->vertex_strides) next_strides{},next_offsets{}; SIZE_T read=0;
    if(start>next_strides.size() || count>next_strides.size()-start || (count &&
        (!strides || !offsets || !ReadProcessMemory(GetCurrentProcess(),strides,next_strides.data(),count*sizeof(UINT),&read) || read!=count*sizeof(UINT) ||
        !ReadProcessMemory(GetCurrentProcess(),offsets,next_offsets.data(),count*sizeof(UINT),&read) || read!=count*sizeof(UINT)))) {default_trap("ID3D11DeviceContextX",20);return;}
    if(!bind_range(self,self->vertex_buffers,start,count,input,[&](Buffer* b){return b->vtable==buffer_vtable().data() && b->device==self->device &&
        (b->desc.standard.BindFlags&D3D11_BIND_VERTEX_BUFFER);},buffer_release)) {default_trap("ID3D11DeviceContextX",20);return;}
    std::copy_n(next_strides.begin(),count,self->vertex_strides.begin()+start);
    std::copy_n(next_offsets.begin(),count,self->vertex_offsets.begin()+start);
}
void STDMETHODCALLTYPE legacy_context_vertices(Context* self,UINT start,UINT count,Buffer* const* input,const UINT* strides,const UINT* offsets) {
    // 11295 180010580: a null array clears all 32 slots without reading strides/offsets.
    if(!input) {
        std::array<UINT,D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> zero{};
        context_vertices(self,0,UINT(zero.size()),nullptr,zero.data(),zero.data());
    } else context_vertices(self,start,count,input,strides,offsets);
}
void STDMETHODCALLTYPE context_indices(Context* self,UINT format,Buffer* buffer,UINT offset) {
    // Xbox hardware index formats 0/1 represent 16/32 bits (title 140214850).
    if(format>1 || (buffer && (buffer->vtable!=buffer_vtable().data() || buffer->device!=self->device ||
        !(buffer->desc.standard.BindFlags&D3D11_BIND_INDEX_BUFFER) || offset>buffer->desc.standard.ByteWidth || offset%(format ? 4 : 2)))) {
        default_trap("ID3D11DeviceContextX",21);return;
    }
    retain_recorded_binding(self,buffer);
    if(buffer) add_ref(buffer);
    if(self->index_buffer) buffer_release(self->index_buffer);
    self->index_buffer=buffer;self->index_offset=offset;mark_binding(self,&self->index_buffer);self->index_format=format ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
}
void STDMETHODCALLTYPE context_set_raster(Context* self,RasterState* state) {
    if(state && (state->vtable!=raster_state_vtable().data() || state->device!=self->device)) {default_trap("ID3D11DeviceContextX",self->device->legacy ? 43 : 44);return;}
    retain_recorded_binding(self,state);
    if(state) add_ref(state);
    if(self->raster_state) raster_state_release(self->raster_state);
    self->raster_state=state;mark_binding(self,&self->raster_state);
}
void STDMETHODCALLTYPE context_set_depth_state(Context* self,DepthState* state,UINT reference) {
    if(state && (state->vtable!=depth_state_vtable().data() || state->device!=self->device)) {default_trap("ID3D11DeviceContextX",self->device->legacy ? 36 : 37);return;}
    retain_recorded_binding(self,state);
    if(state) add_ref(state);
    if(self->depth_state) depth_state_release(self->depth_state);
    self->depth_state=state; self->stencil_reference=reference;mark_binding(self,&self->depth_state);
}
void STDMETHODCALLTYPE context_set_blend(Context* self,BlendState* state,const FLOAT* factor,UINT mask) {
    const UINT slot=self->device->legacy ? 35 : 36;
    if(state && (state->vtable!=blend_state_vtable().data() || state->device!=self->device)) {default_trap("ID3D11DeviceContextX",slot);return;}
    std::array<FLOAT,4> next{1,1,1,1}; SIZE_T read=0;
    if(factor && (!ReadProcessMemory(GetCurrentProcess(),factor,next.data(),sizeof next,&read) || read!=sizeof next)) {default_trap("ID3D11DeviceContextX",slot);return;}
    retain_recorded_binding(self,state);
    if(state) add_ref(state);
    if(self->blend_state) blend_state_release(self->blend_state);
    self->blend_state=state; self->blend_factor=next; self->sample_mask=mask;mark_binding(self,&self->blend_state);
}
void STDMETHODCALLTYPE context_set_render_targets(Context* self, UINT count, BufferView* const* views, BufferView* depth) {
    std::array<BufferView*,D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> next{};
    const auto invalid = [&] {
        if (self->device->legacy) (void)trap_slot<kind_context,33>(self,count,reinterpret_cast<std::uintptr_t>(views),reinterpret_cast<std::uintptr_t>(depth));
        else (void)trap_slot<kind_context,34>(self,count,reinterpret_cast<std::uintptr_t>(views),reinterpret_cast<std::uintptr_t>(depth));
    };
    SIZE_T read = 0;
    if (count > next.size() || (views && count &&
        (!ReadProcessMemory(GetCurrentProcess(),views,next.data(),count*sizeof(void*),&read) || read != count*sizeof(void*)))) {
        invalid(); return;
    }
    for (auto* view : next) if (view && (view->device != self->device || view->view_type != 0 || !view->heap)) { invalid(); return; }
    if (depth && (depth->device != self->device || depth->view_type != 1 || !depth->heap)) { invalid(); return; }
    for (auto* view : next) if (view) {retain_recorded_binding(self,view);view_add_ref(view);}
    if (depth) {retain_recorded_binding(self,depth);view_add_ref(depth);}
    for (auto* view : self->render_targets) if (view) view_release(view);
    if (self->depth_target) view_release(self->depth_target);
    self->render_targets = next; self->depth_target = depth;
    self->rtv_bound_mask = 0;
    for (UINT i = 0; i < next.size(); ++i) if (next[i]) self->rtv_bound_mask |= UINT8(1u << i);
    // Reference 1401e9910: a draw bundle (deferred flag 0x20000) keeps the binding locally but records no
    // target command, so replay draws into the executing context's targets.
    if(self->deferred && (self->creation_flags&0x20000))return;
    mark_binding(self,self->render_targets.data(),self->render_targets.size());mark_binding(self,&self->depth_target);
}
// Reference 1401e9910: each half is skipped by its KEEP count (UINT_MAX); the UAV half
// rebinds all pixel slots, clearing those outside [start, start+count).
void STDMETHODCALLTYPE context_set_targets_and_uavs(Context* self,UINT count,BufferView* const* views,BufferView* depth,
                                                    UINT uav_start,UINT uav_count,BufferView* const* uavs,const UINT* initial) {
    if(uav_count!=UINT_MAX) {
        std::array<BufferView*,D3D11_PS_CS_UAV_REGISTER_COUNT> next{};std::array<UINT,D3D11_PS_CS_UAV_REGISTER_COUNT> counters{};SIZE_T read=0;
        bool valid=uav_start<=next.size() && uav_count<=next.size()-uav_start &&
            (!uavs || !uav_count || (ReadProcessMemory(GetCurrentProcess(),uavs,next.data()+uav_start,uav_count*sizeof(void*),&read) && read==uav_count*sizeof(void*))) &&
            (!initial || !uav_count || (ReadProcessMemory(GetCurrentProcess(),initial,counters.data(),uav_count*sizeof(UINT),&read) && read==uav_count*sizeof(UINT)));
        for(UINT i=0;valid && i<uav_count;++i)if(auto* view=next[uav_start+i])
            valid=view->vtable==uav_vtable().data() && view->device==self->device && view->view_type==3 && view->heap;
        // Reference 1401e9910/14057b0b0: UINT_MAX preserves the shared hidden counter;
        // other values update it in context order, using the existing canonical ownership gate.
        if(valid) {
            const auto hr=reset_uav_counters(self,{next.data()+uav_start,uav_count},{counters.data(),initial ? uav_count:0});
            if(FAILED(hr)){std::fprintf(stderr,"xone-era: OM UAV counter reset failed 0x%08lX\n",hr);valid=false;}
        }
        if(!valid || !bind_range(self,self->pixel_uavs,0,UINT(next.size()),next.data(),[&](BufferView* view) {
            return view->vtable==uav_vtable().data() && view->device==self->device && view->view_type==3 && view->heap;
        },view_release)) {
            std::fprintf(stderr,"xone-era: OMSetRenderTargetsAndUnorderedAccessViews refused UAVs start=%u count=%u\n",uav_start,uav_count);
            (void)trap_slot<kind_context,34>(self,count,reinterpret_cast<std::uintptr_t>(views),reinterpret_cast<std::uintptr_t>(depth),uav_start);return;
        }
    }
    if(count!=UINT_MAX) context_set_render_targets(self,count,views,depth);
}
void STDMETHODCALLTYPE context_get_render_targets(Context* self,UINT count,BufferView** views,BufferView** depth) {
    if (count>self->render_targets.size()) { default_trap("ID3D11DeviceContextX",89);return; }
    // 11295 180007cb0: FAST_SEMANTICS suppresses queries, not deferred type itself.
    if (views) for (UINT i=0;i<count;++i) {
        auto* view=(self->creation_flags&0x80000) ? nullptr : self->render_targets[i];if (view) view_add_ref(view);views[i]=view;
    }
    if (depth) { auto* view=(self->creation_flags&0x80000) ? nullptr : self->depth_target;if (view) view_add_ref(view);*depth=view; }
}
// Same query suppression as OMGetRenderTargets (11295 180007cb0) under FAST_SEMANTICS.
void STDMETHODCALLTYPE context_get_raster(Context* self,RasterState** state) {
    if (!state) return;
    auto* current=(self->creation_flags&0x80000) ? nullptr : self->raster_state;if (current) add_ref(current);*state=current;
}
void STDMETHODCALLTYPE context_get_blend(Context* self,BlendState** state,FLOAT* factor,UINT* mask) {
    const bool hidden=(self->creation_flags&0x80000)!=0;
    if (state) { auto* current=hidden ? nullptr : self->blend_state;if (current) add_ref(current);*state=current; }
    if (factor) for (UINT i=0;i<4;++i) factor[i]=hidden ? 1.0f : self->blend_factor[i];
    if (mask) *mask=hidden ? UINT_MAX : self->sample_mask;
}
template<UINT Stage,UINT Slot> void STDMETHODCALLTYPE context_get_resources(Context* self,UINT start,UINT count,BufferView** views) {
    const auto& current=self->shader_resources[Stage];
    if (start>current.size() || count>current.size()-start) { (void)trap_slot<kind_context,Slot>(self,start,count);return; }
    if (views) for (UINT i=0;i<count;++i) {
        auto* view=(self->creation_flags&0x80000) ? nullptr : current[start+i];if (view) view_add_ref(view);views[i]=view;
    }
}
void STDMETHODCALLTYPE context_get_depth_state(Context* self,DepthState** state,UINT* reference) {
    const bool hidden=(self->creation_flags&0x80000)!=0;
    if (state) { auto* current=hidden ? nullptr : self->depth_state;if (current) add_ref(current);*state=current; }
    if (reference) *reference=hidden ? 0 : self->stencil_reference;
}
void STDMETHODCALLTYPE context_set_viewports(Context* self, UINT count, const D3D11_VIEWPORT* input) {
    decltype(self->viewports) next{};
    SIZE_T read = 0;
    bool valid = count <= next.size() && (!count || (input &&
        ReadProcessMemory(GetCurrentProcess(),input,next.data(),count*sizeof(*input),&read) && read == count*sizeof(*input)));
    for (UINT i = 0; valid && i < count; ++i) {
        const auto& v = next[i];
        valid = std::isfinite(v.TopLeftX) && std::isfinite(v.TopLeftY) && std::isfinite(v.Width) && std::isfinite(v.Height) &&
            std::isfinite(v.MinDepth) && std::isfinite(v.MaxDepth) && v.Width >= 0 && v.Height >= 0 &&
            v.Width <= D3D11_VIEWPORT_BOUNDS_MAX && v.Height <= D3D11_VIEWPORT_BOUNDS_MAX &&
            v.TopLeftX >= D3D11_VIEWPORT_BOUNDS_MIN && v.TopLeftY >= D3D11_VIEWPORT_BOUNDS_MIN &&
            v.TopLeftX + v.Width <= D3D11_VIEWPORT_BOUNDS_MAX && v.TopLeftY + v.Height <= D3D11_VIEWPORT_BOUNDS_MAX &&
            v.MinDepth >= 0 && v.MinDepth <= 1 && v.MaxDepth >= 0 && v.MaxDepth <= 1;
    }
    if (!valid) {
        (void)trap_slot<kind_context,45>(self,count,reinterpret_cast<std::uintptr_t>(input)); return;
    }
    self->viewports = next; self->viewport_count = count; mark_binding(self,self->viewports.data());
}
void STDMETHODCALLTYPE context_get_viewports(Context* self, UINT* count, D3D11_VIEWPORT* out) {
    if (!count) return;
    if (out) {
        if (*count > self->viewports.size()) {
            (void)trap_slot<kind_context,96>(self,reinterpret_cast<std::uintptr_t>(count),reinterpret_cast<std::uintptr_t>(out)); return;
        }
        std::copy_n(self->viewports.begin(),*count,out);
    }
    *count = self->viewport_count;
}
void STDMETHODCALLTYPE legacy_context_set_viewports(Context* self,UINT count,const D3D11_VIEWPORT* input) {
    const D3D11_VIEWPORT zero{}; // 11295 18000b180 substitutes one zero viewport for count zero.
    context_set_viewports(self,count ? count : 1,count ? input : &zero);
}
void STDMETHODCALLTYPE legacy_context_get_viewports(Context* self,UINT* count,D3D11_VIEWPORT* out) {
    if (!count) return;
    const UINT capacity=*count;
    // 11295 180008600 suppresses queries only for FAST_SEMANTICS (private +0xc11 bit 5).
    if (self->creation_flags&0x80000) {
        if (out && capacity>self->viewports.size()) {default_trap("ID3D11DeviceContextX",95);return;}
        if (out) std::fill_n(out,capacity,D3D11_VIEWPORT{});
        *count=0;return;
    }
    context_get_viewports(self,count,out);
    if (out) *count=(std::min)(capacity,*count);
}
void STDMETHODCALLTYPE context_set_scissors(Context* self,UINT count,const D3D11_RECT* input) {
    // Reference 14057ba10 / 1401ea0b0: atomically replace the rectangle array, including zero count.
    decltype(self->scissors) next{};SIZE_T read=0;
    if(count>next.size() || (count && (!input || !ReadProcessMemory(GetCurrentProcess(),input,next.data(),count*sizeof(*input),&read) || read!=count*sizeof(*input)))) {
        default_trap("ID3D11DeviceContextX",45);return;
    }
    self->scissors=next;self->scissor_count=count;mark_binding(self,self->scissors.data());
}
void STDMETHODCALLTYPE context_get_scissors(Context* self,UINT* count,D3D11_RECT* out) {
    if(!count)return;
    // Reference 14057f200: cap the write at sixteen, zero the unused requested entries and return the actual count.
    if(out)std::copy_n(self->scissors.begin(),(std::min)(*count,UINT(self->scissors.size())),out);
    *count=self->scissor_count;
}
// Capture the same state consumed by execute_draw, retaining objects rather than pixel copies.
std::unique_ptr<Context> capture_draw_state(Context* self,std::unique_ptr<Context> state={},bool recorded=false) {
    if(frame_timing())++snapshot_calls;
    OperationTiming timing(frame_timing() ? &snapshot_ticks:nullptr);
    if(!state)state=std::make_unique<Context>();
    state->device=self->device;
    state->inline_state=self->inline_state;
    const auto retain=[](auto* object) { if(object) add_ref(object);return object; };
    const auto copy_masked=[&](auto& out,const auto& in,auto& out_mask,auto in_mask) {
        out_mask=in_mask;
        for(auto m=in_mask;m;m&=m-1) {
            const UINT i=UINT(std::countr_zero(m));
            out[i]=retain(in[i]);
        }
    };
    // A recorded draw already retained the deferred versions. Its snapshot has
    // no live rename table. Immediate versions are applied after inheritance.
    std::unique_lock versions(renamed_buffers,std::defer_lock);if(!recorded && !self->deferred)versions.lock();
    const bool has_versions=!recorded && !self->buffer_versions.empty();
    const auto retain_buffer=[&](Buffer* buffer) {
        if(!buffer)return buffer;
        if(has_versions) {
            const auto version=self->buffer_versions.find(buffer);
            if(version!=self->buffer_versions.end()) buffer=reinterpret_cast<Buffer*>(version->second.version.Get());
        }
        return retain(buffer);
    };
    copy_masked(state->render_targets,self->render_targets,state->rtv_bound_mask,self->rtv_bound_mask);
    state->depth_target=retain(self->depth_target);
    state->viewports=self->viewports;state->viewport_count=self->viewport_count;
    state->scissors=self->scissors;state->scissor_count=self->scissor_count;state->deferred_set=self->deferred_set;
    state->raster_state=retain(self->raster_state);state->depth_state=retain(self->depth_state);
    state->blend_state=retain(self->blend_state);
    state->stencil_reference=self->stencil_reference;state->sample_mask=self->sample_mask;state->blend_factor=self->blend_factor;
    for(SIZE_T i=0;i<state->shaders.size();++i) state->shaders[i]=retain(self->shaders[i]);
    state->input_layout=retain(self->input_layout);
    state->compute_shader=retain(self->compute_shader);
    copy_masked(state->compute_samplers,self->compute_samplers,state->cs_sampler_mask,self->cs_sampler_mask);
    copy_masked(state->compute_uavs,self->compute_uavs,state->cs_uav_mask,self->cs_uav_mask);
    copy_masked(state->pixel_uavs,self->pixel_uavs,state->ps_uav_mask,self->ps_uav_mask);
    copy_masked(state->pixel_samplers,self->pixel_samplers,state->ps_sampler_mask,self->ps_sampler_mask);
    copy_masked(state->vertex_samplers,self->vertex_samplers,state->vs_sampler_mask,self->vs_sampler_mask);
    copy_masked(state->geometry_samplers,self->geometry_samplers,state->gs_sampler_mask,self->gs_sampler_mask);
    state->srv_bound_mask=self->srv_bound_mask;
    for(UINT s=0;s<state->shader_resources.size();++s) for(UINT half=0;half<2;++half) {
        for(UINT64 m=self->srv_bound_mask[s][half];m;m&=m-1) {
            const UINT i=half*64+UINT(std::countr_zero(m));
            state->shader_resources[s][i]=retain(self->shader_resources[s][i]);
        }
    }
    state->srv_inheritance=self->srv_inheritance;
    state->constant_inheritance=self->constant_inheritance;
    state->packet_constants=recorded;
    state->cb_bound_mask=self->cb_bound_mask;
    for(UINT s=0;s<state->constants.size();++s) {
        for(UINT16 m=self->cb_bound_mask[s];m;m&=m-1) {
            const UINT j=UINT(std::countr_zero(m));
            state->constants[s][j]=recorded ? self->constants[s][j]:retain_buffer(self->constants[s][j]);
            state->constant_ranges[s][j]=self->constant_ranges[s][j];
        }
    }
    state->vb_bound_mask=self->vb_bound_mask;
    for(UINT32 m=self->vb_bound_mask;m;m&=m-1) {
        const UINT i=UINT(std::countr_zero(m));
        state->vertex_buffers[i]=retain_buffer(self->vertex_buffers[i]);
        state->vertex_strides[i]=self->vertex_strides[i];
        state->vertex_offsets[i]=self->vertex_offsets[i];
    }
    state->index_buffer=retain_buffer(self->index_buffer);state->index_format=self->index_format;state->index_offset=self->index_offset;
    return state;
}
// Binding words a deferred list never set take the executing context's value at execution time.
void inherit_unset_bindings(Context& to,const Context& from) {
    const auto unset=[&](const auto* field){return !to.deferred_set.test(binding_word(to,field));};
    const auto take=[](auto*& bound,auto* value,auto release){if(value!=bound){if(value)add_ref(value);if(bound)release(bound);bound=value;}};
    const auto slots_masked=[&](auto& bound,const auto& value,auto& to_mask,auto from_mask,auto release) {
        for(auto m=static_cast<decltype(from_mask)>(to_mask|from_mask);m;m&=m-1) {
            const UINT i=UINT(std::countr_zero(m));
            if(unset(&bound[i])) {take(bound[i],value[i],release);set_mask_bit(to_mask,i,bound[i]!=nullptr);}
        }
    };
    if(unset(to.viewports.data())){to.viewports=from.viewports;to.viewport_count=from.viewport_count;}
    if(unset(to.scissors.data())){to.scissors=from.scissors;to.scissor_count=from.scissor_count;}
    slots_masked(to.render_targets,from.render_targets,to.rtv_bound_mask,from.rtv_bound_mask,view_release);
    if(unset(&to.depth_target))take(to.depth_target,from.depth_target,view_release);
    if(unset(&to.raster_state))take(to.raster_state,from.raster_state,raster_state_release);
    if(unset(&to.depth_state)){take(to.depth_state,from.depth_state,depth_state_release);to.stencil_reference=from.stencil_reference;}
    if(unset(&to.blend_state)){take(to.blend_state,from.blend_state,blend_state_release);to.blend_factor=from.blend_factor;to.sample_mask=from.sample_mask;}
    for(SIZE_T i=0;i<to.shaders.size();++i)if(unset(&to.shaders[i]))take(to.shaders[i],from.shaders[i],shader_release);
    if(unset(&to.compute_shader))take(to.compute_shader,from.compute_shader,shader_release);
    if(unset(&to.input_layout))take(to.input_layout,from.input_layout,input_layout_release);
    slots_masked(to.compute_samplers,from.compute_samplers,to.cs_sampler_mask,from.cs_sampler_mask,sampler_release);
    slots_masked(to.pixel_samplers,from.pixel_samplers,to.ps_sampler_mask,from.ps_sampler_mask,sampler_release);
    slots_masked(to.vertex_samplers,from.vertex_samplers,to.vs_sampler_mask,from.vs_sampler_mask,sampler_release);
    slots_masked(to.geometry_samplers,from.geometry_samplers,to.gs_sampler_mask,from.gs_sampler_mask,sampler_release);
    slots_masked(to.compute_uavs,from.compute_uavs,to.cs_uav_mask,from.cs_uav_mask,view_release);
    slots_masked(to.pixel_uavs,from.pixel_uavs,to.ps_uav_mask,from.ps_uav_mask,view_release);
    for(UINT stage=0;stage<to.shader_resources.size();++stage) for(UINT half=0;half<2;++half) {
        for(UINT64 m=to.srv_bound_mask[stage][half]|from.srv_bound_mask[stage][half];m;m&=m-1) {
            const UINT i=half*64+UINT(std::countr_zero(m));
            if(unset(&to.shader_resources[stage][i])) {
                take(to.shader_resources[stage][i],from.shader_resources[stage][i],view_release);
                set_srv_mask_bit(to.srv_bound_mask[stage],i,to.shader_resources[stage][i]!=nullptr);
            }
        }
    }
    for(UINT stage=0;stage<to.constants.size();++stage) {
        for(UINT16 m=UINT16(to.cb_bound_mask[stage]|from.cb_bound_mask[stage]);m;m&=m-1) {
            const UINT i=UINT(std::countr_zero(m));
            if(unset(&to.constants[stage][i])) {
                if(to.packet_constants)to.constants[stage][i]=from.constants[stage][i];
                else take(to.constants[stage][i],from.constants[stage][i],buffer_release);
                set_mask_bit(to.cb_bound_mask[stage],i,to.constants[stage][i]!=nullptr);
                to.constant_ranges[stage][i]=from.constant_ranges[stage][i];
            }
        }
    }
    for(UINT32 m=to.vb_bound_mask|from.vb_bound_mask;m;m&=m-1) {
        const UINT i=UINT(std::countr_zero(m));
        if(unset(&to.vertex_buffers[i])) {
            take(to.vertex_buffers[i],from.vertex_buffers[i],buffer_release);
            set_mask_bit(to.vb_bound_mask,i,to.vertex_buffers[i]!=nullptr);
            to.vertex_strides[i]=from.vertex_strides[i];to.vertex_offsets[i]=from.vertex_offsets[i];
        }
    }
    if(unset(&to.index_buffer)){take(to.index_buffer,from.index_buffer,buffer_release);to.index_format=from.index_format;to.index_offset=from.index_offset;}
}
std::atomic<UINT64> batched_color_clears{0};
// Reference 140581750 opcode 0x1d records a clear in stream order. A target
// already open for writing has its ownership, state and retirement covered
// by that batch. Recording the clear changes no bindings or logical depth.
bool clear_open_target(Context* self,BufferView* view,const FLOAT* color) {
    auto* batch=self->draw_batch.get();
    if(!batch || !batch->draws || batch->clears>=64 || batch->flushing || batch->requested.load() ||
        !view || view->device!=self->device || !view->resource || view->resource->vtable!=texture_vtable().data() ||
        view->view_type!=0 || !view->heap || self->device->suspended)return false;
    auto* texture=static_cast<Texture*>(view->resource);
    const auto open=batch->open_textures.find(&texture->gpu);
    if(open==batch->open_textures.end() || open->second.state!=D3D12_RESOURCE_STATE_RENDER_TARGET ||
        open->second.first_mip || texture->volume || texture->desc.standard.MipLevels!=1 || texture->desc.standard.ArraySize!=1)return false;
    OperationTiming timing(frame_timing() ? &self->device->timing.clear:nullptr);
    self->command_list->ClearRenderTargetView(view->host,color,0,nullptr);
    ++batch->clears;
    batched_color_clears.fetch_add(1,std::memory_order_relaxed);
    return true;
}
HRESULT clear_view(Context* self,BufferView* view,const FLOAT* color,FLOAT depth,UINT clear_flags=D3D11_CLEAR_DEPTH,UINT8 stencil=0) {
    if(!self->deferred && !graphics_worker(self->device)) {
        const bool try_batch=color && self->device->legacy && !graphics_diagnostics.load() &&
            !graphics_capture_requested.load(std::memory_order_relaxed) && !graphics_frame_capture_requested.load(std::memory_order_relaxed);
        return graphics_call(self->device,[=] {
            if(try_batch) {
                if(clear_open_target(self,view,color))return S_OK;
                drain_title_gpu_batch();
            }
            return clear_view(self,view,color,depth,clear_flags,stencil);
        },try_batch,GraphicsWait::clear);
    }
    std::unique_lock submission(self->device->list_execution,std::defer_lock);
    if(!self->deferred)submission.lock();
    if(!self->deferred)retire_graphics_submissions(self->device,true,graphics_submission_depth-1);
    if(!self->deferred)reuse_graphics_commands(self);
    OperationTiming timing(frame_timing() && !self->deferred ? &self->device->timing.clear:nullptr);
    if(!self->deferred && self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    if (!view || view->device != self->device || !view->resource ||
        view->resource->vtable != texture_vtable().data() || !view->heap || view->view_type != (color ? 0u : 1u)) return E_INVALIDARG;
    if(self->deferred) {
        try {
            auto command=std::make_shared<RecordedCommand>();
            command->kind=color ? RecordedCommand::clear_color : RecordedCommand::clear_depth;
            command->view=view;view_add_ref(view);
            if(color) std::copy_n(color,4,command->color.begin());
            command->depth=depth;
            command->clear_flags=clear_flags;command->stencil=stencil;
            self->recording.push_back(std::move(command));
            return S_OK;
        } catch(const std::bad_alloc&) { self->recording_error=E_OUTOFMEMORY;return E_OUTOFMEMORY; }
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=color ? RecordedCommand::clear_color:RecordedCommand::clear_depth;
        command->view=view;view_add_ref(view);if(color)std::copy_n(color,4,command->color.begin());
        command->depth=depth;command->clear_flags=clear_flags;command->stencil=stencil;
        const auto recorded=capture_frame_immediate(self,command,[self,command]{return clear_view(self,command->view,
            command->kind==RecordedCommand::clear_color ? command->color.data():nullptr,command->depth,command->clear_flags,command->stencil);},false);
        if(recorded!=S_FALSE)return recorded;
    }
    auto* texture = static_cast<Texture*>(view->resource);
    HRESULT hr = S_OK;
    if (!self->command_allocator) hr=self->device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&self->command_allocator));
    if (SUCCEEDED(hr)) {
        if (!self->command_list) hr=self->device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,self->command_allocator.Get(),nullptr,IID_PPV_ARGS(&self->command_list));
        else {
            hr=self->command_allocator->Reset();
            if(SUCCEEDED(hr)) hr=self->command_list->Reset(self->command_allocator.Get(),nullptr);
        }
    }
    const auto& desc=texture->desc.standard;
    const bool all_aspects=color || view->dsv_desc.Format==DXGI_FORMAT_D32_FLOAT || view->dsv_desc.Format==DXGI_FORMAT_D16_UNORM || (clear_flags&3)==3;
    const bool discard=all_aspects && !texture->volume && desc.MipLevels==1 && desc.ArraySize==1;
    const auto TMPC0=timing_tick();
    if(SUCCEEDED(hr)) hr=begin_title_gpu_texture(texture->gpu,self->command_list.Get(),color ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE,discard,nullptr,false,self->device->queue);
    const auto TMPC1=timing_tick();
    if(FAILED(hr)) return hr;
    if(color) self->command_list->ClearRenderTargetView(view->host,color,0,nullptr);
    else self->command_list->ClearDepthStencilView(view->host,static_cast<D3D12_CLEAR_FLAGS>(clear_flags),depth,stencil,0,nullptr);
    hr=end_title_gpu_texture(texture->gpu,self->command_list.Get());
    if(SUCCEEDED(hr)) hr=self->command_list->Close();
    if(FAILED(hr)) return hr;
    TitleGpuResource* resources[]{&texture->gpu};GraphicsSubmission retained;
    hr=prepare_graphics_submission(self,resources,texture->creation_fence.Get(),retained);if(FAILED(hr))return hr;
    const bool asynchronous=hr==S_OK;
    Microsoft::WRL::Wrappers::Event completed;
    if(!asynchronous) {
        completed.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if(!completed.IsValid())return HRESULT_FROM_WIN32(GetLastError());
    }
    ID3D12CommandList* lists[]{self->command_list.Get()};
    self->device->queue->ExecuteCommandLists(1,lists);
    const UINT64 value=++texture->gpu_fence_value;
    hr=self->device->queue->Signal(texture->creation_fence.Get(),value);
    if(!asynchronous && SUCCEEDED(hr)) hr=texture->creation_fence->SetEventOnCompletion(value,completed.Get());
    if(!asynchronous && SUCCEEDED(hr) && WaitForSingleObject(completed.Get(),5000)!=WAIT_OBJECT_0) hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if(FAILED(hr)) default_trap("clear submission retirement",50);
    const auto TMPC2=timing_tick();
    if(asynchronous)publish_graphics_submission(self,std::move(retained),value);
    else if(SUCCEEDED(hr))hr=complete_title_gpu_resource(texture->gpu,texture->creation_fence.Get(),value);
    if(frame_timing() && timing_ms(timing_tick()-TMPC0)>=5) {
        static std::atomic<UINT> TMPCLEAR{0};
        if(TMPCLEAR.fetch_add(1)<120) std::fprintf(stderr,"xone-era: TMPCLEAR color=%u format=%u %ux%u mips=%u array=%u discard=%u async=%u begin=%.3f wait=%.3f complete=%.3f\n",
            UINT(color!=nullptr),desc.Format,desc.Width,desc.Height,desc.MipLevels,desc.ArraySize,UINT(discard),UINT(asynchronous),
            timing_ms(TMPC1-TMPC0),timing_ms(TMPC2-TMPC1),timing_ms(timing_tick()-TMPC2));
    }
    if(SUCCEEDED(hr) && !color) hr=set_title_gpu_clear(texture->gpu,clear_flags,std::bit_cast<UINT32>(depth),stencil,true);
    return hr;
}
HRESULT generate_mips(Context* self,BufferView* view) try {
    if(!view) return S_OK; // Reference 140586630 returns no view for null, so 1405867a0 queues nothing.
    if(!self->deferred && !graphics_worker(self->device))return graphics_call(self->device,[=] {return generate_mips(self,view);});
    std::unique_lock submission(self->device->list_execution,std::defer_lock);
    if(!self->deferred)submission.lock();
    if(!self->deferred && self->device->suspended)return DXGI_ERROR_INVALID_CALL;
    if(!view || view->vtable!=srv_vtable().data() || view->device!=self->device || !view->resource ||
        view->resource->vtable!=texture_vtable().data() || view->view_type!=2)return E_INVALIDARG;
    auto* texture=static_cast<Texture*>(view->resource);
    const auto& desc=texture->desc.standard;
    if(texture->volume || texture->texture1d || desc.SampleDesc.Count!=1 || !(desc.BindFlags&D3D11_BIND_RENDER_TARGET))return DXGI_ERROR_UNSUPPORTED;
    const auto dimension=view->srv_desc.ViewDimension;
    if(dimension!=D3D11_SRV_DIMENSION_TEXTURE2D && dimension!=D3D11_SRV_DIMENSION_TEXTURECUBE && dimension!=D3D11_SRV_DIMENSION_TEXTURE2DARRAY)return DXGI_ERROR_UNSUPPORTED;
    const UINT base=view->srv_desc.Texture2D.MostDetailedMip,levels=view->srv_desc.Texture2D.MipLevels;
    const UINT first_slice=dimension==D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? view->srv_desc.Texture2DArray.FirstArraySlice:0;
    const UINT slices=dimension==D3D11_SRV_DIMENSION_TEXTURECUBE ? 6:dimension==D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? view->srv_desc.Texture2DArray.ArraySize:1;
    if(base>=desc.MipLevels || !levels || levels>desc.MipLevels-base || first_slice>=desc.ArraySize || !slices || slices>desc.ArraySize-first_slice)return E_INVALIDARG;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{view->srv_desc.Format};
    HRESULT hr=self->device->d3d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support);
    if(FAILED(hr))return hr;
    constexpr UINT required=D3D12_FORMAT_SUPPORT1_TEXTURE2D|D3D12_FORMAT_SUPPORT1_MIP|D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE|D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
    if((support.Support1&required)!=required)return DXGI_ERROR_UNSUPPORTED;
    // Reference 140586630 validates format/binding before the single-mip no-op.
    if(levels<2)return S_OK;
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::generate_mips;
        command->view=view;view_add_ref(view);self->recording.push_back(std::move(command));return S_OK;
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::generate_mips;
        command->view=view;view_add_ref(view);submission.unlock();
        const auto recorded=capture_frame_immediate(self,command,[self,command]{return generate_mips(self,command->view);},false);
        if(recorded!=S_FALSE)return recorded;
        submission.lock();
    }
    auto& transfer=self->device->mip_transfers[view->srv_desc.Format];
    if(!transfer) {
        auto created=std::make_unique<MipmapTransfer>();hr=created->initialize(self->device->d3d12,view->srv_desc.Format);
        if(FAILED(hr))return hr;transfer=std::move(created);
    }
    const UINT pairs=slices*(levels-1);
    VisibleHeap sources;Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> targets;
    hr=acquire_visible_heap(self->device->d3d12,self->device->visible_heaps,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,pairs,sources);if(FAILED(hr))return hr;
    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,pairs,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
    hr=self->device->d3d12->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&targets));if(FAILED(hr))return hr;
    const UINT source_step=self->device->d3d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT target_step=self->device->d3d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    auto source_cpu=sources.cpu();auto target_cpu=targets->GetCPUDescriptorHandleForHeapStart();
    for(UINT face=first_slice;face<first_slice+slices;++face)for(UINT mip=base+1;mip<base+levels;++mip) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=view->srv_desc.Format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2DArray.MostDetailedMip=mip-1;
        srv.Texture2DArray.MipLevels=1;srv.Texture2DArray.FirstArraySlice=face;srv.Texture2DArray.ArraySize=1;
        self->device->d3d12->CreateShaderResourceView(texture->gpu.resource,&srv,source_cpu);
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};rtv.Format=view->srv_desc.Format;rtv.ViewDimension=D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        rtv.Texture2DArray.MipSlice=mip;rtv.Texture2DArray.FirstArraySlice=face;rtv.Texture2DArray.ArraySize=1;
        self->device->d3d12->CreateRenderTargetView(texture->gpu.resource,&rtv,target_cpu);
        source_cpu.ptr+=source_step;target_cpu.ptr+=target_step;
    }
    if(!self->command_allocator)hr=self->device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&self->command_allocator));
    if(SUCCEEDED(hr)) {
        if(!self->command_list)hr=self->device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,self->command_allocator.Get(),nullptr,IID_PPV_ARGS(&self->command_list));
        else {hr=self->command_allocator->Reset();if(SUCCEEDED(hr))hr=self->command_list->Reset(self->command_allocator.Get(),nullptr);}
    }
    if(SUCCEEDED(hr))hr=begin_title_gpu_texture(texture->gpu,self->command_list.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
    if(FAILED(hr))return hr;
    auto source=sources.gpu();auto target=targets->GetCPUDescriptorHandleForHeapStart();
    // Reference 1405869a0: each array slice, then each next mip, preserving the guest context bindings.
    for(UINT face=first_slice;face<first_slice+slices;++face)for(UINT mip=base+1;mip<base+levels;++mip) {
        D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition={texture->gpu.resource,face*desc.MipLevels+mip-1,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        self->command_list->ResourceBarrier(1,&barrier);
        hr=transfer->record(self->command_list.Get(),sources.Get(),source,target,(std::max)(1u,desc.Width>>mip),(std::max)(1u,desc.Height>>mip));
        if(FAILED(hr))return hr;
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);self->command_list->ResourceBarrier(1,&barrier);
        source.ptr+=source_step;target.ptr+=target_step;
    }
    hr=end_title_gpu_texture(texture->gpu,self->command_list.Get());if(SUCCEEDED(hr))hr=self->command_list->Close();if(FAILED(hr))return hr;
    ID3D12CommandList* lists[]{self->command_list.Get()};self->device->queue->ExecuteCommandLists(1,lists);
    const UINT64 value=++texture->gpu_fence_value;hr=self->device->queue->Signal(texture->creation_fence.Get(),value);
    Microsoft::WRL::Wrappers::Event completed(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(SUCCEEDED(hr) && !completed.IsValid())hr=HRESULT_FROM_WIN32(GetLastError());
    if(SUCCEEDED(hr))hr=texture->creation_fence->SetEventOnCompletion(value,completed.Get());
    if(SUCCEEDED(hr) && WaitForSingleObject(completed.Get(),5000)!=WAIT_OBJECT_0)hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if(FAILED(hr))default_trap("mipmap submission retirement",54);
    return complete_title_gpu_resource(texture->gpu,texture->creation_fence.Get(),value);
}catch(const std::bad_alloc&){if(self->deferred)self->recording_error=E_OUTOFMEMORY;return E_OUTOFMEMORY;}
// Reference 1401ed300 records (SRV, MinLOD) in context order; streaming titles raise the
// clamp as mips become resident. The clamp lives in the view, as in the native SRD.
HRESULT set_srv_min_lod(Context* self,BufferView* view,FLOAT lod) try {
    if(!view)return S_OK; // Reference 1401ed300 ignores a null view.
    if(!self->deferred && !graphics_worker(self->device))return graphics_call(self->device,[=] {return set_srv_min_lod(self,view,lod);});
    if(view->vtable!=srv_vtable().data() || view->device!=self->device || !view->resource ||
        view->resource->vtable!=texture_vtable().data() || !(lod>=0.0f))return E_INVALIDARG;
    auto& native=view->native_srv;
    FLOAT* clamp=native.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE1D ? &native.Texture1D.ResourceMinLODClamp :
        native.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE1DARRAY ? &native.Texture1DArray.ResourceMinLODClamp :
        native.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D ? &native.Texture2D.ResourceMinLODClamp :
        native.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2DARRAY ? &native.Texture2DArray.ResourceMinLODClamp :
        native.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE3D ? &native.Texture3D.ResourceMinLODClamp :
        native.ViewDimension==D3D12_SRV_DIMENSION_TEXTURECUBE ? &native.TextureCube.ResourceMinLODClamp : nullptr;
    if(!clamp)return lod==0.0f ? S_OK : DXGI_ERROR_UNSUPPORTED; // Multisample views have no mips.
    static const bool trace_residency=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TRACE_RESIDENCY",value,2)==1 && value[0]==L'1';}();
    static std::atomic<UINT> residency_observations{0};
    if(trace_residency && residency_observations.fetch_add(1)<4096)
        std::fprintf(stderr,"xone-era: residency LOD context=%p deferred=%u view=%p backing=%p old=%g next=%g thread=%lu\n",
            self,UINT(self->deferred),view,view->allocation_start,double(*clamp),double(lod),GetCurrentThreadId());
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::min_lod;command->depth=lod;
        command->view=view;view_add_ref(view);self->recording.push_back(std::move(command));return S_OK;
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::min_lod;command->depth=lod;
        command->view=view;view_add_ref(view);
        const auto recorded=capture_frame_immediate(self,command,[self,command]{return set_srv_min_lod(self,command->view,command->depth);},false);
        if(recorded!=S_FALSE)return recorded;
    }
    std::lock_guard submission(self->device->list_execution);
    if(*clamp==lod)return S_OK;
    *clamp=lod; // Earlier draws already copied the previous descriptor.
    self->device->d3d12->CreateShaderResourceView(static_cast<Texture*>(view->resource)->gpu.resource,&native,view->host);
    view->applied_min_lod=lod;
    return S_OK;
}catch(const std::bad_alloc&){if(self->deferred)self->recording_error=E_OUTOFMEMORY;return E_OUTOFMEMORY;}
FLOAT* srv_mip_clamp(D3D12_SHADER_RESOURCE_VIEW_DESC& native,UINT& first) {
    switch(native.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE2D:first=native.Texture2D.MostDetailedMip;return &native.Texture2D.ResourceMinLODClamp;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:first=native.Texture2DArray.MostDetailedMip;return &native.Texture2DArray.ResourceMinLODClamp;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:first=native.TextureCube.MostDetailedMip;return &native.TextureCube.ResourceMinLODClamp;
    default:return nullptr;
    }
}
HRESULT prepare_srv_residency(Context* context,BufferView& view,UINT& first) {
    auto* device=context->device;auto native=view.native_srv;first=0;
    auto* clamp=srv_mip_clamp(native,first);if(!clamp)return S_OK;
    const auto* texture=static_cast<const Texture*>(view.resource);
    if(texture->layout.streaming) {
        UINT resident=0;
        const auto captured=context->captured_resident_mips.find(&view);
        if(captured!=context->captured_resident_mips.end())resident=captured->second;
        else {const auto hr=title_gpu_texture_first_resident_mip(texture->gpu,resident);if(FAILED(hr))return hr;}
        *clamp=(std::max)(*clamp,FLOAT(resident));
        // Keep the guest-requested clamp separately; commits may lower the effective value on the next use.
        if(view.applied_min_lod!=*clamp) {
            device->d3d12->CreateShaderResourceView(texture->gpu.resource,&native,view.host);
            view.applied_min_lod=*clamp;
        }
    }
    first=(std::max)(first,UINT((std::min)(double(texture->desc.standard.MipLevels-1),std::floor(double(*clamp)))));
    return S_OK;
}
void STDMETHODCALLTYPE context_set_srv_min_lod(Context* self,BufferView* view,FLOAT lod) {
    const auto hr=set_srv_min_lod(self,view,lod);
    if(FAILED(hr)){std::fprintf(stderr,"xone-era: SetShaderResourceViewMinLOD failed 0x%08lX view=%p srv=%u type=%u resource=%p texture=%u lod=%g\n",hr,
        static_cast<void*>(view),UINT(view && view->vtable==srv_vtable().data()),view ? view->view_type : 0u,view ? static_cast<void*>(view->resource) : nullptr,
        UINT(view && view->resource && view->resource->vtable==texture_vtable().data()),double(lod));(void)trap_slot<kind_context,223>(self);}
}
void STDMETHODCALLTYPE context_generate_mips(Context* self,BufferView* view) {
    const auto hr=generate_mips(self,view);
    if(FAILED(hr)){
        const bool srv=view && view->vtable==srv_vtable().data();
        const auto* texture=srv && view->resource && view->resource->vtable==texture_vtable().data() ? static_cast<const Texture*>(view->resource) : nullptr;
        std::fprintf(stderr,"xone-era: GenerateMips failed 0x%08lX caller=%p deferred=%u view=%p srv=%u type=%u dimension=%u mips=%u+%u texture mips=%u array=%u bind=0x%X\n",
            hr,_ReturnAddress(),self->deferred,view,srv,srv ? view->view_type : 0,srv ? view->srv_desc.ViewDimension : 0,
            srv ? view->srv_desc.Texture2D.MostDetailedMip : 0,srv ? view->srv_desc.Texture2D.MipLevels : 0,
            texture ? texture->desc.standard.MipLevels : 0,texture ? texture->desc.standard.ArraySize : 0,texture ? texture->desc.standard.BindFlags : 0);
        (void)trap_slot<kind_context,54>(self);
    }
}
void STDMETHODCALLTYPE context_clear_rtv(Context* self,BufferView* view,const FLOAT* color) {
    FLOAT value[4]{}; SIZE_T read=0;
    HRESULT hr=color && ReadProcessMemory(GetCurrentProcess(),color,value,sizeof value,&read) && read==sizeof value ? S_OK : E_INVALIDARG;
    if(graphics_diagnostics.load() && SUCCEEDED(hr)) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<32) std::fprintf(stderr,"xone-era: clear RTV caller=%p context=%p deferred=%u view=%p resource=%p color=%g,%g,%g,%g\n",
            _ReturnAddress(),self,self->deferred,view,view ? view->resource : nullptr,value[0],value[1],value[2],value[3]);
    }
    if(SUCCEEDED(hr)) hr=clear_view(self,view,value,0);
    if(FAILED(hr)) { std::fprintf(stderr,"xone-era: render-target clear failed 0x%08lX\n",hr); default_trap("ID3D11DeviceContextX",self->device->legacy ? 50 : 51); }
}
HRESULT clear_uav(Context* self,BufferView* view,const std::array<UINT,4>* input_values,bool float_clear=false) {
    if(!self->deferred && !graphics_worker(self->device))return graphics_call(self->device,[=] {return clear_uav(self,view,input_values,float_clear);},false,GraphicsWait::clear);
    if(!view) return S_OK; // 11295 180033120 returns before reading a null view.
    if(view->vtable!=uav_vtable().data() || view->device!=self->device || !view->heap || !view->resource || view->view_type!=3) return E_INVALIDARG;
    if(!input_values)return S_OK; // Reference 14055d7b0/14055d870 validates the view, then ignores null values.
    const auto& values=*input_values;
    const bool buffer=view->resource->vtable==buffer_vtable().data();
    if(!buffer && view->resource->vtable!=texture_vtable().data()) return E_INVALIDARG;
    const DXGI_FORMAT clear_format=buffer && view->desc.Format==DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_R32_UINT:DXGI_FORMAT_UNKNOWN;
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::clear_uav;
        command->view=view;view_add_ref(view);command->clear_values=values;command->uav_float=float_clear;
        self->recording.push_back(std::move(command));return S_OK;
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::clear_uav;
        command->view=view;view_add_ref(view);command->clear_values=values;command->uav_float=float_clear;
        const auto recorded=capture_frame_immediate(self,command,[self,command]{return clear_uav(self,command->view,&command->clear_values,command->uav_float);},false);
        if(recorded!=S_FALSE)return recorded;
    }
    std::lock_guard submission(self->device->list_execution);
    retire_graphics_submissions(self->device,true,graphics_submission_depth-1);
    reuse_graphics_commands(self);
    auto& gpu=buffer ? static_cast<Buffer*>(view->resource)->gpu : static_cast<Texture*>(view->resource)->gpu;
    // Volumes have a separate public description; validate the common native sample descriptor.
    if(!buffer && gpu.resource->GetDesc().SampleDesc.Count!=1) return DXGI_ERROR_UNSUPPORTED;
    CpuDescriptor buffer_heap;VisibleHeap heap;
    const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    HRESULT hr=S_OK;
    {
        auto host=view->host;
        if(buffer && clear_format!=DXGI_FORMAT_UNKNOWN) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{clear_format};
            hr=self->device->d3d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support);if(FAILED(hr))return hr;
            if(!(support.Support1&D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) || !(support.Support2&D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))return DXGI_ERROR_UNSUPPORTED;
            auto cpu_desc=desc;cpu_desc.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            hr=allocate_cpu_descriptor(self->device->d3d12,self->device->cpu_descriptors[cpu_desc.Type],cpu_desc.Type,buffer_heap);if(FAILED(hr))return hr;
            host=buffer_heap.handle;
            D3D12_UNORDERED_ACCESS_VIEW_DESC native{};native.Format=clear_format;native.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
            // Reference 140561f40/140562b40 aliases structured data as DWORDs for both clear operations.
            const UINT stride=static_cast<Buffer*>(view->resource)->desc.standard.StructureByteStride;
            native.Buffer.FirstElement=(gpu.offset+UINT64(view->desc.Buffer.FirstElement)*stride)/4;
            native.Buffer.NumElements=UINT(UINT64(view->desc.Buffer.NumElements)*stride/4);
            self->device->d3d12->CreateUnorderedAccessView(gpu.resource,nullptr,&native,host);
        }
        hr=acquire_visible_heap(self->device->d3d12,self->device->visible_heaps,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,heap);
        if(SUCCEEDED(hr)) self->device->d3d12->CopyDescriptorsSimple(1,heap.cpu(),host,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if(SUCCEEDED(hr) && !self->submission_fence) hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&self->submission_fence));
    if(SUCCEEDED(hr) && !self->command_allocator) hr=self->device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&self->command_allocator));
    if(SUCCEEDED(hr)) {
        if(!self->command_list) hr=self->device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,self->command_allocator.Get(),nullptr,IID_PPV_ARGS(&self->command_list));
        else {hr=self->command_allocator->Reset();if(SUCCEEDED(hr)) hr=self->command_list->Reset(self->command_allocator.Get(),nullptr);}
    }
    if(FAILED(hr)) return hr;
        // Like clear_view, tracked composite textures retire through the queued path; buffers write back synchronously.
    const bool queued=!buffer; // claim_gpu_window still drains untracked textures.
    hr=buffer ? begin_title_gpu_buffer(gpu,self->command_list.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS) :
        begin_title_gpu_texture(gpu,self->command_list.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,false,nullptr,false,queued ? self->device->queue:nullptr);
    if(FAILED(hr)) return hr;
    // Reference 14055d7b0/14055d870 keeps Uint/Float distinct; all views preserve the native command and conversion.
    {
        ID3D12DescriptorHeap* heaps[]{heap.Get()};self->command_list->SetDescriptorHeaps(1,heaps);
        const auto host=buffer_heap ? buffer_heap.handle:view->host;
        if(!float_clear) self->command_list->ClearUnorderedAccessViewUint(heap.gpu(),host,gpu.resource,values.data(),0,nullptr);
        else {
            const auto color=std::bit_cast<std::array<FLOAT,4>>(values);
            self->command_list->ClearUnorderedAccessViewFloat(heap.gpu(),host,gpu.resource,color.data(),0,nullptr);
        }
    }
    hr=buffer ? end_title_gpu_buffer(gpu,self->command_list.Get()) : end_title_gpu_texture(gpu,self->command_list.Get());
    if(SUCCEEDED(hr)) hr=self->command_list->Close();
    if(FAILED(hr)) return hr;
    TitleGpuResource* resources[]{&gpu};GraphicsSubmission retained;
    hr=prepare_graphics_submission(self,resources,self->submission_fence.Get(),retained);if(FAILED(hr))return hr;
    const bool asynchronous=hr==S_OK;
    if(asynchronous)retained.resources=std::move(heap);
    ID3D12CommandList* lists[]{self->command_list.Get()};self->device->queue->ExecuteCommandLists(1,lists);
    const UINT64 value=++self->submission_value;
    hr=self->device->queue->Signal(self->submission_fence.Get(),value);
    if(asynchronous) {
        if(FAILED(hr)) default_trap("UAV clear retirement",51);
        publish_graphics_submission(self,std::move(retained),value);return S_OK;
    }
    Microsoft::WRL::Wrappers::Event completed(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(SUCCEEDED(hr) && !completed.IsValid()) hr=HRESULT_FROM_WIN32(GetLastError());
    if(SUCCEEDED(hr)) hr=self->submission_fence->SetEventOnCompletion(value,completed.Get());
    if(SUCCEEDED(hr) && WaitForSingleObject(completed.Get(),5000)!=WAIT_OBJECT_0) hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if(FAILED(hr)) default_trap("UAV clear retirement",51);
    return complete_title_gpu_resource(gpu,self->submission_fence.Get(),value);
}
template<UINT Slot> void STDMETHODCALLTYPE context_clear_uav(Context* self,BufferView* view,const UINT* input) {
    std::array<UINT,4> values{};SIZE_T read=0;HRESULT hr=E_INVALIDARG;
    try {
        if(!view || !input || (ReadProcessMemory(GetCurrentProcess(),input,values.data(),sizeof values,&read) && read==sizeof values)) {
            if(graphics_diagnostics.load()) {
                static std::atomic<UINT> observations{0};
                if(observations.fetch_add(1)<16) std::fprintf(stderr,"xone-era: clear UAV caller=%p deferred=%u view=%p values=%08X,%08X,%08X,%08X\n",
                    _ReturnAddress(),self->deferred,view,values[0],values[1],values[2],values[3]);
            }
            hr=clear_uav(self,view,input ? &values:nullptr,Slot==52);
        }
    } catch(const std::bad_alloc&) {hr=E_OUTOFMEMORY;}
    if(FAILED(hr)) {
        if(self->deferred) self->recording_error=hr;
        std::fprintf(stderr,"xone-era: UAV clear format=%u refused 0x%08lX\n",view ? view->desc.Format : DXGI_FORMAT_UNKNOWN,hr);
        if(hr==E_OUTOFMEMORY) log_memory_pressure(self->device);
        (void)trap_slot<kind_context,Slot>(self,reinterpret_cast<std::uintptr_t>(view),reinterpret_cast<std::uintptr_t>(input));
    }
}
void STDMETHODCALLTYPE context_clear_depth(Context* self,BufferView* view,UINT flags,FLOAT depth,UINT8 stencil) {
    // D32 and D16 have no stencil component. A combined clear still clears their depth;
    // the stencil argument has no storage to modify in this verified format.
    const bool has_stencil=view && view->dsv_desc.Format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    UINT aspects=has_stencil ? flags : flags&D3D11_CLEAR_DEPTH;
    HRESULT hr=view && (has_stencil || view->dsv_desc.Format==DXGI_FORMAT_D32_FLOAT || view->dsv_desc.Format==DXGI_FORMAT_D16_UNORM) && aspects && !(flags&~3u) &&
        (!(aspects&D3D11_CLEAR_DEPTH) || (!(view->dsv_desc.Flags&D3D11_DSV_READ_ONLY_DEPTH) && std::isfinite(depth))) &&
        (!(aspects&D3D11_CLEAR_STENCIL) || !(view->dsv_desc.Flags&D3D11_DSV_READ_ONLY_STENCIL)) ? S_OK : DXGI_ERROR_UNSUPPORTED;
    if(SUCCEEDED(hr) && graphics_diagnostics.load() && view->resource && view->resource->vtable==texture_vtable().data()) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<16) std::fprintf(stderr,"xone-era: clear DSV caller=%p deferred=%u backing=%p format=%u samples=%u flags=0x%X depth=%g stencil=%u\n",
            _ReturnAddress(),self->deferred,static_cast<Texture*>(view->resource)->canonical,view->dsv_desc.Format,
            static_cast<Texture*>(view->resource)->desc.standard.SampleDesc.Count,flags,depth,stencil);
    }
    const bool validated=SUCCEEDED(hr);
    if(validated) hr=clear_view(self,view,nullptr,aspects&D3D11_CLEAR_DEPTH ? std::clamp(depth,0.f,1.f) : 0.f,aspects,stencil);
    if(FAILED(hr)) {
        const bool texture=view && view->resource && view->resource->vtable==texture_vtable().data();
        std::fprintf(stderr,"xone-era: depth clear failed 0x%08lX flags 0x%X depth %g stencil %u format=%u view_flags=0x%X samples=%u stage=%s\n",hr,flags,depth,stencil,
            view ? UINT(view->dsv_desc.Format) : 0u,view ? view->dsv_desc.Flags : 0u,texture ? static_cast<Texture*>(view->resource)->desc.standard.SampleDesc.Count : 0u,
            validated ? "clear" : "validation");
        default_trap("ID3D11DeviceContextX",54);
    }
}
HRESULT STDMETHODCALLTYPE context_map_modern(Context*,GraphicsObject*,UINT,D3D11_MAP,UINT,D3D11_MAPPED_SUBRESOURCE*);
void STDMETHODCALLTYPE context_unmap_modern(Context*,GraphicsObject*);
HRESULT refresh_graphics_bindings(Context* self) {
    // Reference 14057a210 / 14057a3b0 leave the guest inline caches untouched in out-of-line mode.
    if(self->device->legacy && (self->inline_state[0x370]&2))
        return self->shaders[1] ? S_OK : DXGI_ERROR_UNSUPPORTED;
    Shader* shaders[3]{};
    std::memcpy(&shaders[0],self->inline_state.data()+0x188-32,sizeof(void*));
    std::memcpy(&shaders[1],self->inline_state.data()+0x180-32,sizeof(void*));
    std::memcpy(&shaders[2],self->inline_state.data()+0x1d0-32,sizeof(void*));
    if(!shaders[1]) {std::fprintf(stderr,"xone-era: draw has no vertex shader\n");return DXGI_ERROR_UNSUPPORTED;}
    for(const UINT offset : {0x1c0u,0x1c8u,0x1d8u}) {
        void* stage=nullptr;std::memcpy(&stage,self->inline_state.data()+offset-32,sizeof stage);
        if(stage) {std::fprintf(stderr,"xone-era: draw stage at inline 0x%X is unsupported\n",offset);return DXGI_ERROR_UNSUPPORTED;}
    }
    for(UINT stage=0;stage<3;++stage) {
        if(!shaders[stage]) continue;
        // A bound shader is pinned by the context. Only a new inline pointer
        // needs a cross-boundary read. Still check the public type and stage.
        if(shaders[stage]==self->shaders[stage]) {
            const auto* bound=self->shaders[stage];
            if(bound->vtable!=shader_vtable().data() || bound->device!=self->device || bound->stage!=stage)return E_INVALIDARG;
            continue;
        }
        struct Prefix { const void* table; UINT refs,flags; Device* device; void* private_data; UINT native_flags,stage; } prefix{};
        static_assert(sizeof prefix==offsetof(Shader,code));
        SIZE_T read=0;
        if(!ReadProcessMemory(GetCurrentProcess(),shaders[stage],&prefix,sizeof prefix,&read) || read!=sizeof prefix ||
            prefix.table!=shader_vtable().data() || prefix.device!=self->device || prefix.stage!=stage) return E_INVALIDARG;
    }
    InputLayout* layout=nullptr;
    std::memcpy(&layout,self->inline_state.data()+0x178-32,sizeof layout);
    if(layout && layout==self->input_layout) {
        if(layout->vtable!=input_layout_vtable().data() || layout->device!=self->device)return E_INVALIDARG;
    } else if(layout) {
        struct Prefix { const void* table; UINT refs,flags; Device* device; void* private_data; } prefix{};
        SIZE_T read=0;
        if(!ReadProcessMemory(GetCurrentProcess(),layout,&prefix,sizeof prefix,&read) || read!=sizeof prefix ||
            prefix.table!=input_layout_vtable().data() || prefix.device!=self->device) return E_INVALIDARG;
    }
    // Native title helpers write these public fields without calling the vtable.
    if(self->shaders[0]!=shaders[0]) context_shader<0,11>(self,shaders[0]);
    if(self->shaders[1]!=shaders[1]) context_shader<1,13>(self,shaders[1]);
    if(self->shaders[2]!=shaders[2]) context_shader<2,25>(self,shaders[2]);
    if(self->input_layout!=layout) context_input_layout(self,layout);
    return S_OK;
}
HRESULT refresh_compute_shader(Context* self) {
    auto* shader=self->device->legacy && (self->inline_state[0x370]&2) ? self->compute_shader : context_state<Shader*,0x1f0>(self);
    if(shader && shader==self->compute_shader)
        return shader->vtable==shader_vtable().data() && shader->device==self->device && shader->stage==5 ? S_OK:E_INVALIDARG;
    struct Prefix {const void* table;UINT refs,flags;Device* device;void* data;UINT native_flags,stage;} prefix{};
    SIZE_T read=0;
    if(!shader || !ReadProcessMemory(GetCurrentProcess(),shader,&prefix,sizeof prefix,&read) || read!=sizeof prefix ||
        prefix.table!=shader_vtable().data() || prefix.device!=self->device || prefix.stage!=5)return E_INVALIDARG;
    if(self->compute_shader!=shader)context_compute_shader(self,shader);
    return S_OK;
}
HRESULT validate_indirect(Context* self,Buffer* buffer,UINT offset,UINT bytes) {
    struct Prefix {const void* table;UINT refs,flags;Device* device;} prefix{};SIZE_T read=0;
    if(!buffer || !ReadProcessMemory(GetCurrentProcess(),buffer,&prefix,sizeof prefix,&read) || read!=sizeof prefix ||
        prefix.table!=buffer_vtable().data() || prefix.device!=self->device)return E_INVALIDARG;
    if(buffer->borrowed)return DXGI_ERROR_UNSUPPORTED; // Reference 1401fe000 explicitly rejects placement arguments.
    if(offset%4 || offset>buffer->desc.standard.ByteWidth || bytes>buffer->desc.standard.ByteWidth-offset)return E_INVALIDARG;
    return S_OK;
}
HRESULT record_indirect(Context* self,RecordedCommand& command,Buffer* buffer,UINT offset) {
    if(!buffer)return S_OK;
    if(const auto version=self->buffer_versions.find(buffer);version!=self->buffer_versions.end()) {
        if(version->second.mapped)return DXGI_ERROR_INVALID_CALL;
        buffer=reinterpret_cast<Buffer*>(version->second.version.Get());
    }
    command.indirect_buffer=reinterpret_cast<IUnknown*>(buffer);command.indirect_offset=offset;return S_OK;
}
HRESULT indirect_signature(Device* self,UINT kind,ID3D12CommandSignature** out) {
    constexpr UINT strides[]{16,20,12}; // Reference 1401fe370: DRAW, DRAW_INDEXED, DISPATCH.
    auto& signature=self->indirect_signatures[kind];
    if(!signature) {
        D3D12_INDIRECT_ARGUMENT_DESC argument{};argument.Type=static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(kind);
        const D3D12_COMMAND_SIGNATURE_DESC desc{strides[kind],1,&argument,0};
        const auto hr=self->d3d12->CreateCommandSignature(&desc,nullptr,IID_PPV_ARGS(&signature));if(FAILED(hr))return hr;
    }
    *out=signature.Get();return S_OK;
}
// Recorded state executes with the immediate submission objects; every operation retires before reuse.
struct ReplaySubmission {
    Context* immediate;Context* recorded;
    void swap() {
        immediate->command_allocator.Swap(recorded->command_allocator);
        immediate->command_list.Swap(recorded->command_list);
        immediate->submission_fence.Swap(recorded->submission_fence);
        std::swap(immediate->submission_value,recorded->submission_value);
        std::swap(immediate->completed_draws,recorded->completed_draws);
        std::swap(immediate->draw_batch,recorded->draw_batch);
    }
    ReplaySubmission(Context* a,Context* b):immediate(a),recorded(b) {
        swap();recorded->replaying=true;
        set_title_gpu_batch_drain([](void* p){finish_draw_batch(static_cast<Context*>(p));},recorded);
    }
    ~ReplaySubmission() {
        recorded->replaying=false;swap();
        set_title_gpu_batch_drain([](void* p){finish_draw_batch(static_cast<Context*>(p));},immediate);
    }
};
using ConstantImages=std::unordered_map<ConstantCacheKey,Context::CapturedConstant,ConstantCacheKeyHash>;
struct QueuedConstant {Context* context;UINT stage,slot;Context::CapturedConstant* image;UINT charge;};
struct QueuedBindings {Context* context;Microsoft::WRL::ComPtr<IUnknown>* indirect;};
constexpr SIZE_T queued_graphics_packet_bytes=8u<<20;
bool reserve_static_buffer_input(const Buffer& buffer) {
    const auto& d=buffer.desc.standard;
    constexpr UINT bindings=D3D11_BIND_VERTEX_BUFFER|D3D11_BIND_INDEX_BUFFER|D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
    // Small suballocations keep snapshots: sealing a shared 4-KiB allocator page costs more than their copy.
    // The queued page lease freezes larger DDR inputs; dynamic/constant/ESRAM-placed inputs keep snapshots.
    if(!(d.ByteWidth>=4096 && !buffer.gpu.deferred_native && !d.CPUAccessFlags && d.BindFlags && !(d.BindFlags&~bindings) &&
        (d.Usage==D3D11_USAGE_DEFAULT || d.Usage==D3D11_USAGE_IMMUTABLE) && !(d.MiscFlags&0x20000u)))return false;
    // Maintainer decision 2026-12-09: title placement storage joins the same lease when it is entirely DDR.
    // A later remap or decommit is refused by the queued guard until the worker hands it off.
    if(buffer.borrowed) {
        if(!title_gpu_resource_ddr(buffer.gpu))return false;
        queued_placement_inputs.fetch_add(1,std::memory_order_relaxed);if(frame_timing())++queued_placement_reads;
    }
    // Maintainer decision 2026-12-10: reads of UAV-bindable DDR buffers join the lease. The worker ingests them
    // in stream order like the synchronous path: an earlier GPU writer's image, or the guarded canonical bytes.
    if(d.BindFlags&D3D11_BIND_UNORDERED_ACCESS){queued_writable_inputs.fetch_add(1,std::memory_order_relaxed);if(frame_timing())++queued_writable_reads;}
    return true;
}
UINT vertex_input_slots(const Context* state) {
    UINT slots=0;if(state->input_layout)for(const auto& element:state->input_layout->elements)slots|=1u<<element.InputSlot;
    return slots;
}
HRESULT prepare_queued_state(Context* state,bool preserve_batch,bool indexed,Buffer* indirect,std::vector<TitleGpuQueuedAccess>& access,
                             std::vector<QueuedConstant>& constants,std::vector<Buffer*>& buffers,SIZE_T& bytes,
                             ConstantImages& constant_images) {
    OperationTiming timing(frame_timing() ? &queued_prepare_ticks:nullptr);
    const auto synchronous=[](std::atomic<UINT64>& reason) {if(frame_timing())++reason;return S_FALSE;};
    const auto over_budget=[&](UINT cause) {if(frame_timing())++queued_budget_causes[cause];return synchronous(queued_budget_sync);};
    if(bytes>queued_graphics_packet_bytes)return over_budget(0);
    state->immediate_snapshot=true;
    const UINT vertex_slots=preserve_batch ? vertex_input_slots(state):0;
    for(UINT32 slots=vertex_slots&state->vb_bound_mask;slots;slots&=slots-1) {
        const auto i=std::countr_zero(slots);if(state->vertex_offsets[i]>state->vertex_buffers[i]->desc.standard.ByteWidth)return synchronous(queued_layout_sync);
    }
    std::array<UINT16,6> constant_slots{};
    if(preserve_batch) {
        for(UINT stage=0;stage<3;++stage)if(auto* shader=state->shaders[stage])for(UINT slot:shader->precomputed_tables[0].slots) {
            if(slot>=state->constants[stage].size())return synchronous(queued_layout_sync);
            constant_slots[stage]|=UINT16(1u<<slot);
        }
    } else if(state->compute_shader) {
        UINT count=0;
        for(const auto& binding:state->compute_shader->bindings)if(binding.Type==D3D_SIT_CBUFFER)
            count=(std::max)(count,binding.BindPoint+binding.BindCount);
        if(count>state->constants[3].size())return synchronous(queued_layout_sync);
        constant_slots[3]=UINT16((1u<<count)-1);
    }
    // Constant bindings are immutable on the worker. Allocate once for the populated slots.
    SIZE_T bound=0;
    for(UINT stage=0;stage<constant_slots.size();++stage) {
        constant_slots[stage]&=state->cb_bound_mask[stage];
        bound+=std::popcount(constant_slots[stage]);
    }
    state->captured_constants.reserve(bound);
    for(UINT stage=0;stage<state->constants.size();++stage)for(UINT16 mask=constant_slots[stage];mask;mask&=mask-1)if(auto* buffer=state->constants[stage][std::countr_zero(mask)]) {
        const UINT slot=std::countr_zero(mask);
        const auto range=state->constant_ranges[stage][slot];
        const UINT64 first=UINT64(range.first)*16,width=buffer->desc.standard.ByteWidth;
        const UINT64 window=first>=width ? 0:(std::min)(width-first,range.count ? UINT64(range.count)*16:UINT64(65536));
        // Map elements stay at stable addresses across rehashes. Charge and populate each image once per packet.
        const auto [image,inserted]=constant_images.try_emplace(ConstantCacheKey{buffer,first,window});
        const UINT charge=inserted ? UINT((window+255)&~UINT64{255}):0;
        bytes+=charge;
        if(bytes>queued_graphics_packet_bytes)return over_budget(1);
        constants.push_back({state,stage,slot,&image->second,charge});
    }
    const auto add=[&](TitleGpuResource* resource,bool write,UINT first_mip=0) {
        if(!resource)return;
        for(auto& entry:access)if(entry.resource==resource) {entry.write|=write;entry.first_mip=(std::min)(entry.first_mip,first_mip);return;}
        access.push_back({resource,write,first_mip});
    };
    bool eligible=true,streaming=false;UINT budget_cause=5;
    const auto buffer=[&](Buffer* source,bool write=false) {
        if(!source)return;
        add(&source->gpu,write);
        if(write)return; // Guarded writers use native staging, not a private canonical image in this packet.
        if(reserve_static_buffer_input(*source)) {
            if(source->borrowed)for(auto& entry:access)if(entry.resource==&source->gpu)entry.ddr=true;
            return;
        }
        if(std::find(buffers.begin(),buffers.end(),source)!=buffers.end())return;
        // Private canonical storage uses the existing 64-KiB allocation granularity.
        const SIZE_T charge=(SIZE_T(source->desc.standard.ByteWidth)+65535)&~SIZE_T(65535);
        if(bytes>queued_graphics_packet_bytes || charge>queued_graphics_packet_bytes-bytes) {
            const auto& d=source->desc.standard;
            if(eligible)budget_cause=source->borrowed ? 2:d.Usage==D3D11_USAGE_DYNAMIC || d.CPUAccessFlags ? 3:d.BindFlags&D3D11_BIND_UNORDERED_ACCESS ? 4:5;
            if(frame_timing() && charge>queued_graphics_packet_bytes) {
                // Names the buffers that alone exceed a packet (the unattributed ~62 MB SRV of the heavy FH2 window).
                static std::mutex seen_lock;static std::array<const Buffer*,8> seen{};static SIZE_T count=0;
                std::lock_guard lock(seen_lock);
                if(count<seen.size() && std::find(seen.begin(),seen.begin()+count,source)==seen.begin()+count) {
                    seen[count++]=source;
                    std::fprintf(stderr,"xone-era: timing-queued-oversize bytes=%u usage=%u bind=0x%X cpu=0x%X misc=0x%X stride=%u borrowed=%u ddr=%u deferred=%u address=%p\n",
                        d.ByteWidth,d.Usage,d.BindFlags,d.CPUAccessFlags,d.MiscFlags,d.StructureByteStride,UINT(source->borrowed),
                        UINT(title_gpu_resource_ddr(source->gpu)),UINT(source->gpu.deferred_native),source->allocation_start);
                }
            }
            eligible=false;return;
        }
        bytes+=charge;buffers.push_back(source);
    };
    const auto view=[&](BufferView* binding,bool write) {
        if(!binding)return;
        if(binding->resource->vtable==buffer_vtable().data())buffer(static_cast<Buffer*>(binding->resource),write);
        else if(binding->resource->vtable==texture_vtable().data()) {
            auto* texture=static_cast<Texture*>(binding->resource);
            UINT first=0;
            if(texture->layout.streaming) {
                UINT resident=0;
                auto native=binding->native_srv;auto* clamp=srv_mip_clamp(native,first);
                if(write || binding->metadata_texture || !clamp || FAILED(title_gpu_texture_first_resident_mip(texture->gpu,resident)))streaming=true;
                else {
                    // A later commit may lower residency; this packet keeps the mip tail it reserved.
                    const auto captured=state->captured_resident_mips.emplace(binding,resident).first;
                    first=(std::max)(first,UINT((std::min)(double(texture->desc.standard.MipLevels-1),
                        std::floor(double((std::max)(*clamp,FLOAT(captured->second)))))));
                }
            }
            add(&texture->gpu,write,first);
        }
        if(binding->metadata_texture)add(&binding->metadata_texture->gpu,false);
        if(binding->counter_buffer)buffer(binding->counter_buffer,write);
    };
    if(preserve_batch) {
        for(UINT32 slots=vertex_slots&state->vb_bound_mask;slots;slots&=slots-1)buffer(state->vertex_buffers[std::countr_zero(slots)]);
        if(indexed)buffer(state->index_buffer);
    }
    buffer(indirect);
    if(preserve_batch) {
        for(UINT stage=0;stage<3;++stage)if(auto* shader=state->shaders[stage]) {
            const UINT resource_stage=stage==2 ? 3:stage==1 ? 0:4;
            for(UINT slot:shader->precomputed_tables[1].slots) {
                if(slot>=state->shader_resources[resource_stage].size())return synchronous(queued_layout_sync);
                view(state->shader_resources[resource_stage][slot],false);
            }
            for(UINT slot:shader->precomputed_tables[3].slots) {
                if(slot>=state->pixel_uavs.size())return synchronous(queued_layout_sync);
                view(state->pixel_uavs[slot],true);
            }
        }
        for(auto* binding:state->render_targets)view(binding,true);
        view(state->depth_target,true);
    } else {
        UINT srvs=0,uavs=0;
        if(state->compute_shader)for(const auto& binding:state->compute_shader->bindings) {
            if(binding.Type==D3D_SIT_CBUFFER || binding.Type==D3D_SIT_SAMPLER)continue;
            const bool read=binding.Type==D3D_SIT_TBUFFER || binding.Type==D3D_SIT_TEXTURE || binding.Type==D3D_SIT_STRUCTURED || binding.Type==D3D_SIT_BYTEADDRESS;
            auto& count=read ? srvs:uavs;count=(std::max)(count,binding.BindPoint+binding.BindCount);
        }
        if(srvs>state->shader_resources[5].size() || uavs>state->compute_uavs.size())return synchronous(queued_layout_sync);
        for(UINT i=0;i<srvs;++i)view(state->shader_resources[5][i],false);
        for(UINT i=0;i<uavs;++i)view(state->compute_uavs[i],true);
    }
    // Unproved view ranges retain the synchronous path before allocating private snapshots.
    if(streaming) {
        if(frame_timing())++queued_reserve_fallbacks[SIZE_T(TitleGpuQueuedFallback::streaming)];
        return S_FALSE;
    }
    return eligible ? S_OK:over_budget(budget_cause);
}
// shortcut: the pool keeps at most 64 MiB of 64-KiB-charged versions and drops newcomers when full; deeper sets allocate.
constexpr SIZE_T snapshot_pool_limit=64u<<20;
SIZE_T snapshot_charge(const Buffer& buffer) {return (SIZE_T(buffer.desc.standard.ByteWidth)+65535)&~SIZE_T(65535);}
QueuedBufferInput::~QueuedBufferInput() {
    auto* buffer=reinterpret_cast<Buffer*>(version.Get());if(!buffer)return;
    auto* device=buffer->device;const auto charge=snapshot_charge(*buffer);
    std::lock_guard lock(device->snapshot_pool_lock); // version, if kept here, is released after this lock.
    if(device->snapshot_pool_closed || device->snapshot_pool_bytes+charge>snapshot_pool_limit)return;
    try {device->snapshot_pool.emplace(buffer->desc.standard.ByteWidth,std::move(version));device->snapshot_pool_bytes+=charge;}
    catch(const std::bad_alloc&) {}
}
// A pooled version is reused only when no binding, view or packet still references it.
Microsoft::WRL::ComPtr<IUnknown> take_queued_snapshot(Device* device,const LegacyBufferDesc& desc) {
    Microsoft::WRL::ComPtr<IUnknown> taken;
    std::lock_guard lock(device->snapshot_pool_lock);
    auto [at,end]=device->snapshot_pool.equal_range(desc.standard.ByteWidth);
    for(;at!=end;++at) {
        auto* buffer=reinterpret_cast<Buffer*>(at->second.Get());
        if(std::memcmp(&buffer->desc,&desc,sizeof desc) || InterlockedCompareExchange(counter(buffer),0,0)!=1)continue;
        device->snapshot_pool_bytes-=snapshot_charge(*buffer);taken=std::move(at->second);device->snapshot_pool.erase(at);break;
    }
    return taken;
}
HRESULT capture_queued_buffers(std::span<Buffer* const> buffers,std::span<const QueuedBindings> bindings,std::vector<TitleGpuQueuedAccess>& access) {
    const bool measure=frame_timing();OperationTiming timing(measure ? &queued_buffer_ticks:nullptr);
    if(buffers.empty())return S_OK;
    // Private readers leave the reservation. Keep every writer, including a buffer also
    // read by this packet, so the page check catches read-after-write dependencies.
    std::erase_if(access,[&](const auto& entry){
        return !entry.write && std::any_of(buffers.begin(),buffers.end(),[&](auto* b){return entry.resource==&b->gpu;});
    });
    for(auto* buffer:buffers) {
        const auto hr=check_title_gpu_snapshot(buffer->gpu,access,true);
        if(hr!=S_OK){if(measure)++(FAILED(hr) ? queued_layout_sync:queued_alias_sync);return S_FALSE;}
    }
    std::unordered_map<Buffer*,std::shared_ptr<QueuedBufferInput>> snapshots;
    std::unordered_map<BufferView*,Microsoft::WRL::ComPtr<IUnknown>> views;
    for(auto* source:buffers) {
        const auto& d=source->desc.standard;
        constexpr UINT ia_flags=D3D11_BIND_VERTEX_BUFFER|D3D11_BIND_INDEX_BUFFER;
        // A single-use IA snapshot is already immutable. Its upload slice can be the native view itself.
        const bool direct_ia=d.BindFlags && !(d.BindFlags&~ia_flags) && !d.MiscFlags && !source->borrowed &&
            d.ByteWidth<=upload_block_limit && !graphics_frame_capture_requested.load(std::memory_order_relaxed) &&
            title_gpu_resource_ddr(source->gpu) &&
            // The original ABI also accepts a plain IA buffer as an indirect argument resource.
            std::none_of(bindings.begin(),bindings.end(),[&](const auto& binding) {
                return binding.indirect && binding.indirect->Get()==reinterpret_cast<IUnknown*>(source);
            });
        if(auto cached=source->queued_input.load().lock();cached && (!cached->ia_page || direct_ia) && cached->proof.unchanged()) {
            // Page generations do not grant CPU ownership; preserve the canonical map contract.
            void* canonical=nullptr;const auto mapped=map_title_gpu_resource(source->gpu,&canonical,false,false);
            if(mapped==E_PENDING || mapped==HRESULT_FROM_WIN32(ERROR_BUSY)){if(measure)++queued_busy_sync;return S_FALSE;}
            if(FAILED(mapped))return mapped;
            const bool current=cached->proof.unchanged();const auto unmapped=unmap_title_gpu_resource(source->gpu);
            if(FAILED(unmapped))return unmapped;
            if(current){snapshots.emplace(source,std::move(cached));if(measure)++queued_buffer_reuses;continue;}
        }
        auto desc=source->desc;desc.standard.Usage=D3D11_USAGE_DEFAULT;desc.standard.CPUAccessFlags=0;
        desc.standard.MiscFlags&=~0x20000u;desc.extension=0;
        void* destination=nullptr;HRESULT hr=S_OK;
        auto captured=std::make_shared<QueuedBufferInput>();
        Microsoft::WRL::ComPtr<IUnknown> owner;
        if(direct_ia) {
            UINT64 at=0;
            hr=allocate_upload_window(source->device,(d.ByteWidth+255u)&~255u,captured->ia_page,at);
            if(FAILED(hr))return hr;
            captured->ia_source=source;captured->ia_address=captured->ia_page->address+at;
            destination=captured->ia_page->mapped+at;
        } else {
            // The non-waiting write map is the same CPU/GPU ownership gate a fresh version passes.
            owner=take_queued_snapshot(source->device,desc);
            if(owner && FAILED(map_title_gpu_resource(reinterpret_cast<Buffer*>(owner.Get())->gpu,&destination,false,true)))owner.Reset();
            else if(owner){queued_snapshot_recycles.fetch_add(1,std::memory_order_relaxed);if(measure)++queued_buffer_recycles;}
            if(!owner) {
                void* raw=nullptr;hr=create_buffer(source->device,&desc,nullptr,&raw,nullptr,true);if(FAILED(hr))return hr;
                owner.Attach(reinterpret_cast<IUnknown*>(raw));
                hr=map_title_gpu_resource(reinterpret_cast<Buffer*>(raw)->gpu,&destination,false,true);
                if(FAILED(hr))return hr;
            }
        }
        auto copied=copy_title_gpu_batch_input(source->gpu,0,d.ByteWidth,destination,&captured->proof);
        if(copied==S_FALSE) {
            void* canonical=nullptr;copied=map_title_gpu_resource(source->gpu,&canonical,false,false);
            if(SUCCEEDED(copied)) {
                copied=copy_title_cpu_memory(destination,canonical,desc.standard.ByteWidth);
                const auto unmapped=unmap_title_gpu_resource(source->gpu);if(SUCCEEDED(copied))copied=unmapped;
            }
        }
        const auto written=owner ? unmap_title_gpu_resource(reinterpret_cast<Buffer*>(owner.Get())->gpu):S_OK;
        if(copied==E_PENDING || copied==HRESULT_FROM_WIN32(ERROR_BUSY)){if(measure)++queued_busy_sync;return S_FALSE;}
        if(FAILED(copied))return copied;if(FAILED(written))return written;
        if(measure){++queued_buffer_copies;queued_buffer_bytes+=desc.standard.ByteWidth;}
        if(measure && direct_ia)queued_ia_bytes+=d.ByteWidth;
        captured->version=std::move(owner);
        source->queued_input.store(captured);snapshots.emplace(source,std::move(captured));
    }
    // Only live packets own versions. The original buffer's weak entry cannot grow an idle cache.
    if(!bindings.empty())for(const auto& [source,captured]:snapshots)if(captured->version)
        bindings.front().context->captured_buffer_inputs.push_back(captured);
    const auto replace=[&](Context* state,Buffer*& slot) {
        const auto found=snapshots.find(slot);if(found==snapshots.end())return;
        if(found->second->ia_page) {
            auto& inputs=state->captured_buffer_inputs;
            if(std::find(inputs.begin(),inputs.end(),found->second)==inputs.end())inputs.push_back(found->second);
            return;
        }
        auto* copy=reinterpret_cast<Buffer*>(found->second->version.Get());add_ref(copy);buffer_release(slot);slot=copy;
    };
    for(const auto& binding:bindings) {
        auto* state=binding.context;
        for(UINT32 mask=state->vb_bound_mask;mask;mask&=mask-1)replace(state,state->vertex_buffers[std::countr_zero(mask)]);
        replace(state,state->index_buffer);
        for(UINT stage=0;stage<state->shader_resources.size();++stage)for(UINT half=0;half<2;++half)
        for(UINT64 mask=state->srv_bound_mask[stage][half];mask;mask&=mask-1) {
            auto*& view=state->shader_resources[stage][half*64+std::countr_zero(mask)];
            if(!view || view->resource->vtable!=buffer_vtable().data())continue;
            const auto copy=snapshots.find(static_cast<Buffer*>(view->resource));if(copy==snapshots.end())continue;
            auto found=views.find(view);
            if(found==views.end()) {
                void* raw=nullptr;const auto hr=device_create_buffer_srv(state->device,reinterpret_cast<Buffer*>(copy->second->version.Get()),&view->srv_desc,&raw);
                if(FAILED(hr))return hr;
                Microsoft::WRL::ComPtr<IUnknown> owner;owner.Attach(reinterpret_cast<IUnknown*>(raw));found=views.emplace(view,std::move(owner)).first;
            }
            auto* copied=reinterpret_cast<BufferView*>(found->second.Get());view_add_ref(copied);view_release(view);view=copied;
        }
        if(binding.indirect)if(const auto found=snapshots.find(reinterpret_cast<Buffer*>(binding.indirect->Get()));found!=snapshots.end())*binding.indirect=found->second->version;
    }
    return S_OK;
}
HRESULT capture_queued_constants(std::span<const QueuedConstant> constants) {
    OperationTiming timing(frame_timing() ? &queued_constant_ticks:nullptr);
    // The packet already has an exact, bounded sum of unique aligned windows.
    // Carve them together but snapshot each source at its normal ownership gate.
    ConstantCursor packet;
    for(const auto& entry:constants)packet.remaining+=entry.charge;
    if(packet.remaining) {
        const auto hr=allocate_upload_window(constants.front().context->device,packet.remaining,packet.page,packet.at);
        if(FAILED(hr))return hr;
    }
    std::vector<ConstantWindow> windows;
    for(const auto& entry:constants) {
        if(entry.charge) {
            windows.clear();
            const auto hr=constant_view(entry.context,entry.stage,entry.slot,entry.image->desc,windows,nullptr,nullptr,&packet);
            if(FAILED(hr))return hr;
            if(windows.size()!=1 || windows.front().size!=entry.charge)return E_UNEXPECTED;
            entry.image->window=std::move(windows.front());
        }
        // Zero-length windows retain a null marker. Duplicates retain the same immutable slice.
        entry.context->captured_constants.push_back({entry.stage,entry.slot,*entry.image});
    }
    return packet.remaining ? E_UNEXPECTED:S_OK;
}
template<class Run> void post_queued_graphics(GraphicsCallStream* stream,Run operation,std::shared_ptr<void> reservation,bool preserve_batch,LONGLONG started,SIZE_T payload_bytes) {
    const bool measure=started!=0;
    // A posted packet must report errors on the worker before releasing its reservation.
    stream->post([operation=std::move(operation),reservation=std::move(reservation),preserve_batch,measure]() mutable noexcept {
        OperationTiming worker(measure ? &graphics_work_ticks:nullptr);
        try {
            if(!preserve_batch)drain_title_gpu_batch();
            const auto hr=operation();reservation.reset();drain_title_gpu_allocation_callbacks();
            if(SUCCEEDED(hr))return;
            std::fprintf(stderr,"xone-era: queued graphics operation failed 0x%08lX\n",hr);
        } catch(...) {std::fputs("xone-era: queued graphics operation raised an exception\n",stderr);}
        default_trap("queued graphics operation",0);
    },payload_bytes);
    if(measure) {++graphics_calls;++graphics_queued_calls;graphics_call_ticks+=timing_tick()-started;}
}
// Capture the producer's bindings, then register the operation on the existing ordered worker.
HRESULT execute_draw(Context*,UINT,UINT,INT,bool,UINT,UINT,Buffer*,UINT);
HRESULT execute_compute(Context*,UINT,UINT,UINT,Buffer*,UINT);
struct ImmediateDraw {
    UINT count,first;INT base;bool indexed;UINT instances,first_instance,argument_offset;
    HRESULT operator()(Context* state,Buffer* indirect) const {return execute_draw(state,count,first,base,indexed,instances,first_instance,indirect,argument_offset);}
    void describe(RecordedCommand& command) const {
        command.kind=indexed ? RecordedCommand::draw_indexed:RecordedCommand::draw;command.count=count;command.first=first;command.base=base;
        command.instances=instances;command.first_instance=first_instance;command.indirect_offset=argument_offset;
    }
};
struct ImmediateDispatch {
    UINT x,y,z,argument_offset;
    HRESULT operator()(Context* state,Buffer* indirect) const {return execute_compute(state,x,y,z,indirect,argument_offset);}
    void describe(RecordedCommand& command) const {command.kind=RecordedCommand::dispatch;command.count=x;command.first=y;command.base=INT(z);command.indirect_offset=argument_offset;}
};
template<class Run> HRESULT queue_immediate(Context* self,Buffer* indirect,Run run,bool preserve_batch,bool indexed=false) {
    const bool measure=frame_timing();const auto started=measure ? timing_tick():0;
    std::shared_ptr<Context> state;
    try {state=capture_draw_state(self);} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
    state->immediate_snapshot=true;
    const auto indirect_owner=std::make_shared<Microsoft::WRL::ComPtr<IUnknown>>(reinterpret_cast<IUnknown*>(indirect));
    auto operation=[self,state,indirect_owner,run] {
        HRESULT hr=S_OK;
        if(frame_timing()) {
            self->device->timing.constant_copies+=state->captured_constant_copies;
            self->device->timing.constant_recording_copies+=state->captured_recording_copies;
        }
        {
            std::lock_guard lock(self->device->list_execution);
            if(self->device->legacy) {
                if(!self->draw_batch)self->draw_batch=std::make_unique<Context::DrawBatch>();
                self->draw_batch->enabled=true;
            }
            // Immediate windows reuse a snapshot only while its shared page generations remain unchanged.
            ReplaySubmission submission(self,state.get());
            try {hr=run(state.get(),reinterpret_cast<Buffer*>(indirect_owner->Get()));} catch(const std::bad_alloc&) {hr=E_OUTOFMEMORY;}
        }
        return hr;
    };
    try {
        if(graphics_frame_capture_requested.load(std::memory_order_relaxed)) {
            auto command=std::make_shared<RecordedCommand>();run.describe(*command);command->state=capture_draw_state(state.get());command->indirect_buffer=*indirect_owner;
            const auto captured=capture_frame_immediate(self,std::move(command),operation,preserve_batch);if(captured!=S_FALSE)return captured;
        }
        auto* stream=self->device->published_call_stream.load(std::memory_order_acquire);
        if(!stream) {graphics_call(self->device,[] {});stream=self->device->published_call_stream.load(std::memory_order_acquire);}
        if(!stream || !self->device->legacy)return graphics_call(self->device,std::move(operation),preserve_batch,GraphicsWait::packet);
        std::vector<TitleGpuQueuedAccess> access;std::vector<QueuedConstant> constants;std::vector<Buffer*> buffers;
        ConstantImages constant_images;
        SIZE_T bytes=sizeof(Context);
        const auto prepared=prepare_queued_state(state.get(),preserve_batch,indexed,indirect,access,constants,buffers,bytes,constant_images);
        if(prepared==S_FALSE) {if(measure){++graphics_guarded_sync;++queued_prepare_sync;}return graphics_call(self->device,std::move(operation),preserve_batch,GraphicsWait::packet);}
        if(FAILED(prepared))return prepared;
        const auto captured=capture_queued_constants(constants);if(FAILED(captured))return captured;
        const QueuedBindings bindings[]{ {state.get(),indirect_owner.get()} };
        const auto copied=capture_queued_buffers(buffers,bindings,access);
        if(copied==S_FALSE) {if(measure){++graphics_guarded_sync;++queued_buffer_sync;}return graphics_call(self->device,std::move(operation),preserve_batch,GraphicsWait::packet);}
        if(FAILED(copied))return copied;
        std::shared_ptr<void> reservation;
        const auto reserved=[&] {
            OperationTiming timing(measure ? &queued_reserve_ticks:nullptr);
            TitleGpuQueuedFallback reason{};
            const auto result=reserve_title_gpu_access(access,state,[](void* p){static_cast<GraphicsCallStream*>(p)->request_drain();},stream,reservation,measure ? &reason:nullptr);
            if(measure && result==S_FALSE)++queued_reserve_fallbacks[SIZE_T(reason)];
            return result;
        }();
        if(reserved==S_FALSE) {if(measure){++graphics_guarded_sync;++queued_reserve_sync;}return graphics_call(self->device,std::move(operation),preserve_batch,GraphicsWait::packet);}
        if(FAILED(reserved))return reserved;
        post_queued_graphics(stream,std::move(operation),std::move(reservation),preserve_batch,started,bytes);
        return S_OK;
    } catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
      catch(const std::system_error&) {return E_FAIL;}
}
#define TMPFAIL(value) ([&](HRESULT TMPV,int TMPL){if(FAILED(TMPV))std::fprintf(stderr,"xone-era: TMPFAIL line=%d hr=0x%08lX\n",TMPL,TMPV);return TMPV;}((value),__LINE__))
D3D_PRIMITIVE_TOPOLOGY draw_primitive(const Context& s) {
    UINT64 topology=0;std::memcpy(&topology,s.inline_state.data()+0x170-32,sizeof topology);
    return topology == 0x000009ffc0009e00ull ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST :
        topology == 0x00000dffc0009e00ull ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP :
        topology == 0x000003ffc0009e00ull ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST : D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
}
// Precomputed root signature and descriptor tables of a shader triple (worker only).
HRESULT graphics_root(Device* device,const Context& s,std::shared_ptr<GraphicsRootEntry>& out) {
    const GraphicsRootKey root_key{{s.shaders[0] ? s.shaders[0]->identity:0,s.shaders[1] ? s.shaders[1]->identity:0,s.shaders[2] ? s.shaders[2]->identity:0}};
    if(const auto found=device->graphics_roots.find(root_key);found!=device->graphics_roots.end()) {out=found->second;return S_OK;}
    auto built=std::make_shared<GraphicsRootEntry>();
    std::array<D3D12_ROOT_PARAMETER,12> parameters{};
    for(UINT stage=0;stage<3;++stage) if(auto* shader=s.shaders[stage]) {
        for(UINT kind=0;kind<4;++kind) if(!shader->precomputed_tables[kind].slots.empty()) {
            const auto& src=shader->precomputed_tables[kind];
            auto& total=kind==2 ? built->samplers : built->resources;
            auto& table=built->tables[built->table_count];
            table={stage,kind,total,&src};
            total+=UINT(src.slots.size());
            parameters[built->table_count].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameters[built->table_count].DescriptorTable={UINT(src.ranges.size()),src.ranges.data()};
            parameters[built->table_count].ShaderVisibility=stage==2 ? D3D12_SHADER_VISIBILITY_GEOMETRY : stage==1 ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
            ++built->table_count;
        }
    }
    const D3D12_ROOT_SIGNATURE_DESC root_desc{built->table_count,parameters.data(),0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    std::vector<UINT> root_layout;
    for(UINT i=0;i<built->table_count;++i) {
        const auto& ranges=built->tables[i].source->ranges;
        root_layout.insert(root_layout.end(),{built->tables[i].stage,built->tables[i].kind,UINT(ranges.size())});
        for(const auto& range:ranges)root_layout.insert(root_layout.end(),{range.BaseShaderRegister,range.NumDescriptors,range.OffsetInDescriptorsFromTableStart});
    }
    HRESULT hr=S_OK;
    auto& serialized=device->graphics_root_layouts[root_layout];
    if(!serialized)hr=D3D12SerializeRootSignature(&root_desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,nullptr);
    if(FAILED(hr)){serialized.Reset();return hr;}
    hr=device->d3d12->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),IID_PPV_ARGS(&built->root));
    if(FAILED(hr))return hr;
    out=device->graphics_roots.emplace(root_key,std::move(built)).first->second;
    return S_OK;
}
struct PipelineTargets {
    DXGI_SAMPLE_DESC samples{};
    UINT num_rtvs=0,dsv_flags=0;
    std::array<DXGI_FORMAT,8> rtv_formats{};
    DXGI_FORMAT dsv_format=DXGI_FORMAT_UNKNOWN;
};
// execute_draw's target validation without registering resource use; false leaves the decision to the draw.
bool pipeline_targets(const Context& s,PipelineTargets& t) {
    const auto same_samples=[&](const Texture* texture) {
        if(!texture->gpu.resource)return false;
        const auto current=texture->gpu.resource->GetDesc().SampleDesc;
        if(!t.samples.Count)t.samples=current;
        return t.samples.Count==current.Count && t.samples.Quality==current.Quality;
    };
    for(UINT i=0;i<s.render_targets.size();++i) if(const auto* view=s.render_targets[i]) {
        if(i!=t.num_rtvs || view->resource->vtable!=texture_vtable().data())return false;
        const auto* texture=static_cast<const Texture*>(view->resource);
        if(texture->volume || !same_samples(texture) || (!s.device->legacy && texture->desc.standard.ArraySize!=1))return false;
        t.rtv_formats[i]=view->rtv_desc.Format;++t.num_rtvs;
    }
    if(const auto* depth=s.depth_target) {
        const auto format=depth->dsv_desc.Format;
        t.dsv_flags=depth->dsv_desc.Flags;
        if(!same_samples(static_cast<const Texture*>(depth->resource)) ||
            (format!=DXGI_FORMAT_D32_FLOAT && format!=DXGI_FORMAT_D16_UNORM && format!=DXGI_FORMAT_D32_FLOAT_S8X24_UINT) ||
            (t.dsv_flags&~(D3D11_DSV_READ_ONLY_DEPTH|D3D11_DSV_READ_ONLY_STENCIL)))return false;
        t.dsv_format=format;
    }
    if(!t.samples.Count)t.samples={1,0};
    return true;
}
GraphicsPipelineKey graphics_pipeline_key(const Context& s,const PipelineTargets& t,bool indexed,D3D_PRIMITIVE_TOPOLOGY primitive) {
    GraphicsPipelineKey key;std::memset(&key,0,sizeof key); // The hash reads every byte, padding included.
    for(UINT stage=0;stage<3;++stage)key.shaders[stage]=s.shaders[stage] ? s.shaders[stage]->identity:0;
    key.input_layout=s.input_layout ? s.input_layout->identity:0;
    key.blend=s.blend_state ? s.blend_state->identity:0;
    key.raster=s.raster_state ? s.raster_state->identity:0;
    key.depth=s.depth_state ? s.depth_state->identity:0;
    key.sample_mask=s.sample_mask;key.sample_count=t.samples.Count;key.sample_quality=t.samples.Quality;
    key.primitive=primitive==D3D_PRIMITIVE_TOPOLOGY_POINTLIST ? 1:0;
    key.strip_cut=(indexed && primitive==D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) ? (s.index_format==DXGI_FORMAT_R16_UINT ? 1:2) : 0;
    key.num_rtvs=UINT8(t.num_rtvs);key.dsv_flags=UINT8(t.dsv_flags);key.dsv_format=t.dsv_format;key.rtv_formats=t.rtv_formats;
    return key;
}
// The key carries every target/sample field; unbound state objects take the D3D11 defaults.
void graphics_pipeline_desc(const Context& s,const GraphicsPipelineKey& key,ID3D12RootSignature* root,D3D12_GRAPHICS_PIPELINE_STATE_DESC& pipeline) {
    const bool depth_target=key.dsv_format!=DXGI_FORMAT_UNKNOWN,stencil_target=key.dsv_format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    pipeline={};
    pipeline.pRootSignature=root;
    pipeline.VS={s.shaders[1]->code.data(),s.shaders[1]->code.size()};
    if(s.shaders[0]) pipeline.PS={s.shaders[0]->code.data(),s.shaders[0]->code.size()};
    if(s.shaders[2]) pipeline.GS={s.shaders[2]->code.data(),s.shaders[2]->code.size()};
    if(s.input_layout) pipeline.InputLayout={s.input_layout->elements.data(),UINT(s.input_layout->elements.size())};
    pipeline.SampleMask=key.sample_mask;pipeline.SampleDesc={key.sample_count,key.sample_quality};
    pipeline.PrimitiveTopologyType=key.primitive ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if(key.strip_cut)
        pipeline.IBStripCutValue=key.strip_cut==1 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
    for(auto& target : pipeline.BlendState.RenderTarget) target={FALSE,FALSE,D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,D3D12_LOGIC_OP_NOOP,D3D12_COLOR_WRITE_ENABLE_ALL};
    if(s.blend_state) pipeline.BlendState=s.blend_state->host;
    pipeline.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pipeline.RasterizerState.CullMode=D3D12_CULL_MODE_BACK;
    pipeline.RasterizerState.DepthClipEnable=TRUE;
    if(s.raster_state) pipeline.RasterizerState=s.raster_state->host;
    pipeline.DepthStencilState.DepthEnable=depth_target;
    pipeline.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;pipeline.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_LESS;
    pipeline.DepthStencilState.StencilReadMask=pipeline.DepthStencilState.StencilWriteMask=0xff;
    pipeline.DepthStencilState.FrontFace=pipeline.DepthStencilState.BackFace={D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};
    if(s.depth_state) pipeline.DepthStencilState=s.depth_state->desc;
    if(!depth_target) pipeline.DepthStencilState.DepthEnable=FALSE;
    if(!stencil_target) pipeline.DepthStencilState.StencilEnable=FALSE;
    if(key.dsv_flags&D3D11_DSV_READ_ONLY_DEPTH) pipeline.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO;
    if(key.dsv_flags&D3D11_DSV_READ_ONLY_STENCIL) pipeline.DepthStencilState.StencilWriteMask=0;
    pipeline.NumRenderTargets=key.num_rtvs;
    for(UINT i=0;i<key.num_rtvs;++i) pipeline.RTVFormats[i]=key.rtv_formats[i];
    pipeline.DSVFormat=key.dsv_format;
}
// Starts the missing pipelines of a list's draws on the compiler pool before the serial replay reaches them.
// Draws still execute in order; each waits in execute_draw only for its own pipeline.
void prefetch_graphics_pipelines(Device* device,const CommandList& list) try {
    for(const auto& command:list.commands) {
        if(command->kind!=RecordedCommand::draw && command->kind!=RecordedCommand::draw_indexed)continue;
        const auto& s=*command->state;
        const auto primitive=draw_primitive(s);
        if((!command->indirect_buffer && (!command->count || !command->instances)) || !s.viewport_count || !s.shaders[1] ||
            primitive==D3D_PRIMITIVE_TOPOLOGY_UNDEFINED || std::any_of(s.shaders.begin(),s.shaders.end(),[](const Shader* shader) {return shader && !shader->bindings_valid;}))
            continue;
        PipelineTargets targets;if(!pipeline_targets(s,targets))continue;
        const auto key=graphics_pipeline_key(s,targets,command->kind==RecordedCommand::draw_indexed,primitive);
        if(device->graphics_pipelines.contains(key) || device->pending_pipelines.contains(key))continue;
        std::shared_ptr<GraphicsRootEntry> root;if(FAILED(graphics_root(device,s,root)))continue;
        // The pool may outlive this list and its shaders: the description owns copies of what it points to.
        struct Owned {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};std::array<std::vector<std::uint8_t>,3> code;
            std::vector<D3D12_INPUT_ELEMENT_DESC> elements;std::vector<std::string> semantics;
            Microsoft::WRL::ComPtr<ID3D12RootSignature> root;Microsoft::WRL::ComPtr<ID3D12Device> device;
        };
        auto owned=std::make_shared<Owned>();
        graphics_pipeline_desc(s,key,root->root.Get(),owned->desc);
        owned->root=root->root;owned->device=device->d3d12;
        std::array<D3D12_SHADER_BYTECODE*,3> stages{&owned->desc.PS,&owned->desc.VS,&owned->desc.GS};
        for(UINT stage=0;stage<3;++stage)if(s.shaders[stage]) {owned->code[stage]=s.shaders[stage]->code;*stages[stage]={owned->code[stage].data(),owned->code[stage].size()};}
        if(s.input_layout) {
            owned->elements=s.input_layout->elements;owned->semantics.reserve(owned->elements.size());
            for(auto& element:owned->elements) {owned->semantics.emplace_back(element.SemanticName);element.SemanticName=owned->semantics.back().c_str();}
            owned->desc.InputLayout={owned->elements.data(),UINT(owned->elements.size())};
        }
        auto entry=std::make_shared<Device::PrefetchedPipeline>();
        entry->build=std::packaged_task<Device::GraphicsPipeline()>([owned] {
            Device::GraphicsPipeline built{owned->root,nullptr};
            if(FAILED(owned->device->CreateGraphicsPipelineState(&owned->desc,IID_PPV_ARGS(&built.pipeline))))built.pipeline.Reset();
            return built;
        });
        entry->ready=entry->build.get_future().share();
        if(!device->pipeline_compiler)device->pipeline_compiler=std::make_unique<PipelineCompiler>();
        device->pipeline_compiler->post([entry] {if(!entry->claimed.exchange(true))entry->build();});
        device->pending_pipelines.emplace(key,std::move(entry));
    }
} catch(const std::exception&) {} // bad_alloc/system_error: those draws create their pipelines synchronously.
// Keeps completed prefetches whose draw did not consume them (for example a failed or diverging draw).
void adopt_prefetched_pipelines(Device* device) {
    for(auto entry=device->pending_pipelines.begin();entry!=device->pending_pipelines.end();) {
        if(entry->second->ready.wait_for(std::chrono::seconds(0))!=std::future_status::ready) {++entry;continue;}
        try {if(auto built=entry->second->ready.get();built.pipeline)device->graphics_pipelines.emplace(entry->first,std::move(built));} catch(const std::exception&) {}
        entry=device->pending_pipelines.erase(entry);
    }
}
HRESULT execute_draw(Context* self,UINT count,UINT first,INT base,bool indexed,UINT instances=1,UINT first_instance=0,Buffer* indirect=nullptr,UINT argument_offset=0) {
    if(indirect){const auto hr=validate_indirect(self,indirect,argument_offset,indexed ? 20:16);if(FAILED(hr))return hr;}
    if(!self->deferred && !graphics_worker(self->device)) {
        const auto refreshed=refresh_graphics_bindings(self);if(FAILED(refreshed))return refreshed;
        if((!indirect && (!count || !instances)) || !self->viewport_count)
            return graphics_call(self->device,[=] {return execute_draw(self,count,first,base,indexed,instances,first_instance,indirect,argument_offset);},true,GraphicsWait::packet);
        return queue_immediate(self,indirect,ImmediateDraw{count,first,base,indexed,instances,first_instance,argument_offset},true,indexed);
    }
    if(self->device->legacy && !self->deferred && !self->replaying) {
        if(!self->draw_batch)self->draw_batch=std::make_unique<Context::DrawBatch>();
        self->draw_batch->enabled=true;
        set_title_gpu_batch_drain([](void* p){finish_draw_batch(static_cast<Context*>(p));},self);
    }
    std::unique_lock submission(self->device->list_execution,std::defer_lock);
    if(!self->deferred)submission.lock();
    // Reference 1401c0de0 retires submitted blocks at their real completion boundary.
    // An open batch retains its allocator/resources; reap between batches or at the queue bound.
    if(!self->deferred && (!self->draw_batch || !self->draw_batch->draws || self->device->submissions.size()>=64))
        retire_graphics_submissions(self->device,true,graphics_submission_depth-1);
    if(!self->deferred)reuse_graphics_commands(self);
    const bool measure=frame_timing() && !self->deferred;
    if(!self->deferred && graphics_capture_requested.load(std::memory_order_relaxed))++graphics_capture_draws;

    if(measure && self->replaying)++self->device->timing.replay_draws;
    DrawTiming timing{measure ? &self->device->timing:nullptr,measure ? timing_tick():0};
    if(!self->deferred && self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    const auto failed=[&](HRESULT hr,UINT line) {
        std::fprintf(stderr,"xone-era: draw failure at era_d3d11x.cpp:%u HRESULT=0x%08lX submissions=%zu\n",line,hr,self->device->submissions.size());
        if(hr==E_OUTOFMEMORY) log_memory_pressure(self->device);
        return TMPFAIL(hr);
    };
    const auto unsupported=[&](UINT line) {
        std::fprintf(stderr,"xone-era: draw unsupported at era_d3d11x.cpp:%u\n",line);
        return DXGI_ERROR_UNSUPPORTED;
    };
    const HRESULT refreshed=refresh_graphics_bindings(self);
    if(FAILED(refreshed)) return refreshed;
    if(self->deferred) {
        if(!self->buffer_versions.empty()) {
            const auto mapped=[&](Buffer* buffer) {if(!buffer)return false;const auto it=self->buffer_versions.find(buffer);return it!=self->buffer_versions.end() && it->second.mapped;};
            if(mapped(self->index_buffer)) return DXGI_ERROR_INVALID_CALL;
            for(UINT32 m=self->vb_bound_mask;m;m&=m-1) if(mapped(self->vertex_buffers[std::countr_zero(m)])) return DXGI_ERROR_INVALID_CALL;
            for(UINT s=0;s<self->constants.size();++s)
                for(UINT16 m=self->cb_bound_mask[s];m;m&=m-1) if(mapped(self->constants[s][std::countr_zero(m)])) return DXGI_ERROR_INVALID_CALL;
        }
        auto command=std::make_shared<RecordedCommand>();
        command->kind=indexed ? RecordedCommand::draw_indexed : RecordedCommand::draw;
        command->state=capture_draw_state(self);command->count=count;command->first=first;command->base=base;
        command->instances=instances;command->first_instance=first_instance;
        const auto recorded=record_indirect(self,*command,indirect,argument_offset);if(FAILED(recorded))return TMPFAIL(recorded);
        self->recording.push_back(std::move(command));
        return S_OK;
    }
    const bool timed=measure && self->completed_draws<7680 && (self->completed_draws<16 || self->completed_draws%120==0);
    if(timed && (instances!=1 || first_instance))std::fprintf(stderr,"xone-era: timing instanced indexed=%u count=%u first=%u base=%d instances=%u first_instance=%u replay=%u mask=0x%X\n",UINT(indexed),count,first,base,instances,first_instance,UINT(self->replaying),self->sample_mask);
    const auto started=measure ? timing_tick() : 0;
    UINT64 topology=0;std::memcpy(&topology,self->inline_state.data()+0x170-32,sizeof topology);
    const auto primitive=draw_primitive(*self);
    // An empty D3D11 draw has no effect; without a viewport nothing is rasterized, so no
    // pixel or UAV output exists (FL11 vertex stages have no side effects, no SO is bound).
    if((!indirect && (!count || !instances)) || !self->viewport_count) {
        if(measure)++self->device->timing.empty_draws;
        static std::atomic<UINT> TMPEMPTY{0};
        if(const auto TMPN=TMPEMPTY.fetch_add(1);frame_timing() && TMPN%2000==0 && TMPN<120000)std::fprintf(stderr,"xone-era: TMPEMPTY replay=%u count=%u instances=%u viewports=%u indexed=%u indirect=%u rt0=%p\n",
            UINT(self->replaying),count,instances,self->viewport_count,UINT(indexed),UINT(indirect!=nullptr),self->render_targets[0]);
        return S_OK;
    }
    if((indexed && !self->index_buffer) ||
        !self->viewport_count || primitive == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) {
        std::fprintf(stderr,"xone-era: draw incomplete indexed=%u count=%u index=%p target=%p viewports=%u topology=0x%llX\n",
            indexed,count,self->index_buffer,self->render_targets[0],self->viewport_count,topology);
        return unsupported(__LINE__);
    }
    const UINT index_bytes=self->index_format==DXGI_FORMAT_R16_UINT ? 2 : 4;
    if(indexed && !indirect && UINT64(first)+count>(self->index_buffer->desc.standard.ByteWidth-self->index_offset)/index_bytes) return E_INVALIDARG;
    for(UINT stage=0;stage<3;++stage) if(self->shaders[stage] && !self->shaders[stage]->bindings_valid) {
        const auto& b=self->shaders[stage]->invalid_binding;
        std::fprintf(stderr,"xone-era: draw unsupported shader binding stage=%u type=%u slot=%u count=%u dimension=%u\n",stage,b.Type,b.BindPoint,b.BindCount,b.Dimension);
        return unsupported(__LINE__);
    }
    std::shared_ptr<GraphicsRootEntry> root_entry;
    HRESULT hr=graphics_root(self->device,*self,root_entry);
    if(FAILED(hr))return failed(hr,__LINE__);
    const UINT table_count=root_entry->table_count,resources=root_entry->resources,samplers=root_entry->samplers;
    const auto& tables=root_entry->tables;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root=root_entry->root;
    struct Use {TitleGpuResource* gpu;GraphicsObject* owner;bool texture;D3D12_RESOURCE_STATES state;UINT first_mip;TitleGpuBufferToken token{};};
    std::vector<Use> uses;uses.reserve(24);
    const auto use=[&](GraphicsObject* object,bool texture,D3D12_RESOURCE_STATES state,UINT first_mip=0) {
        auto& gpu=texture ? static_cast<Texture*>(object)->gpu:static_cast<Buffer*>(object)->gpu;
        for(auto& existing : uses) if(existing.gpu==&gpu || (gpu.representation && existing.gpu->representation==gpu.representation)) {
            const UINT writes=D3D12_RESOURCE_STATE_RENDER_TARGET|D3D12_RESOURCE_STATE_DEPTH_WRITE|D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if(existing.gpu!=&gpu && ((UINT(existing.state|state)&writes) ||
                existing.gpu->clear.depth!=gpu.clear.depth || existing.gpu->clear.stencil!=gpu.clear.stencil ||
                existing.gpu->clear.known!=gpu.clear.known || existing.gpu->clear.bypass_htile!=gpu.clear.bypass_htile))return false;
            if((UINT(existing.state|state)&writes) && existing.state!=state) return false;
            existing.state|=state;existing.first_mip=(std::min)(existing.first_mip,first_mip);return true;
        }
        uses.push_back({&gpu,object,texture,state,first_mip,{}});return true;
    };
    if(indirect && !use(indirect,false,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))return DXGI_ERROR_INVALID_CALL;
    ID3D12CommandSignature* signature=nullptr;
    if(indirect){const auto signature_hr=indirect_signature(self->device,indexed ? 1:0,&signature);if(FAILED(signature_hr))return signature_hr;}
    DXGI_SAMPLE_DESC samples{};
    const auto same_samples=[&](Texture* texture) {
        // Reference 1401c6e80 uses the native standard pattern for MSAA, not guest quality zero.
        const auto current=texture->gpu.resource->GetDesc().SampleDesc;
        if(!samples.Count)samples=current;
        return samples.Count==current.Count && samples.Quality==current.Quality;
    };
    UINT num_rtvs=0;
    std::array<DXGI_FORMAT,8> rtv_formats{};
    for(UINT i=0;i<self->render_targets.size();++i) if(auto* view=self->render_targets[i]) {
        if(i!=num_rtvs || view->resource->vtable!=texture_vtable().data()) return unsupported(__LINE__);
        auto* texture=static_cast<Texture*>(view->resource);
        if(texture->volume || !same_samples(texture) || (!self->device->legacy && texture->desc.standard.ArraySize!=1)) return unsupported(__LINE__);
        rtv_formats[i]=view->rtv_desc.Format;++num_rtvs;
        if(!use(texture,true,D3D12_RESOURCE_STATE_RENDER_TARGET)) return DXGI_ERROR_INVALID_CALL;
    }
    const bool stencil_target=self->depth_target && self->depth_target->dsv_desc.Format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    DXGI_FORMAT dsv_format=DXGI_FORMAT_UNKNOWN;
    UINT dsv_flags=0;
    bool ds_depth_enable=self->depth_target!=nullptr;
    D3D12_DEPTH_WRITE_MASK ds_depth_write_mask=D3D12_DEPTH_WRITE_MASK_ALL;
    D3D12_COMPARISON_FUNC ds_depth_func=D3D12_COMPARISON_FUNC_LESS;
    BOOL ds_stencil_enable=FALSE;
    UINT8 ds_stencil_write_mask=0xff;
    if(self->depth_state) {
        ds_depth_enable=self->depth_target && self->depth_state->desc.DepthEnable;
        ds_depth_write_mask=self->depth_state->desc.DepthWriteMask;
        ds_depth_func=self->depth_state->desc.DepthFunc;
        ds_stencil_enable=stencil_target ? self->depth_state->desc.StencilEnable : FALSE;
        ds_stencil_write_mask=self->depth_state->desc.StencilWriteMask;
    }
    if(self->depth_target) {
        auto* texture=static_cast<Texture*>(self->depth_target->resource);
        dsv_flags=self->depth_target->dsv_desc.Flags;
        if(!same_samples(texture) || (self->depth_target->dsv_desc.Format!=DXGI_FORMAT_D32_FLOAT && self->depth_target->dsv_desc.Format!=DXGI_FORMAT_D16_UNORM && !stencil_target) ||
            (dsv_flags&~(D3D11_DSV_READ_ONLY_DEPTH|D3D11_DSV_READ_ONLY_STENCIL))) {
            static std::atomic<UINT> observations{0};
            if(observations.fetch_add(1)<8) std::fprintf(stderr,"xone-era: draw unsupported depth samples=%u/%u format=%u flags=0x%X\n",texture->desc.standard.SampleDesc.Count,samples.Count,self->depth_target->dsv_desc.Format,self->depth_target->dsv_desc.Flags);
            return unsupported(__LINE__);
        }
        dsv_format=self->depth_target->dsv_desc.Format;
        if(dsv_flags&D3D11_DSV_READ_ONLY_DEPTH) ds_depth_write_mask=D3D12_DEPTH_WRITE_MASK_ZERO;
        if(dsv_flags&D3D11_DSV_READ_ONLY_STENCIL) ds_stencil_write_mask=0;
        const bool stencil_writes=ds_stencil_enable && ds_stencil_write_mask;
        const bool read_only=ds_depth_write_mask==D3D12_DEPTH_WRITE_MASK_ZERO && !stencil_writes && (dsv_flags&D3D11_DSV_READ_ONLY_DEPTH);
        if(!use(texture,true,read_only ? D3D12_RESOURCE_STATE_DEPTH_READ : D3D12_RESOURCE_STATE_DEPTH_WRITE)) return DXGI_ERROR_INVALID_CALL;
    }
    if(!samples.Count) samples={1,0};
    const auto prepared=measure ? timing_tick() : 0;
    // Reference 140205790: cache successful immutable pipelines by complete state, within the device.
    const auto pso_key=graphics_pipeline_key(*self,{samples,num_rtvs,dsv_flags,rtv_formats,dsv_format},indexed,primitive);
    Microsoft::WRL::ComPtr<ID3D12PipelineState> compiled;
    auto cached=self->device->graphics_pipelines.find(pso_key);
    if(cached==self->device->graphics_pipelines.end())
        if(const auto pending=self->device->pending_pipelines.find(pso_key);pending!=self->device->pending_pipelines.end()) {
            Device::GraphicsPipeline prefetched;
            try {prefetched=pending->second->take();} catch(const std::future_error&) {}
            self->device->pending_pipelines.erase(pending);
            // A refused prefetch falls through to the synchronous creation and its diagnostics.
            if(prefetched.pipeline)cached=self->device->graphics_pipelines.emplace(pso_key,std::move(prefetched)).first;
        }
    const bool pipeline_cached=cached!=self->device->graphics_pipelines.end();
    if(pipeline_cached){root=cached->second.root;compiled=cached->second.pipeline;}
    else {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
        graphics_pipeline_desc(*self,pso_key,root.Get(),pipeline);
        hr=self->device->d3d12->CreateGraphicsPipelineState(&pipeline,IID_PPV_ARGS(&compiled));
        if(SUCCEEDED(hr))self->device->graphics_pipelines.emplace(pso_key,Device::GraphicsPipeline{root,compiled});
        else {
            static std::atomic<UINT> observations{0};
            const auto& r=pipeline.RasterizerState;const auto& b=pipeline.BlendState;
            Microsoft::WRL::ComPtr<ID3D12InfoQueue> info;
            if(observations.load()<4 && SUCCEEDED(self->device->d3d12->QueryInterface(IID_PPV_ARGS(&info)))) {
                for(UINT64 i=0,n=info->GetNumStoredMessages();i<n;++i) {
                    SIZE_T bytes=0;if(FAILED(info->GetMessage(i,nullptr,&bytes)))continue;
                    std::vector<BYTE> storage(bytes);auto* message=reinterpret_cast<D3D12_MESSAGE*>(storage.data());
                    if(SUCCEEDED(info->GetMessage(i,message,&bytes)) && message->Severity<=D3D12_MESSAGE_SEVERITY_ERROR)
                        std::fprintf(stderr,"xone-era: d3d12 %.*s\n",int(message->DescriptionByteLength),message->pDescription);
                }
                info->ClearStoredMessages();
            }
            if(observations.load()<4) for(UINT stage=0;stage<3;++stage) if(self->shaders[stage])
                for(const auto& binding:self->shaders[stage]->bindings)
                    std::fprintf(stderr,"xone-era: pipeline binding stage=%u type=%u slot=%u count=%u flags=0x%X\n",stage,binding.Type,binding.BindPoint,binding.BindCount,binding.uFlags);
            if(observations.fetch_add(1)<4)std::fprintf(stderr,"xone-era: pipeline refused 0x%08lX samples=%u/%u rtvs=%u rtv0=%u dsv=%u forced=%u msaa=%u aaline=%u a2c=%u independent=%u ps=%zu gs=%zu mask=0x%X topology=%u\n",
                hr,pipeline.SampleDesc.Count,pipeline.SampleDesc.Quality,pipeline.NumRenderTargets,pipeline.RTVFormats[0],pipeline.DSVFormat,r.ForcedSampleCount,
                r.MultisampleEnable,r.AntialiasedLineEnable,b.AlphaToCoverageEnable,b.IndependentBlendEnable,pipeline.PS.BytecodeLength,pipeline.GS.BytecodeLength,
                pipeline.SampleMask,pipeline.PrimitiveTopologyType);
        }
    }
    const auto pipeline_ready=measure ? timing_tick() : 0;
    if(FAILED(hr)) return failed(hr,__LINE__);
    VisibleHeap resource_heap;
    std::shared_ptr<const SamplerTable> sampler_heap;
    std::vector<ConstantWindow> constant_windows;
    std::vector<std::pair<ConstantCacheKey,D3D12_CONSTANT_BUFFER_VIEW_DESC>> draw_constant_cache;
    if(resources) hr=acquire_visible_heap(self->device->d3d12,self->device->visible_heaps,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,resources,resource_heap);
    if(SUCCEEDED(hr) && samplers) {
        if(samplers>SamplerTable::capacity)return unsupported(__LINE__);
        std::array<Sampler*,SamplerTable::capacity> inputs{};
        for(UINT t=0;t<table_count;++t)if(tables[t].kind==2) {
            const auto& table=tables[t];
            const auto& bound=table.stage==2 ? self->geometry_samplers : table.stage==1 ? self->vertex_samplers : self->pixel_samplers;
            UINT slot=table.offset;
            for(const UINT i:table.source->slots)inputs[slot++]=bound[i];
        }
        hr=acquire_sampler_table(self->device,{inputs.data(),samplers},sampler_heap);
    }
    if(FAILED(hr)) return failed(hr,__LINE__);
    for(UINT t=0;t<table_count;++t) {
        const auto& table=tables[t];
        if(table.kind==2)continue;
        const UINT step=resource_heap.step;
        DescriptorCopies copies{self->device->d3d12,step};
        auto handle=resource_heap.cpu();handle.ptr+=SIZE_T(table.offset)*step;
        const auto& slots=table.source->slots;
        const auto& reflected_indices=table.source->reflected_indices;
        const auto& shader_bindings=self->shaders[table.stage]->bindings;
        for(UINT at=0;at<slots.size();++at,handle.ptr+=step) {
            const UINT i=slots[at];
            if(table.kind==0) {
                auto* buffer=self->constants[table.stage][i];if(!buffer) {
                    // An unbound D3D11 constant buffer reads zero (native 18001f6a0 null bindings).
                    const D3D12_CONSTANT_BUFFER_VIEW_DESC none{};self->device->d3d12->CreateConstantBufferView(&none,handle);continue;
                }
                const auto copied=constant_windows.size();D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
                const auto TMPT0=measure ? timing_tick():0;
                bool did_copy=false;
                hr=constant_view(self,table.stage,i,desc,constant_windows,&draw_constant_cache,&did_copy);if(FAILED(hr))return failed(hr,__LINE__);
                if(measure && did_copy) {auto& tm=self->device->timing;tm.TMPCB_time+=timing_tick()-TMPT0;
                    tm.TMPCB_aligned+=!(UINT64(self->constant_ranges[table.stage][i].first)*16%256);tm.TMPCB_bytes+=desc.SizeInBytes;}
                // A private window owns the GPU input; its canonical parent was synchronized during the copy.
                if(copied==constant_windows.size() && desc.BufferLocation && !use(buffer,false,D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER))return unsupported(__LINE__);
                self->device->d3d12->CreateConstantBufferView(&desc,handle);
            } else if(table.kind==1) {
                auto* view=self->shader_resources[table.stage==2 ? 3 : table.stage==1 ? 0 : 4][i];
                if(!view) {
                    if(!queue_null_view(self->device,&shader_bindings[reflected_indices[at]],false,handle,copies)) return unsupported(__LINE__);
                    continue;
                }
                if(!view->heap) return unsupported(__LINE__);
                const auto state=table.stage ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                if(view->resource->vtable==texture_vtable().data()) {
                    // Prepare the SRV's native backing; FMASK GetResource still names its MSAA owner.
                    auto* texture=view->metadata_texture ? view->metadata_texture : static_cast<Texture*>(view->resource);
                    UINT first_mip=0;hr=prepare_srv_residency(self,*view,first_mip);if(FAILED(hr))return failed(hr,__LINE__);
                    if(!use(texture,true,state,first_mip)) return DXGI_ERROR_INVALID_CALL;
                } else if(view->resource->vtable==buffer_vtable().data()) {
                    if(!use(static_cast<Buffer*>(view->resource),false,state)) return unsupported(__LINE__);
                } else return unsupported(__LINE__);
                copies.copy(handle,view->host);
            } else if(table.kind==3) {
                auto* view=self->pixel_uavs[i];
                if(!view) {
                    if(!queue_null_view(self->device,&shader_bindings[reflected_indices[at]],true,handle,copies)) return unsupported(__LINE__);
                    continue;
                }
                if(view->resource->vtable==texture_vtable().data()) {
                    auto* texture=view->metadata_texture ? view->metadata_texture : static_cast<Texture*>(view->resource);
                    if(!use(texture,true,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) return DXGI_ERROR_INVALID_CALL;
                } else if(view->resource->vtable==buffer_vtable().data()) {
                    if(!use(static_cast<Buffer*>(view->resource),false,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) return DXGI_ERROR_INVALID_CALL;
                } else return unsupported(__LINE__);
                if(view->counter_buffer && !use(view->counter_buffer,false,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) return DXGI_ERROR_INVALID_CALL;
                copies.copy(handle,view->host);
            }
        }
        copies.flush();
    }
    std::array<D3D12_VERTEX_BUFFER_VIEW,D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertices{};
    // One slice may supply multiple IA slots. Charge it once and keep it to the draw's fence.
    for(const auto& input:self->captured_buffer_inputs)if(input->ia_page)
        constant_windows.push_back({input->ia_page,(input->ia_source->desc.standard.ByteWidth+255u)&~255u});
    const auto ia_address=[&](Buffer* buffer,D3D12_RESOURCE_STATES state,UINT64& address) {
        for(const auto& input:self->captured_buffer_inputs)if(input->ia_source==buffer) {
            queued_ia_uploads.fetch_add(1,std::memory_order_relaxed);
            address=input->ia_address;return true;
        }
        if(!use(buffer,false,state))return false;
        address=buffer->gpu.resource->GetGPUVirtualAddress()+buffer->gpu.offset;return true;
    };
    // Reference 1401fca90 clears unused VBVs and prepares only the input layout's slot mask.
    const UINT vertex_slots=vertex_input_slots(self);
    if(measure)for(UINT32 m=self->vb_bound_mask&~vertex_slots;m;m&=m-1)
        self->device->timing.unused_vertex_bytes+=self->vertex_buffers[std::countr_zero(m)]->desc.standard.ByteWidth;
    for(UINT32 m=vertex_slots&self->vb_bound_mask;m;m&=m-1) {
        const UINT i=UINT(std::countr_zero(m));
        auto* buffer=self->vertex_buffers[i];
        UINT64 address=0;
        if(self->vertex_offsets[i]>buffer->desc.standard.ByteWidth || !ia_address(buffer,D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,address))return E_INVALIDARG;
        // Native IA bounds use the logical buffer extent, including its original layout/stride.
        vertices[i]={address+self->vertex_offsets[i],buffer->desc.standard.ByteWidth-self->vertex_offsets[i],self->vertex_strides[i]};
    }
    const UINT vb_count=vertex_slots ? (32u-UINT(std::countl_zero(vertex_slots))) : 0u;
    // Zero-size VBVs preserve native null bindings (DirectX Resource Binding spec, transparent descriptors).
    bool trace_draw_state=graphics_diagnostics.load() && self->completed_draws<2;
    const bool blend0_enable=self->blend_state && self->blend_state->host.RenderTarget[0].BlendEnable;
    if(graphics_diagnostics.load() && !trace_draw_state && indexed && !indirect && instances==1 && count>=3000 &&
        self->shaders[0] && num_rtvs && !blend0_enable && samples.Count>1 &&
        self->viewport_count && self->viewports[0].Width>=1280 && ds_depth_enable) {
        using Key=std::tuple<Shader*,Shader*,UINT,UINT>;
        static std::vector<Key> observed;const Key key{self->shaders[1],self->shaders[0],UINT(ds_depth_write_mask),UINT(ds_depth_func)};
        if(observed.size()<12 && std::find(observed.begin(),observed.end(),key)==observed.end()) {
            observed.push_back(key);trace_draw_state=true;
        }
    }
    if(graphics_diagnostics.load() && !trace_draw_state) if(auto* view=self->shader_resources[4][0];view&&view->resource->vtable==texture_vtable().data()) {
        const auto* texture=static_cast<Texture*>(view->resource);static std::atomic<UINT> rgba_states{0};
        if(texture->desc.standard.Width>=1280&&texture->desc.standard.Format==DXGI_FORMAT_R8G8B8A8_UNORM)
            trace_draw_state=rgba_states.fetch_add(1)<2;
    }
    if (trace_draw_state) {
        const D3D12_RASTERIZER_DESC diag_raster=self->raster_state ? self->raster_state->host : D3D12_RASTERIZER_DESC{D3D12_FILL_MODE_SOLID,D3D12_CULL_MODE_BACK,FALSE,0,0.f,0.f,TRUE,FALSE,FALSE,0,D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
        const UINT8 diag_write_mask=self->blend_state ? self->blend_state->host.RenderTarget[0].RenderTargetWriteMask : D3D12_COLOR_WRITE_ENABLE_ALL;
        std::fprintf(stderr,"xone-era: draw state indexed=%u count=%u first=%u mask=0x%X targets=%u layout=%zu cull=%u blend=%u write=0x%X depth=%u\n",
            indexed,count,first,self->sample_mask,num_rtvs,self->input_layout ? self->input_layout->elements.size() : 0,
            diag_raster.CullMode,UINT(blend0_enable),diag_write_mask,UINT(ds_depth_enable));
        D3D12_DEPTH_STENCIL_DESC ds{};ds.DepthEnable=ds_depth_enable;ds.DepthWriteMask=ds_depth_write_mask;ds.DepthFunc=ds_depth_func;
        ds.StencilEnable=ds_stencil_enable;ds.StencilWriteMask=ds_stencil_write_mask;ds.StencilReadMask=self->depth_state ? self->depth_state->desc.StencilReadMask : 0xff;
        if(self->depth_state){ds.FrontFace=self->depth_state->desc.FrontFace;ds.BackFace=self->depth_state->desc.BackFace;}
        if(self->shaders[0]) for(const UINT i:self->shaders[0]->precomputed_tables[1].slots) {
            const auto* view=self->shader_resources[4][i];
            if(!view) {std::fprintf(stderr,"xone-era: draw composition SRV%u=null\n",i);continue;}
            if(view->resource->vtable==texture_vtable().data()) {
                const auto* texture=static_cast<Texture*>(view->resource);
                std::fprintf(stderr,"xone-era: draw composition SRV%u format=%u resource_format=%u %ux%u backing=%p\n",i,
                    view->srv_desc.Format,texture->desc.standard.Format,texture->desc.standard.Width,texture->desc.standard.Height,texture->canonical);
            }
        }
        std::fprintf(stderr,"xone-era: draw composition base=%d rtv=%u samples=%u front_ccw=%u depth_func=%u stencil=%u ref=%u read=0x%X write=0x%X front=%u/%u/%u/%u back=%u/%u/%u/%u\n",
            base,rtv_formats[0],samples.Count,diag_raster.FrontCounterClockwise,ds.DepthFunc,ds.StencilEnable,
            self->stencil_reference,ds.StencilReadMask,ds.StencilWriteMask,ds.FrontFace.StencilFunc,ds.FrontFace.StencilFailOp,ds.FrontFace.StencilDepthFailOp,ds.FrontFace.StencilPassOp,
            ds.BackFace.StencilFunc,ds.BackFace.StencilFailOp,ds.BackFace.StencilDepthFailOp,ds.BackFace.StencilPassOp);
        for (UINT i=0;i<self->viewport_count;++i) {
            const auto& v=self->viewports[i];
            std::fprintf(stderr,"xone-era: draw viewport %u %g %g %g %g depth %g %g\n",i,v.TopLeftX,v.TopLeftY,v.Width,v.Height,v.MinDepth,v.MaxDepth);
        }
        if(indexed && self->index_buffer && self->vertex_buffers[0]) {
            const auto* ib=self->index_buffer;const auto* vb=self->vertex_buffers[0];
            for(UINT i=0;i<(std::min)(count,8u);++i) {
                const SIZE_T at=self->index_offset+(SIZE_T(first)+i)*index_bytes;UINT value=0;SIZE_T read=0;
                if(at>ib->desc.standard.ByteWidth || index_bytes>ib->desc.standard.ByteWidth-at ||
                    !ReadProcessMemory(GetCurrentProcess(),static_cast<const BYTE*>(ib->allocation_start)+at,&value,index_bytes,&read) || read!=index_bytes)break;
                const INT64 vertex=INT64(value)+base;if(vertex<0)continue;
                const UINT64 offset=UINT64(vertex)*self->vertex_strides[0]+self->vertex_offsets[0];
                std::array<FLOAT,10> values{};
                if(offset>vb->desc.standard.ByteWidth || sizeof values>vb->desc.standard.ByteWidth-offset ||
                    !ReadProcessMemory(GetCurrentProcess(),static_cast<const BYTE*>(vb->allocation_start)+offset,values.data(),sizeof values,&read) || read!=sizeof values)continue;
                std::fprintf(stderr,"xone-era: draw indexed vertex index=%u vertex=%lld data=%g/%g/%g/%g %g/%g/%g/%g %g/%g\n",value,vertex,
                    values[0],values[1],values[2],values[3],values[4],values[5],values[6],values[7],values[8],values[9]);
            }
        }
        if (self->input_layout) for (const auto& element:self->input_layout->elements) {
            const auto slot=element.InputSlot;const auto* buffer=self->vertex_buffers[slot];
            std::fprintf(stderr,"xone-era: draw input %s%u format=%u slot=%u offset=%u stride=%u buffer_offset=%u bytes=%u\n",
                element.SemanticName,element.SemanticIndex,element.Format,slot,element.AlignedByteOffset,self->vertex_strides[slot],self->vertex_offsets[slot],buffer?buffer->desc.standard.ByteWidth:0);
        }
        for (UINT stage=0;stage<2;++stage) if(self->shaders[stage]) {
            diagnose_shader(reinterpret_cast<std::uintptr_t>(self->shaders[stage]->code.data()),self->shaders[stage]->code.size(),true);
            for (const UINT i:self->shaders[stage]->precomputed_tables[0].slots) {
                const auto* buffer=self->constants[stage][i];
                if(!buffer) continue;
                std::array<FLOAT,16> values{};SIZE_T read=0;
                const auto& range=self->constant_ranges[stage][i];
                const SIZE_T offset=SIZE_T(range.first)*16;
                if(offset>=buffer->desc.standard.ByteWidth)continue;
                const auto bytes=(std::min)(SIZE_T(buffer->desc.standard.ByteWidth)-offset,sizeof values);
                if (ReadProcessMemory(GetCurrentProcess(),static_cast<BYTE*>(buffer->allocation_start)+offset,values.data(),bytes,&read) && read==bytes)
                    std::fprintf(stderr,"xone-era: draw CB stage=%u slot=%u bytes=%u first=%u count=%u prefix %g %g %g %g %g %g %g %g %g %g %g %g %g %g %g %g\n",
                        stage,i,buffer->desc.standard.ByteWidth,range.first,range.count,values[0],values[1],values[2],values[3],values[4],values[5],values[6],values[7],
                        values[8],values[9],values[10],values[11],values[12],values[13],values[14],values[15]);
            }
        }
    }
    D3D12_INDEX_BUFFER_VIEW index{};
    if(indexed) {
        UINT64 address=0;
        if(!ia_address(self->index_buffer,D3D12_RESOURCE_STATE_INDEX_BUFFER,address))return unsupported(__LINE__);
        index={address+self->index_offset,
            self->index_buffer->desc.standard.ByteWidth-self->index_offset,self->index_format};
    }
    const auto bound=measure ? timing_tick() : 0;
    const bool queued=std::all_of(uses.begin(),uses.end(),[](const auto& entry) {
        const auto writes=D3D12_RESOURCE_STATE_RENDER_TARGET|D3D12_RESOURCE_STATE_DEPTH_WRITE|D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        return !(entry.state&writes) || (entry.texture && entry.gpu->composite);
    });
    constexpr UINT64 batch_input_limit=32u<<20;
    UINT64 input_bytes=0;
    if(measure) for(const auto& entry:uses)if(!entry.texture)input_bytes+=(entry.gpu->size+65535)&~UINT64{65535};
    // Only new snapshots occupy a batch: constant windows now, buffer uploads after ingress. A current
    // buffer is reused without a copy, so its size alone does not end the batch.
    UINT64 snapshot_bytes=0;for(const auto& window:constant_windows)snapshot_bytes+=window.size; // Page-carved, 256-byte aligned.
    input_bytes+=snapshot_bytes;
    const bool batched=self->draw_batch && self->draw_batch->enabled && queued && snapshot_bytes<=batch_input_limit;
    if(measure) {
        auto& t=self->device->timing;t.queueable_draws+=queued;t.batch_scope_draws+=self->draw_batch && self->draw_batch->enabled;
        t.input_bytes+=input_bytes;t.oversize_draws+=input_bytes>batch_input_limit;
    }
    if(graphics_diagnostics.load() && !batched && self->replaying) {
        static std::atomic<UINT> summaries{0};
        if(summaries.fetch_add(1)<8)std::fprintf(stderr,"xone-era: unbatched replay count=%u indexed=%u scope=%u queueable=%u targets=%u samples=%u\n",
            count,UINT(indexed),UINT(self->draw_batch && self->draw_batch->enabled),UINT(queued),num_rtvs,samples.Count);
        static std::vector<TitleGpuResource*> observed;
        for(const auto& entry:uses)if((entry.state&(D3D12_RESOURCE_STATE_RENDER_TARGET|D3D12_RESOURCE_STATE_DEPTH_WRITE|D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) &&
            (!entry.texture || !entry.gpu->composite) && observed.size()<8 && std::find(observed.begin(),observed.end(),entry.gpu)==observed.end()) {
            observed.push_back(entry.gpu);const auto d=entry.gpu->resource->GetDesc();
            std::fprintf(stderr,"xone-era: unbatched replay write texture=%u composite=%u state=0x%X format=%u extent=%llux%u bytes=%zu backing=%p+0x%zX\n",
                UINT(entry.texture),UINT(entry.gpu->composite),entry.state,d.Format,d.Width,d.Height,entry.gpu->size,entry.gpu->allocation,entry.gpu->canonical_offset);
        }
    }
    if(self->draw_batch && self->draw_batch->draws) {
        if(!batched || snapshot_bytes>batch_input_limit-self->draw_batch->input_bytes){++TMPFIN[batched ? 3:2];finish_draw_batch(self);}
        else for(const auto& entry:uses) {
            if(entry.texture) {
                const auto open=self->draw_batch->open_textures.find(entry.gpu);
                if(open!=self->draw_batch->open_textures.end()) {
                    if(open->second.state==entry.state && open->second.first_mip==entry.first_mip)continue;
                    // A changed use ends only this texture; its next begin resumes in the same list.
                    if(FAILED(end_title_gpu_texture(*entry.gpu,self->command_list.Get()))) {finish_draw_batch(self);break;}
                    self->draw_batch->open_textures.erase(open);
                }
            } else {
                const auto open=self->draw_batch->open_buffers.find(entry.gpu);
                if(open!=self->draw_batch->open_buffers.end()) {
                    if(open->second.state==entry.state && open->second.token.unchanged())continue;
                    if(FAILED(end_title_gpu_buffer(*entry.gpu,self->command_list.Get()))) {finish_draw_batch(self);break;}
                    self->draw_batch->open_buffers.erase(open);
                }
            }
            const auto allowed=can_begin_title_gpu_resource(*entry.gpu,self->command_list.Get(),entry.state,self->device->queue,entry.first_mip);
            if(FAILED(allowed)) {++TMPFIN[4];finish_draw_batch(self);break;}
        }
    }
    if(!self->submission_fence) hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&self->submission_fence));
    if(SUCCEEDED(hr) && !self->command_allocator) hr=self->device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&self->command_allocator));
    if(SUCCEEDED(hr)) {
        if(!self->command_list) {
            hr=self->device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,self->command_allocator.Get(),compiled.Get(),IID_PPV_ARGS(&self->command_list));
            if(self->draw_batch)self->draw_batch->cmd_state.valid=false;
        } else if(!batched || !self->draw_batch->draws) {
            hr=self->command_allocator->Reset();if(SUCCEEDED(hr)) hr=self->command_list->Reset(self->command_allocator.Get(),compiled.Get());
            if(self->draw_batch)self->draw_batch->cmd_state.valid=false;
        }
    }
    if(FAILED(hr)) return failed(hr,__LINE__);
    const auto ingress_started=measure ? timing_tick() : 0;
    const auto is_open=[&](const Use& entry) {
        if(!batched)return false;
        return entry.texture ? self->draw_batch->open_textures.contains(entry.gpu) : self->draw_batch->open_buffers.contains(entry.gpu);
    };
    for(auto& entry : uses) {
        const bool read_only=!(entry.state&(D3D12_RESOURCE_STATE_RENDER_TARGET|D3D12_RESOURCE_STATE_DEPTH_WRITE|D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        if(is_open(entry)) {
            if(!entry.texture && graphics_frame_capture_requested.load(std::memory_order_relaxed))capture_frame_buffer_input(self,*entry.gpu);
            continue;
        } // Already in this state in the batch's list.
        if(entry.texture && self->draw_batch)self->draw_batch->cmd_state.valid=false; // MSAA/GPU-detile ingress may alter command list state.
        const auto entry_started=measure ? timing_tick() : 0;
        UINT64 uploaded_bytes=0;
        hr=entry.texture ? begin_title_gpu_texture(*entry.gpu,self->command_list.Get(),entry.state,false,nullptr,read_only,queued || read_only ? self->device->queue:nullptr,entry.first_mip) : begin_title_gpu_buffer(*entry.gpu,self->command_list.Get(),entry.state,read_only,queued || read_only ? self->device->queue:nullptr,true,&uploaded_bytes,batched ? &entry.token:nullptr);
        if(SUCCEEDED(hr) && !entry.texture && graphics_frame_capture_requested.load(std::memory_order_relaxed))capture_frame_buffer_input(self,*entry.gpu);
        snapshot_bytes+=(uploaded_bytes+65535)&~UINT64{65535};
        if(measure && !entry.texture && SUCCEEDED(hr)) {
            const auto flags=static_cast<Buffer*>(entry.owner)->desc.standard.BindFlags;
            const UINT category=flags&D3D11_BIND_CONSTANT_BUFFER ? 0:flags&(D3D11_BIND_VERTEX_BUFFER|D3D11_BIND_INDEX_BUFFER) ? 1:2;
            auto& t=self->device->timing;t.buffer_input[category]+=entry.gpu->size;
            t.buffer_uploaded[category]+=uploaded_bytes;t.buffer_reused[category]+=!uploaded_bytes;
            static std::atomic<UINT> TMPBIG{0};
            if(entry.gpu->size>=(1u<<20) && timing_ms(timing_tick()-entry_started)>=5 && TMPBIG.fetch_add(1)<300) std::fprintf(stderr,"xone-era: TMPBIG size=%zu flags=0x%X misc=0x%X usage=%u cpu=0x%X uploaded=%llu ms=%.3f base=%p state=0x%X\n",
                SIZE_T(entry.gpu->size),flags,static_cast<Buffer*>(entry.owner)->desc.standard.MiscFlags,static_cast<Buffer*>(entry.owner)->desc.standard.Usage,
                static_cast<Buffer*>(entry.owner)->desc.standard.CPUAccessFlags,uploaded_bytes,timing_ms(timing_tick()-entry_started),
                static_cast<std::uint8_t*>(entry.gpu->allocation)+entry.gpu->canonical_offset,entry.state);
        }
        if(measure) {
            const auto spent=timing_tick()-entry_started;const double ms=timing_ms(spent);
            const UINT bucket=ms<.1 ? 0 : ms<1 ? 1 : ms<5 ? 2 : 3;auto& t=self->device->timing;
            ++t.ingress_count[entry.texture ? 1:0][bucket];t.ingress_time[entry.texture ? 1:0][bucket]+=spent;
        }
        if(measure && SUCCEEDED(hr) && timing_ms(timing_tick()-entry_started)>=20) {
            static std::atomic<UINT> slow{0};
            if(slow.fetch_add(1)<48) {
                const auto desc=entry.gpu->resource->GetDesc();
                std::fprintf(stderr,"xone-era: slow ingress %.3f ms texture=%u backing=%p format=%u %llux%u samples=%u state=0x%X read_only=%u queued=%u\n",
                    timing_ms(timing_tick()-entry_started),entry.texture?1u:0u,static_cast<std::uint8_t*>(entry.gpu->allocation)+entry.gpu->canonical_offset,
                    desc.Format,desc.Width,desc.Height,desc.SampleDesc.Count,entry.state,read_only?1u:0u,queued?1u:0u);
            }
        }
        if(FAILED(hr)) {
            std::fprintf(stderr,"xone-era: draw resource ingress failed backing=%p format=%u samples=%u state=0x%X\n",
                static_cast<std::uint8_t*>(entry.gpu->allocation)+entry.gpu->canonical_offset,entry.gpu->resource->GetDesc().Format,entry.gpu->resource->GetDesc().SampleDesc.Count,entry.state);
            std::fprintf(stderr,"xone-era: draw depth enabled=%u stencil=%u write=%u resource flags=0x%X %llux%u\n",
                UINT(ds_depth_enable),UINT(ds_stencil_enable),UINT(ds_depth_write_mask),
                entry.gpu->resource->GetDesc().Flags,entry.gpu->resource->GetDesc().Width,entry.gpu->resource->GetDesc().Height);
            for(UINT stage=0;stage<self->shader_resources.size();++stage)for(UINT slot=0;slot<self->shader_resources[stage].size();++slot) {
                auto* view=self->shader_resources[stage][slot];
                if(!view || !view->resource || view->resource->vtable!=texture_vtable().data())continue;
                auto* texture=static_cast<Texture*>(view->resource);if(&texture->gpu!=entry.gpu)continue;
                const auto& native=view->native_srv;
                const FLOAT clamp=native.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2DARRAY ? native.Texture2DArray.ResourceMinLODClamp:native.Texture2D.ResourceMinLODClamp;
                std::fprintf(stderr,"xone-era: failed ingress view stage=%u slot=%u dimension=%u first_mip=%u levels=%u clamp=%g resource_mips=%u layout_bytes=0x%llX srd=%08X/%08X/%08X/%08X view=%p\n",
                    stage,slot,UINT(native.ViewDimension),native.Texture2D.MostDetailedMip,native.Texture2D.MipLevels,clamp,texture->desc.standard.MipLevels,UINT64(texture->layout.bytes),
                    view->descriptor[0],view->descriptor[1],view->descriptor[2],view->descriptor[3],view);
            }
            return failed(hr,__LINE__);
        }
        if(batched && FAILED(set_title_gpu_batch_request(*entry.gpu,&self->draw_batch->requested,
            [](void* p){static_cast<Device*>(p)->call_stream->request_drain();},self->device)))return failed(E_INVALIDARG,__LINE__);
    }
    if(measure)self->device->timing.ingress+=timing_tick()-ingress_started;
    // MSAA ingress records its own draw and changes the command list's pipeline state; cmd_state.valid tracks this.
    auto* cmd_state=batched ? &self->draw_batch->cmd_state : nullptr;
    const bool valid_state=cmd_state && cmd_state->valid;
    if(!valid_state || cmd_state->pso!=compiled.Get()) {
        self->command_list->SetPipelineState(compiled.Get());
        if(cmd_state)cmd_state->pso=compiled.Get();
    }
    const bool same_root=valid_state && cmd_state->root==root.Get();
    if(!same_root) {
        self->command_list->SetGraphicsRootSignature(root.Get());
        if(cmd_state)cmd_state->root=root.Get();
    }
    ID3D12DescriptorHeap* heaps[2]{};UINT heap_count=0;
    if(resource_heap) heaps[heap_count++]=resource_heap.Get();if(sampler_heap) heaps[heap_count++]=sampler_heap->heap.Get();
    if(cmd_state && !valid_state) {
        // Reset creates a command list with no bound heaps. A draw using no tables must
        // not validate heap pointers left over from an earlier recording in this cache.
        cmd_state->heap_count=0;cmd_state->heaps[0]=cmd_state->heaps[1]=nullptr;
    }
    const bool same_heaps=valid_state && cmd_state->heap_count==heap_count && cmd_state->heaps[0]==heaps[0] &&
        (heap_count<2 || cmd_state->heaps[1]==heaps[1]);
    if(heap_count && !same_heaps) {
        self->command_list->SetDescriptorHeaps(heap_count,heaps);
        if(cmd_state){cmd_state->heap_count=heap_count;cmd_state->heaps[0]=heaps[0];cmd_state->heaps[1]=heaps[1];}
    }
    for(UINT t=0;t<table_count;++t) {
        const auto& table=tables[t];
        const auto& heap_slice=(table.kind==2 ? sampler_heap->heap : resource_heap);
        auto handle=heap_slice.gpu();
        handle.ptr+=UINT64(table.offset)*heap_slice.step;
        // Root or heap changes invalidate every table, even with an unchanged GPU address.
        if(same_root && same_heaps && cmd_state->table_handles[t]==handle.ptr)continue;
        self->command_list->SetGraphicsRootDescriptorTable(t,handle);
        if(cmd_state)cmd_state->table_handles[t]=handle.ptr;
    }
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE,D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> outputs{};
    for(UINT i=0;i<num_rtvs;++i) outputs[i]=self->render_targets[i]->host;
    const bool has_dsv=self->depth_target!=nullptr;
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle=has_dsv ? self->depth_target->host : D3D12_CPU_DESCRIPTOR_HANDLE{};
    bool rt_changed=!valid_state || cmd_state->rtv_count!=num_rtvs || cmd_state->has_dsv!=has_dsv || (has_dsv && cmd_state->dsv.ptr!=dsv_handle.ptr);
    for(UINT i=0;!rt_changed && i<num_rtvs;++i)if(cmd_state->rtvs[i].ptr!=outputs[i].ptr)rt_changed=true;
    if(rt_changed) {
        self->command_list->OMSetRenderTargets(num_rtvs,outputs.data(),FALSE,has_dsv ? &dsv_handle : nullptr);
        if(cmd_state){cmd_state->rtv_count=num_rtvs;cmd_state->rtvs=outputs;cmd_state->has_dsv=has_dsv;cmd_state->dsv=dsv_handle;}
    }
    std::array<D3D12_VIEWPORT,D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
    for(UINT i=0;i<self->viewport_count;++i) {const auto& v=self->viewports[i];viewports[i]={v.TopLeftX,v.TopLeftY,v.Width,v.Height,v.MinDepth,v.MaxDepth};}
    bool vp_changed=!valid_state || cmd_state->vp_count!=self->viewport_count ||
        std::memcmp(cmd_state->vps.data(),viewports.data(),SIZE_T(self->viewport_count)*sizeof(D3D12_VIEWPORT))!=0;
    if(vp_changed) {
        self->command_list->RSSetViewports(self->viewport_count,viewports.data());
        if(cmd_state){cmd_state->vp_count=self->viewport_count;std::memcpy(cmd_state->vps.data(),viewports.data(),SIZE_T(self->viewport_count)*sizeof(D3D12_VIEWPORT));}
    }
    // Draws without color/depth attachments are valid; their shader outputs are discarded by the native pipeline.
    std::array<D3D12_RECT,D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> effective_scissors{};
    UINT effective_scissor_count=0;
    if(self->raster_state && self->raster_state->desc.ScissorEnable) {
        if(self->scissor_count){effective_scissor_count=self->scissor_count;std::copy_n(self->scissors.begin(),effective_scissor_count,effective_scissors.begin());}
        else {
            // Reference empty clip: a valid native rectangle outside every legal viewport.
            constexpr LONG edge=LONG(D3D12_VIEWPORT_BOUNDS_MAX);
            effective_scissor_count=(std::max)(1u,self->viewport_count);
            std::fill_n(effective_scissors.begin(),effective_scissor_count,D3D12_RECT{edge,edge,edge+1,edge+1});
        }
    } else {
        auto* attachment=self->render_targets[0] ? self->render_targets[0] : self->depth_target;
        D3D12_RECT scissor{LONG(D3D12_VIEWPORT_BOUNDS_MIN),LONG(D3D12_VIEWPORT_BOUNDS_MIN),LONG(D3D12_VIEWPORT_BOUNDS_MAX),LONG(D3D12_VIEWPORT_BOUNDS_MAX)};
        if(attachment) {
            const auto& extent=static_cast<Texture*>(attachment->resource)->desc.standard;
            scissor={0,0,LONG(extent.Width),LONG(extent.Height)};
        }
        effective_scissor_count=self->viewport_count;
        std::fill_n(effective_scissors.begin(),effective_scissor_count,scissor);
    }
    bool scissor_changed=!valid_state || cmd_state->scissor_count!=effective_scissor_count ||
        std::memcmp(cmd_state->scissors.data(),effective_scissors.data(),SIZE_T(effective_scissor_count)*sizeof(D3D12_RECT))!=0;
    if(scissor_changed) {
        self->command_list->RSSetScissorRects(effective_scissor_count,effective_scissors.data());
        if(cmd_state){cmd_state->scissor_count=effective_scissor_count;std::memcpy(cmd_state->scissors.data(),effective_scissors.data(),SIZE_T(effective_scissor_count)*sizeof(D3D12_RECT));}
    }
    if(!valid_state || std::memcmp(cmd_state->blend_factor.data(),self->blend_factor.data(),sizeof self->blend_factor)!=0) {
        self->command_list->OMSetBlendFactor(self->blend_factor.data());
        if(cmd_state)cmd_state->blend_factor=self->blend_factor;
    }
    if(!valid_state || cmd_state->stencil_ref!=self->stencil_reference) {
        self->command_list->OMSetStencilRef(self->stencil_reference);
        if(cmd_state)cmd_state->stencil_ref=self->stencil_reference;
    }
    if(!valid_state || cmd_state->topology!=primitive) {
        self->command_list->IASetPrimitiveTopology(primitive);
        if(cmd_state)cmd_state->topology=primitive;
    }
    const UINT set_vb_count=(std::max)(vb_count,valid_state ? cmd_state->vb_count : 0u);
    const bool vb_changed=!valid_state || cmd_state->vb_count!=vb_count ||
        (set_vb_count && std::memcmp(cmd_state->vbs.data(),vertices.data(),SIZE_T(set_vb_count)*sizeof(D3D12_VERTEX_BUFFER_VIEW))!=0);
    if(vb_changed) {
        if(set_vb_count) self->command_list->IASetVertexBuffers(0,set_vb_count,vertices.data());
        if(cmd_state) {
            cmd_state->vb_count=vb_count;
            if(set_vb_count)std::memcpy(cmd_state->vbs.data(),vertices.data(),SIZE_T(set_vb_count)*sizeof(D3D12_VERTEX_BUFFER_VIEW));
        }
    }
    if(!valid_state || cmd_state->has_ib!=indexed || (indexed && std::memcmp(&cmd_state->ib,&index,sizeof index)!=0)) {
        self->command_list->IASetIndexBuffer(indexed ? &index : nullptr);
        if(cmd_state){cmd_state->has_ib=indexed;cmd_state->ib=index;}
    }
    if(cmd_state)cmd_state->valid=true;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> probe_pipeline,probe_occlusion;
    Microsoft::WRL::ComPtr<ID3D12Resource> probe_output;
    if(trace_draw_state && samples.Count>1) {
        D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS,1,0};
        auto probe_hr=self->device->d3d12->CreateQueryHeap(&query,IID_PPV_ARGS(&probe_pipeline));
        query.Type=D3D12_QUERY_HEAP_TYPE_OCCLUSION;
        if(SUCCEEDED(probe_hr))probe_hr=self->device->d3d12->CreateQueryHeap(&query,IID_PPV_ARGS(&probe_occlusion));
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC output{};output.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
        output.Width=sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)+sizeof(UINT64);output.Height=output.DepthOrArraySize=output.MipLevels=1;
        output.SampleDesc.Count=1;output.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if(SUCCEEDED(probe_hr))probe_hr=self->device->d3d12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&output,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&probe_output));
        if(FAILED(probe_hr)) {std::fprintf(stderr,"xone-era: draw probe unavailable 0x%08lX\n",probe_hr);probe_output.Reset();}
        else {
            self->command_list->BeginQuery(probe_pipeline.Get(),D3D12_QUERY_TYPE_PIPELINE_STATISTICS,0);
            self->command_list->BeginQuery(probe_occlusion.Get(),D3D12_QUERY_TYPE_OCCLUSION,0);
        }
    }
    if(indirect)self->command_list->ExecuteIndirect(signature,1,indirect->gpu.resource,indirect->gpu.offset+argument_offset,nullptr,0);
    else if(indexed) self->command_list->DrawIndexedInstanced(count,instances,first,base,first_instance);
    else self->command_list->DrawInstanced(count,instances,first,first_instance);
    if(probe_output) {
        self->command_list->EndQuery(probe_occlusion.Get(),D3D12_QUERY_TYPE_OCCLUSION,0);
        self->command_list->EndQuery(probe_pipeline.Get(),D3D12_QUERY_TYPE_PIPELINE_STATISTICS,0);
        self->command_list->ResolveQueryData(probe_pipeline.Get(),D3D12_QUERY_TYPE_PIPELINE_STATISTICS,0,1,probe_output.Get(),0);
        self->command_list->ResolveQueryData(probe_occlusion.Get(),D3D12_QUERY_TYPE_OCCLUSION,0,1,probe_output.Get(),sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
    }
    for(auto& entry : uses) {
        if(is_open(entry))continue;
        if(batched && entry.texture && !(entry.state&D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
            self->draw_batch->open_textures.emplace(entry.gpu,Context::DrawBatch::OpenTexture{entry.state,entry.first_mip});continue;
        }
        if(batched && !entry.texture && entry.token.can_stay_open) {
            self->draw_batch->open_buffers.emplace(entry.gpu,Context::DrawBatch::OpenBuffer{entry.state,std::move(entry.token)});continue;
        }
        if(batched && (entry.state&D3D12_RESOURCE_STATE_UNORDERED_ACCESS))self->draw_batch->constant_cache.clear();
        hr=entry.texture ? end_title_gpu_texture(*entry.gpu,self->command_list.Get()) : end_title_gpu_buffer(*entry.gpu,self->command_list.Get());
        if(FAILED(hr)) return failed(hr,__LINE__);
    }
    bool asynchronous=true;LONGLONG submitted=0,retired=0;
    if(batched) {
        auto& batch=*self->draw_batch;
        for(const auto& entry:uses) {
            auto* owner=reinterpret_cast<IUnknown*>(entry.owner);
            if(batch.owner_set.insert(owner).second)batch.owners.emplace_back(owner);
            if(batch.resource_set.insert(entry.gpu).second)batch.resources.push_back(entry.gpu);
        }
        GraphicsSubmission bindings;bindings.resources=std::move(resource_heap);bindings.samplers=std::move(sampler_heap);
        bindings.root=root;bindings.pipeline=compiled;bindings.constant_windows=std::move(constant_windows);
        batch.bindings.push_back(std::move(bindings));++batch.draws;batch.input_bytes+=snapshot_bytes;
        set_title_gpu_batch_drain([](void* p){finish_draw_batch(static_cast<Context*>(p));},self);
        // Reference 1401fdbc0 submits up to 512 draws per batch; a concurrent CPU observer still triggers prompt submission via requested.
        constexpr UINT max_batch_draws=512;
        if(batch.draws>=max_batch_draws || batch.input_bytes>=batch_input_limit || batch.requested.load()){++TMPFIN[batch.draws>=max_batch_draws ? 5:batch.input_bytes>=batch_input_limit ? 6:7];finish_draw_batch(self);}
        submitted=retired=measure ? timing_tick():0;
    } else {
        hr=self->command_list->Close();if(FAILED(hr)) return failed(hr,__LINE__);
        std::vector<TitleGpuResource*> submission_resources;submission_resources.reserve(uses.size());
        for(auto& entry:uses)submission_resources.push_back(entry.gpu);
        GraphicsSubmission retained;
        hr=prepare_graphics_submission(self,submission_resources,self->submission_fence.Get(),retained);
        if(FAILED(hr))return failed(hr,__LINE__);
        asynchronous=hr==S_OK;
        if(asynchronous) {
            retained.resources=std::move(resource_heap);retained.samplers=std::move(sampler_heap);retained.root=root;retained.pipeline=compiled;
            retained.constant_windows=std::move(constant_windows);
        }
        ID3D12CommandList* lists[]{self->command_list.Get()};self->device->queue->ExecuteCommandLists(1,lists);
        const UINT64 value=++self->submission_value;
        hr=self->device->queue->Signal(self->submission_fence.Get(),value);
        Microsoft::WRL::Wrappers::Event completed;
        if(!asynchronous && SUCCEEDED(hr)) {
            completed.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
            if(!completed.IsValid()) hr=HRESULT_FROM_WIN32(GetLastError());
            else hr=self->submission_fence->SetEventOnCompletion(value,completed.Get());
        }
        submitted=measure ? timing_tick():0;
        if(!asynchronous && SUCCEEDED(hr) && WaitForSingleObject(completed.Get(),5000)!=WAIT_OBJECT_0) hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        // Keep descriptors/PSO alive on every in-flight failure path.
        if(FAILED(hr)) default_trap("graphics submission retirement",14);
        retired=measure ? timing_tick() : 0;
        if(asynchronous) {
            publish_graphics_submission(self,std::move(retained),value);
        } else for(auto& entry:uses) {hr=complete_title_gpu_resource(*entry.gpu,self->submission_fence.Get(),value);if(FAILED(hr))return failed(hr,__LINE__);}
    }
    if(!batched)set_title_gpu_batch_drain(nullptr,nullptr);
    if(probe_output) {
        finish_draw_batch(self);
        Microsoft::WRL::Wrappers::Event completed(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        hr=completed.IsValid() ? self->submission_fence->SetEventOnCompletion(self->submission_value,completed.Get()) : HRESULT_FROM_WIN32(GetLastError());
        if(FAILED(hr) || WaitForSingleObject(completed.Get(),5000)!=WAIT_OBJECT_0)default_trap("draw probe retirement",14);
        void* result=nullptr;const D3D12_RANGE read{0,sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)+sizeof(UINT64)},unchanged{};
        hr=probe_output->Map(0,&read,&result);
        if(SUCCEEDED(hr)) {
            D3D12_QUERY_DATA_PIPELINE_STATISTICS stats{};UINT64 samples_passed=0;
            std::memcpy(&stats,result,sizeof stats);std::memcpy(&samples_passed,static_cast<BYTE*>(result)+sizeof stats,8);
            probe_output->Unmap(0,&unchanged);
            std::fprintf(stderr,"xone-era: draw probe count=%u instances=%u vs=%llu clip_in=%llu clip_out=%llu ps=%llu passed_samples=%llu depth_func=%u depth_write=%u stencil=%u reference=%u\n",
                count,instances,stats.VSInvocations,stats.CInvocations,stats.CPrimitives,stats.PSInvocations,samples_passed,
                UINT(ds_depth_func),UINT(ds_depth_write_mask),UINT(ds_stencil_enable),self->stencil_reference);
        } else std::fprintf(stderr,"xone-era: draw probe read failed 0x%08lX\n",hr);
    }
    if(graphics_diagnostics.load()) if(auto* view=self->shader_resources[4][0];view && view->resource->vtable==texture_vtable().data()) {
        auto* texture=static_cast<Texture*>(view->resource);static std::atomic<UINT> observations{0};
        if(texture->desc.standard.Width>=1280 && texture->desc.standard.Format==DXGI_FORMAT_R8G8B8A8_UNORM && observations.fetch_add(1)<6) {
            const auto src_blend=self->blend_state ? self->blend_state->host.RenderTarget[0].SrcBlend : D3D12_BLEND_ONE;
            const auto dst_blend=self->blend_state ? self->blend_state->host.RenderTarget[0].DestBlend : D3D12_BLEND_ZERO;
            std::fprintf(stderr,"xone-era: RGBA draw pixels target=%p depth=%u func=%u blend=%u src=%u dst=%u count=%u\n",self->render_targets[0],UINT(ds_depth_enable),UINT(ds_depth_func),UINT(blend0_enable),UINT(src_blend),UINT(dst_blend),count);
            diagnose_presented_pixels(texture,self->completed_draws+1,"RGBA source");
            if(self->render_targets[0])diagnose_presented_pixels(static_cast<Texture*>(self->render_targets[0]->resource),self->completed_draws+1,"RGBA output");
        }
    }
    if(measure) {
        auto& t=self->device->timing;
        t.refresh+=started-timing.start;t.prepare+=prepared-started;t.pipeline+=pipeline_ready-prepared;t.bindings+=bound-pipeline_ready;
        t.record+=submitted-bound;t.wait+=retired-submitted;t.canonical+=timing_tick()-retired;
    }
    if(timed) std::fprintf(stderr,"xone-era: timing draw=%llu prepare=%.3f pipeline=%.3f bindings=%.3f record_wait=%.3f canonical=%.3f total=%.3f ms pipeline_cached=%u pipeline_entries=%zu async_retirement=%u pending=%zu\n",
        self->completed_draws,timing_ms(prepared-started),timing_ms(pipeline_ready-prepared),timing_ms(bound-pipeline_ready),
        timing_ms(retired-bound),timing_ms(timing_tick()-retired),timing_ms(timing_tick()-started),UINT(pipeline_cached),self->device->graphics_pipelines.size(),UINT(asynchronous),self->device->submissions.size());
    static std::atomic<UINT> replay_observations{0};
    if (graphics_diagnostics.load() && (self->completed_draws<8 || (self->replaying && replay_observations.fetch_add(1)<8))) {
        if(self->shaders[0]) for (const UINT i:self->shaders[0]->precomputed_tables[1].slots) {
            const auto* view=self->shader_resources[4][i];
            if (view && view->resource->vtable==texture_vtable().data()) {
                auto* texture=static_cast<Texture*>(view->resource);
                std::fprintf(stderr,"xone-era: draw PS SRV %u format=%u resource_format=%u %ux%u\n",i,view->srv_desc.Format,
                    texture->desc.standard.Format,texture->desc.standard.Width,texture->desc.standard.Height);
                diagnose_presented_pixels(texture,self->completed_draws+1,"draw sampled");
            }
        }
        if(self->render_targets[0]) diagnose_presented_pixels(static_cast<Texture*>(self->render_targets[0]->resource),self->completed_draws+1,"draw target");
    }
    ++self->completed_draws;
    if((stop_on_missing_service() || self->device->legacy) && self->completed_draws<=2)
        std::fprintf(stderr,"xone-era: native %s draw %llu %s, %u %s, original VS/PS\n",indirect ? (indexed ? "indexed indirect":"indirect") : indexed ? "indexed" : "non-indexed",
            self->completed_draws,asynchronous ? "submitted":"completed",indirect ? argument_offset:count,indirect ? "argument byte offset" : indexed ? "indices" : "vertices");
    return S_OK;
}
HRESULT execute_compute(Context* self,UINT x,UINT y,UINT z,Buffer* indirect=nullptr,UINT argument_offset=0) {
    if(indirect){const auto hr=validate_indirect(self,indirect,argument_offset,12);if(FAILED(hr))return hr;}
    const auto unsupported=[](UINT line) {
        std::fprintf(stderr,"xone-era: compute unsupported at era_d3d11x.cpp:%u\n",line);
        return DXGI_ERROR_UNSUPPORTED;
    };
    if(!self->deferred && !graphics_worker(self->device)) {
        if(self->device->suspended)return DXGI_ERROR_INVALID_CALL;
        if(x>65535 || y>65535 || z>65535)return E_INVALIDARG;
        const auto refreshed=refresh_compute_shader(self);if(FAILED(refreshed))return refreshed;
        return queue_immediate(self,indirect,ImmediateDispatch{x,y,z,argument_offset},false);
    }
    std::unique_lock submission(self->device->list_execution,std::defer_lock);
    if(!self->deferred)submission.lock();
    if(!self->deferred)retire_graphics_submissions(self->device,true,graphics_submission_depth-1);
    if(!self->deferred)reuse_graphics_commands(self);
    OperationTiming timing(frame_timing() && !self->deferred ? &self->device->timing.compute:nullptr);
    if(!self->deferred && self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    if(x>65535 || y>65535 || z>65535) return E_INVALIDARG;
    const auto refreshed=refresh_compute_shader(self);if(FAILED(refreshed))return refreshed;
    auto* shader=self->compute_shader;
    if(self->deferred) {
        for(auto* buffer:self->constants[3]) {
            const auto version=self->buffer_versions.find(buffer);
            if(version!=self->buffer_versions.end() && version->second.mapped) return DXGI_ERROR_INVALID_CALL;
        }
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::dispatch;
        command->state=capture_draw_state(self);command->count=x;command->first=y;command->base=INT(z);
        const auto recorded=record_indirect(self,*command,indirect,argument_offset);if(FAILED(recorded))return TMPFAIL(recorded);
        self->recording.push_back(std::move(command));return S_OK;
    }
    const bool timed=frame_timing();const auto started=timed ? timing_tick():0;
    const auto cached=self->device->compute_pipelines.find(shader->code);
    const bool pipeline_cached=cached!=self->device->compute_pipelines.end();
    HRESULT hr=S_OK;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    std::array<UINT,4> counts{};
    if(pipeline_cached){root=cached->second.root;pipeline=cached->second.pipeline;counts=cached->second.counts;}
    else {
        ValidatedShader validated;
        hr=validated.load(shader->code.data(),shader->code.size(),5);
        if(SUCCEEDED(hr))hr=validate_native_compute(self->device,validated,&root,&pipeline,&counts);
    }
    if(FAILED(hr)) return TMPFAIL(hr);
    if(counts[0]>self->shader_resources[5].size() || counts[1]>self->compute_uavs.size() ||
        counts[2]>self->constants[3].size() || counts[3]>self->compute_samplers.size()) return unsupported(__LINE__);
    // Reference 1402067e0: keep a successful compute pipeline in the device, independent of guest shader lifetime.
    if(!pipeline_cached)self->device->compute_pipelines.emplace(shader->code,Device::ComputePipeline{root,pipeline,counts});
    if(timed){static std::atomic<UINT> observations{0};if(observations.fetch_add(1)<16)
        std::fprintf(stderr,"xone-era: timing compute_pipeline cached=%u entries=%zu total=%.3f ms\n",UINT(pipeline_cached),self->device->compute_pipelines.size(),timing_ms(timing_tick()-started));}
    struct Use {TitleGpuResource* gpu;bool texture;D3D12_RESOURCE_STATES state;UINT first_mip;bool writable;};
    std::vector<Use> uses;
    const auto use=[&](TitleGpuResource& gpu,bool texture,D3D12_RESOURCE_STATES state,UINT first_mip=0) {
        for(auto& entry:uses) if(entry.gpu==&gpu || (gpu.representation && entry.gpu->representation==gpu.representation)) {
            if(entry.gpu!=&gpu && (((entry.state|state)&D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
                entry.gpu->clear.depth!=gpu.clear.depth || entry.gpu->clear.stencil!=gpu.clear.stencil ||
                entry.gpu->clear.known!=gpu.clear.known || entry.gpu->clear.bypass_htile!=gpu.clear.bypass_htile))return false;
            if((entry.state|state)&D3D12_RESOURCE_STATE_UNORDERED_ACCESS && entry.state!=state) {
                if(!texture || (entry.state!=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE && entry.state!=D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
                    (state!=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE && state!=D3D12_RESOURCE_STATE_UNORDERED_ACCESS))return false;
                entry.writable=true;
                entry.state=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                entry.first_mip=0;return true;
            }
            entry.state|=state;entry.first_mip=(std::min)(entry.first_mip,first_mip);return true;
        }
        uses.push_back({&gpu,texture,state,first_mip,bool(state&D3D12_RESOURCE_STATE_UNORDERED_ACCESS)});return true;
    };
    if(indirect && !use(indirect->gpu,false,D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))return DXGI_ERROR_INVALID_CALL;
    ID3D12CommandSignature* signature=nullptr;
    if(indirect){hr=indirect_signature(self->device,2,&signature);if(FAILED(hr))return TMPFAIL(hr);}
    const UINT resources=counts[0]+counts[1]+counts[2];
    VisibleHeap resource_heap;
    std::shared_ptr<const SamplerTable> sampler_heap;
    std::vector<ConstantWindow> constant_windows;
    if(resources) hr=acquire_visible_heap(self->device->d3d12,self->device->visible_heaps,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,resources,resource_heap);
    if(SUCCEEDED(hr) && counts[3])hr=acquire_sampler_table(self->device,{self->compute_samplers.data(),counts[3]},sampler_heap);
    if(FAILED(hr)) return TMPFAIL(hr);
    const UINT resource_stride=resource_heap.step;
    DescriptorCopies resource_copies{self->device->d3d12,resource_stride};
    UINT offset=0;
    for(UINT kind=0;kind<3;++kind) for(UINT i=0;i<counts[kind];++i,++offset) {
        auto destination=resource_heap.cpu();destination.ptr+=SIZE_T(offset)*resource_stride;
        if(kind==2) {
            auto* buffer=self->constants[3][i];
            if(!buffer){const D3D12_CONSTANT_BUFFER_VIEW_DESC none{};self->device->d3d12->CreateConstantBufferView(&none,destination);continue;} // Reads zero.
            const auto copied=constant_windows.size();D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
            hr=constant_view(self,3,i,desc,constant_windows);if(FAILED(hr))return TMPFAIL(hr);
            if(copied==constant_windows.size() && desc.BufferLocation && !use(buffer->gpu,false,D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER))return unsupported(__LINE__);
            self->device->d3d12->CreateConstantBufferView(&desc,destination);
        } else {
            auto* view=kind ? self->compute_uavs[i] : self->shader_resources[5][i];
            if(!view) {
                const D3D11_SHADER_INPUT_BIND_DESC* declared=nullptr;
                for(const auto& binding:shader->bindings) {
                    const bool is_uav=binding.Type!=D3D_SIT_TBUFFER && binding.Type!=D3D_SIT_TEXTURE && binding.Type!=D3D_SIT_STRUCTURED && binding.Type!=D3D_SIT_BYTEADDRESS;
                    if(binding.Type!=D3D_SIT_CBUFFER && binding.Type!=D3D_SIT_SAMPLER && is_uav==(kind==1) &&
                        i>=binding.BindPoint && i-binding.BindPoint<binding.BindCount) declared=&binding;
                }
                if(!queue_null_view(self->device,declared,kind==1,destination,resource_copies)) return unsupported(__LINE__);
                continue;
            }
            if(!view->resource || !view->heap) return unsupported(__LINE__);
            const auto state=kind ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if(view->resource->vtable==texture_vtable().data()) {
                auto* texture=view->metadata_texture ? view->metadata_texture : static_cast<Texture*>(view->resource);
                UINT first=0;if(!kind){hr=prepare_srv_residency(self,*view,first);if(FAILED(hr))return TMPFAIL(hr);}
                if(!use(texture->gpu,true,state,first)) return unsupported(__LINE__);
            } else if(view->resource->vtable==buffer_vtable().data()) {
                if(!use(static_cast<Buffer*>(view->resource)->gpu,false,state)) return unsupported(__LINE__);
            } else return unsupported(__LINE__);
            if(kind && view->counter_buffer && !use(view->counter_buffer->gpu,false,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) return unsupported(__LINE__);
            resource_copies.copy(destination,view->host);
        }
    }
    resource_copies.flush();
    if(!self->submission_fence) hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&self->submission_fence));
    if(SUCCEEDED(hr) && !self->command_allocator) hr=self->device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&self->command_allocator));
    if(SUCCEEDED(hr)) {
        if(!self->command_list) hr=self->device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,self->command_allocator.Get(),pipeline.Get(),IID_PPV_ARGS(&self->command_list));
        else {hr=self->command_allocator->Reset();if(SUCCEEDED(hr)) hr=self->command_list->Reset(self->command_allocator.Get(),pipeline.Get());}
    }
    if(FAILED(hr)) return TMPFAIL(hr);
    // Unsupported writeback batches retire synchronously and can reuse their existing uploads.
    const bool queued=std::all_of(uses.begin(),uses.end(),[](const auto& entry) {return !entry.writable || (entry.texture && entry.gpu->composite);});
    for(auto& entry:uses) {
        const bool read_only=!entry.writable;
        hr=entry.texture ? begin_title_gpu_texture(*entry.gpu,self->command_list.Get(),entry.state,false,nullptr,read_only,queued || read_only ? self->device->queue:nullptr,entry.first_mip) : begin_title_gpu_buffer(*entry.gpu,self->command_list.Get(),entry.state,read_only,queued || read_only ? self->device->queue:nullptr);
        if(FAILED(hr)) return TMPFAIL(hr);
        if(!entry.texture && graphics_frame_capture_requested.load(std::memory_order_relaxed))capture_frame_buffer_input(self,*entry.gpu);
    }
    // Reference 1401f89d0 -> 1401bdea0 applies UAV states after SRVs, to the view's mip/slices only.
    for(UINT i=0;i<counts[1];++i)if(auto* view=self->compute_uavs[i];view && view->resource->vtable==texture_vtable().data()) {
        auto* texture=static_cast<Texture*>(view->resource);
        const bool array=view->desc.ViewDimension==D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
        const UINT first=array ? view->desc.Texture2DArray.FirstArraySlice:0;
        const UINT slices=array ? view->desc.Texture2DArray.ArraySize:1;
        const UINT mips=texture->volume ? texture->volume_desc.standard.MipLevels:texture->desc.standard.MipLevels;
        for(UINT slice=first;slice<first+slices;++slice) {
            hr=transition_title_gpu_texture_subresource(texture->gpu,self->command_list.Get(),slice*mips+view->desc.Texture2D.MipSlice,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if(FAILED(hr))return TMPFAIL(hr);
        }
    }
    self->command_list->SetPipelineState(pipeline.Get());
    self->command_list->SetComputeRootSignature(root.Get());
    ID3D12DescriptorHeap* heaps[2]{};UINT heap_count=0;
    if(resource_heap) heaps[heap_count++]=resource_heap.Get();if(sampler_heap) heaps[heap_count++]=sampler_heap->heap.Get();
    if(heap_count) self->command_list->SetDescriptorHeaps(heap_count,heaps);
    UINT parameter=0;offset=0;
    for(UINT kind=0;kind<4;++kind) if(counts[kind]) {
        auto handle=kind==3 ? sampler_heap->heap.gpu() : resource_heap.gpu();
        if(kind!=3) {handle.ptr+=UINT64(offset)*resource_stride;offset+=counts[kind];}
        self->command_list->SetComputeRootDescriptorTable(parameter++,handle);
    }
    if(indirect)self->command_list->ExecuteIndirect(signature,1,indirect->gpu.resource,indirect->gpu.offset+argument_offset,nullptr,0);
    else self->command_list->Dispatch(x,y,z);
    for(auto& entry:uses) {
        hr=entry.texture ? end_title_gpu_texture(*entry.gpu,self->command_list.Get()) : end_title_gpu_buffer(*entry.gpu,self->command_list.Get());
        if(FAILED(hr)) return TMPFAIL(hr);
    }
    hr=self->command_list->Close();if(FAILED(hr)) return TMPFAIL(hr);
    std::vector<TitleGpuResource*> submission_resources;submission_resources.reserve(uses.size());
    for(auto& entry:uses)submission_resources.push_back(entry.gpu);
    GraphicsSubmission retained;
    hr=prepare_graphics_submission(self,submission_resources,self->submission_fence.Get(),retained);if(FAILED(hr))return TMPFAIL(hr);
    const bool asynchronous=hr==S_OK;
    if(asynchronous) {retained.resources=std::move(resource_heap);retained.samplers=std::move(sampler_heap);retained.root=root;retained.pipeline=pipeline;
        retained.constant_windows=std::move(constant_windows);}
    ID3D12CommandList* lists[]{self->command_list.Get()};self->device->queue->ExecuteCommandLists(1,lists);
    const UINT64 value=++self->submission_value;
    hr=self->device->queue->Signal(self->submission_fence.Get(),value);
    Microsoft::WRL::Wrappers::Event completed;
    if(!asynchronous && SUCCEEDED(hr)) {
        completed.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if(!completed.IsValid()) hr=HRESULT_FROM_WIN32(GetLastError());
        else hr=self->submission_fence->SetEventOnCompletion(value,completed.Get());
    }
    if(!asynchronous && SUCCEEDED(hr) && WaitForSingleObject(completed.Get(),5000)!=WAIT_OBJECT_0) hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if(FAILED(hr)) default_trap("compute submission retirement",41);
    if(asynchronous)publish_graphics_submission(self,std::move(retained),value);
    else for(auto& entry:uses) {hr=complete_title_gpu_resource(*entry.gpu,self->submission_fence.Get(),value);if(FAILED(hr))return TMPFAIL(hr);}
    if(graphics_diagnostics.load()) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<8) {
            if(indirect)std::fprintf(stderr,"xone-era: native compute indirect dispatch at byte offset %u %s at fence %llu\n",argument_offset,asynchronous ? "submitted":"completed",value);
            else std::fprintf(stderr,"xone-era: native compute dispatch %u,%u,%u %s at fence %llu\n",x,y,z,asynchronous ? "submitted":"completed",value);
            for(UINT i=0;i<counts[1];++i) if(self->compute_uavs[i]->resource->vtable==texture_vtable().data())
                diagnose_presented_pixels(static_cast<Texture*>(self->compute_uavs[i]->resource),1,"compute target");
        }
    }
    return S_OK;
}
void STDMETHODCALLTYPE context_dispatch(Context* self,UINT x,UINT y,UINT z) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_compute(self,x,y,z);} catch(const std::bad_alloc&) {}
    if(FAILED(hr)) {std::fprintf(stderr,"xone-era: compute dispatch refused 0x%08lX\n",hr);default_trap("compute dispatch submission",41);}
}
template<bool Indexed> void STDMETHODCALLTYPE context_draw_indirect(Context* self,Buffer* buffer,UINT offset) {
    HRESULT hr=E_INVALIDARG;
    try {if(buffer)hr=execute_draw(self,0,0,0,Indexed,1,0,buffer,offset);}catch(const std::bad_alloc&){hr=E_OUTOFMEMORY;}
    if(FAILED(hr)){std::fprintf(stderr,"xone-era: indirect draw refused 0x%08lX\n",hr);(void)trap_slot<kind_context,Indexed ? 39:40>(self,reinterpret_cast<std::uintptr_t>(buffer),offset);}
}
void STDMETHODCALLTYPE context_dispatch_indirect(Context* self,Buffer* buffer,UINT offset) {
    HRESULT hr=E_INVALIDARG;
    try {if(buffer)hr=execute_compute(self,0,0,0,buffer,offset);}catch(const std::bad_alloc&){hr=E_OUTOFMEMORY;}
    if(FAILED(hr)){std::fprintf(stderr,"xone-era: indirect dispatch refused 0x%08lX\n",hr);(void)trap_slot<kind_context,42>(self,reinterpret_cast<std::uintptr_t>(buffer),offset);}
}
void STDMETHODCALLTYPE context_draw_indexed(Context* self,UINT64 packed,INT base) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_draw(self,UINT(packed>>32),UINT(packed),base,true);} catch(const std::bad_alloc&) {}
    if(FAILED(hr)) {std::fprintf(stderr,"xone-era: indexed draw failed 0x%08lX\n",hr);(void)trap_slot<kind_context,14>(self,packed,base);}
}
// Reference 1401fee40 / 140220990: index start/count, base vertex/first instance, then instance count.
void STDMETHODCALLTYPE legacy_context_draw_indexed_instanced(Context* self,UINT64 indices,UINT64 bases,UINT instances) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_draw(self,UINT(indices>>32),UINT(indices),INT(UINT(bases)),true,instances,UINT(bases>>32));}catch(const std::bad_alloc&) {}
    if(FAILED(hr)){std::fprintf(stderr,"xone-era: indexed instanced draw refused 0x%08lX\n",hr);(void)trap_slot<kind_context,21>(self,indices,bases,instances);}
}
// Reference 1401fece0 / 140220960: vertex count, vertex/instance starts, then instance count.
void STDMETHODCALLTYPE legacy_context_draw_instanced(Context* self,UINT count,UINT64 starts,UINT instances) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_draw(self,count,UINT(starts),0,false,instances,UINT(starts>>32));}catch(const std::bad_alloc&) {}
    if(FAILED(hr)){std::fprintf(stderr,"xone-era: instanced draw refused 0x%08lX\n",hr);(void)trap_slot<kind_context,22>(self,count,starts,instances);}
}
void STDMETHODCALLTYPE legacy_context_draw(Context* self,UINT count,UINT first) {
    if (graphics_diagnostics.load()) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<32) std::fprintf(stderr,"xone-era: draw dispatch caller=%p context=%p target=%p PS0=%p thread=%lu\n",_ReturnAddress(),self,
            self->render_targets[0] ? self->render_targets[0]->resource : nullptr,
            self->shader_resources[4][0] ? self->shader_resources[4][0]->resource : nullptr,GetCurrentThreadId());
    }
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_draw(self,count,first,0,false);} catch(const std::bad_alloc&) {}
    if(FAILED(hr)) {
        std::fprintf(stderr,"xone-era: non-indexed draw caller=%p refused 0x%08lX\n",_ReturnAddress(),hr);
        if(self->input_layout) for(const auto& e:self->input_layout->elements) {
            const auto* buffer=self->vertex_buffers[e.InputSlot];
            std::fprintf(stderr,"xone-era: Draw input %s%u format %u slot %u element_offset %u stride %u buffer_offset %u bytes %u\n",e.SemanticName,e.SemanticIndex,
                e.Format,e.InputSlot,e.AlignedByteOffset,self->vertex_strides[e.InputSlot],self->vertex_offsets[e.InputSlot],buffer ? buffer->desc.standard.ByteWidth : 0);
        }
        (void)trap_slot<kind_context,14>(self,count,first);
    }
}
HRESULT STDMETHODCALLTYPE context_suspend(Context* self,UINT flags);
HRESULT STDMETHODCALLTYPE context_resume(Context* self);
const std::array<const void*, vtable_slots>& context_vtable() {
    static const auto table = [] {
        auto t = traps<kind_context>();
        t[0] = reinterpret_cast<const void*>(&context_query);
        t[1] = reinterpret_cast<const void*>(&context_add_ref);
        t[2] = reinterpret_cast<const void*>(&context_release);
        t[3] = reinterpret_cast<const void*>(&context_get_device);
        t[34] = reinterpret_cast<const void*>(&context_set_render_targets);
        t[16] = reinterpret_cast<const void*>(&context_map_modern);
        t[17] = reinterpret_cast<const void*>(&context_unmap_modern);
        t[45] = reinterpret_cast<const void*>(&context_set_viewports);
        t[96] = reinterpret_cast<const void*>(&context_get_viewports);
        t[51] = reinterpret_cast<const void*>(&context_clear_rtv);
        t[54] = reinterpret_cast<const void*>(&context_clear_depth);
        t[44] = reinterpret_cast<const void*>(&context_set_raster);
        t[37] = reinterpret_cast<const void*>(&context_set_depth_state);
        t[36] = reinterpret_cast<const void*>(&context_set_blend);
        t[12] = reinterpret_cast<const void*>(&context_pixel_samplers);
        t[10] = reinterpret_cast<const void*>(&context_pixel_resources);
        t[9] = reinterpret_cast<const void*>(&context_constants<1,9>);
        t[18] = reinterpret_cast<const void*>(&context_constants<0,18>);
        t[11] = reinterpret_cast<const void*>(&context_shader<0,11>);
        t[13] = reinterpret_cast<const void*>(&context_shader<1,13>);
        t[25] = reinterpret_cast<const void*>(&context_shader<2,25>);
        t[19] = reinterpret_cast<const void*>(&context_input_layout);
        t[20] = reinterpret_cast<const void*>(&context_vertices);
        t[21] = reinterpret_cast<const void*>(&context_indices);
        t[14] = reinterpret_cast<const void*>(&context_draw_indexed);
        t[201] = reinterpret_cast<const void*>(&context_suspend);
        t[202] = reinterpret_cast<const void*>(&context_resume);
        return t;
    }();
    return table;
}
UINT STDMETHODCALLTYPE context_get_type(Context* self) { return self->deferred ? 1 : 0; }
UINT STDMETHODCALLTYPE context_get_flags(Context* self) { return self->creation_flags; }
void STDMETHODCALLTYPE context_automatic_gpu_flush(Context* self, BOOL enabled) { self->automatic_gpu_flush = enabled != FALSE; }
template<class T, std::size_t Offset> T context_state(Context* self) {
    static_assert(Offset >= 32 && Offset + sizeof(T) <= 0x3d0);
    T value;
    std::memcpy(&value, self->inline_state.data() + Offset - 32, sizeof value);
    return value;
}
template<class T, std::size_t Offset> void context_state(Context* self, T value) {
    static_assert(Offset >= 32 && Offset + sizeof(T) <= 0x3d0);
    std::memcpy(self->inline_state.data() + Offset - 32, &value, sizeof value);
}
template<unsigned Slot, std::size_t Offset, UINT32 DirtyMask, UINT64 StageMask>
void STDMETHODCALLTYPE context_unbind_shader_stage(Context* self, void* shader) {
    if (shader) default_trap("shader translation", Slot);
    // Native 6.2.11295 unbinding updates the public shader data/dirty
    // state. A non-null program needs a translated shader, never a dummy shader.
    if constexpr(Slot!=110)if(self->device->legacy && (self->inline_state[0x370]&2))return;
    if (context_state<UINT64, Offset>(self)) {
        context_state<UINT64, Offset>(self, 0);
        context_state<UINT32, 0x168>(self, context_state<UINT32, 0x168>(self) | DirtyMask);
    }
    context_state<UINT64, 0x218>(self, context_state<UINT64, 0x218>(self) | StageMask);
}
void STDMETHODCALLTYPE context_geometry_shader(Context* self, Shader* shader) {
    if(!shader) {
        context_unbind_shader_stage<24, 0x1d0, 0x2800, 8>(self, nullptr);
        context_unbind_shader_stage<24, 0x1d8, 0x3000, 8>(self, nullptr);
    }
    context_shader<2,24>(self,shader);
}
void STDMETHODCALLTYPE context_clear_state(Context* self) {
    // 11295 18000d060 preserves the public input-layout cache at +0x178.
    clear_context_bindings(self,self->device->legacy);
    self->viewports={}; self->viewport_count=0;
    self->scissors={};self->scissor_count=0;self->deferred_set.set();
    self->vertex_strides={}; self->vertex_offsets={};
    self->index_format=DXGI_FORMAT_UNKNOWN; self->index_offset=0;
    self->stencil_reference=0; self->sample_mask=UINT_MAX; self->blend_factor={1,1,1,1};
    // 11295 18000d060 preserves unrelated public bits and dispatch storage.
    UINT dirty=context_state<UINT,0x168>(self)|0x28030;
    const auto vertex=context_state<UINT64,0x180>(self);
    if (vertex && vertex!=0x3a8 && vertex!=0x398) { context_state<UINT64,0x180>(self,0); dirty|=0x2080; }
    const auto pixel=context_state<UINT64,0x188>(self);
    if (pixel && pixel!=0x400 && pixel!=0x3f0) { context_state<UINT64,0x188>(self,0); dirty|=0x100; }
    if (context_state<UINT,0x1e4>(self)) { context_state<UINT,0x1e4>(self,0); dirty|=0x100; }
    context_state<UINT,0x168>(self,dirty);
    context_unbind_shader_stage<110,0x1c0,0x2200,2>(self,nullptr);
    context_unbind_shader_stage<110,0x1c8,0x2400,4>(self,nullptr);
    context_unbind_shader_stage<110,0x1d0,0x2800,8>(self,nullptr);
    context_unbind_shader_stage<110,0x1d8,0x3000,8>(self,nullptr);
    auto predicate_flags=context_state<UINT8,0x1f8>(self);
    if (!(predicate_flags&1) && context_state<UINT64,0x1f0>(self)) ++predicate_flags;
    context_state<UINT8,0x1f8>(self,predicate_flags); context_state<UINT64,0x1f0>(self,0);
    context_state<UINT64,0x218>(self,context_state<UINT64,0x218>(self)|0x4c000020ull);
}
HRESULT STDMETHODCALLTYPE command_list_query(CommandList* self,REFIID iid,void** out) {
    return query(self,iid,out,{iid_unknown,iid_graphics_unknown,iid_device_child,__uuidof(ID3D11CommandList)});
}
ULONG STDMETHODCALLTYPE command_list_add_ref(CommandList* self) { return add_ref(self); }
ULONG STDMETHODCALLTYPE command_list_release(CommandList* self) {
    OperationTiming timing(frame_timing() ? &list_release_ticks:nullptr);
    const ULONG left=InterlockedDecrement(counter(self));
    if(!left) {
        auto* device=self->device;
        delete self; // Retire retained resources before releasing device storage.
        release_device(device);
    }
    return left;
}
void STDMETHODCALLTYPE command_list_get_device(CommandList* self,void** out) {
    if(out) {add_ref(self->device);*out=self->device;}
}
UINT STDMETHODCALLTYPE command_list_get_flags(CommandList* self) { return self->context_flags; }
const std::array<const void*,vtable_slots>& command_list_vtable() {
    static const auto table=[] {
        auto t=traps<kind_command_list>();
        t[0]=reinterpret_cast<const void*>(&command_list_query);
        t[1]=reinterpret_cast<const void*>(&command_list_add_ref);
        t[2]=reinterpret_cast<const void*>(&command_list_release);
        t[3]=reinterpret_cast<const void*>(&command_list_get_device);
        t[8]=reinterpret_cast<const void*>(&command_list_get_flags); // 11295 18004aef0.
        return t;
    }();
    return table;
}
HRESULT STDMETHODCALLTYPE context_finish_list(Context* self,BOOL,void** out) {
    if(!self->deferred) return E_NOTIMPL; // 11295 immediate slot 114, 180001580; output is untouched.
    if(out) *out=nullptr;
    if(FAILED(self->recording_error)) return self->recording_error;
    for(const auto& [buffer,version]:self->buffer_versions) if(version.mapped) return DXGI_ERROR_INVALID_CALL;
    auto list=std::unique_ptr<CommandList>(new(std::nothrow) CommandList);
    if(!list) return E_OUTOFMEMORY;
    list->vtable=command_list_vtable().data();list->flags=1;list->refcount=0;
    list->device=self->device;list->context_flags=self->creation_flags;
    list->commands.swap(self->recording);
    list->references.swap(self->recorded_references);
    self->buffer_versions.clear(); // Lists/snapshots retain every renamed version they consume.
    // 11295 18004acb0 ignores RestoreDeferredContextState; 180046940 starts fresh.
    context_clear_state(self);
    if(self->creation_flags&0x20000) { // Draw Bundles additionally discard the inline layout cache.
        clear_context_bindings(self);
        std::memset(self->inline_state.data()+0x168-32,0,0x88);
        context_state<UINT,0x168>(self,0x3fffc0|0x30000);
        context_state<UINT,0x198>(self,UINT_MAX);
    }
    if(graphics_diagnostics.load()) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<8) std::fprintf(stderr,"xone-era: FinishCommandList commands=%zu flags=0x%X\n",list->commands.size(),list->context_flags);
    }
    self->deferred_set.reset();
    if(out) {retain_device(self->device);*out=list.release();}
    return S_OK;
}
HRESULT execute_gpu_event(Context* self,UINT event);
HRESULT execute_cache_flush(Context* self,UINT flags);
HRESULT submit_global_gpu_barrier(Context* self,bool idle=false);
HRESULT execute_gpu_wait(Context* self,UINT flags=0);
HRESULT execute_write_value(Context* self,void* destination,UINT value,std::shared_ptr<void> owner={});
HRESULT execute_query_end(Context* self,Query* query);
HRESULT execute_update(const RecordedCommand& command) {
    auto* resource=reinterpret_cast<GraphicsObject*>(command.update_resource.Get());
    auto* device=resource->vtable==buffer_vtable().data() ? static_cast<Buffer*>(resource)->device : static_cast<Texture*>(resource)->device;
    if(!graphics_worker(device))return graphics_call(device,[&] {return execute_update(command);},false,GraphicsWait::update);
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto saved=std::make_shared<RecordedCommand>();saved->kind=RecordedCommand::update;saved->update_resource=command.update_resource;
        saved->update_subresource=command.update_subresource;saved->update_offset=command.update_offset;
        saved->update_row_pitch=command.update_row_pitch;saved->update_slice_pitch=command.update_slice_pitch;saved->update_bytes=command.update_bytes;
        const auto recorded=capture_frame_immediate(device->immediate,saved,[saved]{return execute_update(*saved);},false);
        if(recorded!=S_FALSE)return recorded;
    }
    const bool buffer=resource->vtable==buffer_vtable().data();
    auto& gpu=buffer ? static_cast<Buffer*>(resource)->gpu : static_cast<Texture*>(resource)->gpu;
    void* canonical=nullptr;
    HRESULT hr=map_title_gpu_resource(gpu,&canonical,true);
    if(FAILED(hr)) return hr;
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed))capture_frame_cpu_update(resource,command);
    if(buffer) std::memcpy(static_cast<std::uint8_t*>(canonical)+command.update_offset,command.update_bytes.data(),command.update_bytes.size());
    else {
        auto* texture=static_cast<Texture*>(resource);
        hr=texture->layout.copy(texture->layout.context.get(),true,const_cast<std::uint8_t*>(command.update_bytes.data()),canonical,
            command.update_subresource,command.update_row_pitch,command.update_slice_pitch,nullptr);
    }
    const HRESULT closed=unmap_title_gpu_resource(gpu);
    if(SUCCEEDED(closed) && graphics_frame_capture_requested.load(std::memory_order_relaxed))capture_frame_cpu_update_end();
    return FAILED(hr) ? hr : closed;
}
void STDMETHODCALLTYPE context_update(Context* self,GraphicsObject* resource,UINT subresource,const D3D11_BOX* input,
                                      const void* data,UINT row_pitch,UINT slice_pitch) {
    // 11295 18000b240 -> 180030f70: resource, subresource, optional box, data and pitches.
    // FAST_SEMANTICS returns without recording this API in the original implementation.
    if(self->creation_flags&0x80000) return;
    HRESULT hr=E_INVALIDARG;
    try {
        struct Prefix {const void* table;ULONG flags,refs;Device* device;} prefix{};
        SIZE_T read=0;
        if(!resource || !data || !ReadProcessMemory(GetCurrentProcess(),resource,&prefix,sizeof prefix,&read) || read!=sizeof prefix ||
            prefix.device!=self->device || (prefix.table!=buffer_vtable().data() && prefix.table!=texture_vtable().data())) throw hr;
        D3D11_BOX box{};
        if(input && (!ReadProcessMemory(GetCurrentProcess(),input,&box,sizeof box,&read) || read!=sizeof box)) throw hr;
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::update;
        command->update_subresource=subresource;
        UINT rows=1,depth=1;UINT64 row_bytes=0;
        if(prefix.table==buffer_vtable().data()) {
            const auto& desc=static_cast<Buffer*>(resource)->desc.standard;
            if(subresource || desc.Usage!=D3D11_USAGE_DEFAULT || (desc.BindFlags&D3D11_BIND_DEPTH_STENCIL)) throw hr;
            if(!input) box={0,0,0,desc.ByteWidth,1,1};
            if(box.left>=box.right || box.right>desc.ByteWidth || box.top || box.front || box.bottom!=1 || box.back!=1 ||
                ((desc.BindFlags&D3D11_BIND_CONSTANT_BUFFER) && (box.left || box.right!=desc.ByteWidth))) throw hr;
            command->update_offset=box.left;row_bytes=box.right-box.left;
            // Original buffer helper uses a nonzero row pitch as the copy length.
            if(row_pitch && row_pitch!=row_bytes) {hr=DXGI_ERROR_UNSUPPORTED;throw hr;}
        } else {
            auto* texture=static_cast<Texture*>(resource);const auto& desc=texture->desc.standard;
            if(desc.Usage!=D3D11_USAGE_DEFAULT || desc.SampleDesc.Count!=1 || (desc.BindFlags&D3D11_BIND_DEPTH_STENCIL) ||
                subresource>=UINT64(desc.MipLevels)*(texture->volume ? 1 : desc.ArraySize)) throw hr;
            const UINT mip=subresource%desc.MipLevels;
            const UINT width=(std::max)(1u,desc.Width>>mip),height=(std::max)(1u,desc.Height>>mip);
            depth=texture->volume ? (std::max)(1u,texture->volume_desc.standard.Depth>>mip) : 1;
            if(input && (box.left || box.top || box.front || box.right!=width || box.bottom!=height || box.back!=depth)) {
                hr=DXGI_ERROR_UNSUPPORTED;throw hr; // Partial tiled updates require a separately verified copy contract.
            }
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            self->device->d3d12->GetCopyableFootprints(&texture->layout.resource_desc,subresource,1,0,&footprint,&rows,&row_bytes,nullptr);
            if(!row_bytes || row_bytes>UINT_MAX || row_pitch<row_bytes || (depth>1 && slice_pitch<UINT64(row_pitch)*rows)) throw hr;
        }
        const UINT64 bytes=row_bytes*rows*depth;
        if(!bytes || bytes>SIZE_MAX || row_bytes*rows>UINT_MAX) throw hr;
        command->update_row_pitch=UINT(row_bytes);command->update_slice_pitch=UINT(row_bytes*rows);
        command->update_bytes.resize(SIZE_T(bytes));
        const UINT64 source_slice=depth>1 ? slice_pitch : 0;
        const UINT64 source_row=rows>1 ? row_pitch : 0;
        for(UINT z=0;z<depth;++z) for(UINT y=0;y<rows;++y) {
            const UINT64 offset=source_slice*z+source_row*y;
            if(offset>UINTPTR_MAX-reinterpret_cast<std::uintptr_t>(data) ||
                !ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(data)+offset),
                    command->update_bytes.data()+SIZE_T(z)*command->update_slice_pitch+SIZE_T(y)*command->update_row_pitch,SIZE_T(row_bytes),&read) || read!=row_bytes) throw hr;
        }
        command->update_resource=reinterpret_cast<IUnknown*>(resource);
        if(graphics_diagnostics.load()) {
            static std::atomic<UINT> observations{0};
            if(observations.fetch_add(1)<8) std::fprintf(stderr,"xone-era: UpdateSubresource deferred=%u buffer=%u subresource=%u offset=%u bytes=%llu row=%u slice=%u\n",
                self->deferred,prefix.table==buffer_vtable().data(),subresource,command->update_offset,UINT64(bytes),row_pitch,slice_pitch);
        }
        if(self->deferred) {self->recording.push_back(std::move(command));return;}
        hr=execute_update(*command);
        if(SUCCEEDED(hr)) return;
    } catch(HRESULT error) {hr=error;}
    catch(const std::bad_alloc&) {hr=E_OUTOFMEMORY;}
    if(self->deferred) self->recording_error=hr;
    std::fprintf(stderr,"xone-era: UpdateSubresource subresource=%u box=%p row=%u slice=%u failed 0x%08lX\n",subresource,input,row_pitch,slice_pitch,hr);
    default_trap("ID3D11DeviceContextX",48);
}
DXGI_FORMAT resource_format_family(DXGI_FORMAT format) {
    switch(format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_BC7_TYPELESS:case DXGI_FORMAT_BC7_UNORM_SRGB:return DXGI_FORMAT_BC7_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:case DXGI_FORMAT_R10G10B10A2_UINT:return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:case DXGI_FORMAT_R8_UINT:return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS:return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32_TYPELESS:case DXGI_FORMAT_R32_UINT:return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:return format;
    }
}
HRESULT reset_transfer_list(Context* self) {
    HRESULT hr=S_OK;
    if(!self->submission_fence)hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&self->submission_fence));
    if(SUCCEEDED(hr) && !self->command_allocator)hr=self->device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&self->command_allocator));
    if(FAILED(hr))return hr;
    if(!self->command_list)return self->device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,self->command_allocator.Get(),nullptr,IID_PPV_ARGS(&self->command_list));
    hr=self->command_allocator->Reset();if(SUCCEEDED(hr))hr=self->command_list->Reset(self->command_allocator.Get(),nullptr);
    return hr;
}
HRESULT submit_transfer_list(Context* self,HANDLE completed,UINT slot) {
    auto hr=self->command_list->Close();
    if(FAILED(hr))default_trap("resource transfer recording",slot);
    ID3D12CommandList* lists[]{self->command_list.Get()};self->device->queue->ExecuteCommandLists(1,lists);
    const UINT64 value=++self->submission_value;hr=self->device->queue->Signal(self->submission_fence.Get(),value);
    if(SUCCEEDED(hr))hr=self->submission_fence->SetEventOnCompletion(value,completed);
    if(SUCCEEDED(hr) && WaitForSingleObject(completed,5000)!=WAIT_OBJECT_0)hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if(FAILED(hr))default_trap("resource transfer retirement",slot);
    return hr;
}
HRESULT copy_resource(Context* self,GraphicsObject* destination,GraphicsObject* source,const ResourceCopyRegion* region=nullptr) {
    if(!self->deferred && !graphics_worker(self->device))return graphics_call(self->device,[=] {return copy_resource(self,destination,source,region);},false,GraphicsWait::copy);
    std::unique_lock submission(self->device->list_execution,std::defer_lock);
    if(!self->deferred)submission.lock();
    OperationTiming timing(frame_timing() && !self->deferred ? &self->device->timing.copy:nullptr);
    if(!self->deferred && self->device->suspended)return DXGI_ERROR_INVALID_CALL;
    const auto valid=[&](GraphicsObject* object) {
        struct Prefix {const void* table;UINT refs,flags;Device* device;} prefix{};SIZE_T read=0;
        return object && ReadProcessMemory(GetCurrentProcess(),object,&prefix,sizeof prefix,&read) && read==sizeof prefix &&
            prefix.device==self->device && (prefix.table==buffer_vtable().data() || prefix.table==texture_vtable().data());
    };
    if(!valid(destination) || !valid(source) || destination->vtable!=source->vtable)return E_INVALIDARG;
    const bool buffer=destination->vtable==buffer_vtable().data();
    if(buffer && static_cast<Buffer*>(destination)->borrowed)return DXGI_ERROR_UNSUPPORTED;
    if(self->deferred) {
        if(buffer)for(auto** object:{&destination,&source}) {
            if(const auto version=self->buffer_versions.find(static_cast<Buffer*>(*object));version!=self->buffer_versions.end()) {
                if(version->second.mapped)return DXGI_ERROR_INVALID_CALL;
                *object=reinterpret_cast<Buffer*>(version->second.version.Get());
            }
        }
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::copy_resource;
        command->update_resource=reinterpret_cast<IUnknown*>(destination);command->copy_source=reinterpret_cast<IUnknown*>(source);
        if(region){command->copy_region=*region;command->partial_copy=true;}
        self->recording.push_back(std::move(command));return S_OK;
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::copy_resource;
        command->update_resource=reinterpret_cast<IUnknown*>(destination);command->copy_source=reinterpret_cast<IUnknown*>(source);
        if(region){command->copy_region=*region;command->partial_copy=true;}
        const auto recorded=capture_frame_immediate(self,command,[self,command]{return copy_resource(self,reinterpret_cast<GraphicsObject*>(command->update_resource.Get()),
            reinterpret_cast<GraphicsObject*>(command->copy_source.Get()),command->partial_copy ? &command->copy_region:nullptr);},false);
        if(recorded!=S_FALSE)return recorded;
    }
    auto& target=buffer ? static_cast<Buffer*>(destination)->gpu : static_cast<Texture*>(destination)->gpu;
    auto& input=buffer ? static_cast<Buffer*>(source)->gpu : static_cast<Texture*>(source)->gpu;
    const UINT slot=region ? 46:47;
    if(!region && (destination==source || (!buffer && target.resource==input.resource)))return S_OK; // Reference 14055e870 skips identical texture storage.
    const bool same=&target==&input;
    UINT bytes=0,source_offset=0,destination_offset=0,planes=1,source_subresources=0,target_subresources=0;
    bool discard=!region;
    if(buffer) {
        const UINT source_bytes=static_cast<Buffer*>(source)->desc.standard.ByteWidth,target_bytes=static_cast<Buffer*>(destination)->desc.standard.ByteWidth;
        bytes=(std::min)(source_bytes,target_bytes);
        if(region) {
            source_offset=region->has_box ? region->box.left:0;
            const UINT right=region->has_box ? region->box.right:source_bytes;
            destination_offset=region->x;
            // Reference 14055ee10 uses only left/right/x for buffers; invalid ranges are unchanged no-ops.
            if(right<=source_offset || right>source_bytes || destination_offset>target_bytes || right-source_offset>target_bytes-destination_offset)return S_OK;
            bytes=right-source_offset;
            if(same && source_offset==destination_offset)return S_OK;
        }
    }
    if(!buffer) {
        const auto a=target.resource->GetDesc(),b=input.resource->GetDesc();
        if(a.SampleDesc.Count!=b.SampleDesc.Count || a.SampleDesc.Quality!=b.SampleDesc.Quality)return E_INVALIDARG;
        if(!region && (a.Dimension!=b.Dimension || a.Width!=b.Width || a.Height!=b.Height || a.DepthOrArraySize!=b.DepthOrArraySize || a.MipLevels!=b.MipLevels))return E_INVALIDARG;
        if(resource_format_family(a.Format)!=resource_format_family(b.Format))return DXGI_ERROR_UNSUPPORTED;
        if(region) {
            D3D12_FEATURE_DATA_FORMAT_INFO info{a.Format};
            const auto hr=self->device->d3d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO,&info,sizeof info);if(FAILED(hr))return hr;
            planes=info.PlaneCount;
            const bool depth=(a.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || (b.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
            if((depth || a.SampleDesc.Count>1) && (region->has_box || region->x || region->y || region->z))return DXGI_ERROR_UNSUPPORTED;
            target_subresources=UINT(a.MipLevels)*(a.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1:a.DepthOrArraySize);
            source_subresources=UINT(b.MipLevels)*(b.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1:b.DepthOrArraySize);
            if(region->destination_subresource>=target_subresources || region->source_subresource>=source_subresources)return S_OK;
            const auto extent=[](const D3D12_RESOURCE_DESC& desc,UINT subresource) {
                const UINT mip=subresource%desc.MipLevels;
                return std::array<UINT,3>{(std::max)(1u,UINT(desc.Width)>>mip),(std::max)(1u,desc.Height>>mip),
                    desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D ? (std::max)(1u,UINT(desc.DepthOrArraySize)>>mip):1};
            };
            const auto to=extent(a,region->destination_subresource),from=extent(b,region->source_subresource);
            const auto& box=region->box;
            const UINT starts[]{region->has_box ? box.left:0,region->has_box ? box.top:0,region->has_box ? box.front:0};
            const UINT ends[]{region->has_box ? box.right:from[0],region->has_box ? box.bottom:from[1],region->has_box ? box.back:from[2]};
            const UINT offsets[]{region->x,region->y,region->z};
            for(UINT i=0;i<3;++i)if(ends[i]<=starts[i] || ends[i]>from[i] || offsets[i]>to[i] || ends[i]-starts[i]>to[i]-offsets[i])return S_OK;
            if((depth || a.SampleDesc.Count>1) && to!=from)return DXGI_ERROR_UNSUPPORTED;
            if(a.Format==DXGI_FORMAT_BC7_TYPELESS || a.Format==DXGI_FORMAT_BC7_UNORM || a.Format==DXGI_FORMAT_BC7_UNORM_SRGB) {
                if(region->x%4 || region->y%4 || starts[0]%4 || starts[1]%4 ||
                    (ends[0]%4 && ends[0]!=from[0]) || (ends[1]%4 && ends[1]!=from[1]))return E_INVALIDARG;
            }
            if(same && region->source_subresource==region->destination_subresource) {
                if(starts[0]==region->x && starts[1]==region->y && starts[2]==region->z)return S_OK;
                return DXGI_ERROR_UNSUPPORTED; // Same-subresource texture movement needs a separately verified overlap contract.
            }
            discard=target_subresources==1 && !region->x && !region->y && !region->z &&
                ends[0]-starts[0]==to[0] && ends[1]-starts[1]==to[1] && ends[2]-starts[2]==to[2];
        }
    }
    bool overlap=false;
    HRESULT hr=S_OK;
    if(buffer)for(auto* gpu:{&target,&input})if(gpu->deferred_native){hr=realize_title_gpu_buffer(*gpu);if(FAILED(hr))return hr;}
    hr=title_gpu_resources_overlap(target,input,overlap);if(FAILED(hr))return hr;
    const bool split=!same && (overlap || target.resource==input.resource);
    Microsoft::WRL::ComPtr<ID3D12Resource> scratch;
    if((buffer && same) || split) {
        // Reference 14055d930 uses an intermediate GPU allocation for copies within the same buffer.
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const auto desc=buffer ? D3D12_RESOURCE_DESC{D3D12_RESOURCE_DIMENSION_BUFFER,0,bytes,1,1,1,DXGI_FORMAT_UNKNOWN,{1,0},D3D12_TEXTURE_LAYOUT_ROW_MAJOR,D3D12_RESOURCE_FLAG_NONE} : input.resource->GetDesc();
        hr=self->device->d3d12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&scratch));if(FAILED(hr))return hr;
    }
    if(graphics_diagnostics.load()) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<8)std::fprintf(stderr,"xone-era: %s buffer=%u alias_snapshot=%u\n",region ? "CopySubresourceRegion":"CopyResource",UINT(buffer),UINT(split));
    }
    Microsoft::WRL::Wrappers::Event completed(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(!completed.IsValid())return HRESULT_FROM_WIN32(GetLastError());
    hr=reset_transfer_list(self);
    if(FAILED(hr))return hr;
    hr=buffer ? begin_title_gpu_buffer(input,self->command_list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,!same) :
        begin_title_gpu_texture(input,self->command_list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,false,nullptr,!same);
    if(FAILED(hr))return hr;
    if(split) {
        // Preserve the reference's GPU snapshot before releasing shared physical ownership for the destination.
        if(buffer)self->command_list->CopyBufferRegion(scratch.Get(),0,input.resource,input.offset+source_offset,bytes);
        else self->command_list->CopyResource(scratch.Get(),input.resource);
        D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition={scratch.Get(),D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE};
        self->command_list->ResourceBarrier(1,&barrier);
        hr=buffer ? end_title_gpu_buffer(input,self->command_list.Get()) : end_title_gpu_texture(input,self->command_list.Get());
        if(FAILED(hr)){default_trap("alias copy source recording",slot);return hr;}
        hr=submit_transfer_list(self,completed.Get(),slot);if(SUCCEEDED(hr))hr=complete_title_gpu_resource(input,self->submission_fence.Get(),self->submission_value);
        if(SUCCEEDED(hr))hr=reset_transfer_list(self);if(FAILED(hr))return hr;
    }
    if(!same)hr=buffer ? begin_title_gpu_buffer(target,self->command_list.Get(),D3D12_RESOURCE_STATE_COPY_DEST) :
        begin_title_gpu_texture(target,self->command_list.Get(),D3D12_RESOURCE_STATE_COPY_DEST,discard);
    if(SUCCEEDED(hr)) {
        if(buffer) {
            if(same) {
                self->command_list->CopyBufferRegion(scratch.Get(),0,input.resource,input.offset+source_offset,bytes);
                D3D12_RESOURCE_BARRIER barriers[2]{};
                for(auto& barrier:barriers){barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;barrier.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;}
                barriers[0].Transition.pResource=scratch.Get();barriers[0].Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST;barriers[0].Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
                barriers[1].Transition.pResource=input.resource;barriers[1].Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;barriers[1].Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;
                self->command_list->ResourceBarrier(2,barriers);
                self->command_list->CopyBufferRegion(input.resource,input.offset+destination_offset,scratch.Get(),0,bytes);
                std::swap(barriers[1].Transition.StateBefore,barriers[1].Transition.StateAfter);self->command_list->ResourceBarrier(1,&barriers[1]);
            } else self->command_list->CopyBufferRegion(target.resource,target.offset+destination_offset,split ? scratch.Get():input.resource,split ? 0:input.offset+source_offset,bytes);
        } else if(region) {
            const auto& b=region->box;const D3D12_BOX box{b.left,b.top,b.front,b.right,b.bottom,b.back};
            for(UINT plane=0;plane<planes;++plane) {
                D3D12_TEXTURE_COPY_LOCATION to{},from{};to.pResource=target.resource;from.pResource=split ? scratch.Get():input.resource;
                to.Type=from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                to.SubresourceIndex=region->destination_subresource+plane*target_subresources;from.SubresourceIndex=region->source_subresource+plane*source_subresources;
                D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition={target.resource,to.SubresourceIndex,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST};
                if(same)self->command_list->ResourceBarrier(1,&barrier);
                self->command_list->CopyTextureRegion(&to,region->x,region->y,region->z,&from,region->has_box ? &box:nullptr);
                if(same){std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);self->command_list->ResourceBarrier(1,&barrier);}
            }
        } else self->command_list->CopyResource(target.resource,split ? scratch.Get():input.resource);
        if(!same)hr=buffer ? end_title_gpu_buffer(target,self->command_list.Get()) : end_title_gpu_texture(target,self->command_list.Get());
    }
    if(SUCCEEDED(hr) && !split)hr=buffer ? end_title_gpu_buffer(input,self->command_list.Get()) : end_title_gpu_texture(input,self->command_list.Get());
    if(FAILED(hr)){default_trap("resource copy recording",slot);return hr;}
    hr=submit_transfer_list(self,completed.Get(),slot);if(FAILED(hr))return hr;
    if(!split)hr=complete_title_gpu_resource(input,self->submission_fence.Get(),self->submission_value);
    if(SUCCEEDED(hr) && !same)hr=complete_title_gpu_resource(target,self->submission_fence.Get(),self->submission_value);
    return hr;
}
HRESULT resolve_resource(Context* self,Texture* destination,UINT destination_subresource,Texture* source,UINT source_subresource,DXGI_FORMAT format) {
    if(!self->deferred && !graphics_worker(self->device))return graphics_call(self->device,[=] {return resolve_resource(self,destination,destination_subresource,source,source_subresource,format);},false,GraphicsWait::copy);
    std::unique_lock submission(self->device->list_execution,std::defer_lock);
    if(!self->deferred)submission.lock();
    if(!self->deferred && self->device->suspended)return DXGI_ERROR_INVALID_CALL;
    const auto valid=[&](Texture* object) {
        struct Prefix {const void* table;UINT refs,flags;Device* device;} prefix{};SIZE_T read=0;
        return object && ReadProcessMemory(GetCurrentProcess(),object,&prefix,sizeof prefix,&read) && read==sizeof prefix &&
            prefix.table==texture_vtable().data() && prefix.device==self->device && !object->volume && object->desc.standard.Usage!=D3D11_USAGE_STAGING;
    };
    if(!valid(destination) || !valid(source))return E_INVALIDARG;
    const auto a=destination->gpu.resource->GetDesc(),b=source->gpu.resource->GetDesc();
    const UINT target_count=UINT(a.MipLevels)*a.DepthOrArraySize,source_count=UINT(b.MipLevels)*b.DepthOrArraySize;
    if(a.SampleDesc.Count!=1 || destination_subresource>=target_count || source_subresource>=source_count)return E_INVALIDARG;
    const UINT target_mip=destination_subresource%a.MipLevels,source_mip=source_subresource%b.MipLevels;
    if((std::max)(UINT64(1),a.Width>>target_mip)!=(std::max)(UINT64(1),b.Width>>source_mip) ||
        (std::max)(1u,a.Height>>target_mip)!=(std::max)(1u,b.Height>>source_mip))return E_INVALIDARG;
    if(b.SampleDesc.Count==1) {
        // Reference 140560ac0 / 140560720: a single host sample is an exact-format copy; Format is unused.
        if(destination->desc.standard.Format!=source->desc.standard.Format)return E_INVALIDARG;
        ResourceCopyRegion region{destination_subresource,0,0,0,source_subresource};
        return copy_resource(self,destination,source,&region);
    }
    OperationTiming timing(frame_timing() && !self->deferred ? &self->device->timing.copy:nullptr);
    if((a.Flags|b.Flags)&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)return DXGI_ERROR_UNSUPPORTED;
    const auto compatible=[&](DXGI_FORMAT native) {
        if(native==format)return true;
        switch(native) {
        case DXGI_FORMAT_R8_TYPELESS:case DXGI_FORMAT_R10G10B10A2_TYPELESS:case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R32_TYPELESS:case DXGI_FORMAT_R16G16B16A16_TYPELESS:case DXGI_FORMAT_BC7_TYPELESS:
            return resource_format_family(native)==resource_format_family(format);
        default:return false;
        }
    };
    if(!compatible(a.Format) || !compatible(b.Format))return DXGI_ERROR_UNSUPPORTED;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    auto hr=self->device->d3d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof support);if(FAILED(hr))return hr;
    if(!(support.Support1&D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE))return DXGI_ERROR_UNSUPPORTED;
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::resolve;
        command->update_resource=reinterpret_cast<IUnknown*>(destination);command->copy_source=reinterpret_cast<IUnknown*>(source);
        command->copy_region.destination_subresource=destination_subresource;command->copy_region.source_subresource=source_subresource;command->count=UINT(format);
        self->recording.push_back(std::move(command));return S_OK;
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::resolve;
        command->update_resource=reinterpret_cast<IUnknown*>(destination);command->copy_source=reinterpret_cast<IUnknown*>(source);
        command->copy_region.destination_subresource=destination_subresource;command->copy_region.source_subresource=source_subresource;command->count=UINT(format);
        const auto recorded=capture_frame_immediate(self,command,[self,command]{return resolve_resource(self,reinterpret_cast<Texture*>(command->update_resource.Get()),
            command->copy_region.destination_subresource,reinterpret_cast<Texture*>(command->copy_source.Get()),command->copy_region.source_subresource,DXGI_FORMAT(command->count));},false);
        if(recorded!=S_FALSE)return recorded;
    }
    auto& target=destination->gpu;auto& input=source->gpu;bool overlap=false;
    hr=title_gpu_resources_overlap(target,input,overlap);if(FAILED(hr))return hr;
    Microsoft::WRL::ComPtr<ID3D12Resource> scratch;
    if(overlap) {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        hr=self->device->d3d12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&b,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&scratch));if(FAILED(hr))return hr;
    }
    Microsoft::WRL::Wrappers::Event completed(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(!completed.IsValid())return HRESULT_FROM_WIN32(GetLastError());
    hr=reset_transfer_list(self);if(FAILED(hr))return hr;
    hr=begin_title_gpu_texture(input,self->command_list.Get(),overlap ? D3D12_RESOURCE_STATE_COPY_SOURCE:D3D12_RESOURCE_STATE_RESOLVE_SOURCE,false,nullptr,true);
    if(FAILED(hr))return hr;
    if(overlap) {
        self->command_list->CopyResource(scratch.Get(),input.resource);
        D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition={scratch.Get(),D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
        self->command_list->ResourceBarrier(1,&barrier);
        hr=end_title_gpu_texture(input,self->command_list.Get());if(FAILED(hr))default_trap("resolve alias source recording",57);
        hr=submit_transfer_list(self,completed.Get(),57);if(SUCCEEDED(hr))hr=complete_title_gpu_resource(input,self->submission_fence.Get(),self->submission_value);
        if(SUCCEEDED(hr))hr=reset_transfer_list(self);if(FAILED(hr))return hr;
    }
    hr=begin_title_gpu_texture(target,self->command_list.Get(),D3D12_RESOURCE_STATE_RESOLVE_DEST,target_count==1);
    if(FAILED(hr))default_trap("resolve destination ingress",57);
    self->command_list->ResolveSubresource(target.resource,destination_subresource,overlap ? scratch.Get():input.resource,source_subresource,format);
    hr=end_title_gpu_texture(target,self->command_list.Get());
    if(SUCCEEDED(hr) && !overlap)hr=end_title_gpu_texture(input,self->command_list.Get());
    if(FAILED(hr))default_trap("resolve recording",57);
    hr=submit_transfer_list(self,completed.Get(),57);if(FAILED(hr))return hr;
    if(!overlap)hr=complete_title_gpu_resource(input,self->submission_fence.Get(),self->submission_value);
    if(SUCCEEDED(hr))hr=complete_title_gpu_resource(target,self->submission_fence.Get(),self->submission_value);
    if(SUCCEEDED(hr) && graphics_diagnostics.load()) {
        static std::atomic<UINT> observations{0};if(observations.fetch_add(1)<8)
            std::fprintf(stderr,"xone-era: ResolveSubresource samples=%u format=%u source=%u destination=%u alias_snapshot=%u\n",b.SampleDesc.Count,format,source_subresource,destination_subresource,UINT(overlap));
    }
    return hr;
}
void STDMETHODCALLTYPE context_resolve(Context* self,Texture* destination,UINT destination_subresource,Texture* source,UINT source_subresource,DXGI_FORMAT format) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=resolve_resource(self,destination,destination_subresource,source,source_subresource,format);}catch(const std::bad_alloc&){}
    if(FAILED(hr)) {
        if(self->deferred)self->recording_error=hr;
        std::fprintf(stderr,"xone-era: ResolveSubresource failed 0x%08lX\n",hr);
        (void)trap_slot<kind_context,57>(self,reinterpret_cast<std::uintptr_t>(destination),destination_subresource,reinterpret_cast<std::uintptr_t>(source));
    }
}
void STDMETHODCALLTYPE context_copy_resource(Context* self,GraphicsObject* destination,GraphicsObject* source) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=copy_resource(self,destination,source);}catch(const std::bad_alloc&){}
    if(FAILED(hr)) {
        if(self->deferred)self->recording_error=hr;
        std::fprintf(stderr,"xone-era: CopyResource failed 0x%08lX\n",hr);
        (void)trap_slot<kind_context,47>(self,reinterpret_cast<std::uintptr_t>(destination),reinterpret_cast<std::uintptr_t>(source));
    }
}
void STDMETHODCALLTYPE context_copy_region(Context* self,GraphicsObject* destination,UINT subresource,UINT x,UINT y,UINT z,
        GraphicsObject* source,UINT source_subresource,const D3D11_BOX* box) {
    ResourceCopyRegion region{subresource,x,y,z,source_subresource};SIZE_T read=0;HRESULT hr=E_INVALIDARG;
    if(!box || (ReadProcessMemory(GetCurrentProcess(),box,&region.box,sizeof region.box,&read) && read==sizeof region.box)) {
        region.has_box=box!=nullptr;
        try {hr=copy_resource(self,destination,source,&region);}catch(const std::bad_alloc&){hr=E_OUTOFMEMORY;}
    }
    if(FAILED(hr)) {
        if(self->deferred)self->recording_error=hr;
        std::fprintf(stderr,"xone-era: CopySubresourceRegion failed 0x%08lX deferred=%u to=%u+%u,%u,%u from=%u box=%u [%u,%u,%u..%u,%u,%u]\n",
            hr,UINT(self->deferred),subresource,x,y,z,source_subresource,UINT(region.has_box),region.box.left,region.box.top,region.box.front,region.box.right,region.box.bottom,region.box.back);
        for(auto* object:{destination,source}) {
            const void* table=nullptr;SIZE_T copied=0;
            if(!object || !ReadProcessMemory(GetCurrentProcess(),object,&table,sizeof table,&copied) || copied!=sizeof table)continue;
            if(table==texture_vtable().data()) {
                const auto* texture=static_cast<Texture*>(object);const auto& d=texture->desc.standard;
                std::fprintf(stderr,"xone-era: copy texture object=%p backing=%p %ux%u mips=%u array=%u format=%u samples=%u bind=0x%X misc=0x%X streaming=%u\n",
                    object,texture->canonical,d.Width,d.Height,d.MipLevels,d.ArraySize,d.Format,d.SampleDesc.Count,d.BindFlags,d.MiscFlags,UINT(texture->layout.streaming));
            } else if(table==buffer_vtable().data()) {
                const auto* buffer=static_cast<Buffer*>(object);
                std::fprintf(stderr,"xone-era: copy buffer object=%p bytes=%u bind=0x%X placement=%u\n",object,buffer->desc.standard.ByteWidth,buffer->desc.standard.BindFlags,UINT(buffer->borrowed));
            } else std::fprintf(stderr,"xone-era: copy unknown object=%p table=%p\n",object,table);
        }
        (void)trap_slot<kind_context,46>(self,reinterpret_cast<std::uintptr_t>(destination),subresource,x);
    }
}
HRESULT copy_structure_count(Context* self,Buffer* destination,UINT offset,BufferView* source) {
    if(!self->deferred && !graphics_worker(self->device))return graphics_call(self->device,[=] {return copy_structure_count(self,destination,offset,source);},false,GraphicsWait::copy);
    std::unique_lock submission(self->device->list_execution,std::defer_lock);
    if(!self->deferred)submission.lock();
    OperationTiming timing(frame_timing() && !self->deferred ? &self->device->timing.copy:nullptr);
    if(!self->deferred && self->device->suspended)return DXGI_ERROR_INVALID_CALL;
    struct Prefix {const void* table;UINT refs,flags;Device* device;} buffer{},view{};SIZE_T read=0;
    if(!destination || !ReadProcessMemory(GetCurrentProcess(),destination,&buffer,sizeof buffer,&read) || read!=sizeof buffer ||
        buffer.table!=buffer_vtable().data() || buffer.device!=self->device ||
        !source || !ReadProcessMemory(GetCurrentProcess(),source,&view,sizeof view,&read) || read!=sizeof view ||
        view.table!=uav_vtable().data() || view.device!=self->device || !source->counter_buffer)return E_INVALIDARG;
    if(destination->borrowed)return DXGI_ERROR_UNSUPPORTED; // Reference 140561070 rejects placement destinations.
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !self->deferred && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::copy_structure_count;
        command->update_resource=reinterpret_cast<IUnknown*>(destination);command->view=source;if(source)view_add_ref(source);command->update_offset=offset;
        const auto recorded=capture_frame_immediate(self,command,[self,destination,offset,source]{return copy_structure_count(self,destination,offset,source);},false);
        if(recorded!=S_FALSE)return recorded;
    }
    if(graphics_diagnostics.load()) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<8)std::fprintf(stderr,"xone-era: CopyStructureCount deferred=%u offset=%u bytes=%u\n",self->deferred,offset,destination->desc.standard.ByteWidth);
    }
    if(self->deferred) {
        if(const auto version=self->buffer_versions.find(destination);version!=self->buffer_versions.end()) {
            if(version->second.mapped)return DXGI_ERROR_INVALID_CALL;
            destination=reinterpret_cast<Buffer*>(version->second.version.Get());
        }
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::copy_structure_count;
        command->view=source;view_add_ref(source);command->update_resource=reinterpret_cast<IUnknown*>(destination);
        command->update_offset=offset;self->recording.push_back(std::move(command));return S_OK;
    }
    // Reference 140560f70 leaves out-of-range copies unchanged; it permits byte offsets.
    if(offset>destination->desc.standard.ByteWidth || destination->desc.standard.ByteWidth-offset<4)return S_OK;
    if(destination->gpu.deferred_native){const auto hr=realize_title_gpu_buffer(destination->gpu);if(FAILED(hr))return hr;}
    auto& target=destination->gpu;auto& counter=source->counter_buffer->gpu;
    if(target.resource==counter.resource)return DXGI_ERROR_UNSUPPORTED;
    HRESULT hr=S_OK;
    Microsoft::WRL::Wrappers::Event completed(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(!completed.IsValid())return HRESULT_FROM_WIN32(GetLastError());
    if(!self->submission_fence)hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&self->submission_fence));
    if(SUCCEEDED(hr) && !self->command_allocator)hr=self->device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&self->command_allocator));
    if(SUCCEEDED(hr)) {
        if(!self->command_list)hr=self->device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,self->command_allocator.Get(),nullptr,IID_PPV_ARGS(&self->command_list));
        else {hr=self->command_allocator->Reset();if(SUCCEEDED(hr))hr=self->command_list->Reset(self->command_allocator.Get(),nullptr);}
    }
    if(FAILED(hr))return hr;
    hr=begin_title_gpu_buffer(target,self->command_list.Get(),D3D12_RESOURCE_STATE_COPY_DEST);
    if(FAILED(hr))return hr;
    hr=begin_title_gpu_buffer(counter,self->command_list.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,true);
    if(SUCCEEDED(hr)) {
        self->command_list->CopyBufferRegion(target.resource,target.offset+offset,counter.resource,counter.offset,4);
        hr=end_title_gpu_buffer(target,self->command_list.Get());
    }
    if(SUCCEEDED(hr))hr=end_title_gpu_buffer(counter,self->command_list.Get());
    if(SUCCEEDED(hr))hr=self->command_list->Close();
    if(FAILED(hr)){default_trap("structure count copy recording",49);return hr;}
    ID3D12CommandList* lists[]{self->command_list.Get()};self->device->queue->ExecuteCommandLists(1,lists);
    const UINT64 value=++self->submission_value;hr=self->device->queue->Signal(self->submission_fence.Get(),value);
    if(SUCCEEDED(hr))hr=self->submission_fence->SetEventOnCompletion(value,completed.Get());
    if(SUCCEEDED(hr) && WaitForSingleObject(completed.Get(),5000)!=WAIT_OBJECT_0)hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if(FAILED(hr)){default_trap("structure count copy retirement",49);return hr;}
    hr=complete_title_gpu_resource(counter,self->submission_fence.Get(),value);
    if(SUCCEEDED(hr))hr=complete_title_gpu_resource(target,self->submission_fence.Get(),value);
    return hr;
}
void STDMETHODCALLTYPE context_copy_structure_count(Context* self,Buffer* destination,UINT offset,BufferView* source) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=copy_structure_count(self,destination,offset,source);}catch(const std::bad_alloc&){}
    if(FAILED(hr)) {
        if(self->deferred)self->recording_error=hr;
        std::fprintf(stderr,"xone-era: CopyStructureCount failed 0x%08lX\n",hr);
        (void)trap_slot<kind_context,49>(self,reinterpret_cast<std::uintptr_t>(destination),offset,reinterpret_cast<std::uintptr_t>(source));
    }
}
// Immediate-context versions current when a list was appended (reference op 0x14 precedes op 0x28 in the stream).
void resolve_command_bindings(Context& state,const Context& inherited) {
    inherit_unset_bindings(state,inherited);
    // Reference 14057d340: inherited slots take the executing context's view at execution time.
    for(const auto& [stage,slot,source_stage,source_slot]:state.srv_inheritance) {
        auto* view=inherited.shader_resources[source_stage][source_slot];
        auto*& bound=state.shader_resources[stage][slot];
        if(view!=bound) {if(view)view_add_ref(view);if(bound)view_release(bound);bound=view;}
        set_srv_mask_bit(state.srv_bound_mask[stage],slot,bound!=nullptr);
    }
    for(const auto& [stage,slot,source_stage,source_slot]:state.constant_inheritance) {
        auto* buffer=inherited.constants[source_stage][source_slot];
        auto*& bound=state.constants[stage][slot];
        if(state.packet_constants)bound=buffer;
        else if(buffer!=bound) {if(buffer)add_ref(buffer);if(bound)buffer_release(bound);bound=buffer;}
        set_mask_bit(state.cb_bound_mask[stage],slot,bound!=nullptr);
        state.constant_ranges[stage][slot]=inherited.constant_ranges[source_stage][source_slot];
    }
}
using CurrentVersions=std::unordered_map<Buffer*,Microsoft::WRL::ComPtr<IUnknown>>;
template<class F> void visit_renamable_bindings(Context& state,F&& apply) {
    for(UINT stage=0;stage<state.constants.size();++stage)
        for(UINT16 mask=state.cb_bound_mask[stage];mask;mask&=mask-1)
            apply(state.constants[stage][std::countr_zero(mask)],state.packet_constants);
    for(UINT32 mask=state.vb_bound_mask;mask;mask&=mask-1)
        apply(state.vertex_buffers[std::countr_zero(mask)],false);
    if(state.index_buffer)apply(state.index_buffer,false);
}
HRESULT capture_command_list(Context*,CommandList*,const std::shared_ptr<Context>&,const std::shared_ptr<CurrentVersions>&);
HRESULT execute_command_list(Context* self,CommandList* list,const Context& inherited,const CurrentVersions& versions);
// 1401ed080 / 1401ed0c0 record the same ordering point. A legacy list can
// carry it between draws without snapshotting any extra guest bindings.
bool recorded_gpu_barrier(const RecordedCommand& command) {
    return command.kind==RecordedCommand::gpu_wait || command.kind==RecordedCommand::cache_flush ||
        (command.kind==RecordedCommand::gpu_event && (command.count==0x407 || command.count==0x80000001u));
}
// A reservation can keep the packet alive past the call. Return its private
// copies at final destruction, with a pool that can outlive the device.
struct QueuedDrawList final : CommandList {
    std::shared_ptr<QueuedDrawPool> pool;
    // Keep every source of a constant pointer alive through the last reservation.
    // Capture and synchronous replay still own each binding independently.
    std::shared_ptr<const Context> inherited_owner;
    std::shared_ptr<const CurrentVersions> version_owners;
    QueuedDrawList(CommandList* source,const std::shared_ptr<Context>& inherited,const std::shared_ptr<CurrentVersions>& versions):
        pool(source->device->queued_draw_pool),inherited_owner(inherited),version_owners(versions) {
        device=source->device;context_flags=source->context_flags;queued_snapshot=true;
        references.emplace_back(reinterpret_cast<IUnknown*>(source));
        commands.resize(source->commands.size());
        std::lock_guard guard(pool->lock);
        for(SIZE_T i=0;i<commands.size() && pool->count;++i)
            if(!recorded_gpu_barrier(*source->commands[i]))commands[i]=std::move(pool->idle[--pool->count]);
    }
    ~QueuedDrawList() {
        SIZE_T saved=0;
        for(auto& command:commands) {
            if(saved==pool->idle.size())break;
            if(!command || !command->state || command.use_count()!=1)continue;
            auto& state=*command->state;
            // ReplaySubmission must have returned every submission object.
            if(state.replaying || state.draw_batch || state.command_allocator || state.command_list ||
                state.submission_fence || !state.buffer_versions.empty())continue;
            if(state.device) {
                // Never release resources under the pool mutex. A release can
                // invoke guest allocation callbacks or retire another packet.
                {
                    OperationTiming timing(frame_timing() ? &state_release_ticks:nullptr);
                    clear_context_bindings(&state);
                }
                command->indirect_buffer.Reset();
                state.captured_buffer_inputs.clear();state.captured_constants.clear();
                state.captured_resident_mips.clear();
                state.captured_constant_copies=state.captured_recording_copies=0;
                state.vertex_strides={};state.vertex_offsets={};
                state.immediate_snapshot=false;state.device=nullptr;
                // capture_draw_state replaces the whole inline cache, binding
                // flags, viewport/scissor arrays, scalar state and active masks.
            }
            commands[saved++].swap(command);
        }
        std::lock_guard guard(pool->lock);
        for(SIZE_T i=0;i<saved && pool->count<pool->idle.size();++i)
            pool->idle[pool->count++]=std::move(commands[i]);
    }
};
HRESULT queue_command_list(Context* self,CommandList* list,const std::shared_ptr<Context>& inherited,const std::shared_ptr<CurrentVersions>& versions) {
    if(!self->device->legacy || self->device->suspended)return S_FALSE;
    if(list->commands.size()>queued_graphics_packet_bytes/sizeof(Context)) {
        if(frame_timing()) {++graphics_large_lists;graphics_large_commands+=list->commands.size();}return S_FALSE;
    }
    bool has_work=false;
    for(const auto& command:list->commands) {
        if(recorded_gpu_barrier(*command))continue;
        if(command->kind!=RecordedCommand::draw && command->kind!=RecordedCommand::draw_indexed && command->kind!=RecordedCommand::dispatch) {
            if(frame_timing())++graphics_complex_lists;return S_FALSE;
        }
        has_work=true;
    }
    if(!has_work)return S_FALSE; // Standalone idle lists retain the immediate retirement path.
    const auto started=frame_timing() ? timing_tick():0;
    try {
        auto* stream=self->device->published_call_stream.load(std::memory_order_acquire);
        if(!stream) {graphics_call(self->device,[] {});stream=self->device->published_call_stream.load(std::memory_order_acquire);}
        if(!stream)return E_FAIL;
        auto prepared=std::make_shared<QueuedDrawList>(list,inherited,versions);SIZE_T reused=0;
        std::vector<TitleGpuQueuedAccess> access;std::vector<QueuedConstant> constants;std::vector<Buffer*> buffers;
        ConstantImages constant_images;
        std::vector<QueuedBindings> bindings;bindings.reserve(list->commands.size());SIZE_T bytes=0;
        const auto version=[&](Buffer*& slot,bool borrowed) {
            const auto found=versions->find(slot);if(found==versions->end())return;
            auto* current=reinterpret_cast<Buffer*>(found->second.Get());if(current==slot)return;
            if(!borrowed) {if(current)add_ref(current);if(slot)buffer_release(slot);}
            slot=current;
        };
        for(SIZE_T i=0;i<list->commands.size();++i) {
            const auto& original=list->commands[i];auto& command=prepared->commands[i];
            if(recorded_gpu_barrier(*original)) {
                command=original; // Immutable, no resources or inherited state.
                bytes+=sizeof(RecordedCommand);
                if(bytes>queued_graphics_packet_bytes)return S_FALSE;
                continue;
            }
            if(command)++reused;else command=std::make_shared<RecordedCommand>();
            command->kind=original->kind;
            command->count=original->count;command->first=original->first;command->base=original->base;
            command->instances=original->instances;command->first_instance=original->first_instance;
            command->indirect_buffer=original->indirect_buffer;command->indirect_offset=original->indirect_offset;
            command->state=capture_draw_state(original->state.get(),std::move(command->state),true);
            auto* state=command->state.get();
            resolve_command_bindings(*state,*inherited);
            if(!versions->empty())visit_renamable_bindings(*state,version);
            const bool draw=command->kind!=RecordedCommand::dispatch;
            if(draw && FAILED(refresh_graphics_bindings(state)))return S_FALSE;
            if(!draw && FAILED(refresh_compute_shader(state)))return S_FALSE;
            auto* indirect=reinterpret_cast<Buffer*>(command->indirect_buffer.Get());
            bytes+=sizeof(Context);
            if(draw && ((!indirect && (!command->count || !command->instances)) || !state->viewport_count))continue;
            const auto ready=prepare_queued_state(state,draw,command->kind==RecordedCommand::draw_indexed,indirect,access,constants,buffers,bytes,constant_images);
            if(ready!=S_OK){if(ready==S_FALSE && started)++queued_prepare_sync;return ready;}
            // WRL's overloaded operator& is an output operation that releases the current argument.
            bindings.push_back({state,std::addressof(command->indirect_buffer)});
        }
        // A later draw may read a constant image written earlier inside this list. Such lists
        // must retain execution-time capture, rather than snapshot that dependency prematurely.
        for(const auto& image:constant_images)if(check_title_gpu_snapshot(image.first.buffer->gpu,access,false)!=S_OK) {
            if(started)++queued_prepare_sync;return S_FALSE;
        }
        const auto copied=capture_queued_constants(constants);if(FAILED(copied))return copied;
        const auto inputs=capture_queued_buffers(buffers,bindings,access);
        if(inputs!=S_OK){if(inputs==S_FALSE && started)++queued_buffer_sync;return inputs;}
        std::shared_ptr<void> reservation;
        const auto reserved=[&] {
            OperationTiming timing(started ? &queued_reserve_ticks:nullptr);
            TitleGpuQueuedFallback reason{};
            const auto result=reserve_title_gpu_access(access,prepared,[](void* p){static_cast<GraphicsCallStream*>(p)->request_drain();},stream,reservation,frame_timing() ? &reason:nullptr);
            if(frame_timing() && result==S_FALSE)++queued_reserve_fallbacks[SIZE_T(reason)];
            return result;
        }();
        if(reserved!=S_OK){if(reserved==S_FALSE && started)++queued_reserve_sync;return reserved;}
        post_queued_graphics(stream,[self,prepared] {
            return execute_command_list(self,prepared.get(),*prepared->inherited_owner,*prepared->version_owners);
        },
            std::move(reservation),true,started,bytes);
        if(reused)queued_draw_reuses.fetch_add(reused,std::memory_order_relaxed);
        if(frame_timing())++graphics_queued_lists;
        return S_OK;
    } catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
      catch(const std::system_error&) {return E_FAIL;}
}
// 18000b510 ignores RestoreContextState: normal lists call 1800466e0(...,0),
// clearing tracked state; Draw Bundles preserve bindings and invalidate GPU caches.
void finish_command_list_state(Context* self,const CommandList* list) {
    if(!(list->context_flags&0x20000)) context_clear_state(self);
    context_state<UINT,0x168>(self,context_state<UINT,0x168>(self)|0x3f7fc0);
    context_state<UINT,0x198>(self,UINT_MAX);
    context_state<UINT8,0x1f8>(self,context_state<UINT8,0x1f8>(self)|1);
}
void STDMETHODCALLTYPE context_execute_list(Context* self,CommandList* list,BOOL) {
    struct Prefix {const void* table;ULONG flags,refs;Device* device;} prefix{};
    SIZE_T read=0;
    if(!list || !ReadProcessMemory(GetCurrentProcess(),list,&prefix,sizeof prefix,&read) || read!=sizeof prefix ||
        prefix.table!=command_list_vtable().data() || prefix.device!=self->device) {
        (void)trap_slot<kind_context,58>(self,reinterpret_cast<std::uintptr_t>(list));return;
    }
    if(!self->deferred) {
        // Reference 1401ebf10 appends command 0x28. Capture inherited bindings and renamed buffers here;
        // native CPU aliases require resource ownership to be registered before this call returns.
        std::shared_ptr<Context> inherited;auto versions=std::make_shared<CurrentVersions>();
        try {
            inherited=capture_draw_state(self);
            std::lock_guard lock(renamed_buffers);
            for(const auto& [buffer,entry]:self->buffer_versions)versions->emplace(buffer,entry.version);
        } catch(const std::bad_alloc&) {default_trap("command list submission",58);return;}
        if(graphics_worker(self->device))execute_command_list(self,list,*inherited,*versions);
        else {
            const auto recorded=graphics_capture_requested.load(std::memory_order_relaxed) ? capture_command_list(self,list,inherited,versions):S_FALSE;
            const auto queued=recorded==S_FALSE ? queue_command_list(self,list,inherited,versions):recorded;
            if(FAILED(queued)) {std::fprintf(stderr,"xone-era: command list queue failed 0x%08lX\n",queued);default_trap("command list submission",58);}
            if(queued==S_FALSE) {
                if(frame_timing() && self->device->legacy)++graphics_guarded_sync;
                add_ref(list);
                graphics_call(self->device,[self,list,inherited,versions] {execute_command_list(self,list,*inherited,*versions);command_list_release(list);},self->device->legacy,GraphicsWait::list);
            }
        }
        finish_command_list_state(self,list);
        return;
    }
    {
        try {
            // Reference 1401ebf10 records op 0x28 with the parent's state at this boundary.
            auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::execute_list;
            command->state=capture_draw_state(self);command->update_resource=reinterpret_cast<IUnknown*>(list);
            self->recording.push_back(std::move(command));
        }
        catch(const std::bad_alloc&) {self->recording_error=E_OUTOFMEMORY;default_trap("command list recording",58);}
        return;
    }
}
HRESULT execute_command_list(Context* self,CommandList* list,const Context& inherited,const CurrentVersions& versions) {
    static thread_local UINT replay_depth=0;
    struct ReplayTiming {
        UINT& depth;OperationTiming timing;
        ReplayTiming(UINT& value,Device* device):depth(value),timing(frame_timing() && !depth++ ? &device->timing.replay:nullptr) {}
        ~ReplayTiming(){if(frame_timing())--depth;}
    } replay_timing(replay_depth,self->device);
    std::lock_guard lock(self->device->list_execution);
    if(self->device->suspended) { (void)trap_slot<kind_context,58>(self); return DXGI_ERROR_INVALID_CALL; }
    if(!self->draw_batch)self->draw_batch=std::make_unique<Context::DrawBatch>();
    struct BatchScope {
        Context* context;
        explicit BatchScope(Context* value):context(value) {
            context->draw_batch->enabled=true;
            context->draw_batch->constant_cache.clear();
            set_title_gpu_batch_drain([](void* p){finish_draw_batch(static_cast<Context*>(p));},context);
        }
        // Legacy immediate draws keep their batch open with its drain registered (execute_draw); list
        // boundaries do the same, so many small bundles share one submission until a CPU/fence/present drain.
        ~BatchScope() {
            context->draw_batch->constant_cache.clear();
            if(context->device->legacy)return;
            finish_draw_batch(context);context->draw_batch->enabled=false;set_title_gpu_batch_drain(nullptr,nullptr);
        }
    } batch_scope(self);
    // inherited is this execution's immutable snapshot: resolving every command first lets the pipeline
    // prefetch see the execution-time bindings each draw will use.
    if(!list->queued_snapshot)for(const auto& command:list->commands)
        if(command->kind==RecordedCommand::draw || command->kind==RecordedCommand::draw_indexed || command->kind==RecordedCommand::dispatch || command->kind==RecordedCommand::execute_list)
            resolve_command_bindings(*command->state,inherited);
    prefetch_graphics_pipelines(self->device,*list);
    for(SIZE_T i=0;i<list->commands.size();++i) {
        auto& command=*list->commands[i];
        if(graphics_frame_capture_requested.load(std::memory_order_relaxed))capture_frame_operation(UINT(command.kind),i);
        // Worker opcode 0x29 (140581750 -> 1401be030) orders UAV access on the
        // GPU. No CPU visibility request occurs between two queued commands.
        // At a closed list boundary ExecuteCommandLists already orders them.
        if(list->queued_snapshot && recorded_gpu_barrier(command)) {
            if(self->draw_batch->draws) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barrier.UAV.pResource=nullptr;
                self->command_list->ResourceBarrier(1,&barrier);
            }
            continue;
        }
        if(command.kind!=RecordedCommand::draw && command.kind!=RecordedCommand::draw_indexed && command.kind!=RecordedCommand::execute_list){if(self->draw_batch && self->draw_batch->draws)++TMPFIN[8];finish_draw_batch(self);}
        HRESULT hr=E_OUTOFMEMORY;
        try {
            if(command.kind==RecordedCommand::draw || command.kind==RecordedCommand::draw_indexed || command.kind==RecordedCommand::dispatch || command.kind==RecordedCommand::execute_list) {
                if(command.kind==RecordedCommand::execute_list)
                    hr=execute_command_list(self,reinterpret_cast<CommandList*>(command.update_resource.Get()),*command.state,versions);
                else {
                    if(list->queued_snapshot && frame_timing()) {
                        self->device->timing.constant_copies+=command.state->captured_constant_copies;
                        self->device->timing.constant_recording_copies+=command.state->captured_recording_copies;
                    }
                    // Buffers the immediate context renamed read their current version for this execution only;
                    // the recorded state keeps its own references for later executions.
                    struct Versioned {
                        std::vector<std::pair<Buffer**,Buffer*>> replaced;
                        void use(Buffer*& slot,const CurrentVersions& current) {
                            if(!slot)return;
                            const auto found=current.find(slot);if(found==current.end())return;
                            replaced.emplace_back(&slot,slot);slot=reinterpret_cast<Buffer*>(found->second.Get());
                        }
                        ~Versioned() {for(const auto& [slot,original]:replaced)*slot=original;}
                    } versioned;
                    if(!list->queued_snapshot && !versions.empty()) {
                        visit_renamable_bindings(*command.state,[&](Buffer*& slot,bool){versioned.use(slot,versions);});
                    }
                    ReplaySubmission submission(self,command.state.get());
                    auto* indirect=reinterpret_cast<Buffer*>(command.indirect_buffer.Get());
                    hr=command.kind==RecordedCommand::dispatch ? execute_compute(command.state.get(),command.count,command.first,UINT(command.base),indirect,command.indirect_offset) :
                        execute_draw(command.state.get(),command.count,command.first,command.base,command.kind==RecordedCommand::draw_indexed,command.instances,command.first_instance,indirect,command.indirect_offset);
                }
            } else if(command.kind==RecordedCommand::clear_uav)
                hr=clear_uav(self,command.view,&command.clear_values,command.uav_float);
            else if(command.kind==RecordedCommand::update) hr=execute_update(command);
            else if(command.kind==RecordedCommand::gpu_wait) hr=execute_gpu_wait(self);
            else if(command.kind==RecordedCommand::gpu_event) hr=execute_gpu_event(self,command.count);
            else if(command.kind==RecordedCommand::cache_flush) hr=submit_global_gpu_barrier(self);
            else if(command.kind==RecordedCommand::generate_mips)hr=generate_mips(self,command.view);
            else if(command.kind==RecordedCommand::query_end)hr=execute_query_end(self,reinterpret_cast<Query*>(command.update_resource.Get()));
            else if(command.kind==RecordedCommand::write_value)hr=execute_write_value(self,command.destination,command.count,command.destination_owner);
            else if(command.kind==RecordedCommand::min_lod)hr=set_srv_min_lod(self,command.view,command.depth);
            else if(command.kind==RecordedCommand::copy_structure_count)hr=copy_structure_count(self,reinterpret_cast<Buffer*>(command.update_resource.Get()),command.update_offset,command.view);
            else if(command.kind==RecordedCommand::copy_resource)hr=copy_resource(self,reinterpret_cast<GraphicsObject*>(command.update_resource.Get()),reinterpret_cast<GraphicsObject*>(command.copy_source.Get()),command.partial_copy ? &command.copy_region:nullptr);
            else if(command.kind==RecordedCommand::resolve)hr=resolve_resource(self,reinterpret_cast<Texture*>(command.update_resource.Get()),command.copy_region.destination_subresource,reinterpret_cast<Texture*>(command.copy_source.Get()),command.copy_region.source_subresource,DXGI_FORMAT(command.count));
            else hr=clear_view(self,command.view,command.kind==RecordedCommand::clear_color ? command.color.data() : nullptr,command.depth,command.clear_flags,command.stencil);
        } catch(const std::bad_alloc&) {}
        if(FAILED(hr)) {
            std::fprintf(stderr,"xone-era: ExecuteCommandList command=%zu kind=%u failed 0x%08lX\n",i,command.kind,hr);
            default_trap("command list submission",58);return hr;
        }
    }
    if(!self->device->legacy)finish_draw_batch(self);
    adopt_prefetched_pipelines(self->device);
    if(graphics_diagnostics.load()) {
        if(!list->commands.empty()) ++self->device->diagnostic_list_sequence;
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<8) std::fprintf(stderr,"xone-era: ExecuteCommandList commands=%zu flags=0x%X completed after fences\n",list->commands.size(),list->context_flags);
    }
    return S_OK;
}
void STDMETHODCALLTYPE context_flush(Context* self) {
    if(!self->deferred && !graphics_worker(self->device)) {graphics_call(self->device,[=] {context_flush(self);},false,GraphicsWait::barrier);return;}
    if(self->deferred)return; // Original deferred slot 111, 180001810, is RET.
    std::lock_guard submission(self->device->list_execution);
    if(self->device->suspended) { (void)trap_slot<kind_context,111>(self); return; }
    // 18000d080 submits without a CPU wait. Draws/clears already submit through this queue.
    HRESULT hr=S_OK;
    if(!self->submission_fence) hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&self->submission_fence));
    if(SUCCEEDED(hr)) hr=self->device->queue->Signal(self->submission_fence.Get(),++self->submission_value);
    if(FAILED(hr)) default_trap("graphics flush submission",111);
}
HRESULT submit_global_gpu_barrier(Context* self,bool idle) {
    if(!graphics_worker(self->device))return graphics_call(self->device,[=] {return submit_global_gpu_barrier(self,idle);},false,GraphicsWait::barrier);
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && graphics_worker(self->device) && !self->deferred)capture_frame_unrepresented(self->device,"submit_global_gpu_barrier");
    std::lock_guard submission(self->device->list_execution);
    if(self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    // Reference 1401da900 queues worker command 0x29. Every recorded GPU operation is already closed into its
    // own ExecuteCommandLists on device->queue, whose boundaries order and flush them, so GPU events and cache
    // flushes need no CPU sleep; WaitUntilIdle also retires queued submissions so released storage can be freed.
    retire_graphics_submissions(self->device,idle);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE context_suspend(Context* self,UINT flags) {
    if(!graphics_worker(self->device))return graphics_call(self->device,[=] {return context_suspend(self,flags);});
    // 16299 UMD 18001eec0 -> 1800a2ad0; title 1402497a8 requests flags 0.
    // shortcut: immediate modern context, no DMA engines; extend only with verified engine/flag contracts.
    if(self->device->legacy || self->deferred || flags) return E_NOTIMPL;
    std::lock_guard submission(self->device->list_execution);
    std::lock_guard ownership(self->device->ownership);
    for(std::size_t i=1;i<self->device->dma.size();++i) if(self->device->dma[i]) return E_NOTIMPL;
    if(self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::Wrappers::Event completed(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(!completed.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
    HRESULT hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence));
    if(SUCCEEDED(hr)) hr=self->device->queue->Signal(fence.Get(),1);
    if(SUCCEEDED(hr)) hr=fence->SetEventOnCompletion(1,completed.Get());
    if(SUCCEEDED(hr) && WaitForSingleObject(completed.Get(),5000)!=WAIT_OBJECT_0) hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if(SUCCEEDED(hr)) hr=self->device->d3d12->GetDeviceRemovedReason();
    if(SUCCEEDED(hr)) self->device->suspended=true;
    return hr;
}
HRESULT STDMETHODCALLTYPE context_resume(Context* self) {
    if(!graphics_worker(self->device))return graphics_call(self->device,[=] {return context_resume(self);});
    // 16299 UMD 18001eed0 -> 1800a2c50; bindings and canonical pixels survive.
    if(self->device->legacy || self->deferred) return E_NOTIMPL;
    std::lock_guard submission(self->device->list_execution);
    if(!self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    const HRESULT hr=self->device->d3d12->GetDeviceRemovedReason();
    if(SUCCEEDED(hr)) self->device->suspended=false;
    return hr;
}
HRESULT execute_gpu_event(Context* self,UINT event) {
    if(!self->deferred && !graphics_worker(self->device))return graphics_call(self->device,[=] {return execute_gpu_event(self,event);},false,GraphicsWait::event);
    // 11295 180017100: CS_PARTIAL_FLUSH EVENT_WRITE / PFP_SYNC_ME, not CPU sleeps.
    if(event!=0x407 && event!=0x80000001u) return DXGI_ERROR_UNSUPPORTED;
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::gpu_event;command->count=event;
        self->recording.push_back(std::move(command));return S_OK;
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::gpu_event;command->count=event;
        const auto recorded=capture_frame_immediate(self,command,[self,event]{return execute_gpu_event(self,event);},false);
        if(recorded!=S_FALSE)return recorded;
    }
    return submit_global_gpu_barrier(self);
}
HRESULT execute_gpu_wait(Context* self,UINT flags) {
    if(!self->deferred && !graphics_worker(self->device))return graphics_call(self->device,[=] {return execute_gpu_wait(self,flags);},false,GraphicsWait::barrier);
    // Reference 1401ffbf0/1401ed0c0 validates the same zero-flags contract before queueing or recording.
    if(flags) return DXGI_ERROR_UNSUPPORTED;
    // 11295 slot 153 -> 1800071d0: emit the current engine fence and WAIT_REG_MEM.
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::gpu_wait;
        self->recording.push_back(std::move(command));return S_OK;
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::gpu_wait;
        const auto recorded=capture_frame_immediate(self,command,[self]{return submit_global_gpu_barrier(self,true);},false);
        if(recorded!=S_FALSE)return recorded;
    }
    return submit_global_gpu_barrier(self,true);
}
void STDMETHODCALLTYPE context_gpu_wait(Context* self,UINT flags) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_gpu_wait(self,flags);} catch(const std::bad_alloc&) {}
    if(SUCCEEDED(hr) && graphics_diagnostics.load()) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<8) std::fprintf(stderr,"xone-era: GPU idle wait flags=0x%X deferred=%u\n",flags,UINT(self->deferred));
    }
    if(FAILED(hr)) {std::fprintf(stderr,"xone-era: GPU wait flags=0x%X failed 0x%08lX\n",flags,hr);(void)trap_slot<kind_context,153>(self,flags);}
}
HRESULT execute_insert_fence(Context* self,UINT flags,UINT64& token) {
    if(!graphics_worker(self->device))return graphics_call(self->device,[&] {return execute_insert_fence(self,flags,token);},false,GraphicsWait::fence);
    // 11295 slot 154 180015600 returns a fence for the work recorded so far; bit 0 only defers the kickoff.
    if((flags&~1u) || self->deferred) return DXGI_ERROR_UNSUPPORTED;
    std::lock_guard submission(self->device->list_execution);
    std::shared_ptr<DmaEngine> engine;
    {
        std::lock_guard ownership(self->device->ownership);
        engine=self->device->dma[0];
        if(!engine) {
            engine=std::make_shared<DmaEngine>();engine->queue=self->device->queue;
            const HRESULT hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&engine->fence));
            if(FAILED(hr)) return hr;
            self->device->dma[0]=engine;
        }
    }
    // Every recorded operation is already its own ExecuteCommandLists on device->queue, so the signal follows it.
    const UINT64 value=engine->issued.load()+1;
    if(value>dma_sequence_mask) return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
    const HRESULT hr=engine->queue->Signal(engine->fence.Get(),value);
    if(FAILED(hr)) return hr;
    engine->issued=value;engine->submitted=value;
    token=value; // Selector 0: DMA WaitFence and DeviceX IsFencePending resolve it like a DMA token.
    return S_OK;
}
UINT64 STDMETHODCALLTYPE context_insert_fence(Context* self,UINT flags) {
    UINT64 token=0;HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_insert_fence(self,flags,token);} catch(const std::bad_alloc&) {}
    if(FAILED(hr)) {
        std::fprintf(stderr,"xone-era: graphics InsertFence flags=0x%X deferred=%u failed 0x%08lX\n",flags,UINT(self->deferred),hr);
        (void)trap_slot<kind_context,154>(self,flags);
    }
    return token;
}
HRESULT execute_wait_fence(Context* self,UINT64 token) {
    if(!graphics_worker(self->device))return graphics_call(self->device,[=] {return execute_wait_fence(self,token);},false,GraphicsWait::fence);
    if(self->deferred) return DXGI_ERROR_UNSUPPORTED;
    if(!token) return S_OK;
    UINT64 value=0;const auto engine=dma_fence_engine(self->device,token,value);
    // Draws snapshot canonical bytes on the CPU when recorded, so the producer must complete before later work records.
    UINT64 completed=engine->fence->GetCompletedValue();
    if(completed<value) {
        Microsoft::WRL::Wrappers::Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if(!event.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
        HRESULT hr=engine->fence->SetEventOnCompletion(value,event.Get());
        if(SUCCEEDED(hr) && WaitForSingleObject(event.Get(),5000)!=WAIT_OBJECT_0) hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if(FAILED(hr)) return hr;
        completed=engine->fence->GetCompletedValue();
    }
    return completed==UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
}
void STDMETHODCALLTYPE context_wait_fence(Context* self,UINT,UINT64 token) {
    // 11295 180015730 -> 180003fb0 ignores the flags; bits 48..55 of the token select the engine.
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_wait_fence(self,token);} catch(const std::bad_alloc&) {}
    if(FAILED(hr)) {
        std::fprintf(stderr,"xone-era: graphics InsertWaitOnFence token=0x%llX deferred=%u failed 0x%08lX\n",token,UINT(self->deferred),hr);
        (void)trap_slot<kind_context,155>(self,token);
    }
}
void STDMETHODCALLTYPE context_resource_compression(Context* self,GraphicsObject* resource,UINT mode) {
    // 11295 180018100 -> 180017ec0 clears the resource's compression metadata not kept by mode; reference 140561800
    // accepts mode 0 only. Our storage is always expanded, so turning compression off needs no GPU work.
    const bool owned=resource && ((resource->vtable==texture_vtable().data() && static_cast<Texture*>(resource)->device==self->device) ||
        (resource->vtable==buffer_vtable().data() && static_cast<Buffer*>(resource)->device==self->device));
    if(mode || !owned) {
        std::fprintf(stderr,"xone-era: SetResourceCompression resource=%p mode=0x%X refused\n",static_cast<void*>(resource),mode);
        (void)trap_slot<kind_context,240>(self,reinterpret_cast<std::uintptr_t>(resource),mode);
    }
}
HRESULT execute_cache_flush(Context* self,UINT flags) {
    if(flags!=0x400000 && flags!=0x80c00000u) return DXGI_ERROR_UNSUPPORTED;
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::cache_flush;command->count=flags;
        self->recording.push_back(std::move(command));return S_OK;
    }
    // Reference 1401ff790/1401ff8a0 only validate immediate profiles; 1401ed080 records a barrier for replay.
    return S_OK;
}
void STDMETHODCALLTYPE context_cache_flush(Context* self,UINT flags,void* base,SIZE_T bytes) {
    // 11295 1800155b0; FH2 1410c070a requests the global range (null, zero).
    HRESULT hr=DXGI_ERROR_UNSUPPORTED;
    try {if(!base && !bytes) hr=execute_cache_flush(self,flags);} catch(const std::bad_alloc&) {hr=E_OUTOFMEMORY;}
    if(SUCCEEDED(hr) && graphics_diagnostics.load()) {
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<8) std::fprintf(stderr,"xone-era: cache profile flags=0x%X deferred=%u\n",flags,UINT(self->deferred));
    }
    if(FAILED(hr)) {
        std::fprintf(stderr,"xone-era: GPU cache flush flags=0x%X base=%p bytes=%llu refused 0x%08lX\n",flags,base,UINT64(bytes),hr);
        (void)trap_slot<kind_context,152>(self,flags,reinterpret_cast<std::uintptr_t>(base),bytes);
    }
}
Query* context_query_object(Context* self,void* async) {
    auto* query=static_cast<Query*>(async);
    return query && query->vtable==query_vtable().data() && query->device==self->device ? query : nullptr;
}
// D3D11 Begin only opens TIMESTAMP_DISJOINT intervals; EVENT and TIMESTAMP have no Begin, and the interval needs no GPU work.
void STDMETHODCALLTYPE context_begin_query(Context* self,void* async) {
    if(!context_query_object(self,async)) (void)trap_slot<kind_context,27>(self,reinterpret_cast<std::uintptr_t>(async));
}
HRESULT execute_query_end(Context* self,Query* query) {
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && graphics_worker(self->device) && !self->deferred)capture_frame_unrepresented(self->device,"execute_query_end");
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::query_end;
        command->update_resource=reinterpret_cast<IUnknown*>(query);
        self->recording.push_back(std::move(command));return S_OK;
    }
    if(!graphics_worker(self->device))return graphics_call(self->device,[=] {return execute_query_end(self,query);},false,GraphicsWait::query);
    std::lock_guard submission(self->device->list_execution);
    if(self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr=S_OK;
    if(query->heap) {
        // The allocator is reused only after the previous End retires; titles read a query before reissuing it.
        if(query->issued && query->fence->GetCompletedValue()<query->issued) {
            Microsoft::WRL::Wrappers::Event done(CreateEventW(nullptr,FALSE,FALSE,nullptr));
            if(!done.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
            hr=query->fence->SetEventOnCompletion(query->issued,done.Get());
            if(SUCCEEDED(hr) && WaitForSingleObject(done.Get(),5000)!=WAIT_OBJECT_0) hr=HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        if(SUCCEEDED(hr)) hr=query->allocator->Reset();
        if(SUCCEEDED(hr)) hr=query->list->Reset(query->allocator.Get(),nullptr);
        if(FAILED(hr)) return hr;
        query->list->EndQuery(query->heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
        query->list->ResolveQueryData(query->heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,1,query->readback.Get(),0);
        hr=query->list->Close();
        if(FAILED(hr)) return hr;
        ID3D12CommandList* lists[]{query->list.Get()};
        self->device->queue->ExecuteCommandLists(1,lists);
    }
    // Earlier work is already on this queue, so the fence marks the end of the queried interval.
    hr=self->device->queue->Signal(query->fence.Get(),query->issued+1);
    if(SUCCEEDED(hr)) ++query->issued;
    return hr;
}
void STDMETHODCALLTYPE context_end_query(Context* self,void* async) {
    HRESULT hr=E_INVALIDARG;
    try {if(auto* query=context_query_object(self,async)) hr=execute_query_end(self,query);} catch(const std::bad_alloc&) {hr=E_OUTOFMEMORY;}
    if(FAILED(hr)) {
        std::fprintf(stderr,"xone-era: query End %p refused 0x%08lX\n",async,hr);
        (void)trap_slot<kind_context,28>(self,reinterpret_cast<std::uintptr_t>(async));
    }
}
HRESULT STDMETHODCALLTYPE context_get_query_data(Context* self,void* async,void* data,UINT size,UINT flags) {
    auto* query=context_query_object(self,async);
    if(!query || self->deferred || (flags&~D3D11_ASYNC_GETDATA_DONOTFLUSH) || (data ? size!=query_data_size(query) : size!=0))
        return static_cast<HRESULT>(trap_slot<kind_context,29>(self,reinterpret_cast<std::uintptr_t>(async),size,flags));
    if(!query->issued) return DXGI_ERROR_INVALID_CALL;
    const UINT64 completed=query->fence->GetCompletedValue();
    if(completed==UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if(completed<query->issued) return S_FALSE; // Every End is already submitted; DONOTFLUSH changes nothing.
    if(!data) return S_OK;
    if(query->desc.Query==D3D11_QUERY_EVENT) {const BOOL done=TRUE;std::memcpy(data,&done,sizeof done);}
    else if(query->desc.Query==D3D11_QUERY_TIMESTAMP_DISJOINT) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT value{0,FALSE};
        const HRESULT hr=self->device->queue->GetTimestampFrequency(&value.Frequency);
        if(FAILED(hr)) return hr;
        std::memcpy(data,&value,sizeof value);
    } else {
        void* mapped=nullptr;const D3D12_RANGE range{0,sizeof(UINT64)},none{0,0};
        const HRESULT hr=query->readback->Map(0,&range,&mapped);
        if(FAILED(hr)) return hr;
        std::memcpy(data,mapped,sizeof(UINT64));query->readback->Unmap(0,&none);
    }
    return S_OK;
}
struct ValueWait {
    std::shared_ptr<ValueWrites> writes;
    HANDLE event=nullptr;
    ~ValueWait() {if(event)CloseHandle(event);}
};
void publish_completed_value_writes(ValueWrites& writes) {
    std::lock_guard lock(writes.lock);
    const UINT64 completed=writes.fence->GetCompletedValue();
    if(completed==UINT64_MAX)return; // Device removal does not complete a GPU publication.
    while(!writes.pending.empty() && std::get<0>(writes.pending.front())<=completed) {
        const auto& [value,destination,data,owner]=writes.pending.front();
        InterlockedExchange(destination,data);writes.pending.pop_front();
    }
}
HRESULT retire_value_writes(Device* device) {
    auto writes=device->value_writes;if(!writes)return S_OK;
    finish_draw_batch(device->immediate); // A callback fault may need this worker's preceding resource batch.
    ValueWait wait;wait.event=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!wait.event)return HRESULT_FROM_WIN32(GetLastError());
    auto hr=writes->fence->SetEventOnCompletion(writes->issued,wait.event);if(FAILED(hr))return hr;
    if(WaitForSingleObject(wait.event,30000)!=WAIT_OBJECT_0)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if(writes->fence->GetCompletedValue()==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
    publish_completed_value_writes(*writes);return S_OK;
}
VOID CALLBACK value_write_ready(PTP_CALLBACK_INSTANCE,PVOID context,PTP_WAIT wait,TP_WAIT_RESULT) {
    const std::unique_ptr<ValueWait> owned(static_cast<ValueWait*>(context));
    auto& writes=*owned->writes;
    // A later callback may run first; publish every completed write in issue order.
    publish_completed_value_writes(writes);
    CloseThreadpoolWait(wait); // Allowed from its own callback; freed after it returns.
}
HRESULT execute_write_value(Context* self,void* destination,UINT value,std::shared_ptr<void> owner) {
    if(!destination || reinterpret_cast<std::uintptr_t>(destination)&3) return E_INVALIDARG;
    MEMORY_BASIC_INFORMATION info{};
    constexpr DWORD writable=PAGE_READWRITE|PAGE_EXECUTE_READWRITE|PAGE_WRITECOPY|PAGE_EXECUTE_WRITECOPY;
    if((!VirtualQuery(destination,&info,sizeof info) || info.State!=MEM_COMMIT || !(info.Protect&writable) || (info.Protect&PAGE_GUARD)) &&
        !title_graphics_cpu_writable(destination,sizeof(UINT)))
        return E_INVALIDARG;
    if(self->deferred) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::write_value;
        command->destination=destination;command->count=value;command->destination_owner=std::move(owner);
        self->recording.push_back(std::move(command));return S_OK;
    }
    if(graphics_frame_capture_requested.load(std::memory_order_relaxed) && !inside_graphics_capture) {
        auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::write_value;command->destination=destination;command->count=value;
        const auto captured=capture_frame_immediate(self,command,[=]{return execute_write_value(self,destination,value,command->destination_owner);},false);
        if(captured!=S_FALSE)return captured;
    }
    if(!graphics_worker(self->device))return graphics_call(self->device,[=] {return execute_write_value(self,destination,value,owner);},false,GraphicsWait::write);
    finish_draw_batch(self);
    std::lock_guard submission(self->device->list_execution);
    if(self->device->suspended) return DXGI_ERROR_INVALID_CALL;
    auto& writes=self->device->value_writes;
    if(!writes) {
        auto created=std::make_shared<ValueWrites>();
        const HRESULT hr=self->device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&created->fence));
        if(FAILED(hr)) return hr;
        writes=std::move(created);
    }
    auto wait=std::make_unique<ValueWait>();wait->writes=writes;
    wait->event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if(!wait->event) return HRESULT_FROM_WIN32(GetLastError());
    const UINT64 target=writes->issued+1;
    // Capturing drains this diagnostic publication at the real fence, before checking CPU epochs.
    // Normal execution/replay keeps the existing asynchronous callback and retained allocation.
    if(inside_graphics_capture && graphics_frame_capture_requested.load(std::memory_order_relaxed)) {
        HRESULT hr=self->device->queue->Signal(writes->fence.Get(),target);if(FAILED(hr))return hr;
        writes->issued=target;hr=writes->fence->SetEventOnCompletion(target,wait->event);if(FAILED(hr))return hr;
        if(WaitForSingleObject(wait->event,30000)!=WAIT_OBJECT_0)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if(writes->fence->GetCompletedValue()==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        return capture_frame_publish_label(destination,value);
    }
    {std::lock_guard lock(writes->lock);writes->pending.emplace_back(target,static_cast<volatile LONG*>(destination),LONG(value),std::move(owner));}
    PTP_WAIT pool=CreateThreadpoolWait(&value_write_ready,wait.get(),nullptr);
    // Every earlier GPU operation is already submitted to this queue, so the signal orders the write after it.
    HRESULT hr=pool ? self->device->queue->Signal(writes->fence.Get(),target) : HRESULT_FROM_WIN32(GetLastError());
    if(FAILED(hr)) {
        {std::lock_guard lock(writes->lock);writes->pending.pop_back();}
        if(pool)CloseThreadpoolWait(pool);
        return hr;
    }
    writes->issued=target;
    hr=writes->fence->SetEventOnCompletion(target,wait->event);
    if(FAILED(hr)) {CloseThreadpoolWait(pool);return hr;}
    SetThreadpoolWait(pool,wait->event,nullptr);
    wait.release();
    return S_OK;
}
// Reference 1401ecf50 -> 1401ebe00 queues worker command 0x27 with (destination, value); FH2 141385b06 polls the label.
void STDMETHODCALLTYPE context_write_value(Context* self,void* destination,UINT value) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_write_value(self,destination,value);} catch(const std::bad_alloc&) {}
    if(FAILED(hr)) {
        std::fprintf(stderr,"xone-era: GPU value write %p=0x%X refused 0x%08lX\n",destination,value,hr);
        (void)trap_slot<kind_context,214>(self,reinterpret_cast<std::uintptr_t>(destination),value);
    }
}
void STDMETHODCALLTYPE context_gpu_event(Context* self,UINT event) {
    HRESULT hr=E_OUTOFMEMORY;
    try {hr=execute_gpu_event(self,event);} catch(const std::bad_alloc&) {}
    if(FAILED(hr)) {
        std::fprintf(stderr,"xone-era: GPU pipeline event 0x%X refused 0x%08lX\n",event,hr);
        (void)trap_slot<kind_context,197>(self,event);
    }
}
HRESULT map_buffer(Context* self, Buffer* resource, UINT subresource,
        D3D11_MAP mode, UINT flags, D3D11_MAPPED_SUBRESOURCE* out) {
    if(graphics_diagnostics.load()) {
        static std::array<std::atomic<UINT>,2> observations{};
        if(observations[self->deferred].fetch_add(1)<8) std::fprintf(stderr,"xone-era: Map buffer caller=%p deferred=%u resource=%p subresource=%u mode=%u flags=0x%X\n",
            _ReturnAddress(),self->deferred,resource,subresource,mode,flags);
    }
    if (!out) return E_INVALIDARG;
    *out = {};
    if (!resource || resource->vtable != buffer_vtable().data() || resource->device != self->device || subresource) return E_INVALIDARG;
    if (resource->desc.standard.Usage == D3D11_USAGE_STAGING) {
        // CPU readback/upload: wait for the GPU interval, or report it busy for DO_NOT_WAIT.
        const UINT cpu=resource->desc.standard.CPUAccessFlags;
        const UINT need=mode==D3D11_MAP_READ ? D3D11_CPU_ACCESS_READ : mode==D3D11_MAP_WRITE ? D3D11_CPU_ACCESS_WRITE :
            mode==D3D11_MAP_READ_WRITE ? D3D11_CPU_ACCESS_READ|D3D11_CPU_ACCESS_WRITE : 0;
        if (self->deferred || !need || (cpu & need) != need || (flags & ~D3D11_MAP_FLAG_DO_NOT_WAIT)) return E_INVALIDARG;
        void* address=nullptr;
        const HRESULT hr=map_title_gpu_resource(resource->gpu,&address,!flags,mode!=D3D11_MAP_READ);
        if (hr==E_PENDING) return flags ? DXGI_ERROR_WAS_STILL_DRAWING : DXGI_ERROR_UNSUPPORTED;
        if (FAILED(hr)) return hr;
        out->pData=address; out->RowPitch=out->DepthPitch=resource->desc.standard.ByteWidth;
        return S_OK;
    }
    if (resource->desc.standard.Usage != D3D11_USAGE_DYNAMIC || resource->desc.standard.CPUAccessFlags != D3D11_CPU_ACCESS_WRITE)
        return E_INVALIDARG;
    const auto unsupported = [&]() -> HRESULT {
        if (stop_on_missing_service()) return static_cast<HRESULT>(trap_slot<kind_context, 15>(self,
            reinterpret_cast<std::uintptr_t>(resource), subresource, mode, flags));
        return DXGI_ERROR_UNSUPPORTED;
    };
    if (flags) return unsupported();
    if (mode != D3D11_MAP_WRITE_DISCARD && mode != D3D11_MAP_WRITE_NO_OVERWRITE) return E_INVALIDARG;
    if (mode == D3D11_MAP_WRITE_NO_OVERWRITE &&
        (!(resource->desc.standard.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)) ||
         (resource->desc.standard.BindFlags & D3D11_BIND_SHADER_RESOURCE))) return unsupported();
    const UINT renamable=D3D11_BIND_VERTEX_BUFFER|D3D11_BIND_INDEX_BUFFER|D3D11_BIND_CONSTANT_BUFFER;
    const bool rename=!(resource->desc.standard.BindFlags&~renamable) && !resource->desc.standard.MiscFlags && !resource->borrowed && !resource->esram_reservation;
    // Reference 1401ec430 renames WRITE_DISCARD on the immediate context too: queued draws keep the version
    // they captured, and NO_OVERWRITE continues the current version.
    // Immediate tables change only on this thread, but a dying buffer may erase its entry from any thread.
    const auto versions=[&] {return std::unique_lock(renamed_buffers,std::defer_lock_t{});};
    Microsoft::WRL::ComPtr<IUnknown> current;bool current_mapped=false;
    {
        auto lock=versions();if(!self->deferred)lock.lock();
        if(const auto found=self->buffer_versions.find(resource);found!=self->buffer_versions.end()){current=found->second.version;current_mapped=found->second.mapped;}
    }
    if(self->deferred || (rename && (mode==D3D11_MAP_WRITE_DISCARD || current))) {
        if(!rename)return unsupported();
        if(current_mapped) return HRESULT_FROM_WIN32(ERROR_BUSY);
        Microsoft::WRL::ComPtr<IUnknown> version;
        if(mode==D3D11_MAP_WRITE_NO_OVERWRITE) {
            if(!current) return DXGI_ERROR_INVALID_CALL;
            version=current;
            // Queued draws may still read this version; their ranges stay valid, but the CPU gate needs them retired.
            if(!self->deferred)graphics_call(self->device,[] {},false,GraphicsWait::map);
        } else {
            // 11295 18000ff10 renames WRITE_DISCARD per context, never overwriting immediate storage.
            void* buffer=nullptr;
            const HRESULT hr=device_create_buffer(self->device,&resource->desc,nullptr,&buffer);
            if(FAILED(hr)) return hr;
            version.Attach(reinterpret_cast<IUnknown*>(buffer));
        }
        auto* renamed=reinterpret_cast<Buffer*>(version.Get());
        void* address=nullptr;
        const HRESULT hr=map_title_gpu_resource(renamed->gpu,&address,true);
        if(FAILED(hr)) return hr;
        try {
            DeferredBuffer entry;entry.version=version;entry.mapped=true;
            std::map<Buffer*,DeferredBuffer>::node_type replaced; // Released after the lock.
            auto lock=versions();
            if(self->deferred)entry.original=reinterpret_cast<IUnknown*>(resource);
            else {lock.lock();resource->renamed_by=self;}
            replaced=self->buffer_versions.extract(resource);
            self->buffer_versions.emplace(resource,std::move(entry));
        } catch(const std::bad_alloc&) {
            if(FAILED(unmap_title_gpu_resource(renamed->gpu))) default_trap("deferred map rollback",15);
            return E_OUTOFMEMORY;
        }
        retain_recorded_binding(self,resource);retain_recorded_binding(self,renamed);
        out->pData=address;out->RowPitch=out->DepthPitch=resource->desc.standard.ByteWidth;
        return S_OK;
    }
    graphics_call(self->device,[] {},false,GraphicsWait::map); // In-place storage: queued draws reading it retire first.
    void* address = nullptr;
    const HRESULT hr = map_title_gpu_resource(resource->gpu, &address,true);
    if (hr == E_PENDING) {
        return unsupported(); // An unsubmitted interval on this thread cannot be waited out.
    }
    if (FAILED(hr)) return hr;
    out->pData = address;
    out->RowPitch = out->DepthPitch = resource->desc.standard.ByteWidth; // Original 180051690, buffer span from SRD stride/count.
    return S_OK;
}
HRESULT map_staging_texture(Context* self,Texture* texture,UINT subresource,D3D11_MAP mode,UINT flags,D3D11_MAPPED_SUBRESOURCE* out) {
    if(!out)return E_POINTER;*out={};
    const auto& d=texture->desc.standard;
    const bool read=mode==D3D11_MAP_READ || mode==D3D11_MAP_READ_WRITE;
    const bool write=mode==D3D11_MAP_WRITE || mode==D3D11_MAP_READ_WRITE;
    if(texture->device!=self->device || self->deferred || d.Usage!=D3D11_USAGE_STAGING || texture->volume ||
        subresource>=UINT64(d.MipLevels)*d.ArraySize || (!read && !write) || (flags&~D3D11_MAP_FLAG_DO_NOT_WAIT) ||
        (read && !(d.CPUAccessFlags&D3D11_CPU_ACCESS_READ)) || (write && !(d.CPUAccessFlags&D3D11_CPU_ACCESS_WRITE)))return E_INVALIDARG;
    if(texture->mapped_canonical)return HRESULT_FROM_WIN32(ERROR_BUSY);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT rows=0;UINT64 row_bytes=0;
    self->device->d3d12->GetCopyableFootprints(&texture->layout.resource_desc,subresource,1,0,&footprint,&rows,&row_bytes,nullptr);
    const UINT64 slice=UINT64(footprint.Footprint.RowPitch)*rows;
    if(!row_bytes || !slice || slice>UINT_MAX)return E_INVALIDARG;
    void* canonical=nullptr;
    auto hr=map_title_gpu_resource(texture->gpu,&canonical,(flags&D3D11_MAP_FLAG_DO_NOT_WAIT)==0,write);
    if(hr==E_PENDING && (flags&D3D11_MAP_FLAG_DO_NOT_WAIT))return DXGI_ERROR_WAS_STILL_DRAWING;
    if(FAILED(hr))return hr;
    try {
        texture->mapped_linear.assign(SIZE_T(slice),0);
        if(write)texture->mapped_tiled.assign(static_cast<BYTE*>(canonical),static_cast<BYTE*>(canonical)+texture->layout.bytes);
        hr=texture->layout.copy(texture->layout.context.get(),false,texture->mapped_linear.data(),canonical,subresource,footprint.Footprint.RowPitch,UINT(slice),nullptr);
    }catch(const std::bad_alloc&){hr=E_OUTOFMEMORY;}
    if(FAILED(hr)) {
        const auto retired=unmap_title_gpu_resource(texture->gpu);
        texture->mapped_linear.clear();texture->mapped_tiled.clear();return FAILED(retired) ? retired:hr;
    }
    texture->mapped_canonical=canonical;texture->mapped_subresource=subresource;texture->mapped_mode=mode;
    texture->mapped_row_pitch=footprint.Footprint.RowPitch;texture->mapped_slice_pitch=UINT(slice);
    out->pData=texture->mapped_linear.data();out->RowPitch=texture->mapped_row_pitch;out->DepthPitch=texture->mapped_slice_pitch;return S_OK;
}
HRESULT unmap_staging_texture(Context* self,Texture* texture) {
    if(texture->device!=self->device || self->deferred || texture->desc.standard.Usage!=D3D11_USAGE_STAGING || !texture->mapped_canonical)return E_INVALIDARG;
    HRESULT hr=S_OK;
    if(texture->mapped_mode!=D3D11_MAP_READ) {
        const auto& layout=texture->layout;
        hr=layout.copy(layout.context.get(),true,texture->mapped_linear.data(),texture->mapped_tiled.data(),texture->mapped_subresource,
            texture->mapped_row_pitch,texture->mapped_slice_pitch,nullptr);
        if(SUCCEEDED(hr))std::memcpy(texture->mapped_canonical,texture->mapped_tiled.data(),layout.bytes);
    }
    const auto retired=unmap_title_gpu_resource(texture->gpu);
    texture->mapped_canonical=nullptr;texture->mapped_linear.clear();texture->mapped_tiled.clear();
    return FAILED(hr) ? hr:retired;
}
HRESULT STDMETHODCALLTYPE context_map_buffer(Context* self,Buffer* resource,UINT subresource,D3D11_MAP mode,UINT flags,D3D11_MAPPED_SUBRESOURCE* out) {
    const bool texture=resource && resource->vtable==texture_vtable().data();
    const HRESULT hr=texture ? map_staging_texture(self,reinterpret_cast<Texture*>(resource),subresource,mode,flags,out):map_buffer(self,resource,subresource,mode,flags,out);
    if(FAILED(hr)) {
        const bool buffer=resource && resource->vtable==buffer_vtable().data();
        static std::atomic<UINT> failures{0};
        if(failures.fetch_add(1)<16) std::fprintf(stderr,"xone-era: Map buffer failed 0x%08lX caller=%p deferred=%u resource=%p subresource=%u mode=%u flags=0x%X usage=%u bind=0x%X cpu=0x%X bytes=%u\n",
            hr,_ReturnAddress(),self->deferred,resource,subresource,mode,flags,buffer ? resource->desc.standard.Usage : 0,
            buffer ? resource->desc.standard.BindFlags : 0,buffer ? resource->desc.standard.CPUAccessFlags : 0,buffer ? resource->desc.standard.ByteWidth : 0);
    }
    return hr;
}
void STDMETHODCALLTYPE context_unmap_buffer(Context* self, Buffer* resource) {
    // 11295 180009c80/1800104f0 take only context/resource; R8 is not a subresource.
    HRESULT hr=E_INVALIDARG;
    if(resource && resource->vtable==texture_vtable().data()) {
        hr=unmap_staging_texture(self,reinterpret_cast<Texture*>(resource));
        if(FAILED(hr))default_trap("staging texture CPU retirement",16);
        return;
    }
    if(resource && resource->vtable==buffer_vtable().data() && resource->device==self->device) {
        std::unique_lock versions(renamed_buffers,std::defer_lock);if(!self->deferred)versions.lock();
        auto version=self->buffer_versions.find(resource);
        if(self->deferred || version!=self->buffer_versions.end()) {
            // UMD 11295 1800104f0 returns immediately for dynamic resources; reference 140560710 is RET.
            // Retire a real CPU mapping when present, but a redundant Unmap owns no work.
            if(self->device->legacy && resource->desc.standard.Usage==D3D11_USAGE_DYNAMIC) hr=S_OK;
            if(version!=self->buffer_versions.end() && version->second.mapped) {
                hr=unmap_title_gpu_resource(reinterpret_cast<Buffer*>(version->second.version.Get())->gpu);
                if(SUCCEEDED(hr)) version->second.mapped=false;
            }
        } else {versions.unlock();hr=unmap_title_gpu_resource(resource->gpu);}
    }
    if(FAILED(hr)) {
        if(graphics_diagnostics.load()) std::fprintf(stderr,"xone-era: Unmap buffer caller=%p deferred=%u resource=%p failed 0x%08lX\n",_ReturnAddress(),self->deferred,resource,hr);
        default_trap("ID3D11DeviceContextX",16);
    }
}
HRESULT STDMETHODCALLTYPE context_map_modern(Context* self,GraphicsObject* resource,UINT subresource,
        D3D11_MAP mode,UINT flags,D3D11_MAPPED_SUBRESOURCE* out) {
    if (!out) return E_POINTER;
    *out = {};
    if (!resource || !modern_display_abi_bound || self->device->legacy) return E_INVALIDARG;
    if (resource->vtable == buffer_vtable().data())
        return context_map_buffer(self,static_cast<Buffer*>(resource),subresource,mode,flags,out);
    if (resource->vtable != texture_vtable().data()) return E_INVALIDARG;
    auto* texture = static_cast<Texture*>(resource);
    const auto& d = texture->desc.standard;
    if (texture->device != self->device || subresource || d.Usage != D3D11_USAGE_DYNAMIC ||
        texture->volume || d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1 ||
        (d.Format != DXGI_FORMAT_B5G6R5_UNORM && d.Format != DXGI_FORMAT_B8G8R8A8_UNORM)) return E_INVALIDARG;
    if (self->deferred || flags || mode != D3D11_MAP_WRITE_DISCARD) return DXGI_ERROR_UNSUPPORTED;
    if (texture->mapped_canonical) return HRESULT_FROM_WIN32(ERROR_BUSY);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    self->device->d3d12->GetCopyableFootprints(&texture->layout.resource_desc,0,1,0,&footprint,nullptr,nullptr,nullptr);
    const UINT64 slice = UINT64(footprint.Footprint.RowPitch)*d.Height;
    if (!slice || slice > UINT_MAX) return E_OUTOFMEMORY;
    try {
        texture->mapped_linear.assign(static_cast<std::size_t>(slice),0);
        texture->mapped_tiled.resize(texture->layout.bytes);
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    void* canonical = nullptr;
    const HRESULT hr = map_title_gpu_resource(texture->gpu,&canonical,true);
    if (FAILED(hr)) return hr;
    // Keep the canonical preimage until the original XG retile succeeds.
    std::memcpy(texture->mapped_tiled.data(),canonical,texture->layout.bytes);
    texture->mapped_canonical = canonical;
    texture->mapped_row_pitch = footprint.Footprint.RowPitch;
    texture->mapped_slice_pitch = static_cast<UINT>(slice);
    out->pData = texture->mapped_linear.data(); out->RowPitch = texture->mapped_row_pitch; out->DepthPitch = texture->mapped_slice_pitch;
    return S_OK;
}
void STDMETHODCALLTYPE context_unmap_modern(Context* self,GraphicsObject* resource) {
    if (resource && resource->vtable == buffer_vtable().data()) {
        context_unmap_buffer(self,static_cast<Buffer*>(resource)); return;
    }
    if (!resource || resource->vtable != texture_vtable().data()) { default_trap("ID3D11DeviceContextX",17); return; }
    auto* texture = static_cast<Texture*>(resource);
    if (texture->device != self->device || !texture->mapped_canonical) { default_trap("ID3D11DeviceContextX",17); return; }
    if(stop_on_missing_service()) {
        static std::atomic<UINT> observations{0};static std::atomic<bool> colored{false};
        if(!colored.load()) {
            const UINT pixel=texture->desc.standard.Format==DXGI_FORMAT_B5G6R5_UNORM ? 2 : 4;
            UINT64 nonblack=0;
            for(UINT y=0;y<texture->desc.standard.Height;++y) for(UINT x=0;x<texture->desc.standard.Width;++x) {
                const auto* p=texture->mapped_linear.data()+SIZE_T(y)*texture->mapped_row_pitch+x*pixel;
                nonblack+=p[0] || p[1] || (pixel==4 && p[2]);
            }
            if(observations.fetch_add(1)<2 || nonblack) std::fprintf(stderr,"xone-era: mapped image %ux%u format %u nonblack pixels %llu\n",
                texture->desc.standard.Width,texture->desc.standard.Height,texture->desc.standard.Format,nonblack);
            if(nonblack) colored=true;
        }
    }
    const auto& layout = texture->layout;
    const HRESULT hr = layout.copy(layout.context.get(),true,texture->mapped_linear.data(),texture->mapped_tiled.data(),0,
        texture->mapped_row_pitch,texture->mapped_slice_pitch,nullptr);
    if (FAILED(hr)) { default_trap("texture retile",17); return; }
    std::memcpy(texture->mapped_canonical,texture->mapped_tiled.data(),layout.bytes);
    if (FAILED(unmap_title_gpu_resource(texture->gpu))) { default_trap("texture CPU retirement",17); return; }
    texture->mapped_canonical = nullptr;
    texture->mapped_linear.clear(); texture->mapped_tiled.clear();
}
// Reference 14057d530/1401da240 (mode 0): CB inheritance, fourteen slots; immediate UMD 11295 180001810 is RET.
void STDMETHODCALLTYPE context_inherit_constants(Context* self,UINT stage,UINT slot,UINT source_stage,UINT source_slot) {
    constexpr UINT stages[]{1,4,5,2,0,3};
    bool valid=stage<6 && source_stage<6 && slot<D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT &&
        source_slot<D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
    try {
        if(valid && self->deferred) {
            if(valid) {
                self->constant_inheritance.reserve(self->constant_inheritance.size()+1);
                Buffer* none=nullptr;
                valid=bind_range(self,self->constants[stages[stage]],slot,1,&none,[](Buffer*){return true;},buffer_release);
                if(valid) self->constant_inheritance.push_back({stages[stage],slot,stages[source_stage],source_slot});
            }
        }
    } catch(const std::bad_alloc&) {valid=false;}
    if(!valid) (void)trap_slot<kind_context,156>(self,stage,slot,source_stage,source_slot);
}
// Reference 1401ecfa0 -> 1401ea6e0 (mode 1): SRV inheritance remap; 14057d2c0 bounds stages to 6 and slots to 128.
// UMD 11295 deferred table 180117b60 records it (180018bc0); the immediate table 1800d6950 makes it a RET.
void STDMETHODCALLTYPE context_inherit_resource(Context* self,UINT stage,UINT slot,UINT source_stage,UINT source_slot) {
    constexpr UINT slots=D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    bool valid=stage<6 && source_stage<6 && slot<slots && source_slot<slots;
    try {
        if(valid && self->deferred) {
            BufferView* none=nullptr;
            valid=bind_range(self,self->shader_resources[stage],slot,1,&none,[](BufferView*){return true;},view_release);
            if(valid) self->srv_inheritance.push_back({stage,slot,source_stage,source_slot});
        }
    } catch(const std::bad_alloc&) {valid=false;}
    if(!valid) (void)trap_slot<kind_context,157>(self,stage,slot,source_stage,source_slot);
}
// UMD 11295 slot 151 180015570: SURFACE_SYNC of every cache over the whole address range, no arguments.
void STDMETHODCALLTYPE context_flush_gpu_caches(Context* self) {
    try {
        if(self->deferred) {
            // Replay of a recorded cache flush submits a global barrier, as for slot 152.
            auto command=std::make_shared<RecordedCommand>();command->kind=RecordedCommand::cache_flush;
            self->recording.push_back(std::move(command));
        }
        // Immediate operations are already closed into their own ordered submissions (see execute_cache_flush).
    } catch(const std::bad_alloc&) {(void)trap_slot<kind_context,151>(self);}
}
// Reference 1401eca40: IASetPrimitiveResetIndex keeps the native all-ones strip cut; custom values are unsupported.
void STDMETHODCALLTYPE context_set_primitive_reset_index(Context* self,UINT value) {
    if(value!=UINT_MAX) (void)trap_slot<kind_context,222>(self,value);
}
const std::array<const void*, vtable_slots>& legacy_context_vtable() {
    static const auto table = [] {
        auto t = context_vtable();
        t[222] = reinterpret_cast<const void*>(&context_set_primitive_reset_index);
        t[223] = reinterpret_cast<const void*>(&context_set_srv_min_lod); // Reference 1401ed300.
        t[214] = reinterpret_cast<const void*>(&context_write_value); // Reference 1401ecf50.
        t[157] = reinterpret_cast<const void*>(&context_inherit_resource);
        t[156] = reinterpret_cast<const void*>(&context_inherit_constants);
        t[151] = reinterpret_cast<const void*>(&context_flush_gpu_caches);
        t[27] = reinterpret_cast<const void*>(&context_begin_query);
        t[28] = reinterpret_cast<const void*>(&context_end_query);
        t[29] = reinterpret_cast<const void*>(&context_get_query_data);
        t[201] = traps<kind_context>()[201]; // The old revision has different slots here.
        t[202] = traps<kind_context>()[202];
        for(UINT slot : {9u,10u,11u,12u,13u,14u,18u,19u,20u,21u,25u}) t[slot]=traps<kind_context>()[slot];
        t[10] = reinterpret_cast<const void*>(&context_shader<0,10>); // Reference 14021f120 -> 14057a210.
        t[12] = reinterpret_cast<const void*>(&context_shader<1,12>); // Reference 14021e960 -> 14057a210.
        t[21] = reinterpret_cast<const void*>(&legacy_context_draw_indexed_instanced); // Reference 1401fee40.
        t[22] = reinterpret_cast<const void*>(&legacy_context_draw_instanced); // Reference 1401fece0.
        t[18] = reinterpret_cast<const void*>(&context_input_layout); // Reference 14057a3b0.
        t[8] = reinterpret_cast<const void*>(&context_constants<1,8>); // 11295 180010b90, VS constant buffers.
        t[34] = reinterpret_cast<const void*>(&trap_slot<kind_context,34>);
        t[33] = reinterpret_cast<const void*>(&context_set_render_targets); // Original 11295 180014fc0.
        t[89] = reinterpret_cast<const void*>(&context_get_render_targets); // Original 11295 18000c9f0 -> 180007cb0.
        t[34] = reinterpret_cast<const void*>(&context_set_targets_and_uavs); // Reference 1401ecae0 -> 1401e9910.
        t[91] = reinterpret_cast<const void*>(&context_get_blend); // OMGetBlendState.
        t[92] = reinterpret_cast<const void*>(&context_get_depth_state); // OMGetDepthStencilState.
        t[94] = reinterpret_cast<const void*>(&context_get_raster); // RSGetState.
        t[73] = reinterpret_cast<const void*>(&context_get_resources<4,73>); // PSGetShaderResources; FH2 14137ff55 saves 0..15 and 104..107.
        t[45] = reinterpret_cast<const void*>(&context_set_scissors); // Reference 14057ba10.
        t[44] = reinterpret_cast<const void*>(&legacy_context_set_viewports); // 11295 18000b180 -> 180007f70.
        t[95] = reinterpret_cast<const void*>(&legacy_context_get_viewports); // 11295 18000cc10 -> 180008600.
        t[96] = reinterpret_cast<const void*>(&context_get_scissors); // Reference 14057b8d0 / 14057f200.
        t[51] = reinterpret_cast<const void*>(&context_clear_uav<51>); // 11295 18000b3d0 -> 180033120.
        t[52] = reinterpret_cast<const void*>(&context_clear_uav<52>); // 11295 18000b3f0 -> 180033120.
        t[50] = reinterpret_cast<const void*>(&context_clear_rtv); // Original 11295 1800151f0 -> 180035d90.
        t[53] = reinterpret_cast<const void*>(&context_clear_depth); // 11295 180015270 stores XMM3 in the recorded command at +0x24.
        t[54] = reinterpret_cast<const void*>(&context_generate_mips); // Reference 1405867a0 / 1405869a0.
        t[43] = reinterpret_cast<const void*>(&context_set_raster); // Original 11295 18000b140 -> 180032490.
        t[37] = reinterpret_cast<const void*>(&trap_slot<kind_context,37>);
        t[36] = reinterpret_cast<const void*>(&context_set_depth_state); // 11295 18000af30 -> 180039bc0.
        t[35] = reinterpret_cast<const void*>(&context_set_blend); // Original 11295 18000aeb0.
        t[17] = reinterpret_cast<const void*>(&context_constants<0,17>); // 11295 180010f70, PS constant buffers.
        t[15] = reinterpret_cast<const void*>(&context_map_buffer); // Original 18000ff10, not desktop slot 14.
        t[16] = reinterpret_cast<const void*>(&context_unmap_buffer); // Original 1800104f0.
        t[24] = reinterpret_cast<const void*>(&context_geometry_shader);
        t[60] = reinterpret_cast<const void*>(&context_unbind_shader_stage<60, 0x1c0, 0x2200, 2>);
        t[64] = reinterpret_cast<const void*>(&context_unbind_shader_stage<64, 0x1c8, 0x2400, 4>);
        // Native 6.2.11295 table: public reference headers differ by one here.
        t[112] = reinterpret_cast<const void*>(&context_get_type);
        t[113] = reinterpret_cast<const void*>(&context_get_flags);
        t[110] = reinterpret_cast<const void*>(&context_clear_state);
        t[111] = reinterpret_cast<const void*>(&context_flush);
        t[114] = reinterpret_cast<const void*>(&context_finish_list); // 11295 18000ff00 -> 18004acb0.
        t[58] = reinterpret_cast<const void*>(&context_execute_list); // 11295 1800154e0.
        t[48] = reinterpret_cast<const void*>(&context_update); // 11295 18000b240 -> 180030f70.
        t[49] = reinterpret_cast<const void*>(&context_copy_structure_count); // Reference 1405611a0 / 140560f70.
        t[47] = reinterpret_cast<const void*>(&context_copy_resource); // Reference 14055ecc0 / 14055e870.
        t[46] = reinterpret_cast<const void*>(&context_copy_region); // Reference 14055f690 / 14055ee10; UMD 11295 18000b1a0.
        t[57] = reinterpret_cast<const void*>(&context_resolve); // Reference 140560d10 / 140560720; UMD 11295 18000b4c0.
        t[196] = reinterpret_cast<const void*>(&context_automatic_gpu_flush);
        t[197] = reinterpret_cast<const void*>(&context_gpu_event); // 11295 180017100.
        t[152] = reinterpret_cast<const void*>(&context_cache_flush); // 11295 1800155b0, global range profile.
        t[153] = reinterpret_cast<const void*>(&context_gpu_wait); // 11295 1800155f0 -> 1800071d0.
        t[154] = reinterpret_cast<const void*>(&context_insert_fence); // 11295 180015600.
        t[155] = reinterpret_cast<const void*>(&context_wait_fence); // 11295 180015730.
        t[240] = reinterpret_cast<const void*>(&context_resource_compression); // 11295 180018100.
        t[209] = reinterpret_cast<const void*>(&context_fast_resources); // 11295 180019f00.
        t[25] = reinterpret_cast<const void*>(&context_resources<0,25>); // 11295 180010860 -> 18001f6a0.
        t[31] = reinterpret_cast<const void*>(&context_resources<3,31>); // 11295 180010880 -> 18001fa80, GS SRVs.
        t[59] = reinterpret_cast<const void*>(&context_resources<1,59>); // 11295 18000b540 -> 18001cd50, HS SRVs.
        t[63] = reinterpret_cast<const void*>(&context_resources<2,63>); // 11295 18000b9e0 -> 18001d340, DS SRVs.
        t[32] = reinterpret_cast<const void*>(&context_geometry_samplers); // 11295 18000a930, GS samplers.
        t[26] = reinterpret_cast<const void*>(&context_vertex_samplers); // Reference 14021e850, VS samplers.
        t[9] = reinterpret_cast<const void*>(&context_resources<4,9>); // 11295 180010840 -> 18001f2c0.
        t[67] = reinterpret_cast<const void*>(&context_resources<5,67>); // 11295 1800108e0 -> 180020640.
        t[23] = reinterpret_cast<const void*>(&context_constants<2,23>); // 11295 180011350, GS constant buffers.
        t[71] = reinterpret_cast<const void*>(&context_constants<3,71>); // 11295 180011ef0, CS constant buffers.
        t[62] = reinterpret_cast<const void*>(&context_constants<4,62>); // 11295 deferred 180011730, HS constant buffers.
        t[66] = reinterpret_cast<const void*>(&context_constants<5,66>); // 11295 deferred 180011b10, DS constant buffers.
        t[119]=reinterpret_cast<const void*>(&context_constants1<1,119>); // Reference 14021e800; UMD 180012570.
        t[120]=reinterpret_cast<const void*>(&context_constants1<4,120>);
        t[121]=reinterpret_cast<const void*>(&context_constants1<5,121>);
        t[122]=reinterpret_cast<const void*>(&context_constants1<2,122>);
        t[123]=reinterpret_cast<const void*>(&context_constants1<0,123>);
        t[124]=reinterpret_cast<const void*>(&context_constants1<3,124>);
        t[68] = reinterpret_cast<const void*>(&context_compute_uavs); // 11295 1800153c0.
        t[69] = reinterpret_cast<const void*>(&context_compute_shader); // 11295 18000c0d0, public CS at +0x1f0.
        t[70] = reinterpret_cast<const void*>(&context_compute_samplers); // 11295 18000c140 -> 18001dbb0.
        t[41] = reinterpret_cast<const void*>(&context_dispatch); // 11295 18000b120 -> 180030aa0.
        t[39] = reinterpret_cast<const void*>(&context_draw_indirect<true>); // Reference 1401fefa0, 11295 18000afe0.
        t[40] = reinterpret_cast<const void*>(&context_draw_indirect<false>); // Reference 1401fefd0, 11295 18000b060.
        t[42] = reinterpret_cast<const void*>(&context_dispatch_indirect); // Reference argument stride 12, 11295 18000b130.
        t[19] = reinterpret_cast<const void*>(&legacy_context_vertices); // 11295 180010580 -> 18001ee50.
        t[20] = reinterpret_cast<const void*>(&context_indices); // 11295 1800107a0, format/buffer/offset.
        t[11] = reinterpret_cast<const void*>(&context_pixel_samplers); // 11295 180009230 -> 18001b900.
        t[14] = reinterpret_cast<const void*>(&legacy_context_draw); // 11295 180009480, Draw(vertex count, first vertex).
        t[13] = reinterpret_cast<const void*>(&context_draw_indexed); // 11295 180009350, packed start/count and base vertex.
        return t;
    }();
    return table;
}

// Highest requested level the D3D12 device supports, capped at 11_1 (the
// Xbox One D3D11.X level); the default list matches D3D11's when none is given.
bool select_level(ID3D12Device* device, const D3D_FEATURE_LEVEL* levels, UINT count, D3D_FEATURE_LEVEL& out) {
    static constexpr D3D_FEATURE_LEVEL defaults[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                                  D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    if (!levels) { levels = defaults; count = static_cast<UINT>(std::size(defaults)); }
    for (UINT i = 0; i < count; ++i) {
        if (levels[i] > D3D_FEATURE_LEVEL_11_1) continue;
        D3D12_FEATURE_DATA_FEATURE_LEVELS query{1, &levels[i], D3D_FEATURE_LEVEL_9_1};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &query, sizeof query)) &&
            query.MaxSupportedFeatureLevel >= levels[i]) {
            out = levels[i];
            return true;
        }
    }
    return false;
}

void CALLBACK diagnostic_d3d12_message(D3D12_MESSAGE_CATEGORY category,D3D12_MESSAGE_SEVERITY severity,
                                     D3D12_MESSAGE_ID id,LPCSTR description,void*) {
    if(severity>D3D12_MESSAGE_SEVERITY_WARNING)return;
    static std::array<std::atomic<UINT>,2> counts{};
    const bool warning=severity==D3D12_MESSAGE_SEVERITY_WARNING;
    if(counts[warning].fetch_add(1)>=(warning ? 32u:128u))return;
    std::fprintf(stderr,"xone-era: D3D12 validation severity=%u category=%u id=%u %.2048s\n",
        UINT(severity),UINT(category),UINT(id),description ? description:"(no description)");
}
HRESULT create_d3d12(D3D_DRIVER_TYPE type, ID3D12Device** out) {
    static const bool debug_layer=[] { // Diagnostics only: XONE_ERA_D3D12_DEBUG=1.
        wchar_t value[2]{};if(GetEnvironmentVariableW(L"XONE_ERA_D3D12_DEBUG",value,2)!=1 || value[0]!=L'1')return false;
        Microsoft::WRL::ComPtr<ID3D12Debug> debug;
        if(FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))return false;
        debug->EnableDebugLayer();return true;
    }();
    const auto diagnosed=[&](HRESULT hr) {
        if(SUCCEEDED(hr) && debug_layer && out && *out) {
            Microsoft::WRL::ComPtr<ID3D12InfoQueue1> info;
            HRESULT logged=(*out)->QueryInterface(IID_PPV_ARGS(&info));DWORD cookie=0;
            if(SUCCEEDED(logged)) {
                info->SetMessageCountLimit(256);
                logged=info->RegisterMessageCallback(&diagnostic_d3d12_message,D3D12_MESSAGE_CALLBACK_FLAG_NONE,nullptr,&cookie);
            }
            std::fprintf(stderr,"xone-era: D3D12 validation callback 0x%08lX\n",logged);
        }
        return hr;
    };
    if (diagnostic_warp.load() && (type==D3D_DRIVER_TYPE_HARDWARE || type==D3D_DRIVER_TYPE_UNKNOWN)) type=D3D_DRIVER_TYPE_WARP;
    if (type == D3D_DRIVER_TYPE_HARDWARE || type == D3D_DRIVER_TYPE_UNKNOWN)
        return diagnosed(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(out)));
    if (type != D3D_DRIVER_TYPE_WARP) return DXGI_ERROR_UNSUPPORTED;
    IDXGIFactory4* factory = nullptr;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    IDXGIAdapter* warp = nullptr;
    hr = factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));
    factory->Release();
    if (FAILED(hr)) return hr;
    hr = D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(out));
    warp->Release();
    return diagnosed(hr);
}

HRESULT WINAPI D3D11CreateDevice(void* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT, const D3D_FEATURE_LEVEL* levels,
                                 UINT level_count, UINT, void** device_out, D3D_FEATURE_LEVEL* level_out, void** context_out) {
    if (device_out) *device_out = nullptr;
    if (context_out) *context_out = nullptr;
    if (adapter || software || (levels && level_count == 0)) return E_INVALIDARG; // Not observed on the title path.
    ID3D12Device* d3d12 = nullptr;
    HRESULT hr = create_d3d12(type, &d3d12);
    if (FAILED(hr)) return hr;
    D3D_FEATURE_LEVEL level{};
    if (!select_level(d3d12, levels, levels ? level_count : 0, level)) {
        d3d12->Release();
        return E_INVALIDARG;
    }
    if (graphics_diagnostics.load()) {
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> selected;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->EnumAdapterByLuid(d3d12->GetAdapterLuid(),IID_PPV_ARGS(&selected))) && SUCCEEDED(selected->GetDesc1(&desc)))
            std::fprintf(stderr,"xone-era: graphics adapter %ls software=%u\n",desc.Description,(desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)!=0);
    }
    if (level_out) *level_out = level;
    if (!device_out && !context_out) { d3d12->Release(); return S_FALSE; }

    D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    ID3D12CommandQueue* queue = nullptr;
    hr = d3d12->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) { d3d12->Release(); return hr; }

    auto* device = new (std::nothrow) Device;
    if (!device) { queue->Release(); d3d12->Release(); return E_OUTOFMEMORY; }
    device->vtable = device_vtable().data();
    device->flags = 0;
    device->refcount = 1;
    device->d3d12 = d3d12;
    device->queue = queue;
    device->level = level;
    Microsoft::WRL::ComPtr<ID3D12Fence> retirement;
    hr=d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&retirement));
    Microsoft::WRL::Wrappers::Event retired(SUCCEEDED(hr) ? CreateEventW(nullptr,FALSE,FALSE,nullptr) : nullptr);
    if(FAILED(hr) || !retired.IsValid()) {
        if(SUCCEEDED(hr))hr=HRESULT_FROM_WIN32(GetLastError());
        device_release(device);return hr;
    }
    device->retirement=retirement.Detach();device->retired=retired.Detach();
    if (context_out) {
        auto* context = new (std::nothrow) Context;
        if (!context) { device_release(device); return E_OUTOFMEMORY; }
        // Sonic 140211f9f calls OMSetRenderTargets directly at context+0x4e0:
        // slot 34 of the embedded table at +0x3d0, as in the public Xbox ABI.
        context->functions = context_vtable();
        context->inline_state[0x370] = 2; // Modern shader/layout setters use bit 1 at public +0x390.
        context->vtable = context->functions.data();
        context->flags = 0;
        context->refcount = 1;
        context->device = device;
        add_ref(device);
        *context_out = context;
    }
    if (device_out) *device_out = device;
    else device_release(device);
    return S_OK;
}

// Layout checked against the original 6.2.11295 D3D11.X creation boundary.
struct CreateParameters {
    UINT version, flags;
    void* tessellation_buffer;
    void* tessellation_factors;
    UINT deletion_affinity, de_ring_bytes, ce_ring_bytes, de_segment_bytes, ce_segment_bytes;
};
static_assert(sizeof(CreateParameters) == 48 && offsetof(CreateParameters, deletion_affinity) == 24);
HRESULT WINAPI D3D11XCreateDeviceX(const CreateParameters* parameters, void** device_out, void** context_out) {
    if (device_out) *device_out = nullptr;
    if (context_out) *context_out = nullptr;
    if (!parameters || !device_out || !context_out || device_out == context_out) return E_INVALIDARG;
    const auto p = *parameters;
    std::fprintf(stderr, "xone-era: D3D11XCreateDeviceX version 0x%X flags 0x%X affinity 0x%X\n",
                 p.version, p.flags, p.deletion_affinity);
    if (p.version != 0x1000b) return E_INVALIDARG;
    // Only synchronous deletion and default command/tessellation storage have
    // a translated contract. Other flags and caller-owned GPU rings are explicit gaps.
    if (!legacy_abi_bound || p.flags != 0x04000000 || p.tessellation_buffer || p.tessellation_factors ||
        p.de_ring_bytes || p.ce_ring_bytes || p.de_segment_bytes || p.ce_segment_bytes ||
        (p.deletion_affinity & ~0x3fu)) {
        std::fputs("xone-era: unsupported D3D11.X creation parameters\n", stderr);
        return DXGI_ERROR_UNSUPPORTED;
    }
    void* raw_device = nullptr;
    void* raw_context = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, 0,
                                   &raw_device, nullptr, &raw_context);
    if (FAILED(hr)) {
        std::fprintf(stderr, "xone-era: D3D11.X host device creation failed 0x%08lX\n", hr);
        return hr;
    }
    auto* device = static_cast<Device*>(raw_device);
    auto* context = static_cast<Context*>(raw_context);
    device->legacy = true;
    device->creation_flags = p.flags;
    device->vtable = legacy_device_vtable().data();
    device->flags = 1;
    device->refcount = 0;
    device->legacy_dependents = 1;
    device->immediate = context;
    context->flags = context->refcount;
    context->refcount = 0;
    initialize_legacy_context(context);
    *device_out = device;
    *context_out = context;
    std::fputs("xone-era: D3D11.X ABI 6.2.11295.0 device created; synchronous deletion\n", stderr);
    return S_OK;
}

} // namespace

void set_d3d11x_trap_handler(D3D11XTrapHandler handler) { trap_handler.store(handler); }
UINT64 graphics_descriptor_materializations() {return descriptor_materializations.load(std::memory_order_relaxed);}
UINT64 graphics_dma_drain_signals(void* context) {
    auto* dma=static_cast<Dma*>(context);
    if(!dma || dma->vtable!=dma_vtable().data())return UINT64_MAX;
    std::lock_guard lock(dma->mutex);
    return dma->engine->drained;
}
UINT64 graphics_queued_ia_uploads() {return queued_ia_uploads.load(std::memory_order_relaxed);}
UINT64 graphics_batched_color_clears() {return batched_color_clears.load(std::memory_order_relaxed);}
UINT64 graphics_queued_draw_reuses() {return queued_draw_reuses.load(std::memory_order_relaxed);}
UINT64 graphics_queued_snapshot_recycles() {return queued_snapshot_recycles.load(std::memory_order_relaxed);}
UINT64 graphics_queued_placement_inputs() {return queued_placement_inputs.load(std::memory_order_relaxed);}
UINT64 graphics_queued_writable_inputs() {return queued_writable_inputs.load(std::memory_order_relaxed);}
void set_graphics_diagnostics(bool enabled, bool warp) {
    graphics_diagnostics.store(enabled);
    diagnostic_warp.store(warp);
}

HRESULT bind_d3d11x_abi(const std::wstring& original_combase) {
    legacy_abi_bound = false;
    modern_display_abi_bound = false;
    DWORD ignored = 0;
    const auto path = detail::file_path(std::filesystem::path(original_combase));
    const DWORD bytes = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!bytes) return HRESULT_FROM_WIN32(GetLastError());
    if (bytes > (1u << 20)) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    try {
        std::vector<std::uint8_t> info(bytes);
        if (!GetFileVersionInfoW(path.c_str(), 0, bytes, info.data())) return HRESULT_FROM_WIN32(GetLastError());
        VS_FIXEDFILEINFO* version = nullptr;
        UINT size = 0;
        if (!VerQueryValueW(info.data(), L"\\", reinterpret_cast<void**>(&version), &size) ||
            !version || size < sizeof(*version) || version->dwSignature != VS_FFI_SIGNATURE)
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        if (version->dwFileVersionMS == MAKELONG(0,10) && version->dwFileVersionLS == MAKELONG(5104,16299)) {
            // The display flag is independent of the modern object's prefix;
            // other original module/texture ABIs remain deliberately unbound.
            Microsoft::WRL::Wrappers::FileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
            if (!file.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
            LARGE_INTEGER length{};
            if (!GetFileSizeEx(file.Get(),&length)) return HRESULT_FROM_WIN32(GetLastError());
            if (length.QuadPart != 896000) return HRESULT_FROM_WIN32(ERROR_CRC);
            detail::Sha256 hash;
            std::array<std::uint8_t,16384> block{};
            DWORD read = 0;
            do {
                if (!ReadFile(file.Get(),block.data(),static_cast<DWORD>(block.size()),&read,nullptr)) return HRESULT_FROM_WIN32(GetLastError());
                hash.update(std::span<const std::uint8_t>(block.data(),read));
            } while (read);
            if (hash.finish() != "c22ac3a822ff2a421a995949ff36ee84a922f74f2998d084556e9d92b48cf3e5")
                return HRESULT_FROM_WIN32(ERROR_CRC);
            modern_display_abi_bound = true;
            return S_OK;
        }
        if (version->dwFileVersionMS != MAKELONG(2, 6) || version->dwFileVersionLS != MAKELONG(0, 11295))
            return DXGI_ERROR_UNSUPPORTED;
        legacy_abi_bound = true;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT bind_xg_module(const std::wstring& original_xg) {
    std::lock_guard lock(xg_module_mutex);
    try {
        const auto path = detail::file_path(std::filesystem::path(original_xg));
        Microsoft::WRL::Wrappers::FileHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!file.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.Get(), &size)) return HRESULT_FROM_WIN32(GetLastError());
        if (size.QuadPart <= 0 || size.QuadPart > (1u << 20)) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file.Get(), bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) return HRESULT_FROM_WIN32(GetLastError());
        if (read != bytes.size()) return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        detail::Sha256 hash;
        hash.update(bytes);
        const auto identity = hash.finish();
        const bool modern = identity == "044dbeedef84002976166ae964439159ed83a0b31feb6d185bee4f37af0d92bc";
        if (!modern && identity != "9e3a06d02784699c252bea271090b9e2a04ef2cb29b5b0647c6ce6e73b19db67")
            return HRESULT_FROM_WIN32(ERROR_CRC);
        if (modern ? !modern_display_abi_bound : !legacy_abi_bound) return DXGI_ERROR_UNSUPPORTED;
        if (xg_module.load()) return xg_identity == identity ? S_FALSE : DXGI_ERROR_INVALID_CALL;
        auto module = std::make_shared<Image>();
        LoadResult result;
        if (!module->load(bytes, resolve_title_import, result, ImageKind::module)) {
            for (const auto& missing : result.unresolved)
                std::fprintf(stderr, "xone-era: XG unresolved %s!%s ordinal=%u\n", missing.library.c_str(), missing.name.c_str(), missing.ordinal);
            for (const auto& error : result.errors) std::fprintf(stderr, "xone-era: XG module blocked: %s\n", error.c_str());
            return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
        }
        for (const auto* name : {"XGCreateTexture2DComputer", "XGComputeTexture2DLayout", "XGComputeOptimalTileMode"})
            if (!module->find_export(name)) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        xg_identity = identity; xg_modern = modern;
        xg_module.store(std::move(module));
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT initialize_xg_module() {
    std::lock_guard lock(xg_module_mutex);
    const auto module = xg_module.load();
    if (!module) return S_FALSE;
    if (!module->attach_module()) return HRESULT_FROM_WIN32(ERROR_DLL_INIT_FAILED);
    xg_initialized = true;
    std::fprintf(stderr,"xone-era: original XG %s CPU layout module initialized (pinned SHA-256)\n",xg_modern ? "10.0.16299.5104" : "6.2.11295.0");
    return S_OK;
}

void* resolve_xg_module(const ImportRequest& request) {
    if (!same_library(request.library, "xg_x.dll")) return nullptr;
    const auto module = xg_module.load();
    if (!module) return nullptr;
    void* address = module->find_export(request.name, request.ordinal);
    if (!address) return nullptr;
    for (const auto* name : {"XGCreateTexture1DComputer", "XGCreateTexture2DComputer", "XGCreateTexture3DComputer",
        "XGComputeOptimalDepthStencilTileModes", "XGComputeOptimalTileMode", "XGComputeTexture2DLayout", "XGComputeTexture3DLayout"})
        if (address == module->find_export(name)) return address;
    return nullptr;
}

namespace {
// Reference 14016abc0/14016eb30: 8x8 relative offsets plus one base per tile,
// or the complete address table when the microtile pattern is not reusable.
struct XgTileOffsets {
    std::array<INT32,64> relative{};
    std::vector<UINT32> bases;
    bool initialize(std::span<const UINT32> offsets,UINT width,UINT height,UINT samples) {
        if(width<8 || height<8 || offsets.size()!=SIZE_T(width)*height*samples)return false;
        std::array<INT32,64> pattern{};
        for(UINT y=0;y<8;++y)for(UINT x=0;x<8;++x) {
            const INT64 delta=INT64(offsets[(SIZE_T(y)*width+x)*samples])-offsets[0];
            if(delta<INT32_MIN || delta>INT32_MAX)return false;
            pattern[y*8+x]=INT32(delta);
        }
        const UINT columns=(width+7)/8;
        std::vector<UINT32> compact(SIZE_T(columns)*((height+7)/8)*samples);
        for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x)for(UINT sample=0;sample<samples;++sample) {
            const auto base=offsets[(SIZE_T(y&~7u)*width+(x&~7u))*samples+sample];
            if(INT64(base)+pattern[(y%8)*8+x%8]!=offsets[(SIZE_T(y)*width+x)*samples+sample])return false;
            compact[(SIZE_T(y/8)*columns+x/8)*samples+sample]=base;
        }
        relative=pattern;bases=std::move(compact);return true;
    }
    template<UINT Element>
    void copy(bool into_tiled,void* linear,void* tiled,UINT width,UINT height,UINT samples,UINT pitch,UINT stride,bool stencil) const {
        const UINT columns=(width+7)/8;
        for(UINT ty=0;ty<(height+7)/8;++ty)for(UINT tx=0;tx<columns;++tx)for(UINT sample=0;sample<samples;++sample) {
            const auto base=bases[(SIZE_T(ty)*columns+tx)*samples+sample];
            const UINT rows=(std::min)(8u,height-ty*8),count=(std::min)(8u,width-tx*8);
            for(UINT y=0;y<rows;++y) {
                auto* row=static_cast<BYTE*>(linear)+SIZE_T(ty*8+y)*pitch+(SIZE_T(tx*8)*samples+sample)*stride;
                const auto element=[&](UINT x) {
                    auto* a=row+SIZE_T(x)*samples*stride;
                    auto* b=static_cast<BYTE*>(tiled)+SIZE_T(INT64(base)+relative[y*8+x]);
                    std::memcpy(into_tiled ? b:a,into_tiled ? a:b,Element);
                    if(stencil && !into_tiled)std::memset(a+1,0,3);
                };
                if(count==8) {element(0);element(1);element(2);element(3);element(4);element(5);element(6);element(7);}
                else for(UINT x=0;x<count;++x)element(x);
            }
        }
    }
};
struct XgTextureContext {
    std::shared_ptr<Image> module;
    void* computer = nullptr;
    UINT width = 0, height = 0, mips = 0, arrays = 0, block = 0, bytes_per_block = 0, samples = 1;
    SIZE_T bytes = 0;
    bool modern = false, volume = false;
    std::array<UINT,15> descriptor{};
    // Per-subresource byte offsets from the original texel-address getter,
    // verified once against the original copy; empty means use XG copy.
    std::mutex offsets_mutex;
    std::vector<std::vector<UINT32>> offsets;
    std::vector<unsigned char> offsets_state; // 0 unseen, 1 seen once, 2 verified, 3 refused
    std::vector<TitleTextureRange> subresource_ranges;
    struct Plane { UINT64 offset = 0, bytes = 0; } htile, depth, stencil;
    std::array<void*,2> typed_computers{};
    std::array<std::vector<UINT32>,2> depth_offsets;
    std::array<XgTileOffsets,2> depth_tiles;
    unsigned char depth_offsets_state = 0;
    UINT htile_pitch_tiles = 0; // Nonzero only for the linear P4_16x16 HTILE map below.
    ~XgTextureContext() {
        for (auto* typed:typed_computers) if (typed) reinterpret_cast<ULONG (*)(void*)>((*static_cast<void***>(typed))[1])(typed);
        if (computer) reinterpret_cast<ULONG (*)(void*)>((*static_cast<void***>(computer))[1])(computer);
    }
};
// Pure address metadata: the pinned XG revision and complete creator descriptor
// determine the mapping. No texture bytes, GPU objects or ownership survive here.
using XgOffsetsKey=std::tuple<bool,std::array<UINT,15>,UINT,SIZE_T>;
struct XgOffsetsEntry { std::vector<UINT32> values; UINT64 used=0; bool single_output=false; };
std::mutex xg_offsets_cache_mutex;
std::map<XgOffsetsKey,XgOffsetsEntry> xg_offsets_cache;
SIZE_T xg_offsets_cache_bytes=0;
UINT64 xg_offsets_cache_clock=0;
constexpr SIZE_T xg_offsets_budget=64u*1024*1024;
// Transient render targets can retire after their only copy. A repeat is
// just a hint to run the original verification, never a source of addresses.
bool repeated_xg_output(const XgTextureContext& context,UINT subresource) {
    if(context.samples!=1 || context.htile.bytes)return false;
    std::lock_guard lock(xg_offsets_cache_mutex);
    static std::array<XgOffsetsKey,64> recent{};
    static SIZE_T next=0;
    const XgOffsetsKey key{context.modern,context.descriptor,subresource,context.bytes};
    if(std::find(recent.begin(),recent.end(),key)!=recent.end())return true;
    recent[next]=key;
    next=(next+1)%recent.size();
    return false;
}
bool restore_xg_offsets(XgTextureContext& context,UINT subresource,bool for_transfer=false) try {
    if(context.volume || context.samples!=1 || context.block!=1 || context.htile.bytes)return false;
    std::vector<UINT32> values;
    {
        std::lock_guard lock(xg_offsets_cache_mutex);
        auto found=xg_offsets_cache.find({context.modern,context.descriptor,subresource,context.bytes});
        if(found==xg_offsets_cache.end())return false;
        // A repeated descriptor with just one output per lifetime benefits
        // from verified CPU scatter. Defer allocating a GPU transfer until
        // this particular context actually uses its offsets.
        if(for_transfer && found->second.single_output)return false;
        values=found->second.values;
        found->second.used=++xg_offsets_cache_clock;
    }
    if(context.offsets_state.empty()) {
        std::vector<std::vector<UINT32>> offsets(SIZE_T(context.mips)*context.arrays);
        std::vector<unsigned char> states(offsets.size(),0);
        offsets[subresource]=std::move(values);states[subresource]=2;
        context.offsets.swap(offsets);context.offsets_state.swap(states);
    } else {
        context.offsets[subresource]=std::move(values);context.offsets_state[subresource]=2;
    }
    return true;
} catch(const std::bad_alloc&) { return false; }
void remember_xg_offsets(const XgTextureContext& context,UINT subresource,bool single_output) try {
    constexpr SIZE_T budget=xg_offsets_budget;
    if(context.volume || context.samples!=1 || context.block!=1 || context.htile.bytes)return;
    const auto& values=context.offsets[subresource];
    const SIZE_T bytes=values.size()*sizeof(UINT32);
    if(!bytes || bytes>budget)return;
    const XgOffsetsKey key{context.modern,context.descriptor,subresource,context.bytes};
    std::lock_guard lock(xg_offsets_cache_mutex);
    if(xg_offsets_cache.contains(key))return;
    XgOffsetsEntry entry{values,++xg_offsets_cache_clock,single_output};
    while(!xg_offsets_cache.empty() && (xg_offsets_cache_bytes+bytes>budget || xg_offsets_cache.size()>=4096)) {
        auto oldest=std::min_element(xg_offsets_cache.begin(),xg_offsets_cache.end(),
            [](const auto& a,const auto& b){return a.second.used<b.second.used;});
        xg_offsets_cache_bytes-=oldest->second.values.size()*sizeof(UINT32);
        xg_offsets_cache.erase(oldest);
    }
    xg_offsets_cache.emplace(key,std::move(entry));xg_offsets_cache_bytes+=bytes;
} catch(const std::bad_alloc&) {}
HRESULT xg_subresource_range(void* opaque,UINT subresource,TitleTextureRange* out) try {
    auto* context=static_cast<XgTextureContext*>(opaque);
    if(!context || !out || subresource>=context->mips*context->arrays)return E_INVALIDARG;
    if(context->volume || context->samples!=1 || context->htile.bytes)return DXGI_ERROR_UNSUPPORTED;
    std::lock_guard lock(context->offsets_mutex);
    if(context->subresource_ranges.empty())context->subresource_ranges.resize(SIZE_T(context->mips)*context->arrays);
    auto& range=context->subresource_ranges[subresource];
    if(!range.size) {
        using Address=UINT64(*)(void*,UINT,UINT,UINT64,UINT,UINT,UINT);
        const auto address=reinterpret_cast<Address>((*static_cast<void***>(context->computer))[context->modern ? 6:4]);
        const UINT mip=subresource%context->mips,width=(std::max)(1u,context->width>>mip),height=(std::max)(1u,context->height>>mip);
        UINT64 first=UINT64_MAX,last=0;
        const UINT columns=(width+context->block-1)/context->block,rows=(height+context->block-1)/context->block;
        for(UINT y=0;y<rows;++y)for(UINT x=0;x<columns;++x) {
            const auto at=address(context->computer,0,mip,x,y,subresource/context->mips,0);
            if(at>context->bytes || context->bytes-at<context->bytes_per_block)return E_INVALIDARG;
            first=(std::min)(first,at);last=(std::max)(last,at+context->bytes_per_block);
        }
        range={SIZE_T(first),SIZE_T(last-first)};
    }
    *out=range;return S_OK;
}catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
HRESULT typed_buffer_format(DXGI_FORMAT format,UINT& element,UINT& encoding) {
    const auto module=xg_module.load();
    if(!module || !xg_initialized)return E_UNEXPECTED;
    XgTextureContext context;context.module=module;
    using Optimal=UINT(*)(UINT,DXGI_FORMAT,UINT,UINT,UINT,UINT,UINT,UINT);
    using Create=HRESULT(*)(const void*,void**);
    const auto optimal=reinterpret_cast<Optimal>(module->find_export("XGComputeOptimalTileMode"));
    const auto create=reinterpret_cast<Create>(module->find_export("XGCreateTexture2DComputer"));
    if(!optimal || !create)return E_NOINTERFACE;
    const UINT tile=optimal(3,format,1,1,1,1,D3D11_BIND_SHADER_RESOURCE,0);
    if(tile==UINT_MAX)return DXGI_ERROR_UNSUPPORTED;
    std::array<UINT,15> desc{1,1,1,1,UINT(format),1,0,0,0,0,0,0,0,tile,0};
    HRESULT hr=create(desc.data(),&context.computer);if(FAILED(hr))return hr;
    if(!context.computer)return E_UNEXPECTED;
    std::array<BYTE,0x1740+16> layout;layout.fill(0x5a);
    using Layout=HRESULT(*)(void*,void*);
    hr=reinterpret_cast<Layout>((*static_cast<void***>(context.computer))[2])(context.computer,layout.data());
    if(FAILED(hr))return hr;
    const SIZE_T size=xg_modern ? 0x1740:0xd40;
    if(!std::all_of(layout.begin()+size,layout.begin()+size+16,[](BYTE v){return v==0x5a;}))return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    UINT planes=0;std::memcpy(&planes,layout.data()+20,4);std::memcpy(&element,layout.data()+56,4);
    if(planes!=1 || !element || element>16)return DXGI_ERROR_UNSUPPORTED;
    std::array<UINT,8> srd{};std::memcpy(srd.data(),static_cast<BYTE*>(context.computer)+0x10,sizeof srd);
    const UINT data=(srd[1]>>20)&63,numeric=(srd[1]>>26)&15;
    if(!data || data>14 || numeric>7)return DXGI_ERROR_UNSUPPORTED;
    // XG supplies format/selectors; original UMD 11295 180099860 packs the corresponding buffer SRD.
    encoding=(srd[3]&0xfff)|(numeric<<12)|(data<<15);
    return S_OK;
}
// HTILE word of 8x8 tile (tx,ty) for a linear HTILE surface with PIPE_CONFIG P4_16x16 and
// 256-byte pipe interleave: AMD addrlib SiLib::HwlComputeXmaskAddrFromCoord (factor 1, isLinear,
// MIT). UMD 11295 18009de20 selects linear HTILE; XG 11295 reports the pipe configuration.
// The per-tile map itself is the public AMD model, not verified against original code.
UINT64 htile_linear_p4_16x16_word(UINT tx,UINT ty,UINT pitch_tiles) {
    const auto bit=[](UINT v,UINT i){return (v>>i)&1u;};
    UINT64 micro=(UINT64(tx>>2)+UINT64(ty>>2)*(pitch_tiles>>2))<<2;
    micro+=(bit(tx,1)<<1)|(bit(tx,1)^bit(ty,0));
    const UINT pipe=(bit(tx,0)^bit(ty,0)^bit(tx,1))|((bit(tx,1)^bit(ty,1))<<1);
    return micro%64+UINT64(pipe)*64+(micro/64)*256; // 2048-bit interleave = 64 words, 4 pipes.
}
HRESULT copy_xg_texture(void* opaque, bool into_tiled, void* linear, void* tiled,
                       UINT subresource, UINT row_pitch, UINT slice_pitch,const TitleGpuClearState* clear) {
    auto* context = static_cast<XgTextureContext*>(opaque);
    if (!context || !linear || !tiled || subresource >= context->mips * context->arrays) return E_INVALIDARG;
    struct CopyTiming {
        XgTextureContext* context; bool into; LONGLONG started;
        ~CopyTiming() {
            if(!started) return;
            const auto elapsed=timing_ms(timing_tick()-started);
            static std::atomic<UINT> observations{0};
            if(elapsed>50 && observations.fetch_add(1)<64)
                std::fprintf(stderr,"xone-era: slow XG copy %ux%u samples=%u element=%u depth=%u into=%u %.3f ms\n",
                    context->width,context->height,context->samples,context->bytes_per_block,context->htile.bytes!=0,into,elapsed);
        }
    } timing{context,into_tiled,frame_timing() ? timing_tick() : 0};
    const UINT mip = subresource % context->mips;
    const UINT width = (std::max)(1u, context->width >> mip), height = (std::max)(1u, context->height >> mip);
    const UINT row_bytes = ((width + context->block - 1) / context->block) * context->bytes_per_block * context->samples;
    const UINT rows = (height + context->block - 1) / context->block;
    if (row_pitch < row_bytes || UINT64(row_pitch) * rows > slice_pitch) return E_INVALIDARG;
    if (context->htile.bytes) {
        // Original typed R32/R8 computers have the same physical sample order,
        // while the combined depth computer publishes no shader SRD.
        using Address = UINT64 (*)(void*,UINT,UINT,UINT64,UINT,UINT,UINT);
        const UINT32 expanded=context->stencil.bytes ? 0xfffff3ffu : 0xfffc000fu;
        auto* metadata = static_cast<unsigned char*>(tiled) + context->htile.offset;
        if(!into_tiled) {
            UINT32 first=0;std::memcpy(&first,metadata,4);
            // With stencil, word 0 is ZMask 0 and SMem 0 with a zero HiZ range: both planes hold the known clear.
            const bool stencil_cleared=context->stencil.bytes && context->bytes_per_block==8 && clear && (clear->known&3)==3 && clear->depth==0 && first==0;
            if(stencil_cleared || (first!=expanded && !context->stencil.bytes && context->bytes_per_block==4 && clear && (clear->known&1) &&
                ((clear->depth==0 && first==0) || (clear->depth==0x3f800000u && first==0xfffffff0u)))) {
                // GCN ZMask=0 uses DB_DEPTH_CLEAR. Only proven exact 0/1 clears are decoded.
                bool uniform=true;
                for(SIZE_T at=0;uniform && at<context->htile.bytes;at+=4) {
                    UINT32 word=0;std::memcpy(&word,metadata+at,4);
                    if(word!=first) {
                        uniform=false;
                        if(graphics_diagnostics.load()) std::fprintf(stderr,"xone-era: non-uniform fast-clear HTILE first=0x%08X word=0x%08X offset=%llu clear=0x%08X\n",first,word,UINT64(at),clear->depth);
                        // Mixed cleared/expanded tiles continue to the per-tile decoder when its map applies.
                        if(!context->htile_pitch_tiles || context->samples!=1) return DXGI_ERROR_UNSUPPORTED;
                    }
                }
                if(uniform) {
                    const UINT64 element=stencil_cleared ? UINT64(clear->stencil)<<32 | clear->depth : clear->depth;
                    for(UINT y=0;y<height;++y) for(UINT x=0;x<width*context->samples;++x)
                        std::memcpy(static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch+SIZE_T(x)*context->bytes_per_block,&element,context->bytes_per_block);
                    return S_OK; // The compressed clear is authoritative; base-plane bytes may be stale.
                }
            }
            // Every depth-only tile expanded (ZMask 15) reads the raw plane; a uniform plane (e.g. a DMA fill to 1.0)
            // therefore decodes to that value at every texel without per-texel address lookups.
            if(!context->stencil.bytes && context->bytes_per_block==4 && context->samples==1 && context->mips==1 && context->arrays==1 &&
                !context->volume && context->htile.offset+context->htile.bytes<=context->bytes && !(context->bytes&3) && !(context->htile.offset&3)) {
                bool expanded_tiles=true;
                for(SIZE_T at=0;expanded_tiles && at<context->htile.bytes;at+=4) {
                    UINT32 word;std::memcpy(&word,metadata+at,4);expanded_tiles=(word&15u)==15u;
                }
                const auto* base=static_cast<const unsigned char*>(tiled);
                UINT32 value=0;const SIZE_T first_plane=context->htile.offset ? 0:SIZE_T(context->htile.bytes);
                bool uniform=expanded_tiles && first_plane<context->bytes;
                if(uniform)std::memcpy(&value,base+first_plane,4);
                for(SIZE_T at=0;uniform && at<context->bytes;at+=4) {
                    if(at>=context->htile.offset && at<context->htile.offset+context->htile.bytes) {at=SIZE_T(context->htile.offset+context->htile.bytes)-4;continue;}
                    UINT32 word;std::memcpy(&word,base+at,4);uniform=word==value;
                }
                if(uniform) {
                    for(UINT y=0;y<height;++y) {
                        auto* row=static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch;
                        for(UINT x=0;x<width;++x)std::memcpy(row+SIZE_T(x)*4,&value,4);
                    }
                    return S_OK;
                }
            }
        }
        // Tiles mixing a proven fast clear (ZMask 0) with expanded tiles: decode per tile.
        const UINT32 cleared_tag=clear && (clear->known&1) ? (clear->depth==0 ? 0u : clear->depth==0x3f800000u ? 0xfffffff0u : expanded) : expanded;
        const bool per_tile=!into_tiled && !(clear && clear->bypass_htile) && context->htile_pitch_tiles && cleared_tag!=expanded &&
            !context->stencil.bytes && context->samples==1;
        bool any_cleared=false;
        // A proven fast clear above still wins; otherwise non-depth-block reads take the raw planes.
        if (!into_tiled && !(clear && clear->bypass_htile)) for (SIZE_T at=0;at<context->htile.bytes;at+=4) {
            UINT32 word; std::memcpy(&word,metadata+at,4);
            if (per_tile && word==cleared_tag) {any_cleared=true;continue;}
            // Reference 140570df0 supplies a conservative initialization word, not the
            // only expanded state. AMD PAL Gfx9Htile::GetInitialValue identifies the
            // low four ZMask bits as compression; the remaining depth-only bits are HiZ bounds.
            const bool expanded_depth=!context->stencil.bytes && (word&15u)==15u;
            if (word!=expanded && !expanded_depth) {
                {static std::atomic<UINT> TMPH{0};if(TMPH.fetch_add(1)<20)std::fprintf(stderr,"xone-era: TMPHTILE word=0x%08X expanded=0x%08X offset=%llu samples=%u stencil=%zu bpb=%u %ux%u clear=%u depth=0x%08X bypass=%u pitch_tiles=%u\n",word,expanded,UINT64(at),context->samples,SIZE_T(context->stencil.bytes),context->bytes_per_block,width,height,clear?clear->known:99u,clear?clear->depth:0u,clear?UINT(clear->bypass_htile):9u,UINT(context->htile_pitch_tiles));}
                return DXGI_ERROR_UNSUPPORTED;
            }
        }
        // Memoize the original immutable address getter, including every MSAA sample.
        const std::array<std::vector<UINT32>,2>* tables=nullptr;
        {
            std::lock_guard lock(context->offsets_mutex);
            auto& state=context->depth_offsets_state;
            const SIZE_T count=SIZE_T(width)*height*context->samples;
            const UINT planes=context->stencil.bytes ? 2 : 1;
            if(state==1) {
                state=3;
                if(count<=((64u<<20)/sizeof(UINT32))/planes && context->bytes<=UINT32_MAX) try {
                    std::array<std::vector<UINT32>,2> offsets;
                    for(UINT plane=0;plane<planes;++plane) {
                        const auto& bounds=plane ? context->stencil : context->depth;
                        const UINT element=plane ? 1 : (context->stencil.bytes ? 4 : context->bytes_per_block);
                        const auto address=reinterpret_cast<Address>((*static_cast<void***>(context->typed_computers[plane]))[4]);
                        offsets[plane].resize(count);
                        for(UINT y=0;y<height;++y) for(UINT x=0;x<width;++x) for(UINT sample=0;sample<context->samples;++sample) {
                            const UINT64 relative=address(context->typed_computers[plane],0,0,x,y,0,sample);
                            if(relative>bounds.bytes || element>bounds.bytes-relative) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
                            offsets[plane][(SIZE_T(y)*width+x)*context->samples+sample]=UINT32(bounds.offset+relative);
                        }
                    }
                    for(UINT plane=0;plane<planes;++plane)
                        if(context->depth_tiles[plane].initialize(offsets[plane],width,height,context->samples)) {
                            static std::atomic<UINT> observations{0};
                            if(graphics_diagnostics.load() && observations.fetch_add(1)<16)
                                std::fprintf(stderr,"xone-era: XG depth offsets verified 8x8 plane=%u samples=%u entries=%zu tiles=%zu\n",
                                    plane,context->samples,offsets[plane].size(),context->depth_tiles[plane].bases.size());
                            std::vector<UINT32>{}.swap(offsets[plane]);
                        }
                    context->depth_offsets=std::move(offsets);state=2;
                } catch(const std::bad_alloc&) {} // Keep the original getter when the cache cannot fit.
            } else if(state==0) state=1;
            if(state==2) tables=&context->depth_offsets;
        }
        // Validate every offset before touching the destination; cached offsets were validated at publication.
        for (UINT pass=0;pass<2;++pass) for (UINT plane=1;plane<(context->stencil.bytes ? 3u : 2u);++plane) {
            if(!pass && tables) continue;
            const auto& bounds = plane==1 ? context->depth : context->stencil;
            const UINT element = plane==1 ? (context->stencil.bytes ? 4 : context->bytes_per_block) : 1;
            const auto& tiles=context->depth_tiles[plane-1];
            if(pass && tables && !tiles.bases.empty()) {
                auto* destination=static_cast<BYTE*>(linear)+(plane==1 ? 0:4);
                auto* source=static_cast<BYTE*>(tiled);
                if(element==4)tiles.copy<4>(into_tiled,destination,source,width,height,context->samples,row_pitch,context->bytes_per_block,false);
                else if(element==2)tiles.copy<2>(into_tiled,destination,source,width,height,context->samples,row_pitch,context->bytes_per_block,false);
                else tiles.copy<1>(into_tiled,destination,source,width,height,context->samples,row_pitch,context->bytes_per_block,true);
                continue;
            }
            auto* typed = context->typed_computers[plane-1];
            const auto address = reinterpret_cast<Address>((*static_cast<void***>(typed))[4]);
            for (UINT y=0;y<height;++y) for (UINT x=0;x<width;++x) for (UINT sample=0;sample<context->samples;++sample) {
                UINT64 at;
                if(tables) at=(*tables)[plane-1][(SIZE_T(y)*width+x)*context->samples+sample];
                else {
                    const UINT64 relative = address(typed,0,0,x,y,0,sample);
                    if (relative>bounds.bytes || element>bounds.bytes-relative)
                        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
                    at=bounds.offset+relative;
                }
                if (!pass) continue;
                auto* a = static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch+(SIZE_T(x)*context->samples+sample)*context->bytes_per_block+(plane==1 ? 0 : 4);
                auto* b = static_cast<unsigned char*>(tiled)+at;
                std::memcpy(into_tiled ? b : a,into_tiled ? a : b,element);
                if (!into_tiled && plane==2) std::memset(a+1,0,3);
            }
        }
        if (any_cleared) {
            // Cleared tiles read DB_DEPTH_CLEAR; their base-plane bytes are stale.
            const UINT element=context->bytes_per_block;
            const UINT32 value32=clear->depth;const UINT16 value16=clear->depth ? 0xffffu : 0u;
            for (UINT ty=0;ty<(height+7)/8;++ty) for (UINT tx=0;tx<(width+7)/8;++tx) {
                UINT32 word;std::memcpy(&word,metadata+SIZE_T(htile_linear_p4_16x16_word(tx,ty,context->htile_pitch_tiles))*4,4);
                if (word!=cleared_tag) continue;
                for (UINT y=ty*8;y<(std::min)(ty*8+8,height);++y) for (UINT x=tx*8;x<(std::min)(tx*8+8,width);++x)
                    std::memcpy(static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch+SIZE_T(x)*element,element==4 ? static_cast<const void*>(&value32) : &value16,element);
            }
        }
        if (into_tiled) for (SIZE_T at=0;at<context->htile.bytes;at+=4) {
            std::memcpy(metadata+at,&expanded,4);
        }
        return S_OK;
    }
    if (context->samples > 1) {
        // Original CopyInto/FromSubresource at 2b40/2fa0 hardcodes sample 0.
        // Slot 4 (2a70) accepts the sample index and returns its exact byte offset.
        using Address = UINT64 (*)(void*, UINT, UINT, UINT64, UINT, UINT, UINT);
        const auto address = reinterpret_cast<Address>((*static_cast<void***>(context->computer))[context->modern ? 6 : 4]);
        const std::vector<UINT32>* table=nullptr;
        {
            std::lock_guard lock(context->offsets_mutex);
            if(context->offsets_state.empty()) {
                context->offsets_state.assign(SIZE_T(context->mips)*context->arrays,0);
                context->offsets.resize(context->offsets_state.size());
            }
            auto& state=context->offsets_state[subresource];
            if(state==1) {
                state=3;
                const SIZE_T count=SIZE_T(width)*height*context->samples;
                SIZE_T cached=0;for(const auto& offsets:context->offsets)cached+=offsets.size();
                if(count<=((64u<<20)/sizeof(UINT32))-cached && context->bytes<=UINT32_MAX) try {
                    std::vector<UINT32> offsets(count);
                    for(UINT y=0;y<height;++y) for(UINT x=0;x<width;++x) for(UINT sample=0;sample<context->samples;++sample) {
                        const UINT64 at=address(context->computer,0,mip,x,y,subresource/context->mips,sample);
                        if(at>context->bytes || context->bytes-at<context->bytes_per_block)return E_INVALIDARG;
                        offsets[(SIZE_T(y)*width+x)*context->samples+sample]=UINT32(at);
                    }
                    context->offsets[subresource]=std::move(offsets);state=2;
                } catch(const std::bad_alloc&) {} // Keep the original getter when the bounded cache cannot fit.
            } else if(state==0)state=1;
            if(state==2)table=&context->offsets[subresource];
        }
        // Keep original per-sample addresses/bounds; specialize the same raw copies as the single-sample path.
        const auto transfer=[&]<UINT E>() -> HRESULT {
            const UINT element=E ? E:context->bytes_per_block;
            for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x)for(UINT sample=0;sample<context->samples;++sample) {
                const UINT64 offset=table ? (*table)[(SIZE_T(y)*width+x)*context->samples+sample] :
                    address(context->computer,0,mip,x,y,subresource/context->mips,sample);
                if(offset>context->bytes || context->bytes-offset<element)return E_INVALIDARG;
                auto* a=static_cast<unsigned char*>(linear)+SIZE_T(y)*row_pitch+(SIZE_T(x)*context->samples+sample)*element;
                auto* b=static_cast<unsigned char*>(tiled)+offset;
                std::memcpy(into_tiled ? b:a,into_tiled ? a:b,element);
            }
            return S_OK;
        };
        switch(context->bytes_per_block) {
        case 1:return transfer.template operator()<1>();
        case 2:return transfer.template operator()<2>();
        case 4:return transfer.template operator()<4>();
        case 8:return transfer.template operator()<8>();
        case 16:return transfer.template operator()<16>();
        default:return transfer.template operator()<0>();
        }
    }
    // Slots 5/6 at 180002b40/180002fa0: tiled destination / linear destination.
    using Copy = HRESULT (*)(void*, void*, UINT, UINT, const void*, UINT, UINT);
    const auto functions = *static_cast<void***>(context->computer);
    const auto copy = reinterpret_cast<Copy>(functions[context->modern ? (into_tiled ? 8 : 9) : (into_tiled ? 5 : 6)]);
    // Repeated copies (render targets refreshed every submission) use the same
    // XG mapping memoized per texel; one-shot uploads keep the original copy.
    const std::vector<UINT32>* table = nullptr;
    if (context->block == 1 && !context->volume && context->bytes <= UINT32_MAX) {
        std::lock_guard lock(context->offsets_mutex);
        try {
            if (context->offsets_state.empty()) {
                std::vector<std::vector<UINT32>> offsets(SIZE_T(context->mips)*context->arrays);
                std::vector<unsigned char> states(offsets.size(),0);
                context->offsets.swap(offsets);context->offsets_state.swap(states);
            }
            auto& state = context->offsets_state[subresource];
            if(state<2)restore_xg_offsets(*context,subresource);
            const bool single_output=!state && into_tiled && context->bytes<=xg_offsets_budget &&
                UINT64(width)*height<=xg_offsets_budget/sizeof(UINT32) && repeated_xg_output(*context,subresource);
            if (state == 1 || single_output) {
                // Second use: derive offsets, then prove them against the original copy.
                using Address = UINT64 (*)(void*, UINT, UINT, UINT64, UINT, UINT, UINT);
                const auto address = reinterpret_cast<Address>(functions[context->modern ? 6 : 4]);
                const UINT element = context->bytes_per_block;
                std::vector<UINT32> offsets(SIZE_T(width) * height);
                bool valid = true;
                for (UINT y = 0; valid && y < height; ++y) for (UINT x = 0; x < width; ++x) {
                    const UINT64 offset = address(context->computer, 0, mip, x, y, subresource / context->mips, 0);
                    if (offset > context->bytes || context->bytes - offset < element) { valid = false; break; }
                    offsets[SIZE_T(y) * width + x] = UINT32(offset);
                }
                if (valid) {
                    std::vector<unsigned char> pattern(context->bytes), expected(SIZE_T(width) * element * height), actual(expected.size());
                    for (SIZE_T i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<unsigned char>((i * 2654435761ull) >> 13);
                    const UINT pitch = width * element;
                    valid = SUCCEEDED(reinterpret_cast<Copy>(functions[context->modern ? 9 : 6])(context->computer, expected.data(), 0,
                        subresource, pattern.data(), pitch, pitch * height));
                    for (SIZE_T i = 0; valid && i < offsets.size(); ++i) std::memcpy(actual.data() + i * element, pattern.data() + offsets[i], element);
                    valid = valid && expected == actual;
                }
                if (valid) context->offsets[subresource] = std::move(offsets);
                state = valid ? 2 : 3;
                if(valid)remember_xg_offsets(*context,subresource,single_output);
                if (!valid && graphics_diagnostics.load())
                    std::fprintf(stderr, "xone-era: XG offset table refused for subresource %u; using original copy\n", subresource);
            } else if (state == 0) state = 1;
            if (state == 2) table = &context->offsets[subresource];
        } catch (const std::bad_alloc&) {}
    }
    if (table) {
        const UINT element = context->bytes_per_block;
        auto* t = static_cast<unsigned char*>(tiled);
        for (UINT y = 0; y < height; ++y) {
            auto* row = static_cast<unsigned char*>(linear) + SIZE_T(y) * row_pitch;
            const UINT32* o = table->data() + SIZE_T(y) * width;
            // Constant-size copies inline; contiguous texels of one micro-tile row (8+ bytes) move together.
            const auto texels=[&]<UINT E>() {
                constexpr UINT K=2;
                for (UINT x=0;x<width;) {
                    bool run=x+K<=width;
                    for (UINT i=1;run && i<K;++i) run=o[x+i]==o[x]+i*E;
                    if (run) into_tiled ? std::memcpy(t+o[x],row+SIZE_T(x)*E,K*E) : std::memcpy(row+SIZE_T(x)*E,t+o[x],K*E);
                    else into_tiled ? std::memcpy(t+o[x],row+SIZE_T(x)*E,E) : std::memcpy(row+SIZE_T(x)*E,t+o[x],E);
                    x+=run ? K : 1;
                }
            };
            switch (element) {
            case 1: texels.template operator()<1>(); break;
            case 2: texels.template operator()<2>(); break;
            case 4: texels.template operator()<4>(); break;
            case 8: texels.template operator()<8>(); break;
            case 16: texels.template operator()<16>(); break;
            default:
                for (UINT x = 0; x < width; ++x) into_tiled ? std::memcpy(t + o[x], row + SIZE_T(x) * element, element)
                                                            : std::memcpy(row + SIZE_T(x) * element, t + o[x], element);
            }
        }
        return S_OK;
    }
    return copy(context->computer, into_tiled ? tiled : linear, 0, subresource,
                into_tiled ? linear : tiled, row_pitch, slice_pitch);
}
}

namespace {
HRESULT rebase_texture_uav_descriptor(Texture* texture,UINT mip,UINT first,UINT count,std::array<UINT32,8>& descriptor) {
    const auto& layout=texture->layout;
    auto* context=static_cast<XgTextureContext*>(layout.context.get());
    if(!context || !context->computer || mip>=context->mips || !count)return DXGI_ERROR_UNSUPPORTED;
    // UMD 11295 18009b2f0/18009a450 rebases UAV mips; SRV base/last-mip fields cannot describe this view.
    descriptor[1]&=0xfff000ffu;
    descriptor[3]&=~0xff000u;
    if(mip) {
        if(context->modern)return DXGI_ERROR_UNSUPPORTED;
        std::array<BYTE,0xd40+16> raw;raw.fill(0x5a);
        const auto get_layout=reinterpret_cast<HRESULT(*)(void*,void*)>((*static_cast<void***>(context->computer))[2]);
        const HRESULT hr=get_layout(context->computer,raw.data());if(FAILED(hr))return hr;
        if(!std::all_of(raw.begin()+0xd40,raw.end(),[](BYTE value){return value==0x5a;}))return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        UINT planes=0,pitch=0,alignment=0,tile=0;UINT64 offset=0;
        std::memcpy(&planes,raw.data()+20,4);
        const auto* record=raw.data()+64+mip*72;
        std::memcpy(&offset,record+8,8);std::memcpy(&pitch,record+24,4);
        std::memcpy(&alignment,record+32,4);std::memcpy(&tile,record+64,4);
        if(planes!=1 || offset>=layout.bytes || (offset&255) || !pitch || pitch>16384 || !alignment || alignment>(1u<<21) ||
            (alignment&(alignment-1)) || tile>31)return DXGI_ERROR_UNSUPPORTED;
        const UINT width=(std::max)(1u,UINT(layout.resource_desc.Width)>>mip),height=(std::max)(1u,layout.resource_desc.Height>>mip);
        descriptor[0]+=UINT32(offset>>8);
        descriptor[2]=(descriptor[2]&0xf0000000u)|(width-1)|((height-1)<<14);
        descriptor[3]=(descriptor[3]&~0x1f00000u)|(tile<<20);
        descriptor[4]=(descriptor[4]&~0x7ffe000u)|((pitch-1)<<13);
        descriptor[7]=(descriptor[7]&~31u)|std::countr_zero(alignment);
        if(texture->volume)descriptor[4]=(descriptor[4]&~0x1fffu)|((std::max)(1u,UINT(layout.resource_desc.DepthOrArraySize)>>mip)-1);
    }
    if(texture->volume)descriptor[3]=(descriptor[3]&0x0fffffffu)|0xd0000000u;
    descriptor[5]=(descriptor[5]&~0x3ffffffu)|first|((first+count-1)<<13);
    return S_OK;
}
HRESULT verified_xg_offsets(void* opaque,const UINT32** values,std::size_t* count) {
    if(!values || !count)return E_POINTER;*values=nullptr;*count=0;
    auto* context=static_cast<XgTextureContext*>(opaque);
    if(!context || context->volume || context->block!=1 || (context->bytes_per_block!=1 && context->bytes_per_block!=4) || context->samples!=1 ||
        context->mips!=1 || context->arrays!=1 || context->htile.bytes)return S_FALSE;
    std::lock_guard lock(context->offsets_mutex);
    if(context->offsets_state.empty() || context->offsets_state[0]<2)restore_xg_offsets(*context,0,true);
    if(context->offsets_state.empty() || context->offsets_state[0]!=2)return S_FALSE;
    *values=context->offsets[0].data();*count=context->offsets[0].size();return S_OK;
}
HRESULT verified_xg_sample_offsets(void* opaque,TitleTextureSampleOffsets* out) {
    if(!out)return E_POINTER;*out={};
    auto* context=static_cast<XgTextureContext*>(opaque);
    if(!context || context->modern || context->volume || context->mips!=1 || context->arrays!=1 || context->samples<2)return S_FALSE;
    std::lock_guard lock(context->offsets_mutex);
    const SIZE_T count=SIZE_T(context->width)*context->height*context->samples;
    if(!context->htile.bytes) {
        if(context->block!=1 || (context->bytes_per_block!=4 && context->bytes_per_block!=8) ||
            context->offsets_state.empty() || context->offsets_state[0]!=2 || context->offsets[0].size()!=count)return S_FALSE;
        out->planes[0]=context->offsets[0].data();out->count=count;
        out->element_bytes=context->bytes_per_block;out->depth_stencil=false;return S_OK;
    }
    if(context->bytes_per_block!=8 || !context->stencil.bytes)return S_FALSE;
    if(context->depth_offsets_state!=2 || context->depth_offsets[0].size()!=count || context->depth_offsets[1].size()!=count)return S_FALSE;
    out->planes={context->depth_offsets[0].data(),context->depth_offsets[1].data()};out->count=count;
    out->htile_offset=SIZE_T(context->htile.offset);out->htile_bytes=SIZE_T(context->htile.bytes);
    out->expanded_htile=0xfffff3ffu; // Same three-plane expansion as copy_xg_texture.
    return S_OK;
}
}
static HRESULT create_xg_texture_layout_impl(UINT width, UINT height, UINT depth, UINT mips, UINT arrays, DXGI_FORMAT format,
                                             UINT tile_mode, UINT bind_flags, UINT samples, TitleTextureLayout& out) {
    out = {};
    const auto module = xg_module.load();
    if (!module || !xg_initialized) return E_UNEXPECTED;
    if (!width || !height || width > 16384 || height > 16384 || !arrays || arrays > 2048) return E_INVALIDARG;
    if (depth > 2048 || (depth && (width > 2048 || height > 2048 || arrays != 1))) return E_INVALIDARG;
    const UINT levels = std::bit_width((std::max)((std::max)(width, height), depth));
    if (!mips) mips = levels;
    if (mips > levels || mips > 15) return E_INVALIDARG;
    if (!samples || samples > 8 || (samples & (samples - 1)) || (samples > 1 && (mips != 1 || depth))) return E_INVALIDARG;
    // 4x4 block formats (reference 1401ca160 keeps the native format); XG's own copy knows each block layout.
    // BC1/BC4 blocks are 8 bytes; BC2/BC3/BC5/BC6H/BC7 are 16.
    const UINT block_bytes = (format >= DXGI_FORMAT_BC1_TYPELESS && format <= DXGI_FORMAT_BC1_UNORM_SRGB) ||
        (format >= DXGI_FORMAT_BC4_TYPELESS && format <= DXGI_FORMAT_BC4_SNORM) ? 8 :
        (format >= DXGI_FORMAT_BC2_TYPELESS && format <= DXGI_FORMAT_BC3_UNORM_SRGB) ||
        (format >= DXGI_FORMAT_BC5_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) ||
        (format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB) ? 16 : 0;
    const bool bc7 = block_bytes != 0;
    const UINT snorm_bytes=format==DXGI_FORMAT_R8_SNORM ? 1:
        format==DXGI_FORMAT_R8G8_SNORM || format==DXGI_FORMAT_R16_SNORM ? 2:
        format==DXGI_FORMAT_R8G8B8A8_SNORM || format==DXGI_FORMAT_R16G16_SNORM ? 4:
        format==DXGI_FORMAT_R16G16B16A16_SNORM ? 8:0;
    if ((!bc7 && !snorm_bytes && format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
         format != DXGI_FORMAT_R8G8B8A8_TYPELESS && format != DXGI_FORMAT_R8G8B8A8_UINT &&
         format != DXGI_FORMAT_R10G10B10A2_UNORM && format != DXGI_FORMAT_R10G10B10A2_TYPELESS && format!=DXGI_FORMAT_R10G10B10A2_UINT &&
         format != DXGI_FORMAT_R11G11B10_FLOAT && format != DXGI_FORMAT_R8_UINT &&
         format != DXGI_FORMAT_R8_TYPELESS && format != DXGI_FORMAT_R8_UNORM && format != DXGI_FORMAT_A8_UNORM &&
         format != DXGI_FORMAT_R16G16B16A16_FLOAT && format != DXGI_FORMAT_R16G16_FLOAT && format != DXGI_FORMAT_R32G32B32A32_FLOAT &&
         format != DXGI_FORMAT_R16_TYPELESS && format != DXGI_FORMAT_R16_UNORM && format != DXGI_FORMAT_R8G8_UNORM &&
         format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB && format != DXGI_FORMAT_R32_FLOAT && format != DXGI_FORMAT_R32_UINT &&
         format != DXGI_FORMAT_B5G6R5_UNORM &&
         format != DXGI_FORMAT_R32G8X24_TYPELESS && format!=DXGI_FORMAT_R32_TYPELESS) ||
        ((depth || samples > 1) && bc7) || (samples>1 && snorm_bytes)) return DXGI_ERROR_UNSUPPORTED;
    if (samples > 1 && format == DXGI_FORMAT_R8_UINT) return DXGI_ERROR_UNSUPPORTED;
    if (format == DXGI_FORMAT_B5G6R5_UNORM && (!xg_modern || samples != 1)) return DXGI_ERROR_UNSUPPORTED;
    try {
        auto context = std::make_shared<XgTextureContext>();
        context->modern = xg_modern;
        if (context->modern && depth) return DXGI_ERROR_UNSUPPORTED; // The volume ABI is separately revision-bound.
        context->module = module; context->width = width; context->height = height;
        context->mips = mips; context->arrays = arrays; context->block = bc7 ? 4 : 1; context->bytes_per_block = bc7 ? block_bytes : 4;
        if (format == DXGI_FORMAT_R8_UINT || format==DXGI_FORMAT_R8_UNORM || format==DXGI_FORMAT_R8_TYPELESS || format==DXGI_FORMAT_A8_UNORM) context->bytes_per_block = 1;
        if (format == DXGI_FORMAT_B5G6R5_UNORM) context->bytes_per_block = 2;
        if (format == DXGI_FORMAT_R16_TYPELESS || format==DXGI_FORMAT_R16_UNORM) context->bytes_per_block=2;
        if (format == DXGI_FORMAT_R32G8X24_TYPELESS) context->bytes_per_block = 8;
        if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) context->bytes_per_block = 8;
        if (format == DXGI_FORMAT_R32G32B32A32_FLOAT) context->bytes_per_block = 16; // Reference 1401ca160 preserves the native format.
        if (snorm_bytes) context->bytes_per_block=snorm_bytes;
        context->samples = samples; context->volume = depth != 0;
        // 180052210 constructs the 60-byte XG descriptor independently of the
        // 52-byte public texture descriptor. Single-sample, default SRV storage.
        if (!depth && tile_mode == UINT_MAX) {
            if (format==DXGI_FORMAT_R32_TYPELESS || format==DXGI_FORMAT_R32G8X24_TYPELESS || format==DXGI_FORMAT_R16_TYPELESS) {
                if (context->modern) return DXGI_ERROR_UNSUPPORTED;
                // 11295 180001350 consumes scalar argument 5 and writes modes
                // through arguments 7/8. Other scalar arguments are unused.
                using OptimalDepth=void(*)(UINT,UINT,UINT,UINT,UINT,UINT,UINT*,UINT*);
                const auto optimal=reinterpret_cast<OptimalDepth>(module->find_export("XGComputeOptimalDepthStencilTileModes"));
                if (!optimal) return E_NOINTERFACE;
                UINT stencil_mode=UINT_MAX;
                optimal(0,0,0,0,samples,0,&tile_mode,&stencil_mode);
                if (tile_mode>=32 || (format==DXGI_FORMAT_R32G8X24_TYPELESS && tile_mode!=stencil_mode)) return DXGI_ERROR_UNSUPPORTED;
            } else {
                using Optimal = UINT (*)(UINT, DXGI_FORMAT, UINT, UINT, UINT, UINT, UINT, UINT);
                const auto optimal = reinterpret_cast<Optimal>(module->find_export("XGComputeOptimalTileMode"));
                if (!optimal) return E_NOINTERFACE;
                tile_mode = optimal(3, format, width, height, 1, samples, bind_flags, 0);
            }
            if (tile_mode == UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
        }
        // Approved expanded canonical image: host render-target capabilities
        // remain below; Xbox auxiliary compression planes are not fabricated.
        std::array<UINT, 15> desc{width, height, mips, arrays, static_cast<UINT>(format), samples, 0, 0, 0, 0, 0, 0, 0, tile_mode, 0};
        // Original 180052210 carries the depth bind into XG. Omitting it yields
        // E_INVALIDARG and conceals the real three-plane depth/stencil contract.
        if (format == DXGI_FORMAT_R32G8X24_TYPELESS || format==DXGI_FORMAT_R32_TYPELESS || format==DXGI_FORMAT_R16_TYPELESS) desc[8] = D3D11_BIND_DEPTH_STENCIL;
        if (depth) {
            // Original 180052210: 52-byte volume descriptor; tile mode at +44.
            using Optimal = UINT (*)(UINT, DXGI_FORMAT, UINT, UINT, UINT, UINT, UINT, UINT);
            const auto optimal = reinterpret_cast<Optimal>(module->find_export("XGComputeOptimalTileMode"));
            if (!optimal) return E_NOINTERFACE;
            if (tile_mode == UINT_MAX) tile_mode = optimal(4, format, width, height, depth, 1, bind_flags, 0);
            if (tile_mode == UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
            desc = {width, height, depth, mips, static_cast<UINT>(format), 0, 0, 0, 0, 0, 0, tile_mode, 0, 0, 0};
        }
        using Create = HRESULT (*)(const void*, void**);
        const auto create = reinterpret_cast<Create>(module->find_export(depth ? "XGCreateTexture3DComputer" : "XGCreateTexture2DComputer"));
        if (!create) return E_NOINTERFACE;
        HRESULT hr = create(desc.data(), &context->computer);
        if (FAILED(hr)) return hr;
        if (!context->computer) return E_UNEXPECTED;
        context->descriptor=desc;
        const SIZE_T layout_bytes = context->modern ? 0x1740 : 0xd40;
        std::vector<std::uint8_t> layout_storage(layout_bytes + 16,0x5a);
        auto* layout = layout_storage.data();
        using GetLayout = HRESULT (*)(void*, void*);
        const auto get_layout = reinterpret_cast<GetLayout>((*static_cast<void***>(context->computer))[2]);
        hr = get_layout(context->computer, layout);
        if (FAILED(hr)) return hr;
        if (!std::all_of(layout_storage.begin()+layout_bytes,layout_storage.end(),[](auto byte){return byte==0x5a;}))
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        UINT64 bytes = 0, alignment = 0;
        UINT mip_count = 0, plane_count = 0;
        std::memcpy(&bytes, layout, 8); std::memcpy(&alignment, layout + 8, 8);
        std::memcpy(&mip_count, layout + 16, 4); std::memcpy(&plane_count, layout + 20, 4);
        const bool depth_stencil = !context->modern && format==DXGI_FORMAT_R32G8X24_TYPELESS &&
            (samples==4 || samples==1) && arrays==1 && mips==1 && plane_count==3;
        const bool depth_only = !context->modern && (format==DXGI_FORMAT_R32_TYPELESS || (format==DXGI_FORMAT_R16_TYPELESS && samples==1)) &&
            arrays==1 && mips==1 && plane_count==2;
        const bool depth_planes=depth_stencil || depth_only;
        if (!bytes || bytes > (1ull << 30) || !alignment || alignment > (1u << 21) || (alignment & (alignment - 1)) ||
            mip_count != mips || (plane_count != 1 && !depth_planes)) {
            if (stop_on_missing_service()) std::fprintf(stderr, "xone-era: unsupported XG layout header size %llu alignment %llu mips %u planes %u\n",
                static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(alignment), mip_count, plane_count);
            return DXGI_ERROR_UNSUPPORTED;
        }
        std::array<std::array<UINT32,8>,2> typed_descriptors{};
        if (depth_planes) {
            for (UINT plane=0;plane<plane_count;++plane) {
                const auto* record=layout+24+plane*0x460;
                UINT usage=0,element=0; UINT64 size=0,offset=0;
                std::memcpy(&usage,record,4); std::memcpy(&size,record+8,8);
                std::memcpy(&offset,record+16,8); std::memcpy(&element,record+32,4);
                if (usage!=(plane==0 ? 4u : plane==1 ? 7u : 8u) || !size || offset>bytes || size>bytes-offset ||
                    (plane && element!=(plane==1 ? (format==DXGI_FORMAT_R16_TYPELESS ? 2u : 4u) : 1u)) || (!plane && size%4)) return DXGI_ERROR_UNSUPPORTED;
                auto& target=plane==0 ? context->htile : plane==1 ? context->depth : context->stencil;
                target={offset,size};
            }
            if (context->htile.offset+context->htile.bytes>context->depth.offset ||
                (depth_stencil && context->depth.offset+context->depth.bytes>context->stencil.offset)) return DXGI_ERROR_UNSUPPORTED;
            for (UINT plane=0;plane<plane_count-1;++plane) {
                auto typed_desc=desc;
                typed_desc[4]=plane==0 ? (format==DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R32_FLOAT) : DXGI_FORMAT_R8_UINT; typed_desc[8]=0;
                auto*& typed=context->typed_computers[plane];
                hr=create(typed_desc.data(),&typed);
                if (FAILED(hr)) return hr;
                if (!typed) return E_UNEXPECTED;
                std::array<unsigned char,0xd40+16> typed_layout;
                typed_layout.fill(0x5a);
                hr=reinterpret_cast<GetLayout>((*static_cast<void***>(typed))[2])(typed,typed_layout.data());
                if (FAILED(hr)) return hr;
                const auto& physical=plane==0 ? context->depth : context->stencil;
                UINT64 typed_bytes=0,typed_offset=0; UINT typed_planes=0;
                std::memcpy(&typed_bytes,typed_layout.data(),8); std::memcpy(&typed_planes,typed_layout.data()+20,4);
                std::memcpy(&typed_offset,typed_layout.data()+24+16,8);
                if (typed_bytes!=physical.bytes || typed_planes!=1 || typed_offset || physical.offset%256 ||
                    !std::all_of(typed_layout.begin()+0xd40,typed_layout.end(),[](auto x){return x==0x5a;})) return DXGI_ERROR_UNSUPPORTED;
                auto& descriptor=typed_descriptors[plane];
                std::memcpy(descriptor.data(),static_cast<unsigned char*>(typed)+0x10,sizeof descriptor);
                const UINT type=descriptor[3]>>28;
                if ((samples>1 ? (type!=14 && type!=15) : (type!=9 && type!=13)) || ((descriptor[3]>>16)&15)!=UINT(std::countr_zero(samples)))
                    return DXGI_ERROR_UNSUPPORTED;
                descriptor[0]+=static_cast<UINT32>(physical.offset>>8);
            }
            if (depth_only && samples==1) {
                // XG 11295 depth-plane record (computer+0xd8+plane*0x1c18): +0x18 pipes, +0x15c PIPE_CONFIG.
                const auto* record=static_cast<const unsigned char*>(context->computer)+0xd8+0x1c18;
                UINT pipes=0,pipe_config=0;std::memcpy(&pipes,record+0x18,4);std::memcpy(&pipe_config,record+0x15c,4);
                // UMD 11295 18009de20: LINEAR when width*height/4 <= 0x80000 for one slice; size = tiles of
                // width aligned to 128 and height to 64, 4 bytes each, rounded to 16 KiB.
                const UINT pitch=(width+127)&~127u,rows=(height+63)&~63u;
                const UINT64 umd_bytes=((UINT64(pitch/8)*(rows/8)*4)+0x3fff)&~UINT64(0x3fff);
                if (pipes==4 && pipe_config==5 && UINT64(width)*height/4<=0x80000 && pitch==((width+31)&~31u) &&
                    context->htile.bytes==umd_bytes)
                    context->htile_pitch_tiles=pitch/8;
            }
        }
        out.bytes = static_cast<SIZE_T>(bytes); out.alignment = static_cast<SIZE_T>(alignment);
        out.tile_mode=tile_mode;
        context->bytes = out.bytes;
        out.resource_desc.Dimension = depth ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        out.resource_desc.Width = width; out.resource_desc.Height = height;
        out.resource_desc.DepthOrArraySize = static_cast<UINT16>(depth ? depth : arrays); out.resource_desc.MipLevels = static_cast<UINT16>(mips);
        out.resource_desc.Format = format; out.resource_desc.SampleDesc.Count = samples;
        // Reference 1401c6e80/1401c6f00 preserves the requested count and selects the standard host pattern.
        out.resource_desc.SampleDesc.Quality = samples>1 ? UINT_MAX : 0;
        if (format==DXGI_FORMAT_R16G16B16A16_FLOAT && samples>1) out.resource_desc.Format=DXGI_FORMAT_R16G16B16A16_TYPELESS;
        if (bind_flags & D3D11_BIND_UNORDERED_ACCESS) out.resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (bind_flags & D3D11_BIND_RENDER_TARGET) out.resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (bind_flags & D3D11_BIND_DEPTH_STENCIL) out.resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (depth_planes) {
            out.guest_descriptor=typed_descriptors[0]; out.stencil_descriptor=typed_descriptors[1];
        } else std::memcpy(out.guest_descriptor.data(), static_cast<unsigned char*>(context->computer) + 0x10, sizeof out.guest_descriptor);
        out.context = std::move(context); out.copy = &copy_xg_texture;out.offsets=&verified_xg_offsets;
        out.subresource_range=&xg_subresource_range;
        out.sample_offsets=&verified_xg_sample_offsets;
        out.demand_coherence=true;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT create_xg_texture_layout(UINT width, UINT height, UINT mips, UINT arrays, DXGI_FORMAT format,
                                 UINT tile_mode, TitleTextureLayout& out, UINT bind_flags, UINT samples) {
    // As D32 below: legacy XG lays out D32S8 as the typeless HTILE+depth+stencil planes.
    if (format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
        out = {};
        if (xg_modern || !(bind_flags & D3D11_BIND_DEPTH_STENCIL) || (bind_flags & ~(D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE)))
            return DXGI_ERROR_UNSUPPORTED;
        return create_xg_texture_layout_impl(width,height,0,mips,arrays,DXGI_FORMAT_R32G8X24_TYPELESS,tile_mode,bind_flags,samples,out);
    }
    if (format == DXGI_FORMAT_D32_FLOAT) {
        out = {};
        if (!xg_modern && (bind_flags & D3D11_BIND_DEPTH_STENCIL) && !(bind_flags & ~(D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE)))
            // XG 11295 lays out D32 exactly as R32_TYPELESS depth (verified byte-for-byte in tests):
            // the approved HTILE+depth planes with a typeless native resource.
            return create_xg_texture_layout_impl(width,height,0,mips,arrays,DXGI_FORMAT_R32_TYPELESS,tile_mode,bind_flags,samples,out);
        if (!xg_modern || samples != 1 || arrays != 1 || mips != 1 || !(bind_flags & D3D11_BIND_DEPTH_STENCIL) ||
            (bind_flags & ~(D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE))) return DXGI_ERROR_UNSUPPORTED;
        // Approved expanded depth image: R32_FLOAT canonical bits, with a real
        // typeless native resource for D32 DSV / R32 SRV interpretations.
        const HRESULT hr = create_xg_texture_layout_impl(width,height,0,mips,arrays,DXGI_FORMAT_R32_FLOAT,tile_mode,
            D3D11_BIND_SHADER_RESOURCE,1,out);
        if (FAILED(hr)) return hr;
        out.resource_desc.Format = DXGI_FORMAT_R32_TYPELESS;
        out.resource_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        return S_OK;
    }
    if (bind_flags & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) return DXGI_ERROR_UNSUPPORTED;
    return create_xg_texture_layout_impl(width, height, 0, mips, arrays, format, tile_mode, bind_flags, samples, out);
}
HRESULT create_xg_texture3d_layout(UINT width, UINT height, UINT depth, UINT mips, DXGI_FORMAT format,
                                  UINT bind_flags, TitleTextureLayout& out, UINT tile_mode) {
    if (!depth) return E_INVALIDARG;
    if (bind_flags & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)) return DXGI_ERROR_UNSUPPORTED;
    return create_xg_texture_layout_impl(width, height, depth, mips, 1, format, tile_mode, bind_flags, 1, out);
}

#include "era_graphics_capture.inc"

void* resolve_d3d11x(const ImportRequest& request) {
    if (!same_library(request.library, "d3d11_x.dll")) return nullptr;
    if (request.name == "D3D11CreateDevice") return reinterpret_cast<void*>(&D3D11CreateDevice);
    if (request.name == "D3D11XCreateDeviceX" && legacy_abi_bound) return reinterpret_cast<void*>(&D3D11XCreateDeviceX);
    if (request.name == "D3DMapEsramMemory" && legacy_abi_bound) return reinterpret_cast<void*>(&map_title_esram);
    if (request.name == "DXGIXPresentArray" && legacy_abi_bound) return reinterpret_cast<void*>(&era_DXGIXPresentArray);
    return nullptr;
}

} // namespace xboxone::era
