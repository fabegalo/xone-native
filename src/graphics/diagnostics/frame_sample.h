// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <atomic>
#include <string>
#include <windows.h>
#include <wrl/wrappers/corewrappers.h>

namespace xboxone::era::graphics {
// Serialize with the chain. Failed flips leave the request pending.
class FrameSample {
    static constexpr UINT limit=8;
    inline static std::atomic<UINT> count{0};
    std::wstring prefix;
    Microsoft::WRL::Wrappers::FileHandle trigger;
    ULONGLONG last=0;
    bool pending=false;
public:
    FrameSample() {
        wchar_t value[32768]{};
        const auto size=GetEnvironmentVariableW(L"XONE_ERA_CAPTURE_PREFIX",value,32768);
        if(!size || size>=32768)return;
        prefix.assign(value,size);
        const auto n=GetEnvironmentVariableW(L"XONE_ERA_CAPTURE_EVENT",value,32768);
        if(n) {
            const auto event=n<32768 ? OpenEventW(SYNCHRONIZE,FALSE,value):nullptr;
            if(event)trigger.Attach(event);
            else prefix.clear();
        }
    }
    bool requested() {
        if(prefix.empty() || count.load()>=limit)return false;
        if(pending)return true;
        if(trigger.IsValid())pending=WaitForSingleObject(trigger.Get(),0)==WAIT_OBJECT_0;
        else {
            const auto now=GetTickCount64();
            if(!last)last=now;
            pending=now-last>=60000;
        }
        return pending;
    }
    std::wstring accept() {
        pending=false;
        last=GetTickCount64();
        const auto index=count.fetch_add(1);
        return index<limit ? prefix+L"-"+std::to_wstring(index+1)+L".ppm":std::wstring{};
    }
};
}
