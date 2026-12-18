// SPDX-License-Identifier: BSD-3-Clause
#include "value_writes.h"
#include "dependency_trace.h"

#include <deque>
#include <tuple>
#include <memory>
#include <mutex>
#include <d3d12.h>
#include <wrl/client.h>

namespace xboxone::era::graphics {
// GPU-ordered 32-bit title memory writes (reference worker command 0x27), retired in issue order.
struct ValueWrites {
    std::mutex lock;
    struct Publication {
        UINT64 target;
        volatile LONG* destination;
        LONG data;
        UINT64 queued_ns;
    };
    std::deque<Publication> pending;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 issued=0;
};
namespace {
struct ValueWait {
    std::shared_ptr<ValueWrites> writes;
    HANDLE event=nullptr;
    ~ValueWait() {if(event)CloseHandle(event);}
};
void publish_completed_value_writes(ValueWrites& writes) {
    std::lock_guard lock(writes.lock);
    const UINT64 completed=writes.fence->GetCompletedValue();
    if(completed==UINT64_MAX)return; // Device removal does not complete a GPU publication.
    const auto observed=trace_gpu_dependencies() ? dependency_ns():0;
    while(!writes.pending.empty() && writes.pending.front().target<=completed) {
        const auto& [value,destination,data,queued]=writes.pending.front();
        InterlockedExchange(destination,data);
        if(queued) {
            const auto published=dependency_ns();
            static std::atomic<UINT> reports{};
            if(published-queued>=1000000 && dependency_report(reports,"label"))
                std::fprintf(stderr,"xone-era: dependency label fence=%p value=%llu address=%p bytes=4 queued_ns=%llu observed_ns=%llu published_ns=%llu\n",
                    writes.fence.Get(),value,const_cast<LONG*>(destination),queued,observed,published);
        }
        writes.pending.pop_front();
    }
}
VOID CALLBACK value_write_ready(PTP_CALLBACK_INSTANCE,PVOID context,PTP_WAIT wait,TP_WAIT_RESULT) {
    const std::unique_ptr<ValueWait> owned(static_cast<ValueWait*>(context));
    auto& writes=*owned->writes;
    // A later callback may run first; publish every completed write in issue order.
    publish_completed_value_writes(writes);
    CloseThreadpoolWait(wait); // Allowed from its own callback; freed after it returns.
}
}
HRESULT signal_value_write(std::shared_ptr<ValueWrites>& writes,ID3D12Device* device,ID3D12CommandQueue* queue,void* destination,UINT value) {
    if(!writes) {
        auto created=std::make_shared<ValueWrites>();
        const HRESULT hr=device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&created->fence));
        if(FAILED(hr)) return hr;
        writes=std::move(created);
    }
    auto wait=std::make_unique<ValueWait>();wait->writes=writes;
    wait->event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if(!wait->event) return HRESULT_FROM_WIN32(GetLastError());
    const UINT64 target=writes->issued+1;
    {
        std::lock_guard lock(writes->lock);
        writes->pending.push_back({target,static_cast<volatile LONG*>(destination),LONG(value),
            trace_gpu_dependencies() ? dependency_ns():0});
    }
    PTP_WAIT pool=CreateThreadpoolWait(&value_write_ready,wait.get(),nullptr);
    // Every earlier GPU operation is already submitted to this queue, so the signal orders the write after it.
    HRESULT hr=pool ? queue->Signal(writes->fence.Get(),target) : HRESULT_FROM_WIN32(GetLastError());
    if(FAILED(hr)) {
        {std::lock_guard lock(writes->lock);writes->pending.pop_back();}
        if(pool)CloseThreadpoolWait(pool);
        return hr;
    }
    writes->issued=target;
    hr=writes->fence->SetEventOnCompletion(target,wait->event);
    if(FAILED(hr)) {CloseThreadpoolWait(pool);return hr;}
    SetThreadpoolWait(pool,wait->event,nullptr);
    wait.release();
    return S_OK;
}
}
