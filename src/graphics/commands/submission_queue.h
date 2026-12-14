// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "../device/submission.h"
#include <array>
#include <deque>
#include "../synchronization/completion.h"

namespace xboxone::era::graphics {
// Serialized by the device worker. A queue entry owns its memory, descriptors
// and command storage until the corresponding fence completes.
class SubmissionQueue {
    std::deque<GraphicsSubmission> pending;
    std::array<GraphicsCommands,128> idle_commands;
    size_t idle_count=0;
    FenceCompletion completion;
public:
    static constexpr size_t depth=64;
    size_t size() const {return pending.size();}
    void publish(GraphicsSubmission&& submission) {pending.push_back(std::move(submission));}
    void track_present(ID3D12Fence* fence,UINT64 value) {
        auto& marker=pending.emplace_back();
        marker.fence=fence;
        marker.value=value;
    }
    void reuse(Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& allocator,
               Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& list) {
        if(allocator || list || !idle_count)return;
        auto& idle=idle_commands[--idle_count];
        allocator.Swap(idle.allocator);
        list.Swap(idle.list);
    }
    HRESULT retire(bool wait,size_t keep);
};
}
