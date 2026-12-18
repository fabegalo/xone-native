// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>

namespace xboxone::era {
// Host observations only. A fence may have completed before the thread woke up.
inline bool trace_gpu_dependencies() {
    // Optional delay from the first probe keeps the bounded trace available after loading.
    static const ULONGLONG start=[]() -> ULONGLONG {
        const auto error=GetLastError();
        wchar_t value[12]{};
        const bool active=GetEnvironmentVariableW(L"XONE_ERA_TRACE_DEPENDENCIES",value,2)==1 && value[0]==L'1';
        const auto n=active ? GetEnvironmentVariableW(L"XONE_ERA_TRACE_AFTER_MS",value,12):0;
        SetLastError(error);
        if(!active || n>10)return UINT64_MAX;
        ULONGLONG delay=0;
        for(DWORD i=0;i<n;++i) {
            if(value[i]<L'0' || value[i]>L'9')return UINT64_MAX;
            delay=delay*10+(value[i]-L'0');
        }
        return delay ? GetTickCount64()+delay:0;
    }();
    return !start || (start!=UINT64_MAX && GetTickCount64()>=start);
}
inline UINT64 dependency_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline bool dependency_report(std::atomic<UINT>& reports,const char* kind) {
    const auto index=reports.fetch_add(1,std::memory_order_relaxed);
    if(index==4096)std::fprintf(stderr,"xone-era: dependency %s truncated\n",kind);
    return index<4096;
}
}
