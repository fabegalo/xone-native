// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <vector>
#include <d3d12.h>
#include <d3d11.h>
#include <wrl/client.h>

namespace xboxone::era::graphics {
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

HRESULT acquire_visible_heap(ID3D12Device* d3d12,const std::shared_ptr<VisibleHeapPool>& pool,D3D12_DESCRIPTOR_HEAP_TYPE type,UINT count,VisibleHeap& out);
HRESULT allocate_cpu_descriptor(ID3D12Device* d3d12,const std::shared_ptr<CpuDescriptorPool>& pool,D3D12_DESCRIPTOR_HEAP_TYPE type,CpuDescriptor& out);
}
