// SPDX-License-Identifier: BSD-3-Clause
#define NOMINMAX
#include "heaps.h"

namespace xboxone::era::graphics {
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
}
