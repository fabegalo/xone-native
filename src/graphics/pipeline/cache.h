// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "compiler.h"
#include <array>
#include <atomic>
#include <future>
#include <memory>
#include <unordered_map>
#include <d3d12.h>
#include <d3d11.h>
#include <wrl/client.h>

namespace xboxone::era::graphics {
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
struct GraphicsPipeline {
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    };
// Only the graphics worker accesses these maps. Pool jobs own immutable inputs.
class PipelineCache {
    struct PrefetchedPipeline {
        std::atomic<bool> claimed{false};
        std::packaged_task<GraphicsPipeline()> build;
        std::shared_future<GraphicsPipeline> ready;
        GraphicsPipeline take() {if(!claimed.exchange(true))build();return ready.get();}
    };
    std::unordered_map<GraphicsPipelineKey,GraphicsPipeline,GraphicsPipelineKeyHash> ready;
    std::unordered_map<GraphicsPipelineKey,std::shared_ptr<PrefetchedPipeline>,GraphicsPipelineKeyHash> pending;
    PipelineCompiler compiler;
public:
    bool contains(const GraphicsPipelineKey& key) const {return ready.contains(key) || pending.contains(key);}
    size_t size() const {return ready.size();}
    void prefetch(ID3D12Device*,const GraphicsPipelineKey&,const D3D12_GRAPHICS_PIPELINE_STATE_DESC&);
    const GraphicsPipeline* acquire(const GraphicsPipelineKey&);
    HRESULT create(ID3D12Device*,const GraphicsPipelineKey&,const D3D12_GRAPHICS_PIPELINE_STATE_DESC&,
                   Microsoft::WRL::ComPtr<ID3D12PipelineState>&);
    void collect();
    void stop() {compiler.stop();pending.clear();}
};

void configure_pipeline(const GraphicsPipelineKey&,const D3D12_BLEND_DESC*,const D3D12_RASTERIZER_DESC*,
                        const D3D12_DEPTH_STENCIL_DESC*,D3D12_GRAPHICS_PIPELINE_STATE_DESC&);
}
