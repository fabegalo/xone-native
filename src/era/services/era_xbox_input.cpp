// SPDX-License-Identifier: BSD-3-Clause
#include "era_winrt_classes.h"
#include "era_winrt_object.h"
#include "../session/era_session.h"
#include <activation.h>
#include <xinput.h>
#include <winstring.h>
#include <atomic>
#include <memory>
#include <new>
#include <cstdio>
#include <cmath>
#include <intrin.h>
#include <GameInput.h>
#include <wrl/client.h>
#include <algorithm>

namespace xboxone::era {
HRESULT translate_host_gamepad(const GameInputGamepadState& input,XINPUT_GAMEPAD& output) {
    const float triggers[]{input.leftTrigger,input.rightTrigger};
    const float axes[]{input.leftThumbstickX,input.leftThumbstickY,input.rightThumbstickX,input.rightThumbstickY};
    for(float value:triggers)if(!std::isfinite(value) || value<0 || value>1)return E_INVALIDARG;
    for(float value:axes)if(!std::isfinite(value) || value< -1 || value>1)return E_INVALIDARG;
    XINPUT_GAMEPAD next{};
    const std::pair<GameInputGamepadButtons,UINT> buttons[]{
        {GameInputGamepadMenu,XINPUT_GAMEPAD_START},{GameInputGamepadView,XINPUT_GAMEPAD_BACK},
        {GameInputGamepadA,XINPUT_GAMEPAD_A},{GameInputGamepadB,XINPUT_GAMEPAD_B},{GameInputGamepadX,XINPUT_GAMEPAD_X},{GameInputGamepadY,XINPUT_GAMEPAD_Y},
        {GameInputGamepadDPadUp,XINPUT_GAMEPAD_DPAD_UP},{GameInputGamepadDPadDown,XINPUT_GAMEPAD_DPAD_DOWN},
        {GameInputGamepadDPadLeft,XINPUT_GAMEPAD_DPAD_LEFT},{GameInputGamepadDPadRight,XINPUT_GAMEPAD_DPAD_RIGHT},
        {GameInputGamepadLeftShoulder,XINPUT_GAMEPAD_LEFT_SHOULDER},{GameInputGamepadRightShoulder,XINPUT_GAMEPAD_RIGHT_SHOULDER},
        {GameInputGamepadLeftThumbstick,XINPUT_GAMEPAD_LEFT_THUMB},{GameInputGamepadRightThumbstick,XINPUT_GAMEPAD_RIGHT_THUMB}};
    for(const auto& [native,legacy]:buttons)if(input.buttons&native)next.wButtons|=legacy;
    const auto axis=[](float value){return SHORT(std::lround(value*(value<0 ? 32768.f:32767.f)));};
    next.bLeftTrigger=BYTE(std::lround(input.leftTrigger*255.f));next.bRightTrigger=BYTE(std::lround(input.rightTrigger*255.f));
    next.sThumbLX=axis(input.leftThumbstickX);next.sThumbLY=axis(input.leftThumbstickY);
    next.sThumbRX=axis(input.rightThumbstickX);next.sThumbRY=axis(input.rightThumbstickY);
    output=next;return S_OK;
}
HRESULT prepare_host_rumble(UINT motors,const std::array<float,4>& levels,GameInputRumbleParams& output,UINT& unavailable) {
    constexpr UINT bits[]{GameInputRumbleLowFrequency,GameInputRumbleHighFrequency,GameInputRumbleLeftTrigger,GameInputRumbleRightTrigger};
    UINT requested=0;
    for(UINT i=0;i<4;++i) {
        if(!std::isfinite(levels[i]) || levels[i]<0 || levels[i]>1)return E_INVALIDARG;
        if(levels[i])requested|=bits[i];
    }
    auto applied=levels;
    for(UINT i=0;i<4;++i)if(!(motors&bits[i]))applied[i]=0;
    output={applied[0],applied[1],applied[2],applied[3]};unavailable=requested&~motors;return S_OK;
}
namespace {
constexpr wchar_t controller_class[] = L"Windows.Xbox.Input.Controller";
constexpr GUID iid_statics{0x7400624f,0x144b,0x47fc,{0x9f,0x3b,0x1d,0xca,0xfb,0x48,0x28,0x73}};
constexpr GUID iid_controller{0x9776ff56,0x9bfd,0x4581,{0xad,0x45,0xb6,0x45,0xbb,0xa5,0x26,0xd6}};
WinrtEvent added, removed;
WinrtEvent gamepad_added, gamepad_removed;
WinrtEvent pairing_changed;
constexpr GUID iid_gamepad_statics{0x8c4c1bcd,0xfdab,0x4bf8,{0xbd,0xe9,0xab,0xb2,0xb1,0xd6,0xfd,0xd3}};
constexpr GUID iid_gamepad{0x082e402c,0x07df,0x45e1,{0xa5,0xab,0xa3,0x12,0x7a,0xf1,0x97,0xb5}};
constexpr wchar_t gamepad_class[] = L"Windows.Xbox.Input.Gamepad";
std::mutex input_mutex;
std::atomic<DWORD> event_thread{0};
UINT_PTR input_timer = 0;
bool initialized = false;
ULONGLONG last_poll = 0; // Connection discovery uses the existing 32-ms timer, not every dispatched message.
std::array<bool, XUSER_MAX_COUNT> connected{};
bool vibration_work_pending=false; // At most one coalesced hardware update on the Windows thread pool.
void CALLBACK apply_vibration_work(PTP_CALLBACK_INSTANCE,void*,PTP_WORK);

struct HostGamepad {
    std::shared_ptr<void> library; // The device may outlive its slot or the active title.
    Microsoft::WRL::ComPtr<IGameInputDevice> device;
};
std::array<std::shared_ptr<HostGamepad>,XUSER_MAX_COUNT> connected_devices{};
struct GameInputHost {
    std::shared_ptr<void> library;
    Microsoft::WRL::ComPtr<IGameInput> api;
    GameInputCallbackToken callback=0;
    std::mutex mutex;
    std::array<std::shared_ptr<HostGamepad>,XUSER_MAX_COUNT> devices{};
    std::atomic<HRESULT> discovery_error{S_OK};
    static void CALLBACK changed(GameInputCallbackToken,void* context,IGameInputDevice* device,UINT64,
                                GameInputDeviceStatus current,GameInputDeviceStatus) {
        auto& host=*static_cast<GameInputHost*>(context);
        try {
            std::lock_guard lock(host.mutex);
            const auto existing=std::find_if(host.devices.begin(),host.devices.end(),[&](const auto& pad){return pad && pad->device.Get()==device;});
            if(!(current&GameInputDeviceConnected)) {if(existing!=host.devices.end())existing->reset();return;}
            if(existing!=host.devices.end())return;
            const auto slot=std::find(host.devices.begin(),host.devices.end(),nullptr);if(slot==host.devices.end())return;
            auto pad=std::make_shared<HostGamepad>();pad->library=host.library;pad->device=device;*slot=std::move(pad);
            std::fprintf(stderr,"xone-era: GameInput pad %zu connected rumble_motors=0x%X\n",SIZE_T(slot-host.devices.begin()),
                UINT(device->GetDeviceInfo()->supportedRumbleMotors));
        }catch(const std::bad_alloc&){host.discovery_error=E_OUTOFMEMORY;}
    }
    GameInputHost() {
        const auto module=LoadLibraryExW(L"gameinput.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);if(!module)return;
        library=std::shared_ptr<void>(module,[](void* p){FreeLibrary(static_cast<HMODULE>(p));});
        const auto create=reinterpret_cast<decltype(&GameInputCreate)>(GetProcAddress(module,"GameInputCreate"));
        HRESULT hr=create ? create(&api):HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        if(SUCCEEDED(hr))hr=start_callbacks();
        if(FAILED(hr)) {api.Reset();std::fprintf(stderr,"xone-era: GameInput unavailable 0x%08lX; XInput two-motor adapter retained\n",hr);}
        else std::fputs("xone-era: GameInput device adapter active; rumble requires reported motor capabilities\n",stderr);
    }
    HRESULT start_callbacks() {
        if(!api || callback)return S_OK;
        {std::lock_guard lock(mutex);devices={};}
        discovery_error=S_OK;
        return api->RegisterDeviceCallback(nullptr,GameInputKindGamepad,GameInputDeviceConnected,
            GameInputBlockingEnumeration,this,changed,&callback);
    }
    void stop_callbacks() {
        if(api && callback) {
            // Unregister also stops dispatch; the legacy runtime can fail retirement after StopCallback.
            if(!api->UnregisterCallback(callback,5000000)) {
                std::fputs("xone-era: GameInput callback did not retire before teardown\n",stderr);
                RaiseFailFastException(nullptr,nullptr,0);
            }
            callback=0;
        }
    }
    ~GameInputHost() {
        stop_callbacks();
        devices={};api.Reset();
    }
    std::shared_ptr<HostGamepad> pad(DWORD index) {
        std::lock_guard lock(mutex);return index<devices.size() ? devices[index]:nullptr;
    }
    DWORD read(const std::shared_ptr<HostGamepad>& pad,XINPUT_STATE* out,RawGamepadReading* precise=nullptr) const {
        if(!pad || !(pad->device->GetDeviceStatus()&GameInputDeviceConnected))return ERROR_DEVICE_NOT_CONNECTED;
        Microsoft::WRL::ComPtr<IGameInputReading> reading;
        auto hr=api->GetCurrentReading(GameInputKindGamepad,pad->device.Get(),&reading);if(FAILED(hr))return DWORD(hr);
        GameInputGamepadState state{};if(!reading->GetGamepadState(&state))return ERROR_INVALID_DATA;
        XINPUT_STATE next{};hr=translate_host_gamepad(state,next.Gamepad);if(FAILED(hr))return DWORD(hr);
        next.dwPacketNumber=DWORD(reading->GetTimestamp());*out=next;
        if(precise) {
            precise->left_trigger=state.leftTrigger;precise->right_trigger=state.rightTrigger;
            precise->left_x=state.leftThumbstickX;precise->left_y=state.leftThumbstickY;
            precise->right_x=state.rightThumbstickX;precise->right_y=state.rightThumbstickY;
        }
        return ERROR_SUCCESS;
    }
};

struct HostInput {
    GameInputHost native;
    PTP_WORK vibration_work=CreateThreadpoolWork(apply_vibration_work,nullptr,nullptr);
    HRESULT vibration_work_error=vibration_work ? S_OK:HRESULT_FROM_WIN32(GetLastError());
    HMODULE module = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    decltype(&XInputGetState) get = module ? reinterpret_cast<decltype(get)>(GetProcAddress(module, "XInputGetState")) : nullptr;
    decltype(&XInputSetState) set = module ? reinterpret_cast<decltype(set)>(GetProcAddress(module, "XInputSetState")) : nullptr;
    // Unattended test runs only: XONE_ERA_AUTO_A=<period ms> holds A for 150 ms each period on pad 0,
    // which then reads as connected; real input on that pad is merged. Off unless the host sets it.
    const DWORD auto_a = [] {
        wchar_t value[16]{};
        const DWORD n = GetEnvironmentVariableW(L"XONE_ERA_AUTO_A", value, 16);
        return n && n < 16 ? DWORD(wcstoul(value, nullptr, 10)) : 0ul;
    }();
    // Timed drive alone leaves a connected physical controller in control.
    // An explicit supervisor event isolates the test slot, including rumble.
    // XONE_ERA_TEST_DRIVE_AFTER_MS moves the A-to-drive switch (default 120000) for slow storage mounts.
    const DWORD drive_after = [] {
        wchar_t value[16]{};const DWORD n=GetEnvironmentVariableW(L"XONE_ERA_TEST_DRIVE_AFTER_MS",value,16);
        const auto after=n && n<16 ? DWORD(wcstoul(value,nullptr,10)) : 0ul;
        return after>=10000 && after<=300000 ? after : 120000ul;
    }();
    const DWORD test_drive = [this] {
        wchar_t value[16]{};const DWORD n=GetEnvironmentVariableW(L"XONE_ERA_TEST_DRIVE_MS",value,16);
        if(!n || n>=16)return 0ul;
        wchar_t* end=nullptr;const auto duration=wcstoul(value,&end,10);
        if(!end || *end || duration<=drive_after || duration>600000)return 0ul;
        std::fprintf(stderr,"xone-era: synthetic test-pad drive enabled for %lu ms; controls begin after %lu ms\n",duration,drive_after);
        return DWORD(duration);
    }();
    // A test supervisor can delay the scripted drive past a slow menu. This
    // opt-in gate never consumes input from a connected physical controller.
    const HANDLE drive_ready=[this]() -> HANDLE {
        if(!test_drive)return nullptr;
        wchar_t name[260]{};
        const DWORD length=GetEnvironmentVariableW(L"XONE_ERA_TEST_DRIVE_EVENT",name,260);
        if(!length)return nullptr;
        const auto event=length<260 ? OpenEventW(SYNCHRONIZE,FALSE,name):nullptr;
        if(!event) {
            std::fputs("xone-era: test-pad start event unavailable, drive disabled\n",stderr);
            return INVALID_HANDLE_VALUE;
        }
        return event;
    }();
    // An optional auto-reset event requests B on the isolated synthetic pad only.
    const HANDLE test_back=[this]() -> HANDLE {
        if(!drive_ready || drive_ready==INVALID_HANDLE_VALUE)return nullptr;
        wchar_t name[260]{};
        const auto n=GetEnvironmentVariableW(L"XONE_ERA_TEST_B_EVENT",name,260);
        return n && n<260 ? OpenEventW(SYNCHRONIZE,FALSE,name):nullptr;
    }();
    std::atomic<ULONGLONG> back_until{0};
    const ULONGLONG test_start=GetTickCount64();
    std::atomic<ULONGLONG> drive_start{0};
    std::atomic<bool> menu_press_reported{false};
    bool scripted(DWORD index) const {return !index && drive_ready && drive_ready!=INVALID_HANDLE_VALUE;}
    bool available() const {return native.api || get;}
    DWORD state(DWORD index, XINPUT_STATE* out,const std::shared_ptr<HostGamepad>* retained=nullptr,RawGamepadReading* precise=nullptr) {
        const DWORD error = scripted(index) ? ERROR_DEVICE_NOT_CONNECTED:
            native.api ? native.read(retained ? *retained:native.pad(index),out,precise):
            get ? get(index,out):ERROR_PROC_NOT_FOUND;
        if ((!auto_a && !test_drive) || index) return error;
        if (error == ERROR_DEVICE_NOT_CONNECTED) *out = {};
        else if (error) return error;
        if(test_drive && error==ERROR_SUCCESS)return error;
        const auto elapsed=GetTickCount64()-test_start;
        auto start=drive_ready ? drive_start.load():ULONGLONG(drive_after);
        if(!start && drive_ready!=INVALID_HANDLE_VALUE && elapsed>=drive_after && elapsed<test_drive &&
            WaitForSingleObject(drive_ready,0)==WAIT_OBJECT_0) {
            if(drive_start.compare_exchange_strong(start,elapsed)) {
                start=elapsed;
                std::fprintf(stderr,"xone-era: synthetic test-pad drive started elapsed_ms=%llu\n",start);
            }
        }
        const bool menu=!test_drive || (elapsed<test_drive && (!start || elapsed<start));
        if(auto_a && menu && GetTickCount64() % (auto_a < 300 ? 300 : auto_a) < 150) {
            out->Gamepad.wButtons |= XINPUT_GAMEPAD_A;
            if(precise && scripted(index) && !menu_press_reported.exchange(true))
                std::fprintf(stderr,"xone-era: scripted pad 0 menu A read elapsed_ms=%llu\n",elapsed);
        }
        if(test_drive && error==ERROR_DEVICE_NOT_CONNECTED && start && elapsed>=start && elapsed<test_drive) {
            if(test_back && WaitForSingleObject(test_back,0)==WAIT_OBJECT_0) {
                back_until.store(elapsed+1200);
                std::fprintf(stderr,"xone-era: synthetic pad B elapsed_ms=%llu\n",elapsed);
            }
            if(elapsed<back_until.load())out->Gamepad.wButtons|=XINPUT_GAMEPAD_B;
            const auto phase=(elapsed-start)%16000;
            out->Gamepad.bRightTrigger=phase<8000 || phase>=12000 ? 255:0;
            out->Gamepad.sThumbLX=phase>=6000 && phase<8000 ? 16384:phase>=12000 ? -16384:0;
        }
        ++out->dwPacketNumber;
        return ERROR_SUCCESS;
    }
    HRESULT rumble(DWORD index,const std::shared_ptr<HostGamepad>& pad,const std::array<float,4>& levels,UINT* unavailable=nullptr) const {
        const UINT motors=scripted(index) ? 0u:native.api ? (pad ? UINT(pad->device->GetDeviceInfo()->supportedRumbleMotors):0u):
            UINT(GameInputRumbleLowFrequency|GameInputRumbleHighFrequency);
        GameInputRumbleParams request{};UINT missing=0;
        const auto hr=prepare_host_rumble(motors,levels,request,missing);if(FAILED(hr))return hr;
        if(unavailable)*unavailable=missing;
        if(scripted(index))return hr; // The virtual pad has no physical motors.
        if(native.api) {
            if(!pad || !(pad->device->GetDeviceStatus()&GameInputDeviceConnected))return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
            pad->device->SetRumbleState(&request);return S_OK;
        }
        if(!set)return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        XINPUT_VIBRATION value{WORD(std::lround(request.lowFrequency*65535.f)),WORD(std::lround(request.highFrequency*65535.f))};
        const auto error=set(index,&value);
        if(error==ERROR_DEVICE_NOT_CONNECTED && auto_a && !index && !levels[0] && !levels[1])return S_OK;
        return HRESULT_FROM_WIN32(error);
    }
    ~HostInput() {
        if(test_back)CloseHandle(test_back);
        if(drive_ready && drive_ready!=INVALID_HANDLE_VALUE)CloseHandle(drive_ready);
        if(vibration_work) {WaitForThreadpoolWorkCallbacks(vibration_work,TRUE);CloseThreadpoolWork(vibration_work);}
        if (module) FreeLibrary(module);
    }
};
HostInput& host() { static HostInput input; return input; }

template<class T> ULONG STDMETHODCALLTYPE retain(T* self) { return ++self->refs; }
template<class T> ULONG STDMETHODCALLTYPE release(T* self) {
    const ULONG refs = --self->refs;
    if (!refs) delete self;
    return refs;
}
template<class T> HRESULT STDMETHODCALLTYPE dynamic_query(T* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    return self->query(self, iid, out);
}
struct Controller;
struct Gamepad : WinrtObject { Controller* owner = nullptr; };
struct Controller : WinrtObject {
    std::atomic<ULONG> refs{1}; DWORD index = 0; Gamepad gamepad;
    std::shared_ptr<HostGamepad> native_device;
    IInspectable* user = nullptr;
    bool vibrating = false;
    std::array<float,4> requested_vibration{};
    bool vibration_pending=false;
    void* vibration_caller=nullptr;
    void apply_vibration() {
        if(!vibration_pending)return;
        UINT unavailable=0;const auto hr=host().rumble(index,native_device,requested_vibration,&unavailable);
        vibration_pending=false;
        static std::atomic<UINT> limitations{0},failures{0};
        if(unavailable && limitations.fetch_add(1)<8)std::fprintf(stderr,
            "xone-era: gamepad %lu vibration accepted; unavailable physical motors=0x%X requested=%g/%g/%g/%g caller=%p\n",
            index,unavailable,requested_vibration[0],requested_vibration[1],requested_vibration[2],requested_vibration[3],vibration_caller);
        if(FAILED(hr)) {
            if(failures.fetch_add(1)<8)std::fprintf(stderr,"xone-era: gamepad %lu physical vibration failed 0x%08lX; title request remains accepted\n",index,hr);
            if(hr==HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED))vibrating=false;
        }else {
            vibrating=false;
            for(UINT i=0;i<4;++i)if(requested_vibration[i] && !(unavailable&(1u<<i)))vibrating=true;
        }
    }
    void stop_vibration() {
        requested_vibration={};vibration_pending=false;
        if (vibrating) {
            const auto hr=host().rumble(index,native_device,{});
            if (SUCCEEDED(hr) || hr==HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED)) vibrating = false;
            else std::fprintf(stderr, "xone-era: controller %lu vibration teardown failed HRESULT 0x%08lX\n", index, hr);
        }
    }
    ~Controller() { stop_vibration(); if (user) user->Release(); }
};
std::array<Controller*, XUSER_MAX_COUNT> controller_objects{};
void CALLBACK apply_vibration_work(PTP_CALLBACK_INSTANCE,void*,PTP_WORK) {
    std::lock_guard lock(input_mutex);
    for(auto* controller:controller_objects)if(controller) {
        if(event_thread && session_title_input())controller->apply_vibration();else controller->stop_vibration();
    }
    vibration_work_pending=false;
}
HRESULT controller_query(WinrtObject* self, REFIID iid, void** out) {
    if (iid == iid_gamepad) {
        auto* controller = static_cast<Controller*>(self);
        *out = &controller->gamepad; retain(controller); return S_OK;
    }
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IInspectable) && iid != iid_controller) return E_NOINTERFACE;
    *out = self; retain(static_cast<Controller*>(self)); return S_OK;
}
HRESULT gamepad_query(WinrtObject* self, REFIID iid, void** out) {
    return controller_query(static_cast<Gamepad*>(self)->owner, iid, out);
}
ULONG STDMETHODCALLTYPE gamepad_retain(Gamepad* self) { return retain(self->owner); }
ULONG STDMETHODCALLTYPE gamepad_release(Gamepad* self) { return release(self->owner); }
HRESULT STDMETHODCALLTYPE controller_id(Controller* self, UINT64* out) {
    if (!out) return E_POINTER;
    *out = UINT64(self->index) + 1; return S_OK;
}
HRESULT STDMETHODCALLTYPE controller_type(Controller*, HSTRING* out) {
    if (!out) return E_POINTER;
    return WindowsCreateString(L"Windows.Xbox.Input.Gamepad", 26, out);
}
HRESULT STDMETHODCALLTYPE controller_user(Controller* self, IInspectable** out) {
    if (!out) return E_POINTER;
    *out = self->user;
    self->user->AddRef();
    return S_OK;
}
HRESULT STDMETHODCALLTYPE gamepad_vibration(Gamepad* self, const std::array<float, 4>* input) {
    std::array<float, 4> value{}; SIZE_T read = 0;
    if (!input || !ReadProcessMemory(GetCurrentProcess(), input, value.data(), sizeof value, &read) || read != sizeof value)
        return E_INVALIDARG;
    for (float level : value) if (!std::isfinite(level) || level < 0 || level > 1) return E_INVALIDARG;
    std::lock_guard lock(input_mutex);
    if (!session_title_input()) { self->owner->stop_vibration(); return S_OK; }
    // Reference 14019a500/1404b0e40 accepts desired state; hardware application is separate.
    if(self->owner->requested_vibration!=value) {
        self->owner->requested_vibration=value;self->owner->vibration_pending=true;
        self->owner->vibration_caller=_ReturnAddress();
        if(event_thread && !vibration_work_pending) {
            vibration_work_pending=true;SubmitThreadpoolWork(host().vibration_work);
        }
    }
    return S_OK;
}
HRESULT STDMETHODCALLTYPE raw_gamepad_reading(Gamepad* self,RawGamepadReading* out) {
    if (!out) return E_POINTER;
    *out = {};
    if (!host().available()) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    XINPUT_STATE state{};
    RawGamepadReading precise{};
    const DWORD error=host().state(self->owner->index,&state,&self->owner->native_device,&precise);
    if (error) return HRESULT_FROM_WIN32(error);
    if (!session_title_input()) {
        state.Gamepad = {};
        std::lock_guard lock(input_mutex);
        self->owner->stop_vibration();
    }
    LARGE_INTEGER counter{},frequency{};
    if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&frequency) || frequency.QuadPart<=0)
        return E_FAIL;
    RawGamepadReading value{};
    value.timestamp=UINT64(counter.QuadPart/frequency.QuadPart)*10000000 +
        UINT64(counter.QuadPart%frequency.QuadPart)*10000000/UINT64(frequency.QuadPart);
    const UINT buttons=state.Gamepad.wButtons;
    value.buttons=((buttons&0xf)<<8) | ((buttons&0x30)>>2) | ((buttons&0xc0)<<8) |
        ((buttons&0x300)<<4) | ((buttons&0xf000)>>8);
    value.left_trigger=state.Gamepad.bLeftTrigger/255.f;
    value.right_trigger=state.Gamepad.bRightTrigger/255.f;
    const auto axis=[](SHORT v){return v/(v<0 ? 32768.f : 32767.f);};
    value.left_x=axis(state.Gamepad.sThumbLX); value.left_y=axis(state.Gamepad.sThumbLY);
    value.right_x=axis(state.Gamepad.sThumbRX); value.right_y=axis(state.Gamepad.sThumbRY);
    if(host().native.api && self->owner->native_device && session_title_input()) {
        value.left_trigger=precise.left_trigger;value.right_trigger=precise.right_trigger;
        value.left_x=precise.left_x;value.left_y=precise.left_y;value.right_x=precise.right_x;value.right_y=precise.right_y;
    }
    *out=value;
    return S_OK;
}
struct GamepadReading : WinrtObject {
    std::atomic<ULONG> refs{1};
    RawGamepadReading value{};
    UINT64 timestamp = 0; // Foundation.DateTime: UTC FILETIME units, unlike the raw monotonic timestamp.
};
HRESULT reading_query(WinrtObject* self, REFIID iid, void** out) {
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IInspectable)) return E_NOINTERFACE;
    *out = self; retain(static_cast<GamepadReading*>(self)); return S_OK;
}
HRESULT STDMETHODCALLTYPE reading_iids(GamepadReading*, ULONG* count, IID** iids) {
    if (!count || !iids) return E_POINTER;
    *count = 0; *iids = nullptr; return S_OK; // Reference 14019a0a0; private reading IID remains unaudited.
}
HRESULT STDMETHODCALLTYPE reading_time(GamepadReading* self, UINT64* out) {
    if (!out) return E_POINTER; *out = self->timestamp; return S_OK;
}
HRESULT STDMETHODCALLTYPE reading_buttons(GamepadReading* self, UINT* out) {
    if (!out) return E_POINTER; *out = self->value.buttons; return S_OK;
}
template<UINT Mask> HRESULT STDMETHODCALLTYPE reading_button(GamepadReading* self, boolean* out) {
    if (!out) return E_POINTER; *out = (self->value.buttons & Mask) != 0; return S_OK;
}
template<float RawGamepadReading::*Member> HRESULT STDMETHODCALLTYPE reading_axis(GamepadReading* self, float* out) {
    if (!out) return E_POINTER; *out = self->value.*Member; return S_OK;
}
HRESULT STDMETHODCALLTYPE gamepad_reading(Gamepad* self, GamepadReading** out) try {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto reading = std::make_unique<GamepadReading>();
    const HRESULT hr = raw_gamepad_reading(self, &reading->value);
    if (FAILED(hr)) return hr;
    FILETIME time{}; GetSystemTimePreciseAsFileTime(&time);
    reading->timestamp = (UINT64(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    static const auto table = [] {
        auto t = winrt_vtable();
        t[0] = reinterpret_cast<const void*>(&dynamic_query<GamepadReading>);
        t[1] = reinterpret_cast<const void*>(&retain<GamepadReading>); t[2] = reinterpret_cast<const void*>(&release<GamepadReading>);
        t[3] = reinterpret_cast<const void*>(&reading_iids);
        t[6] = reinterpret_cast<const void*>(&reading_time); t[7] = reinterpret_cast<const void*>(&reading_buttons);
        t[8] = reinterpret_cast<const void*>(&reading_button<0x100>); t[9] = reinterpret_cast<const void*>(&reading_button<0x200>);
        t[10] = reinterpret_cast<const void*>(&reading_button<0x400>); t[11] = reinterpret_cast<const void*>(&reading_button<0x800>);
        t[12] = reinterpret_cast<const void*>(&reading_button<0x4>); t[13] = reinterpret_cast<const void*>(&reading_button<0x8>);
        t[14] = reinterpret_cast<const void*>(&reading_button<0x4000>); t[15] = reinterpret_cast<const void*>(&reading_button<0x8000>);
        t[16] = reinterpret_cast<const void*>(&reading_button<0x1000>); t[17] = reinterpret_cast<const void*>(&reading_button<0x2000>);
        t[18] = reinterpret_cast<const void*>(&reading_button<0x10>); t[19] = reinterpret_cast<const void*>(&reading_button<0x20>);
        t[20] = reinterpret_cast<const void*>(&reading_button<0x40>); t[21] = reinterpret_cast<const void*>(&reading_button<0x80>);
        t[22] = reinterpret_cast<const void*>(&reading_axis<&RawGamepadReading::left_trigger>);
        t[23] = reinterpret_cast<const void*>(&reading_axis<&RawGamepadReading::right_trigger>);
        t[24] = reinterpret_cast<const void*>(&reading_axis<&RawGamepadReading::left_x>);
        t[25] = reinterpret_cast<const void*>(&reading_axis<&RawGamepadReading::left_y>);
        t[26] = reinterpret_cast<const void*>(&reading_axis<&RawGamepadReading::right_x>);
        t[27] = reinterpret_cast<const void*>(&reading_axis<&RawGamepadReading::right_y>);
        return t;
    }();
    static_cast<WinrtObject&>(*reading) = {table.data(), L"Windows.Xbox.Input.GamepadReading", __uuidof(IInspectable), &reading_query};
    *out = reading.release(); return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
HRESULT make_controller(DWORD index, Controller** out,const std::shared_ptr<HostGamepad>& device) {
    static const auto table = [] {
        auto t = winrt_vtable();
        t[0] = reinterpret_cast<const void*>(&dynamic_query<Controller>);
        t[1] = reinterpret_cast<const void*>(&retain<Controller>); t[2] = reinterpret_cast<const void*>(&release<Controller>);
        t[6] = reinterpret_cast<const void*>(&controller_id); t[7] = reinterpret_cast<const void*>(&controller_type);
        t[8] = reinterpret_cast<const void*>(&controller_user); // IController.User, shared local session profile.
        return t;
    }();
    auto object = std::make_unique<Controller>();
    const HRESULT hr = title_local_user(reinterpret_cast<void**>(&object->user));
    if (FAILED(hr)) return hr;
    static_cast<WinrtObject&>(*object) = {table.data(), controller_class, iid_controller, &controller_query};
    object->index = index;
    object->native_device=device;
    static const auto pad_table = [] {
        auto t = winrt_vtable();
        t[0] = reinterpret_cast<const void*>(&dynamic_query<Gamepad>);
        t[1] = reinterpret_cast<const void*>(&gamepad_retain); t[2] = reinterpret_cast<const void*>(&gamepad_release);
        t[6] = reinterpret_cast<const void*>(&gamepad_vibration); // Reference 14019a500: four floats, by address on x64.
        t[7] = reinterpret_cast<const void*>(&gamepad_reading); // Reference 14019a5c0 returns an immutable reading object.
        t[8] = reinterpret_cast<const void*>(&raw_gamepad_reading); // Reference 14019a690 copies exactly 40 bytes.
        return t;
    }();
    static_cast<WinrtObject&>(object->gamepad) = {pad_table.data(), gamepad_class, iid_gamepad, &gamepad_query};
    object->gamepad.owner = object.get();
    *out = object.release();
    return S_OK;
}

struct ControllerView : WinrtObject {
    std::atomic<ULONG> refs{1};
    std::vector<IUnknown*> items;
    ~ControllerView() { for (auto* item : items) item->Release(); }
};
GUID view_iid() {
    static const GUID iid = winrt_pinterface_iid("pinterface({bbe1fa4c-b0e3-4583-baef-1f1b2e483e56};{9776ff56-9bfd-4581-ad45-b645bba526d6})");
    return iid;
}
HRESULT view_query(WinrtObject* self, REFIID iid, void** out) {
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IInspectable) && iid != self->iid) return E_NOINTERFACE;
    *out = self; retain(static_cast<ControllerView*>(self)); return S_OK;
}
HRESULT STDMETHODCALLTYPE view_get(ControllerView* self, UINT index, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (index >= self->items.size()) return E_BOUNDS;
    self->items[index]->AddRef(); *out = self->items[index]; return S_OK;
}
HRESULT STDMETHODCALLTYPE view_size(ControllerView* self, UINT* out) {
    if (!out) return E_POINTER;
    *out = static_cast<UINT>(self->items.size()); return S_OK;
}
HRESULT STDMETHODCALLTYPE view_index(ControllerView* self, void* item, UINT* index, boolean* found) {
    if (!index || !found) return E_POINTER;
    *index = 0; *found = false;
    for (UINT i = 0; i < self->items.size(); ++i) if (self->items[i] == item) { *index = i; *found = true; break; }
    return S_OK;
}
HRESULT STDMETHODCALLTYPE view_many(ControllerView* self, UINT start, UINT capacity, void** items, UINT* actual) {
    if (!actual) return E_POINTER;
    *actual = 0;
    if (start > self->items.size()) return E_BOUNDS;
    if (capacity && !items) return E_POINTER;
    for (; *actual < capacity && start + *actual < self->items.size(); ++*actual) {
        auto* item = self->items[start + *actual]; item->AddRef(); items[*actual] = item;
    }
    return S_OK;
}
HRESULT STDMETHODCALLTYPE controllers(WinrtObject* self, void** out) try {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!host().available()) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    if(!event_thread) {const auto hr=start_title_input();if(FAILED(hr))return hr;}
    if(event_thread==GetCurrentThreadId()) {const auto hr=poll_title_input();if(FAILED(hr))return hr;}
    static const auto table = [] {
        auto t = winrt_vtable();
        t[0] = reinterpret_cast<const void*>(&dynamic_query<ControllerView>);
        t[1] = reinterpret_cast<const void*>(&retain<ControllerView>); t[2] = reinterpret_cast<const void*>(&release<ControllerView>);
        t[6] = reinterpret_cast<const void*>(&view_get); t[7] = reinterpret_cast<const void*>(&view_size);
        t[8] = reinterpret_cast<const void*>(&view_index); t[9] = reinterpret_cast<const void*>(&view_many);
        return t;
    }();
    const bool pads = self->iid == iid_gamepad_statics;
    auto view = std::make_unique<ControllerView>();
    const GUID iid = pads ? winrt_pinterface_iid("pinterface({bbe1fa4c-b0e3-4583-baef-1f1b2e483e56};{082e402c-07df-45e1-a5ab-a3127af197b5})") : view_iid();
    static_cast<WinrtObject&>(*view) = {table.data(), pads ? gamepad_class : controller_class, iid, &view_query};
    std::lock_guard lock(input_mutex);
    for (DWORD index = 0; index < XUSER_MAX_COUNT; ++index) {
        if(!connected[index])continue;
        auto*& controller = controller_objects[index];
        if (!controller) { const HRESULT hr = make_controller(index, &controller,connected_devices[index]); if (FAILED(hr)) return hr; }
        auto* item = reinterpret_cast<IUnknown*>(pads ? static_cast<WinrtObject*>(&controller->gamepad) : static_cast<WinrtObject*>(controller));
        view->items.push_back(item); item->AddRef();
    }
    *out = view.release(); return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
HRESULT register_handler(WinrtEvent& event, IUnknown* handler, INT64* token) {
    if (!handler || !token) return E_INVALIDARG;
    *token=0;
    if (!host().available()) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    if (!event_thread) {
        const HRESULT hr=start_title_input();if (FAILED(hr)) return hr;
    }
    if (event_thread != GetCurrentThreadId()) {
        // The dispatcher can invoke an agile delegate registered by a worker.
        // Non-agile delegates still require an apartment-aware marshaling path.
        IUnknown* agile=nullptr;
        const HRESULT hr=handler->QueryInterface(__uuidof(IAgileObject),reinterpret_cast<void**>(&agile));
        if (FAILED(hr)) return hr==E_NOINTERFACE ? RPC_E_WRONG_THREAD : hr;
        agile->Release();
    }
    return event.add(handler, token);
}
HRESULT STDMETHODCALLTYPE add_added(WinrtObject*, IUnknown* h, INT64* t) { return register_handler(added,h,t); }
HRESULT STDMETHODCALLTYPE remove_added(WinrtObject*, INT64 t) { return added.remove(t); }
HRESULT STDMETHODCALLTYPE add_removed(WinrtObject*, IUnknown* h, INT64* t) { return register_handler(removed,h,t); }
HRESULT STDMETHODCALLTYPE remove_removed(WinrtObject*, INT64 t) { return removed.remove(t); }
HRESULT STDMETHODCALLTYPE add_pairing(WinrtObject*, IUnknown* h, INT64* t) { return register_handler(pairing_changed,h,t); }
HRESULT STDMETHODCALLTYPE remove_pairing(WinrtObject*, INT64 t) { return pairing_changed.remove(t); }
HRESULT factory_query(WinrtObject*, REFIID iid, void** out) { return xbox_controller_factory(iid,out); }
HRESULT pad_factory_query(WinrtObject*, REFIID iid, void** out) { return xbox_gamepad_factory(iid,out); }
HRESULT STDMETHODCALLTYPE add_pad_added(WinrtObject*, IUnknown* h, INT64* t) { return register_handler(gamepad_added,h,t); }
HRESULT STDMETHODCALLTYPE remove_pad_added(WinrtObject*, INT64 t) { return gamepad_added.remove(t); }
HRESULT STDMETHODCALLTYPE add_pad_removed(WinrtObject*, IUnknown* h, INT64* t) { return register_handler(gamepad_removed,h,t); }
HRESULT STDMETHODCALLTYPE remove_pad_removed(WinrtObject*, INT64 t) { return gamepad_removed.remove(t); }

struct InputEventArgs : WinrtObject {
    std::atomic<ULONG> refs{1};
    IUnknown* item = nullptr;
    ~InputEventArgs() { if (item) item->Release(); }
};
HRESULT args_query(WinrtObject* self, REFIID iid, void** out) {
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IInspectable) && iid != self->iid) return E_NOINTERFACE;
    *out = self; retain(static_cast<InputEventArgs*>(self)); return S_OK;
}
HRESULT STDMETHODCALLTYPE event_item(InputEventArgs* self, void** out) {
    if (!out) return E_POINTER;
    *out = self->item; self->item->AddRef(); return S_OK;
}
HRESULT STDMETHODCALLTYPE args_iids(InputEventArgs*, ULONG* count, IID** iids) {
    if (!count || !iids) return E_POINTER;
    *count = 0; *iids = nullptr; return S_OK;
}
HRESULT notify(WinrtEvent& event, Controller* controller, bool is_added, bool pads) {
    static const auto table = [] {
        auto t = winrt_vtable();
        t[0] = reinterpret_cast<const void*>(&dynamic_query<InputEventArgs>);
        t[1] = reinterpret_cast<const void*>(&retain<InputEventArgs>); t[2] = reinterpret_cast<const void*>(&release<InputEventArgs>);
        t[3] = reinterpret_cast<const void*>(&args_iids);
        t[6] = reinterpret_cast<const void*>(&event_item); return t;
    }();
    auto* args = new (std::nothrow) InputEventArgs;
    if (!args) return E_OUTOFMEMORY;
    // The reference's InputArgs (19b6d0/19b790) exposes base interfaces and an
    // empty IID list. Do not invent the unpublished gamepad event IIDs.
    const GUID iid = pads ? __uuidof(IInspectable) : is_added ? GUID{0x3dacf202,0x8c03,0x4db7,{0x9e,0x89,0x8f,0x2e,0x1c,0x53,0x74,0xbe}} :
        GUID{0xfd4af91e,0x40c3,0x4de0,{0x82,0x1b,0x0b,0xe1,0xbd,0x14,0x17,0xd1}};
    const wchar_t* name = pads ? (is_added ? L"Windows.Xbox.Input.GamepadAddedEventArgs" : L"Windows.Xbox.Input.GamepadRemovedEventArgs") :
        (is_added ? L"Windows.Xbox.Input.ControllerAddedEventArgs" : L"Windows.Xbox.Input.ControllerRemovedEventArgs");
    static_cast<WinrtObject&>(*args) = {table.data(), name, iid, &args_query};
    args->item = reinterpret_cast<IUnknown*>(pads ? static_cast<WinrtObject*>(&controller->gamepad) : static_cast<WinrtObject*>(controller));
    args->item->AddRef();
    HRESULT result = S_OK;
    std::vector<IUnknown*> handlers;
    try { handlers = event.snapshot(); }
    catch (const std::bad_alloc&) { release(args); return E_OUTOFMEMORY; }
    void* sender = nullptr;
    (pads ? xbox_gamepad_factory : xbox_controller_factory)(__uuidof(IInspectable), &sender);
    for (IUnknown* handler : handlers) {
        const auto invoke = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IUnknown*, IInspectable*, void*)>((*reinterpret_cast<void***>(handler))[3]);
        const HRESULT hr = invoke(handler, static_cast<IInspectable*>(sender), args);
        handler->Release(); if (FAILED(hr) && SUCCEEDED(result)) result = hr;
    }
    release(args); return result;
}
}

