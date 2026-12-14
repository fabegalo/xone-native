// SPDX-License-Identifier: BSD-3-Clause
#define WIN32_LEAN_AND_MEAN
#include "tables.h"
#include <algorithm>

namespace xboxone::era::graphics {
static std::atomic<UINT64> descriptor_materializations{0};
UINT64 DescriptorTables::materializations() {return descriptor_materializations.load(std::memory_order_relaxed);}

// Graphics stages and compute may share an identical sequence. Table offsets are
// applied by the caller when binding the current root signature.
HRESULT DescriptorTables::samplers(ID3D12Device* device,std::span<const SamplerSource> inputs,std::shared_ptr<const SamplerTable>& out) try {
    if(inputs.empty() || inputs.size()>SamplerTable::capacity)return E_INVALIDARG;
    UINT64 key=inputs.size();
    for(const auto& sampler:inputs)key=(key^sampler.identity)*1099511628211ull;
    auto& cached=sampler_tables[(key^(key>>32))%sampler_tables.size()];
    const UINT count=UINT(inputs.size());
    if(cached && cached->count==count && std::equal(inputs.begin(),inputs.end(),cached->identities.begin(),
        [](const SamplerSource& sampler,UINT64 id){return sampler.identity==id;})) {
        out=cached;return S_OK;
    }
    auto table=std::make_shared<SamplerTable>();
    constexpr auto kind=D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    const auto hr=acquire_visible_heap(device,visible_heaps,kind,count,table->heap);
    if(FAILED(hr))return hr;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE,SamplerTable::capacity> sources;
    for(UINT i=0;i<count;++i) {
        table->identities[i]=inputs[i].identity;
        if(inputs[i].identity) {sources[i]=inputs[i].host;continue;}
        // Reference 14047e300, constants 140721c60 and 140722050. A missing slot
        // selects the device's default sampler, including gaps in a compute range.
        if(!default_sampler) {
            const auto allocated=cpu(device,kind,default_sampler);
            if(FAILED(allocated))return allocated;
            constexpr auto clamp=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            const D3D12_SAMPLER_DESC desc{D3D12_FILTER_MIN_MAG_MIP_LINEAR,clamp,clamp,clamp,0,1,
                D3D12_COMPARISON_FUNC_NEVER,{1,1,1,1},-D3D11_FLOAT32_MAX,D3D11_FLOAT32_MAX};
            device->CreateSampler(&desc,default_sampler.handle);
        }
        sources[i]=default_sampler.handle;
    }
    table->count=count;
    const auto first=table->heap.cpu();
    if(count==1)device->CopyDescriptorsSimple(1,first,sources[0],kind);
    else device->CopyDescriptors(1,&first,&count,count,sources.data(),nullptr,kind);
    descriptor_materializations.fetch_add(1,std::memory_order_relaxed);
    cached=std::move(table);out=cached;
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
// Native 18001f6a0 clears null bindings. A typed D3D12 null descriptor keeps D3D11 zero reads and
// dropped writes; a register the shader does not declare gets any null buffer view.
static bool write_null_view(ID3D12Device* device,const D3D11_SHADER_INPUT_BIND_DESC* binding,bool uav,D3D12_CPU_DESCRIPTOR_HANDLE handle) {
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
        device->CreateUnorderedAccessView(nullptr,nullptr,&desc,handle);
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
    device->CreateShaderResourceView(nullptr,&desc,handle);
    return true;
}

// Reference 1401faf90 / 1401fb220 source missing SRVs and UAVs from the device.
// Include the reflected stride for structured views. Unusual or excessive layouts
// can still use the original direct write without growing the cache indefinitely.
bool DescriptorTables::queue_null(ID3D12Device* device,const D3D11_SHADER_INPUT_BIND_DESC* binding,bool uav,
                     D3D12_CPU_DESCRIPTOR_HANDLE destination,DescriptorCopies& copies) {
    const std::array<UINT,5> key{UINT(uav),binding ? UINT(binding->Type):UINT_MAX,
        binding ? UINT(binding->Dimension):0,binding ? UINT(binding->ReturnType):0,binding ? binding->NumSamples:0};
    auto& cache=null_descriptors;
    const auto hit=cache.find(key);
    if(hit!=cache.end()) {
        copies.copy(destination,hit->second.handle);
        return true;
    }
    constexpr auto kind=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    CpuDescriptor source;
    if(cache.size()>=256 || FAILED(cpu(device,kind,source)))
        return write_null_view(device,binding,uav,destination);
    if(!write_null_view(device,binding,uav,source.handle))return false;
    try {
        const auto inserted=cache.emplace(key,std::move(source));
        copies.copy(destination,inserted.first->second.handle);
        descriptor_materializations.fetch_add(1,std::memory_order_relaxed);
    } catch(const std::bad_alloc&) {return write_null_view(device,binding,uav,destination);}
    return true;
}
}
