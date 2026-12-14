// SPDX-License-Identifier: BSD-3-Clause
#define WIN32_LEAN_AND_MEAN
#include "submission_queue.h"
#include <wrl/wrappers/corewrappers.h>

namespace xboxone::era::graphics {
HRESULT SubmissionQueue::retire(bool wait,size_t keep) {
    while(!pending.empty()) {
        const auto& first=pending.front();
        const auto completed=first.fence->GetCompletedValue();
        if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        if(completed<first.value) {
            if(!wait || pending.size()<=keep)break;
            const auto hr=completion.wait(first.fence.Get(),first.value);
            if(FAILED(hr))return hr;
        }
        auto retired=std::move(pending.front());
        pending.pop_front();
        // A presentation fence participates in WaitUntilIdle. Its command storage belongs to the swap chain.
        if(retired.allocator && retired.list && idle_count<idle_commands.size()) {
            auto& idle=idle_commands[idle_count++];
            idle.allocator=std::move(retired.allocator);idle.list=std::move(retired.list);
        }
    }
    return S_OK;
}
}