HRESULT poll_title_input() try {
    if (!event_thread) return S_OK;
    if (!host().available()) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    if(FAILED(host().native.discovery_error.load()))return host().native.discovery_error.load();
    if (event_thread && event_thread != GetCurrentThreadId()) {
        std::fprintf(stderr,"xone-era: input poll thread %lu differs from owner %lu\n",GetCurrentThreadId(),event_thread.load());
        return RPC_E_WRONG_THREAD;
    }
    // Reference 1404b18c0 reads an already discovered pad; raw readings below still query live input.
    if (initialized && GetTickCount64() - last_poll < 32) return S_OK;
    std::array<bool, XUSER_MAX_COUNT> current{};
    std::array<Microsoft::WRL::ComPtr<IUnknown>,XUSER_MAX_COUNT> departed{},arrived{};
    {
        std::lock_guard lock(input_mutex);
        for (DWORD index = 0; index < XUSER_MAX_COUNT; ++index) {
            // Do not replace scripted axes with GameInput's precise physical
            // reading, or re-enumerate this virtual controller on hotplug.
            const auto device=host().scripted(index) ? std::shared_ptr<HostGamepad>{}:host().native.pad(index);
            if(host().native.api)current[index]=device && (device->device->GetDeviceStatus()&GameInputDeviceConnected);
            else {
                XINPUT_STATE state{};const auto error=host().state(index,&state);
                if(error && error!=ERROR_DEVICE_NOT_CONNECTED)return HRESULT_FROM_WIN32(error);
                current[index]=error==ERROR_SUCCESS;
            }
            if(!index && (host().auto_a || host().test_drive))current[index]=true;
            const bool replacement=connected_devices[index]!=device;
            if(connected[index] && (!current[index] || replacement)) {
                if(!controller_objects[index]) {const auto hr=make_controller(index,&controller_objects[index],connected_devices[index]);if(FAILED(hr))return hr;}
                auto* old=controller_objects[index];
                if(initialized)departed[index]=reinterpret_cast<IUnknown*>(static_cast<WinrtObject*>(old));
                old->stop_vibration();release(old);controller_objects[index]=nullptr;
            }
            if(initialized && current[index] && (!connected[index] || replacement)) {
                if(!controller_objects[index]) {const auto hr=make_controller(index,&controller_objects[index],device);if(FAILED(hr))return hr;}
                arrived[index]=reinterpret_cast<IUnknown*>(static_cast<WinrtObject*>(controller_objects[index]));
            }
            connected_devices[index]=device;
        }
        if(!session_title_input())for(auto* controller:controller_objects)if(controller)controller->stop_vibration();
        connected = current; initialized = true; last_poll = GetTickCount64();
    }
    for (DWORD index = 0; index < XUSER_MAX_COUNT; ++index) {
        for(bool is_added:{false,true}) {
            auto* controller=reinterpret_cast<Controller*>((is_added ? arrived[index]:departed[index]).Get());if(!controller)continue;
            auto hr=notify(is_added ? added:removed,controller,is_added,false);
            if(SUCCEEDED(hr))hr=notify(is_added ? gamepad_added:gamepad_removed,controller,is_added,true);
            if(FAILED(hr))return hr;
        }
    }
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
HRESULT start_title_input() {
    if(FAILED(host().vibration_work_error))return host().vibration_work_error;
    const auto discovery=host().native.start_callbacks();if(FAILED(discovery))return discovery;
    DWORD previous=0;
    if (!event_thread.compare_exchange_strong(previous,GetCurrentThreadId()))
        return previous==GetCurrentThreadId() ? S_OK : RPC_E_WRONG_THREAD;
    const HRESULT hr=poll_title_input();
    if (FAILED(hr)) { event_thread=0;host().native.stop_callbacks();return hr; }
    input_timer=SetTimer(nullptr,0,32,nullptr);
    if (!input_timer) {const auto error=GetLastError();event_thread=0;host().native.stop_callbacks();return HRESULT_FROM_WIN32(error);}
    return S_OK;
}
void stop_title_input() {
    if (event_thread && event_thread != GetCurrentThreadId()) return;
    const bool started=event_thread!=0;
    if (input_timer && event_thread == GetCurrentThreadId()) KillTimer(nullptr,input_timer);
    input_timer = 0; event_thread = 0; initialized = false; last_poll = 0;
    if(started)WaitForThreadpoolWorkCallbacks(host().vibration_work,TRUE);
    added.clear(); removed.clear(); gamepad_added.clear(); gamepad_removed.clear(); pairing_changed.clear();
    std::lock_guard lock(input_mutex);
    for (auto*& controller : controller_objects) { if (controller) { controller->stop_vibration(); release(controller); } controller = nullptr; }
    connected = {};connected_devices={};
    vibration_work_pending=false;
    if(started)host().native.stop_callbacks();
}

HRESULT xbox_controller_factory(REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    static const auto activation_table = winrt_vtable();
    static const auto statics_table = [] {
        auto t = winrt_vtable();
        t[6] = reinterpret_cast<const void*>(&controllers);
        t[7] = reinterpret_cast<const void*>(&add_added); t[8] = reinterpret_cast<const void*>(&remove_added);
        t[9] = reinterpret_cast<const void*>(&add_removed); t[10] = reinterpret_cast<const void*>(&remove_removed);
        t[11] = reinterpret_cast<const void*>(&add_pairing); t[12] = reinterpret_cast<const void*>(&remove_pairing);
        return t;
    }();
    static WinrtObject activation{activation_table.data(), controller_class, __uuidof(IActivationFactory), &factory_query};
    static WinrtObject statics{statics_table.data(), controller_class, iid_statics, &factory_query};
    if (iid == iid_statics) *out = &statics;
    else if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(IActivationFactory)) *out = &activation;
    else return E_NOINTERFACE;
    return S_OK;
}
HRESULT xbox_gamepad_factory(REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    static const auto activation_table = winrt_vtable();
    static const auto statics_table = [] {
        auto t = winrt_vtable(); t[6] = reinterpret_cast<const void*>(&controllers);
        t[7] = reinterpret_cast<const void*>(&add_pad_added); t[8] = reinterpret_cast<const void*>(&remove_pad_added);
        t[9] = reinterpret_cast<const void*>(&add_pad_removed); t[10] = reinterpret_cast<const void*>(&remove_pad_removed); return t;
    }();
    static WinrtObject activation{activation_table.data(), gamepad_class, __uuidof(IActivationFactory), &pad_factory_query};
    static WinrtObject statics{statics_table.data(), gamepad_class, iid_gamepad_statics, &pad_factory_query};
    if (iid == iid_gamepad_statics) *out = &statics;
    else if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(IActivationFactory)) *out = &activation;
    else return E_NOINTERFACE;
    return S_OK;
}
}
