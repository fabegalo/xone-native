// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <atomic>
#include "../synchronization/completion.h"
#include <d3d12.h>
#include <wrl/client.h>

namespace xboxone::era::graphics {
struct DmaEngine {
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::atomic<UINT64> issued{0}, submitted{0};
    Microsoft::WRL::ComPtr<ID3D12Fence> drain; // CPU-side packets wait for earlier queue operations here.
    UINT64 drained = 0;
    FenceCompletion completion;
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
}
