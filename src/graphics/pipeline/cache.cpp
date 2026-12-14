// SPDX-License-Identifier: BSD-3-Clause
#define WIN32_LEAN_AND_MEAN
#include "cache.h"
#include <chrono>
#include <string>

namespace xboxone::era::graphics {
void configure_pipeline(const GraphicsPipelineKey& key,const D3D12_BLEND_DESC* blend,
        const D3D12_RASTERIZER_DESC* raster,const D3D12_DEPTH_STENCIL_DESC* depth,
        D3D12_GRAPHICS_PIPELINE_STATE_DESC& pipeline) {
    const bool depth_target=key.dsv_format!=DXGI_FORMAT_UNKNOWN,stencil_target=key.dsv_format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    pipeline.SampleMask=key.sample_mask;pipeline.SampleDesc={key.sample_count,key.sample_quality};
    pipeline.PrimitiveTopologyType=key.primitive ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if(key.strip_cut)
        pipeline.IBStripCutValue=key.strip_cut==1 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
    for(auto& target : pipeline.BlendState.RenderTarget) target={FALSE,FALSE,D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,D3D12_LOGIC_OP_NOOP,D3D12_COLOR_WRITE_ENABLE_ALL};
    if(blend) pipeline.BlendState=*blend;
    pipeline.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pipeline.RasterizerState.CullMode=D3D12_CULL_MODE_BACK;
    pipeline.RasterizerState.DepthClipEnable=TRUE;
    if(raster) pipeline.RasterizerState=*raster;
    pipeline.DepthStencilState.DepthEnable=depth_target;
    pipeline.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;pipeline.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_LESS;
    pipeline.DepthStencilState.StencilReadMask=pipeline.DepthStencilState.StencilWriteMask=0xff;
    pipeline.DepthStencilState.FrontFace=pipeline.DepthStencilState.BackFace={D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};
    if(depth) pipeline.DepthStencilState=*depth;
    if(!depth_target) pipeline.DepthStencilState.DepthEnable=FALSE;
    if(!stencil_target) pipeline.DepthStencilState.StencilEnable=FALSE;
    if(key.dsv_flags&D3D11_DSV_READ_ONLY_DEPTH) pipeline.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO;
    if(key.dsv_flags&D3D11_DSV_READ_ONLY_STENCIL) pipeline.DepthStencilState.StencilWriteMask=0;
    pipeline.NumRenderTargets=key.num_rtvs;
    for(UINT i=0;i<key.num_rtvs;++i) pipeline.RTVFormats[i]=key.rtv_formats[i];
    pipeline.DSVFormat=key.dsv_format;
}

void PipelineCache::prefetch(ID3D12Device* device,const GraphicsPipelineKey& key,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    // The pool may outlive this list and its shaders: the description owns copies of what it points to.
    struct Owned {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};std::array<std::vector<std::uint8_t>,3> code;
        std::vector<D3D12_INPUT_ELEMENT_DESC> elements;std::vector<std::string> semantics;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;Microsoft::WRL::ComPtr<ID3D12Device> device;
    };
    auto owned=std::make_shared<Owned>();
    owned->desc=desc;
    owned->root=desc.pRootSignature;owned->device=device;
    std::array<D3D12_SHADER_BYTECODE*,3> stages{&owned->desc.PS,&owned->desc.VS,&owned->desc.GS};
    for(UINT i=0;i<stages.size();++i) {
        auto& stage=*stages[i];
        if(!stage.BytecodeLength)continue;
        const auto* bytes=static_cast<const std::uint8_t*>(stage.pShaderBytecode);
        owned->code[i].assign(bytes,bytes+stage.BytecodeLength);
        stage.pShaderBytecode=owned->code[i].data();
    }
    if(desc.InputLayout.NumElements) {
        const auto* first=desc.InputLayout.pInputElementDescs;
        owned->elements.assign(first,first+desc.InputLayout.NumElements);
        owned->semantics.reserve(owned->elements.size());
        for(auto& element:owned->elements) {owned->semantics.emplace_back(element.SemanticName);element.SemanticName=owned->semantics.back().c_str();}
        owned->desc.InputLayout={owned->elements.data(),UINT(owned->elements.size())};
    }
    auto entry=std::make_shared<PrefetchedPipeline>();
    entry->build=std::packaged_task<GraphicsPipeline()>([owned] {
        GraphicsPipeline built{owned->root,nullptr};
        if(FAILED(owned->device->CreateGraphicsPipelineState(&owned->desc,IID_PPV_ARGS(&built.pipeline))))built.pipeline.Reset();
        return built;
    });
    entry->ready=entry->build.get_future().share();
    compiler.post([entry] {if(!entry->claimed.exchange(true))entry->build();});
    pending.emplace(key,std::move(entry));
}

const GraphicsPipeline* PipelineCache::acquire(const GraphicsPipelineKey& key) {
    if(auto it=ready.find(key);it!=ready.end())return &it->second;
    // Claim unstarted work locally. A failed prefetch falls back to normal creation.
    auto job=pending.extract(key);
    if(job.empty())return nullptr;
    GraphicsPipeline built;
    try {built=job.mapped()->take();} catch(const std::future_error&) {}
    if(!built.pipeline)return nullptr;
    return &ready.emplace(key,std::move(built)).first->second;
}

HRESULT PipelineCache::create(ID3D12Device* device,const GraphicsPipelineKey& key,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,Microsoft::WRL::ComPtr<ID3D12PipelineState>& result) {
    const auto hr=device->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&result));
    if(SUCCEEDED(hr))ready.emplace(key,GraphicsPipeline{desc.pRootSignature,result});
    return hr;
}

// Keeps completed prefetches whose draw did not consume them (for example a failed or diverging draw).
void PipelineCache::collect() {
    for(auto entry=pending.begin();entry!=pending.end();) {
        if(entry->second->ready.wait_for(std::chrono::seconds(0))!=std::future_status::ready) {++entry;continue;}
        try {if(auto built=entry->second->ready.get();built.pipeline)ready.emplace(entry->first,std::move(built));} catch(const std::exception&) {}
        entry=pending.erase(entry);
    }
}
}
