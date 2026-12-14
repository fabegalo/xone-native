// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <d3d12.h>
#include <wrl/wrappers/corewrappers.h>

namespace xboxone::era::graphics {
// Each serial queue owns its event. Never reuse a timed-out registration.
class FenceCompletion {
    Microsoft::WRL::Wrappers::Event event;
public:
    HRESULT wait(ID3D12Fence* fence,UINT64 target) {
        const auto done=fence->GetCompletedValue();
        if(done==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        if(done>=target)return S_OK;
        if(!event.IsValid()) {
            event.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
            if(!event.IsValid())return HRESULT_FROM_WIN32(GetLastError());
        }
        const HRESULT hr=fence->SetEventOnCompletion(target,event.Get());
        if(FAILED(hr))return hr;
        const DWORD status=WaitForSingleObject(event.Get(),5000);
        if(status!=WAIT_OBJECT_0) {
            const auto error=status==WAIT_FAILED ? GetLastError():ERROR_TIMEOUT;
            event.Close();
            return HRESULT_FROM_WIN32(error);
        }
        const auto completed=fence->GetCompletedValue();
        if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        return completed>=target ? S_OK:E_FAIL;
    }
};
}
