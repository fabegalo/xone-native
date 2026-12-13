// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "../d3d12/commands.h"
#include "../descriptors/heaps.h"
#include "../memory/upload.h"

namespace xboxone::era::graphics {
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
}
