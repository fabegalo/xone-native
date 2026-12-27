// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstddef>
#include <memory>
#include <array>
#include <span>
#include <atomic>
#include <vector>
#include <cstdint>
#include <string>
#include <utility>

namespace xboxone::era {
// Publish tracked GPU writes before host-side CPU I/O; preserve CPU/GPU exclusion.
HRESULT prepare_title_cpu_access(const void* address,std::size_t bytes,bool write);
struct TitleDmaFill { UINT* destination=nullptr; SIZE_T dwords=0; UINT pattern=0; };
// S_FALSE leaves both packets for the CPU path. Count writes even if protection restoration fails.
HRESULT try_fill_title_gpu_texture(const TitleDmaFill& first,const TitleDmaFill& next,UINT& consumed);
// Graphics page watches may hide the guest's writable protection from VirtualQuery.
bool title_graphics_cpu_writable(const void* address,std::size_t bytes);
// Fault-aware CPU copy; invalid addresses return E_INVALIDARG. The destination may be partial on failure.
HRESULT copy_title_cpu_memory(void* destination,const void* source,std::size_t bytes);
// The console's CPU and GPU share one memory and one address for it. This is that memory as a D3D12 buffer, for the
// original graphics driver, which orders CPU and GPU itself: no copy, no ownership tracking. A buffer reaches to the
// end of the committed range that holds the address. DXGI_ERROR_UNSUPPORTED for ESRAM.
HRESULT title_memory_buffer(const void* address,ID3D12Device* device,Microsoft::WRL::ComPtr<ID3D12Resource>& buffer,UINT64& offset);
// The first committed piece of graphics memory in a range. Windows notes the processor's writes to a watched one for
// GetWriteWatch, which only the renderer may ask. Asked, without locks, before a known piece goes away: release returns
// once nothing refers to it.
struct TitleMemoryBlock { std::uintptr_t address=0; std::size_t bytes=0; bool watched=false; };
bool title_memory_block(std::uintptr_t first,std::uintptr_t end,TitleMemoryBlock& block);
UINT64 title_memory_shape(); // grows when pieces come and go
// Adds the ranges where pieces came or went since the shape was that one, and returns the shape now.
UINT64 title_memory_changes(UINT64 since,std::vector<std::pair<std::uintptr_t,std::uintptr_t>>& ranges);
void set_title_memory_release(void(*release)(std::uintptr_t address));
// Opening a piece for the GPU takes about a millisecond, so it is done ahead of its first use. Opens the next watched
// piece from an address on, and moves the address past it; false once none is left. Younger pieces than age, in
// milliseconds, wait: many go away at once, and giving back one just opened waits for the GPU.
bool prepare_title_memory_buffer(std::uintptr_t& from,ID3D12Device* device,ULONGLONG age);
// Keeps the addresses that titles choose themselves away from everything else in the process. Call it first of all.
void keep_title_addresses();
bool title_large_pages(const void* address); // allocated in 4 MiB pages
// Adapter-owned GPU input copies share registry ownership but do not consume the console title quota.
void* WINAPI allocate_title_gpu_input_storage(std::size_t bytes,UINT64 attributes);
// ACP heaps retain registered CPU backing until their session ends.
HRESULT pin_title_audio_memory(void* address, std::size_t bytes);
void unpin_title_audio_memory(void* address);
struct TitleGpuClearState {
    UINT32 depth = 0; // Full IEEE bits, not quantized HTILE bounds.
    UINT8 stencil = 0, known = 0; // D3D11_CLEAR_DEPTH / D3D11_CLEAR_STENCIL.
    // Ingress only: read without the depth block (shader/copy). The GCN 2 texture unit
    // does not consult HTILE (TC-compatible HTILE starts with GFX8), so it reads the base plane.
    bool bypass_htile = false;
};
struct TitleTextureSampleOffsets {
    std::array<const UINT32*,2> planes{}; // Primary sample and optional stencil byte, indexed by (y*width+x)*samples+sample.
    std::size_t count=0,htile_offset=0,htile_bytes=0;
    UINT32 expanded_htile=0;
    UINT element_bytes=8;
    bool depth_stencil=true;
};
struct TitleTextureRange {std::size_t offset=0,size=0;};
struct TitleTextureLayout {
    std::size_t bytes = 0, alignment = 0;
    bool demand_coherence = false; // Provider is retained and supports publication through a private canonical image.
    bool streaming = false; // Placement SRVs use the reference's contiguous resident-mip tail.
    UINT tile_mode = UINT_MAX;
    D3D12_RESOURCE_DESC resource_desc{};
    std::array<UINT32, 8> guest_descriptor{}; // Produced by the pinned XG revision, before memory binding.
    std::array<UINT32, 8> stencil_descriptor{}; // Optional typed plane SRD, with relative physical base.
    std::shared_ptr<void> context;
    // Original helper copies one subresource between tiled canonical bytes and
    // a linear footprint. Both pitches describe the linear side, in bytes.
    HRESULT (*copy)(void* context, bool into_tiled, void* linear, void* tiled,
                    UINT subresource, UINT row_pitch, UINT slice_pitch,const TitleGpuClearState* clear) = nullptr;
    // Immutable, original-XG-verified 32-bit texel byte offsets, when available.
    // S_FALSE keeps the CPU reference path for other layouts/revisions.
    HRESULT (*offsets)(void* context,const UINT32** values,std::size_t* count) = nullptr;
    HRESULT (*sample_offsets)(void* context,TitleTextureSampleOffsets* out) = nullptr;
    // Conservative original-provider byte bounds for one subresource; required for partial residency.
    HRESULT (*subresource_range)(void* context,UINT subresource,TitleTextureRange* out) = nullptr;
};
HRESULT create_xg_texture_layout(UINT width, UINT height, UINT mips, UINT arrays, DXGI_FORMAT format,
                                 UINT tile_mode, TitleTextureLayout& out, UINT bind_flags = 0, UINT samples = 1);
HRESULT create_xg_texture3d_layout(UINT width, UINT height, UINT depth, UINT mips, DXGI_FORMAT format,
                                  UINT bind_flags, TitleTextureLayout& out, UINT tile_mode = ~UINT{0});
// A pin keeps the single CPU allocation alive while its buffer is used by GPU.
// Direct pins exclude other bindings; CPU access resumes only after release.
// Aligned bindings separate storage ownership from the begin/end GPU interval.
// A live pin must not be copied or used after a successful release.
// Return the buffer to initial_state before signaling the completion fence.
struct TitleGpuResource {
    ID3D12Resource* resource = nullptr;
    void* allocation = nullptr;
    UINT64 offset = 0;
    D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON;
    void* representation = nullptr; // Registry-owned aligned window, if requested.
    std::size_t canonical_offset = 0, size = 0;
    bool composite = false; // A graphics reservation spanning physical/shared commitments.
    bool deferred_native = false; // Logical buffer ownership exists before its first native GPU use.
    TitleGpuClearState clear; // Logical resource state; physical aliases retain independent clear registers.
    std::shared_ptr<void> allocation_owner; // Original allocation/alias callback, retained through queued GPU use.
};
HRESULT set_title_gpu_clear(TitleGpuResource& resource,UINT aspects,UINT32 depth,UINT8 stencil,bool native_write=false);
HRESULT map_title_esram(UINT flags, void* address, UINT pages, const UINT* page_list);
// A title may see the same ESRAM at several addresses. The runtime sees all of it at one place, where the calls about
// title memory above find it as a single block. shape grows whenever the windows change.
struct TitleEsramWindow { std::uintptr_t first, bytes, place; };
std::vector<TitleEsramWindow> title_esram_windows();
UINT64 title_esram_shape();
// Resource capabilities are fixed by the first binding; later requests never
// replace a cached resource with an unsynchronized alias.
HRESULT acquire_title_gpu_buffer(void* address, std::size_t size, ID3D12Device* device, TitleGpuResource& out,
                                 D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE, bool aligned = false,bool defer_native=false);
HRESULT realize_title_gpu_buffer(TitleGpuResource& buffer);
HRESULT acquire_title_gpu_texture(void* address, const TitleTextureLayout& layout, ID3D12Device* device, TitleGpuResource& out);
HRESULT title_gpu_texture_first_resident_mip(const TitleGpuResource& texture,UINT& first_mip);
// Query the existing ownership registry, including distinct virtual views of ESRAM.
HRESULT title_gpu_resources_overlap(const TitleGpuResource& first,const TitleGpuResource& second,bool& overlap,bool shared_pages=false);
// A batch stays inside the existing recording interval. CPU observers request its submission;
// the recording thread drains it before entering a blocking CPU operation.
// The flag and notification context stay alive until submission/completion clears the request.
// notify only wakes the consumer; it must not wait for GPU work or queue capacity.
void set_title_gpu_batch_drain(void(*drain)(void*),void* context);
void drain_title_gpu_batch();
// Original allocation hooks may touch neighboring bytes on a protected page.
// Worker frees wait until queued buffer users have handed off their guards.
void release_title_gpu_allocation(void* address,UINT64 attributes,bool worker);
void drain_title_gpu_allocation_callbacks();
HRESULT set_title_gpu_batch_request(TitleGpuResource& resource,std::atomic<bool>* request,void(*notify)(void*)=nullptr,void* context=nullptr);
// ddr: read in place without a private snapshot; the reservation declines unless every byte is committed DDR.
struct TitleGpuQueuedAccess {TitleGpuResource* resource=nullptr;bool write=false;UINT first_mip=0;bool ddr=false;};
// S_FALSE if an in-packet writer changes the snapshot, or a retained guard shares its allocator page.
// Constants retain their original binding and only need the writer check.
HRESULT check_title_gpu_snapshot(const TitleGpuResource& input,std::span<const TitleGpuQueuedAccess> access,bool shared_pages);
enum class TitleGpuQueuedFallback { none, source_unavailable, cpu_owner, texture_coherence, allocator_callback,
    active_buffer, streaming, page_budget, worker_mismatch, tracking_busy, mixed_alias, placement_remapped, count };
// Reserve canonical pages before enqueue. owner retains the actual resource handles; releasing
// the lease hands CPU exclusion back to the existing active/fenced GPU intervals, without a gap.
// S_FALSE requires synchronous execution; writable buffers use guarded canonical mirrors.
HRESULT reserve_title_gpu_access(std::span<const TitleGpuQueuedAccess> access,std::shared_ptr<void> owner,
                                void(*notify)(void*),void* context,std::shared_ptr<void>& lease,TitleGpuQueuedFallback* fallback=nullptr);
// True when every byte is currently committed DDR (no ESRAM page, no gap).
bool title_gpu_resource_ddr(const TitleGpuResource& resource);
// Recorder-only immutable copy, with existing CPU ownership when the source is idle,
// or current canonical input of this thread's read-only batch. S_FALSE requires
// normal drain/map synchronization; this never grants a guest CPU map.
// An optional snapshot token proves unchanged bytes; it does not reserve queued GPU ownership.
struct TitleGpuBufferToken;
HRESULT copy_title_gpu_batch_input(TitleGpuResource& resource,std::size_t offset,std::size_t bytes,void* destination,TitleGpuBufferToken* snapshot=nullptr);
HRESULT can_begin_title_gpu_resource(TitleGpuResource& resource,ID3D12GraphicsCommandList* list,
                                     D3D12_RESOURCE_STATES state,ID3D12CommandQueue* queue,UINT first_mip=0);
// Aligned bindings retain storage; GPU use remains explicit. Tracked graphics
// mappings keep native contents resident and publish canonical bytes on CPU
// access or incompatible alias use. Completion still requires the real fence.
// Overlapping representations cannot be active together. Never copy a live handle.
// Return the representation to the state passed to begin before calling end.
// read_only promises no writes or write-state transitions within this interval;
// it skips redundant writeback, but retains exclusion and fence retirement.
// cache_input validates read-only native contents against bounded cached CPU bytes.
// Reuse across submissions requires actual publication; GPU writes invalidate the proof.
struct TitleGpuBufferToken {
    std::shared_ptr<const void> owner;
    const std::atomic<UINT64>* fault_seq = nullptr;
    UINT64 clean_seq = 0;
    bool can_stay_open = false;
    bool unchanged() const {
        return can_stay_open && (!fault_seq || fault_seq->load(std::memory_order_acquire) == clean_seq);
    }
};
HRESULT begin_title_gpu_buffer(TitleGpuResource& buffer, ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state,bool read_only=false,ID3D12CommandQueue* ordered_queue=nullptr,bool cache_input=true,UINT64* uploaded_bytes=nullptr,TitleGpuBufferToken* open_token=nullptr);
HRESULT end_title_gpu_buffer(TitleGpuResource& buffer, ID3D12GraphicsCommandList* list);
// discard_contents requires a full overwrite: every aspect/subresource for COPY_DEST/RESOLVE_DEST,
// or every aspect of a single-subresource texture for render/depth clears.
// first_mip restricts a read-only interval to resident mips in every array slice.
// Lowering it revalidates required pages before expanding the coherent image.
HRESULT begin_title_gpu_texture(TitleGpuResource& texture, ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state,bool discard_contents=false,
                                const D3D12_SUBRESOURCE_DATA* first_subresource=nullptr,bool read_only=false,ID3D12CommandQueue* ordered_queue=nullptr,UINT first_mip=0);
// Reference 1401bdea0: view-local states share the active ownership interval.
// end restores the uniform state before canonical publication and fence retirement.
HRESULT transition_title_gpu_texture_subresource(TitleGpuResource& texture,ID3D12GraphicsCommandList* list,UINT subresource,D3D12_RESOURCE_STATES state);
HRESULT end_title_gpu_texture(TitleGpuResource& texture, ID3D12GraphicsCommandList* list);
// Publish guest completion only after S_OK. For tracked mappings, protected CPU
// reads/writes retire the canonical image before the faulting access resumes.
// Prepare native retention before submission. S_FALSE preserves synchronous retirement
// for untracked writable resources. Publish only after a real queue signal.
HRESULT prepare_title_gpu_submission(std::span<TitleGpuResource* const> resources,std::shared_ptr<void>& lease);
HRESULT publish_title_gpu_submission(const std::shared_ptr<void>& lease,ID3D12CommandQueue* queue,ID3D12Fence* fence,UINT64 value);
HRESULT complete_title_gpu_resource(TitleGpuResource& buffer, ID3D12Fence* fence, UINT64 value);
// CPU maps share the canonical bytes and exclude GPU access to the parent.
// E_PENDING means a GPU interval still needs its completion fence. Blocking maps
// wait for another submission thread's retirement, with the normal 5 s deadline.
// write=false publishes preceding GPU writes without invalidating unchanged native contents.
// Current tracked canonical pixels can be read while a queued native image is only being read by the GPU.
HRESULT map_title_gpu_resource(TitleGpuResource& buffer, void** address, bool wait=false,bool write=true);
HRESULT unmap_title_gpu_resource(TitleGpuResource& buffer);
// E_PENDING preserves the pin; a logical retained_owner may hand off to an existing queued lease.
HRESULT release_title_gpu_resource(TitleGpuResource& buffer, ID3D12Fence* fence, UINT64 value,bool retained_owner=false);
// Drops recycled buffer/upload resources of a native device after its queue has retired.
void forget_title_gpu_pools(ID3D12Device* device);
}
