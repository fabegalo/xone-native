// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <atomic>
#include <windows.h>

namespace xboxone::era::graphics {
inline UINT frame_timing_level() {
    static const UINT level=[] {
        const DWORD error=GetLastError();wchar_t value[8]{};
        const DWORD count=GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,8);
        const UINT result=count==1 && value[0]==L'1' ? 2u:
            count==3 && value[0]==L'f' && value[1]==L'p' && value[2]==L's' ? 1u:0u;
        SetLastError(error);return result;
    }();
    return level;
}
inline bool frame_timing() {return frame_timing_level()==2;}
inline LONGLONG timing_tick() {LARGE_INTEGER value{};QueryPerformanceCounter(&value);return value.QuadPart;}
inline double timing_ms(LONGLONG delta) {
    static const auto frequency=[] {LARGE_INTEGER value{};QueryPerformanceFrequency(&value);return value.QuadPart;}();
    return double(delta)*1000/double(frequency);
}
struct OperationTiming {
    LONGLONG* total=nullptr;
    std::atomic<UINT64>* aggregate=nullptr;
    LONGLONG start;
    explicit OperationTiming(LONGLONG* value):total(value),start(value ? timing_tick():0) {}
    explicit OperationTiming(std::atomic<UINT64>* value):aggregate(value),start(value ? timing_tick():0) {}
    ~OperationTiming(){if(total)*total+=timing_tick()-start;else if(aggregate)*aggregate+=timing_tick()-start;}
};
}
