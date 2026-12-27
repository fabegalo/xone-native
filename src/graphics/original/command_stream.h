// SPDX-License-Identifier: BSD-3-Clause
// A command list written by one thread and played into Direct3D 12 by another. Reading the title's commands and
// recording them cost about the same, so each has a processor of its own. What a command still waits for, such as a
// pipeline being compiled, holds back the player only: nothing is left out and the order stays the title's.
#pragma once

#include "step_stream.h"

#include <d3d12.h>
#include <wrl/client.h>

namespace xboxone::era::graphics::original {
struct ListPlayer {
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList7> owned;
    ID3D12GraphicsCommandList7* list = owned.Get();
    bool usable = true; // the pipeline set last exists; without one nothing is drawn
    bool draws = false, computes = false; // the list has a root signature; what comes before one was meant for the list that just ended
    void begin() { usable = true; draws = computes = false; }
    static constexpr bool called() { return false; }
    static void answer() {}
};
class CommandStream : public StepStream<ListPlayer> {
public:
    using Player = ListPlayer;
    void start(Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList7> list) { StepStream::start({std::move(list)}); }

    void SetDescriptorHeaps(UINT count, ID3D12DescriptorHeap* const* heaps) { add(heaps, count, [=](Player& p, ID3D12DescriptorHeap* const* all) { p.list->SetDescriptorHeaps(count, all); }); }
    void ResourceBarrier(UINT count, const D3D12_RESOURCE_BARRIER* barriers) { add(barriers, count, [=](Player& p, const D3D12_RESOURCE_BARRIER* all) { p.list->ResourceBarrier(count, all); }); }
    void Barrier(const D3D12_GLOBAL_BARRIER& barrier) { add([=](Player& p) { const D3D12_BARRIER_GROUP group{.Type = D3D12_BARRIER_TYPE_GLOBAL, .NumBarriers = 1, .pGlobalBarriers = &barrier}; p.list->Barrier(1, &group); }); }
    void CopyBufferRegion(ID3D12Resource* to, UINT64 to_offset, ID3D12Resource* from, UINT64 from_offset, UINT64 bytes) { add([=](Player& p) { p.list->CopyBufferRegion(to, to_offset, from, from_offset, bytes); }); }
    void CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION* to, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* from, const D3D12_BOX* box) {
        add([=, to = *to, from = *from, part = box ? *box : D3D12_BOX{}, whole = !box](Player& p) { p.list->CopyTextureRegion(&to, x, y, z, &from, whole ? nullptr : &part); });
    }
    void DiscardResource(ID3D12Resource* resource) { add([=](Player& p) { p.list->DiscardResource(resource, nullptr); }); }
    void ResolveSubresource(ID3D12Resource* to, UINT to_part, ID3D12Resource* from, UINT from_part, DXGI_FORMAT format) { add([=](Player& p) { p.list->ResolveSubresource(to, to_part, from, from_part, format); }); }
    void ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE target, const float* color) { add(color, 4, [=](Player& p, const float* all) { p.list->ClearRenderTargetView(target, all, 0, nullptr); }); }
    void ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE target, D3D12_CLEAR_FLAGS what, float depth, UINT8 stencil) { add([=](Player& p) { p.list->ClearDepthStencilView(target, what, depth, stencil, 0, nullptr); }); }
    void OMSetRenderTargets(UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
        add(targets, count, [=, at = depth ? *depth : D3D12_CPU_DESCRIPTOR_HANDLE{}, none = !depth](Player& p, const D3D12_CPU_DESCRIPTOR_HANDLE* all) { p.list->OMSetRenderTargets(count, all, FALSE, none ? nullptr : &at); });
    }
    void OMSetStencilRef(UINT value) { add([=](Player& p) { p.list->OMSetStencilRef(value); }); }
    void OMSetBlendFactor(const float* factor) { add(factor, 4, [](Player& p, const float* all) { p.list->OMSetBlendFactor(all); }); }
    void RSSetViewports(const D3D12_VIEWPORT& viewport) { add([=](Player& p) { p.list->RSSetViewports(1, &viewport); }); }
    void RSSetScissorRects(const D3D12_RECT& area) { add([=](Player& p) { p.list->RSSetScissorRects(1, &area); }); }
    void IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY topology) { add([=](Player& p) { p.list->IASetPrimitiveTopology(topology); }); }
    void IASetVertexBuffers(UINT first, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) { add(views, count, [=](Player& p, const D3D12_VERTEX_BUFFER_VIEW* all) { p.list->IASetVertexBuffers(first, count, all); }); }
    void IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW& view) { add([=](Player& p) { p.list->IASetIndexBuffer(&view); }); }
    void SetGraphicsRootSignature(ID3D12RootSignature* root) { add([=](Player& p) { p.list->SetGraphicsRootSignature(root); p.draws = true; }); }
    void SetComputeRootSignature(ID3D12RootSignature* root) { add([=](Player& p) { p.list->SetComputeRootSignature(root); p.computes = true; }); }
    void SetGraphicsRootConstantBufferView(UINT at, D3D12_GPU_VIRTUAL_ADDRESS address) { add([=](Player& p) { if (p.draws) p.list->SetGraphicsRootConstantBufferView(at, address); }); }
    void SetComputeRootConstantBufferView(UINT at, D3D12_GPU_VIRTUAL_ADDRESS address) { add([=](Player& p) { if (p.computes) p.list->SetComputeRootConstantBufferView(at, address); }); }
    void SetGraphicsRootDescriptorTable(UINT at, D3D12_GPU_DESCRIPTOR_HANDLE table) { add([=](Player& p) { if (p.draws) p.list->SetGraphicsRootDescriptorTable(at, table); }); }
    void SetComputeRootDescriptorTable(UINT at, D3D12_GPU_DESCRIPTOR_HANDLE table) { add([=](Player& p) { if (p.computes) p.list->SetComputeRootDescriptorTable(at, table); }); }
    void DrawInstanced(UINT vertices, UINT instances, UINT first, UINT first_instance) { add([=](Player& p) { if (p.usable) p.list->DrawInstanced(vertices, instances, first, first_instance); }); }
    void DrawIndexedInstanced(UINT indices, UINT instances, UINT first, INT base, UINT first_instance) { add([=](Player& p) { if (p.usable) p.list->DrawIndexedInstanced(indices, instances, first, base, first_instance); }); }
    void Dispatch(UINT x, UINT y, UINT z) { add([=](Player& p) { if (p.usable) p.list->Dispatch(x, y, z); }); }
    void ExecuteIndirect(ID3D12CommandSignature* kind, UINT most, ID3D12Resource* arguments, UINT64 offset, ID3D12Resource* number, UINT64 number_offset) { add([=](Player& p) { if (p.usable) p.list->ExecuteIndirect(kind, most, arguments, offset, number, number_offset); }); }

};
} // namespace xboxone::era::graphics::original
