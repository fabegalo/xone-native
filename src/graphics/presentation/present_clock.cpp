// SPDX-License-Identifier: BSD-3-Clause
#define WIN32_LEAN_AND_MEAN
#include "present_clock.h"

namespace xboxone::era::graphics {
HRESULT PresentClock::pace(UINT interval) {
    if(!interval) {tick=0;fraction=0;return S_OK;}
    LARGE_INTEGER now{},rate{};
    if(!QueryPerformanceCounter(&now)) return HRESULT_FROM_WIN32(GetLastError());
    if(!frequency) {
        if(!QueryPerformanceFrequency(&rate)) return HRESULT_FROM_WIN32(GetLastError());
        if(rate.QuadPart<60 || rate.QuadPart>(LLONG_MAX-59)/4) return E_INVALIDARG;
        frequency=rate.QuadPart;
    }
    if(!tick) {tick=now.QuadPart;return S_OK;}
    // Reference 14004cae0 uses 60 Hz. Sonic 16299 140210bf0 advances its clock
    // by 100/60 each frame; 140214850 requests Present(1,0), also at 60 Hz.
    const auto numerator=frequency*interval+fraction;
    const auto period=numerator/60;
    if(tick>LLONG_MAX-period) return E_INVALIDARG;
    auto deadline=tick+period;
    if(now.QuadPart>deadline && now.QuadPart-deadline>period) deadline=now.QuadPart;
    while(now.QuadPart<deadline) {
        const auto remaining=deadline-now.QuadPart;
        if(remaining>LLONG_MAX/10000000) return E_INVALIDARG;
        const auto scaled=remaining*10000000;
        LARGE_INTEGER due{};
        due.QuadPart=-(scaled/frequency+(scaled%frequency ? 1 : 0));
        if(!timer.IsValid()) {
            timer.Attach(CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS));
            if(!timer.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
        }
        if(!SetWaitableTimer(timer.Get(),&due,0,nullptr,nullptr,FALSE)) return HRESULT_FROM_WIN32(GetLastError());
        const DWORD waited=WaitForSingleObject(timer.Get(),5000);
        if(waited!=WAIT_OBJECT_0) return HRESULT_FROM_WIN32(waited==WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
        if(!QueryPerformanceCounter(&now)) return HRESULT_FROM_WIN32(GetLastError());
    }
    tick=deadline;fraction=UINT(numerator%60);
    return S_OK;
}
}
