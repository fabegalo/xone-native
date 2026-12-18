// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>

namespace xboxone::era {
// Host observations only. A fence may have completed before the thread woke up.
inline bool trace_gpu_dependencies() {
    static const bool enabled=[] {
        const auto error=GetLastError();
        wchar_t value[2]{};
        const bool active=GetEnvironmentVariableW(L"XONE_ERA_TRACE_DEPENDENCIES",value,2)==1 && value[0]==L'1';
        SetLastError(error);
        return active;
    }();
    return enabled;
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
