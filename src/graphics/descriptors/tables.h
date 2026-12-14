// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "heaps.h"
#include <atomic>
#include <map>
#include <span>
#include <d3d11shader.h>

namespace xboxone::era::graphics {
struct SamplerSource {
    UINT64 identity;
    D3D12_CPU_DESCRIPTOR_HANDLE host;
};

// Pools synchronize their own allocations. Only the serial worker mutates the tables.
class DescriptorTables {
    std::shared_ptr<VisibleHeapPool> visible_heaps=std::make_shared<VisibleHeapPool>();
    std::array<std::shared_ptr<const SamplerTable>,32> sampler_tables{};
    std::map<std::array<UINT,5>,CpuDescriptor> null_descriptors;
    CpuDescriptor default_sampler;
    std::array<std::shared_ptr<CpuDescriptorPool>,D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> cpu_descriptors{
        std::make_shared<CpuDescriptorPool>(),std::make_shared<CpuDescriptorPool>(),std::make_shared<CpuDescriptorPool>(),std::make_shared<CpuDescriptorPool>()};
public:
    HRESULT cpu(ID3D12Device* device,D3D12_DESCRIPTOR_HEAP_TYPE type,CpuDescriptor& out) {
        return allocate_cpu_descriptor(device,cpu_descriptors[type],type,out);
    }
    HRESULT resources(ID3D12Device* device,UINT count,VisibleHeap& out) {
        return acquire_visible_heap(device,visible_heaps,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,count,out);
    }
    HRESULT samplers(ID3D12Device*,std::span<const SamplerSource>,std::shared_ptr<const SamplerTable>&);
    bool queue_null(ID3D12Device*,const D3D11_SHADER_INPUT_BIND_DESC*,bool,D3D12_CPU_DESCRIPTOR_HANDLE,DescriptorCopies&);
    static UINT64 materializations();
};
}
