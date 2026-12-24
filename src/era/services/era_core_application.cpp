// SPDX-License-Identifier: BSD-3-Clause
// Windows.ApplicationModel.Core.CoreApplication served by the title layer.
// The host's CoreApplication::Run only works in a packaged, system-activated
// process; the launcher is neither, so the view lifecycle is driven here, in
// the order of the Windows contract: CreateView, Initialize, SetWindow, Load,
// Activated, Run, Uninitialize. The window is a real Win32 window.
//
// Interface layouts are the public Windows SDK ones. Only slots the title has
// been observed to call are filled; every other slot traps.
// Observed (Sonic Mania 1.0.4.2): ICoreApplication 13 Run, 7 add_Suspending;
// ICoreApplicationResourceAvailability 7 add_ResourceAvailabilityChanged;
// ICoreWindow (Xbox layout) 19 add_Closed;
// ICoreApplicationView 7 add_Activated.
#include "era_winrt_classes.h"
#include "era_winrt_object.h"
#include "../session/era_session.h"

#include <activation.h>
#include <timeapi.h>
#include <winstring.h>
#include <windows.ui.core.h>
#include <wrl.h>

#include <cstdio>
#include <cwchar>
#include <atomic>
#include <deque>
#include <iterator>
#include <new>

#pragma comment(lib, "winmm.lib")

namespace xboxone::era {
namespace {

constexpr wchar_t class_name[] = L"Windows.ApplicationModel.Core.CoreApplication";
constexpr wchar_t view_class[] = L"Windows.ApplicationModel.Core.CoreApplicationView";
constexpr wchar_t window_class[] = L"Windows.UI.Core.CoreWindow";
constexpr wchar_t args_class[] = L"Windows.ApplicationModel.Activation.LaunchActivatedEventArgs";

constexpr GUID iid_core_application{0x0aacf7a4, 0x5e1d, 0x49df, {0x80, 0x34, 0xfb, 0x6a, 0x68, 0xbc, 0x5e, 0xd1}};
// Xbox extension of CoreApplication: 6 get_ResourceAvailability,
// 7/8 ResourceAvailabilityChanged (layout per WinDurango's public headers).
constexpr GUID iid_resource_availability{0x9ff3799e, 0x6e83, 0x468c, {0xa5, 0xb0, 0x50, 0x1c, 0xe6, 0xbb, 0x0f, 0xa1}};
constexpr GUID iid_gpu_policy{0x42a6a529,0x3cc6,0x4867,{0xb5,0xb7,0x6d,0x1f,0xaf,0x53,0x25,0xf9}};
constexpr GUID iid_view{0x638bb2db, 0x451d, 0x4661, {0xb0, 0x99, 0x41, 0x4f, 0x34, 0xff, 0xb9, 0xf1}};
constexpr GUID iid_view_source{0xcd770614, 0x65c4, 0x426c, {0x94, 0x94, 0x34, 0xfc, 0x43, 0x55, 0x48, 0x62}};
constexpr GUID iid_framework_view{0xfaab5cd0, 0x8924, 0x45ac, {0xad, 0x0f, 0xa0, 0x8f, 0xae, 0x5d, 0x03, 0x24}};
constexpr GUID iid_core_window{0x79b9d5f2, 0x879e, 0x4b89, {0xb7, 0x98, 0x79, 0xe4, 0x75, 0x98, 0x03, 0x0c}};
constexpr GUID iid_activated_args{0xcf651713, 0xcd08, 0x4fd8, {0xb6, 0x97, 0xa2, 0x81, 0xb6, 0x54, 0x4e, 0x2e}};
constexpr GUID iid_launch_args{0xfbc93e26,0xa14a,0x4b4f,{0x82,0xb0,0x33,0xbe,0xd9,0x20,0xaf,0x52}};

// Window client size: the 1080p output Xbox One titles render for.
constexpr int window_width = 1920;
constexpr int window_height = 1080;

void note(const char* text) {
    std::fputs(text, stderr);
    std::fflush(stderr);
}

template <typename R, typename... A>
R call(void* object, unsigned slot, A... args) {
    auto** vt = *static_cast<void***>(object);
    return reinterpret_cast<R(STDMETHODCALLTYPE*)(void*, A...)>(vt[slot])(object, args...);
}

// --- CoreApplicationView -----------------------------------------------------
WinrtEvent view_activated;

HRESULT self_query(WinrtObject* self, REFIID iid, void** out) {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable)) { *out = self; return S_OK; }
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE add_activated(WinrtObject*, IUnknown* h, std::int64_t* t) { return view_activated.add(h, t); }
HRESULT STDMETHODCALLTYPE remove_activated(WinrtObject*, std::int64_t t) { return view_activated.remove(t); }

WinrtObject& view() {
    static const auto vt = [] {
        auto t = winrt_vtable();
        t[7] = reinterpret_cast<const void*>(&add_activated);
        t[8] = reinterpret_cast<const void*>(&remove_activated);
        return t;
    }();
    static WinrtObject object{vt.data(), view_class, iid_view, &self_query};
    return object;
}

// --- CoreWindow over a Win32 window -------------------------------------------
// The Xbox ICoreWindow keeps the desktop IID but has its own, shorter layout
// (per WinDurango's public headers; slot 19 add_Closed matches what SetWindow
// registers): 6 get_Bounds, 7 get_Dispatcher, 8/9 IsInputEnabled, 10 get_Visible,
// 11 Activate, 12 Close, 13 GetAsyncKeyState, 14 GetKeyState, then add/remove
// pairs from 15: Activated, CharacterReceived, Closed (19/20), InputEnabled,
// KeyDown, KeyUp, PointerMoved, PointerEntered, PointerExited, SizeChanged
// (33/34), VisibilityChanged (35/36).
HWND window = nullptr;
WinrtObject& core_window();
std::atomic<DWORD> window_thread{0};
bool dispatcher_quit = false; // Accessed only by the window thread.
WinrtEvent window_closed;
WinrtEvent window_visibility;
WinrtEvent window_activated;
WinrtEvent window_key_down,window_key_up;
bool last_visible=false,last_active=false;
HRESULT window_event_error=S_OK;
struct PendingWindowEvent {WinrtEvent* event;Microsoft::WRL::ComPtr<IInspectable> args;};
std::deque<PendingWindowEvent> pending_window_events;
class VisibilityArgs final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,ABI::Windows::UI::Core::IVisibilityChangedEventArgs> {
    InspectableClass(L"Windows.UI.Core.VisibilityChangedEventArgs",BaseTrust);
    const boolean visible_;
public:
    explicit VisibilityArgs(boolean visible):visible_(visible) {}
    HRESULT STDMETHODCALLTYPE get_Visible(boolean* value) override {
        if(!value)return E_POINTER;*value=visible_;return S_OK;
    }
};
class WindowActivationArgs final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,ABI::Windows::UI::Core::IWindowActivatedEventArgs> {
    InspectableClass(L"Windows.UI.Core.WindowActivatedEventArgs",BaseTrust);
    const ABI::Windows::UI::Core::CoreWindowActivationState state_;
public:
    explicit WindowActivationArgs(ABI::Windows::UI::Core::CoreWindowActivationState state):state_(state) {}
    HRESULT STDMETHODCALLTYPE get_WindowActivationState(ABI::Windows::UI::Core::CoreWindowActivationState* value) override {
        if(!value)return E_POINTER;*value=state_;return S_OK;
    }
};
class KeyArgs final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,ABI::Windows::UI::Core::IKeyEventArgs,ABI::Windows::UI::Core::ICoreWindowEventArgs> {
    InspectableClass(L"Windows.UI.Core.KeyEventArgs",BaseTrust);
    const ABI::Windows::System::VirtualKey key_;
    const ABI::Windows::UI::Core::CorePhysicalKeyStatus status_;
    std::atomic<boolean> handled_{false};
public:
    KeyArgs(WPARAM key,LPARAM status):key_(static_cast<ABI::Windows::System::VirtualKey>(key)),status_{
        UINT32(status&0xffff),UINT32((status>>16)&255),boolean((status>>24)&1),boolean((status>>29)&1),boolean((status>>30)&1),boolean((status>>31)&1)} {}
    HRESULT STDMETHODCALLTYPE get_VirtualKey(ABI::Windows::System::VirtualKey* value) override {if(!value)return E_POINTER;*value=key_;return S_OK;}
    HRESULT STDMETHODCALLTYPE get_KeyStatus(ABI::Windows::UI::Core::CorePhysicalKeyStatus* value) override {if(!value)return E_POINTER;*value=status_;return S_OK;}
    HRESULT STDMETHODCALLTYPE get_Handled(boolean* value) override {if(!value)return E_POINTER;*value=handled_.load();return S_OK;}
    HRESULT STDMETHODCALLTYPE put_Handled(boolean value) override {handled_=value!=FALSE;return S_OK;}
    bool handled() const {return handled_.load()!=FALSE;}
};
void dispatch_window_event(WinrtEvent& event,IInspectable* args) {
    for(auto* handler:event.snapshot()) {
        const auto hr=call<HRESULT>(handler,3,&core_window(),args);
        handler->Release();
        if(FAILED(hr) && SUCCEEDED(window_event_error))window_event_error=hr;
    }
}
void queue_window_event(WinrtEvent& event,IInspectable* args) {
    try {pending_window_events.push_back({&event,args});}
    catch(const std::bad_alloc&) {window_event_error=E_OUTOFMEMORY;}
}
void drain_window_events() {
    // Reference 14006d860/14006f190: window notifications reach the title at dispatcher boundaries.
    while(!pending_window_events.empty() && SUCCEEDED(window_event_error)) {
        auto event=std::move(pending_window_events.front());pending_window_events.pop_front();
        dispatch_window_event(*event.event,event.args.Get());
    }
}
HRESULT STDMETHODCALLTYPE get_visible(WinrtObject*,boolean* value) {
    if(!value)return E_POINTER;
    if(!window)return RO_E_CLOSED;
    *value=IsWindowVisible(window)!=FALSE;return S_OK;
}
HRESULT STDMETHODCALLTYPE add_visibility(WinrtObject*,IUnknown* handler,std::int64_t* token) {return window_visibility.add(handler,token);}
HRESULT STDMETHODCALLTYPE remove_visibility(WinrtObject*,std::int64_t token) {return window_visibility.remove(token);}
HRESULT STDMETHODCALLTYPE add_window_activated(WinrtObject*,IUnknown* handler,std::int64_t* token) {return window_activated.add(handler,token);}
HRESULT STDMETHODCALLTYPE remove_window_activated(WinrtObject*,std::int64_t token) {return window_activated.remove(token);}
HRESULT STDMETHODCALLTYPE add_key_down(WinrtObject*,IUnknown* handler,std::int64_t* token) {return window_key_down.add(handler,token);}
HRESULT STDMETHODCALLTYPE remove_key_down(WinrtObject*,std::int64_t token) {return window_key_down.remove(token);}
HRESULT STDMETHODCALLTYPE add_key_up(WinrtObject*,IUnknown* handler,std::int64_t* token) {return window_key_up.add(handler,token);}
HRESULT STDMETHODCALLTYPE remove_key_up(WinrtObject*,std::int64_t token) {return window_key_up.remove(token);}
void notify_visibility(HWND hwnd) {
    const boolean visible=IsWindowVisible(hwnd)!=FALSE;
    if((visible!=FALSE)==last_visible)return;
    last_visible=visible!=FALSE;
    auto args=Microsoft::WRL::Make<VisibilityArgs>(visible);
    if(!args){window_event_error=E_OUTOFMEMORY;return;}
    queue_window_event(window_visibility,static_cast<ABI::Windows::UI::Core::IVisibilityChangedEventArgs*>(args.Get()));
}
void notify_activation(ABI::Windows::UI::Core::CoreWindowActivationState state) {
    auto args=Microsoft::WRL::Make<WindowActivationArgs>(state);
    if(args)queue_window_event(window_activated,static_cast<ABI::Windows::UI::Core::IWindowActivatedEventArgs*>(args.Get()));
    else window_event_error=E_OUTOFMEMORY;
}
// Windows never sends WM_ACTIVATE to a child window, which is what a title is inside a session. A console activates the
// title that owns the screen and deactivates it for the Guide or Home; a title that was never activated stays paused.
void update_session_activation() {
    using namespace ABI::Windows::UI::Core;
    if(!session_parent() || !GetForegroundWindow())return; // no window is in front for a moment while it changes
    const bool active=session_title_input();
    if(active==last_active)return;
    last_active=active;
    notify_activation(active ? CoreWindowActivationState_CodeActivated : CoreWindowActivationState_Deactivated);
}

HRESULT STDMETHODCALLTYPE thread_access(WinrtObject*, boolean* value) {
    if (!value) return E_POINTER;
    *value = window_thread != 0 && GetCurrentThreadId() == window_thread;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE process_events(WinrtObject*, INT32 option) {
    if (option < 0 || option > 3) return E_INVALIDARG;
    if (!window_thread || GetCurrentThreadId() != window_thread) return RPC_E_WRONG_THREAD;
    if (dispatcher_quit) return S_OK;
    update_session_activation();
    const bool had_pending=!pending_window_events.empty();
    drain_window_events();
    if(FAILED(window_event_error))return window_event_error;
    if(had_pending && option==1)return S_OK;
    MSG message{};
    bool wait = (option == 0 && !had_pending) || option == 2;
    do {
        const HRESULT input = poll_title_input();
        if (FAILED(input)) return input;
        if (wait) {
            const BOOL result = GetMessageW(&message, nullptr, 0, 0);
            if (result == -1) return HRESULT_FROM_WIN32(GetLastError());
            if (!result) { dispatcher_quit = true; return S_OK; }
        } else if (!PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) return S_OK;
        if (message.message == WM_QUIT) { dispatcher_quit = true; return S_OK; }
        TranslateMessage(&message);
        DispatchMessageW(&message);
        update_session_activation();
        drain_window_events();
        if(FAILED(window_event_error))return window_event_error;
        if (option == 1) return S_OK;
        wait = option == 2;
    } while (!dispatcher_quit);
    return S_OK;
}
WinrtObject& dispatcher() {
    static const auto vt = [] {
        auto t = winrt_vtable();
        t[6] = reinterpret_cast<const void*>(&thread_access);
        t[7] = reinterpret_cast<const void*>(&process_events);
        return t;
    }();
    static constexpr GUID iid{0x60db2fa8, 0xb705, 0x4fde, {0xa7, 0xd6, 0xeb, 0xbb, 0x18, 0x91, 0xd3, 0x9e}};
    static WinrtObject object{vt.data(), L"Windows.UI.Core.CoreDispatcher", iid, &self_query};
    return object;
}
HRESULT STDMETHODCALLTYPE get_dispatcher(WinrtObject*, IInspectable** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!window_thread) return RO_E_CLOSED;
    *out = reinterpret_cast<IInspectable*>(&dispatcher());
    (*out)->AddRef();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE add_closed(WinrtObject*, IUnknown* h, std::int64_t* t) { return window_closed.add(h, t); }
HRESULT STDMETHODCALLTYPE remove_closed(WinrtObject*, std::int64_t t) { return window_closed.remove(t); }

HRESULT STDMETHODCALLTYPE activate_window(WinrtObject*) {
    if (!window) return RO_E_CLOSED;
    if (GetCurrentThreadId() != window_thread) return RPC_E_WRONG_THREAD;
    ShowWindow(window, SW_SHOW);
    if (auto parent = session_parent()) { SetForegroundWindow(parent); SetFocus(window); }
    else {SetForegroundWindow(window);SetFocus(window);}
    return window_event_error;
}
HRESULT core_window_query(WinrtObject* self,REFIID iid,void** out) {
    // Reference Window QI accepts the standard COM agility marker; methods keep their thread checks.
    if(iid==__uuidof(IAgileObject)){*out=self;return S_OK;}
    return self_query(self,iid,out);
}

void raise_suspending();
constexpr UINT suspend_message = WM_APP + 0x53;
std::atomic<HWND> suspend_window{nullptr};
std::atomic<HANDLE> suspend_event{nullptr}; // Owned by the suspend watch for the process lifetime.

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == suspend_message) { raise_suspending(); return 0; }
    // Console titles never end themselves when their window goes away: closing takes the system's suspend path.
    if (message == WM_CLOSE) if (const HANDLE event = suspend_event) { SetEvent(event); return 0; }
    if (auto parent = session_parent()) {
        if (message == WM_KEYDOWN && (wparam == VK_HOME || wparam == VK_F1)) {
            if (!(lparam & (1LL << 30))) PostMessageW(parent, WM_KEYDOWN, wparam, lparam);
            return 0;
        }
        if ((message >= WM_KEYFIRST && message <= WM_KEYLAST) && !session_title_input()) return 0;
    }
    if (message == WM_DESTROY && window_thread == GetCurrentThreadId()) PostQuitMessage(0);
    if(message==WM_KEYDOWN || message==WM_SYSKEYDOWN || message==WM_KEYUP || message==WM_SYSKEYUP) {
        auto args=Microsoft::WRL::Make<KeyArgs>(wparam,lparam);
        if(!args){window_event_error=E_OUTOFMEMORY;return 0;}
        dispatch_window_event(message==WM_KEYDOWN || message==WM_SYSKEYDOWN ? window_key_down : window_key_up,
            static_cast<ABI::Windows::UI::Core::IKeyEventArgs*>(args.Get()));
        if(args->handled())return 0;
    }
    const auto result=DefWindowProcW(hwnd, message, wparam, lparam);
    if(message==WM_WINDOWPOSCHANGED)notify_visibility(hwnd);
    if(message==WM_ACTIVATE) {
        using namespace ABI::Windows::UI::Core;
        notify_activation(LOWORD(wparam)==WA_INACTIVE ? CoreWindowActivationState_Deactivated :
            LOWORD(wparam)==WA_CLICKACTIVE ? CoreWindowActivationState_PointerActivated : CoreWindowActivationState_CodeActivated);
    }
    return result;
}

HRESULT create_window() {
    pending_window_events.clear();
    last_visible=false;last_active=false;window_event_error=S_OK;
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
    wc.lpszClassName = L"xone-era-core-window";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return HRESULT_FROM_WIN32(GetLastError());
    RECT r{0, 0, window_width, window_height};
    const auto parent = session_parent();
    const DWORD style = parent ? WS_CHILD : WS_OVERLAPPEDWINDOW;
    if (parent) GetClientRect(parent, &r);
    else AdjustWindowRect(&r, style, FALSE);
    window = CreateWindowExW(0, wc.lpszClassName, L"xone-era", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                             r.bottom - r.top, parent, nullptr, wc.hInstance, nullptr);
    if (window && parent) SetWindowPos(window, nullptr, 0, 0, r.right, r.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
    window_thread = window ? GetCurrentThreadId() : 0;
    suspend_window = window;
    dispatcher_quit = false;
    return window ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

WinrtObject& core_window() {
    static const auto vt = [] {
        auto t = winrt_vtable();
        t[10] = reinterpret_cast<const void*>(&get_visible);
        t[7] = reinterpret_cast<const void*>(&get_dispatcher);
        t[11] = reinterpret_cast<const void*>(&activate_window);
        t[15] = reinterpret_cast<const void*>(&add_window_activated);
        t[16] = reinterpret_cast<const void*>(&remove_window_activated);
        t[23] = reinterpret_cast<const void*>(&add_key_down);
        t[24] = reinterpret_cast<const void*>(&remove_key_down);
        t[25] = reinterpret_cast<const void*>(&add_key_up);
        t[26] = reinterpret_cast<const void*>(&remove_key_up);
        t[19] = reinterpret_cast<const void*>(&add_closed);
        t[20] = reinterpret_cast<const void*>(&remove_closed);
        t[35] = reinterpret_cast<const void*>(&add_visibility);
        t[36] = reinterpret_cast<const void*>(&remove_visibility);
        return t;
    }();
    static WinrtObject object{vt.data(), window_class, iid_core_window, &core_window_query};
    return object;
}

// --- Launch activation arguments --------------------------------------------
WinrtObject& launch_args();
WinrtObject& launch_options();
HRESULT launch_query(WinrtObject*,REFIID iid,void** out) {
    if(iid==__uuidof(IUnknown) || iid==__uuidof(IInspectable) || iid==iid_activated_args) {*out=&launch_args();return S_OK;}
    if(iid==iid_launch_args) {*out=&launch_options();return S_OK;}
    return E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE empty_launch_string(WinrtObject*,HSTRING* value) {
    if(!value)return E_POINTER;
    return WindowsCreateString(L"",0,value); // This session has no guest arguments or pinned-tile activation.
}
WinrtObject& launch_options() {
    static const auto vt=[] {auto t=winrt_vtable();t[6]=reinterpret_cast<const void*>(&empty_launch_string);t[7]=t[6];return t;}();
    static WinrtObject object{vt.data(),args_class,iid_launch_args,&launch_query};
    return object;
}
HRESULT STDMETHODCALLTYPE activation_kind(WinrtObject*, INT32* kind) {
    if (!kind) return E_POINTER;
    *kind = 0; // ActivationKind::Launch: this event is dispatched by CoreApplication::Run.
    return S_OK;
}
HRESULT STDMETHODCALLTYPE previous_execution_state(WinrtObject*,INT32* value) {
    if(!value)return E_POINTER;
    *value=0;return S_OK; // NotRunning: this is a new title process, not a resumed session.
}
HRESULT STDMETHODCALLTYPE activation_splash(WinrtObject*,IInspectable** value) {
    if(!value)return E_POINTER;
    *value=nullptr;return S_OK; // This local activation has no SystemOS splash-screen object.
}

WinrtObject& launch_args() {
    static const auto vt = [] {
        auto t = winrt_vtable();
        t[6] = reinterpret_cast<const void*>(&activation_kind);
        t[7] = reinterpret_cast<const void*>(&previous_execution_state);
        t[8] = reinterpret_cast<const void*>(&activation_splash);
        return t;
    }();
    static WinrtObject object{vt.data(), args_class, iid_activated_args, &launch_query};
    return object;
}

// --- ICoreApplication::Run(IFrameworkViewSource*) ------------------------------
HRESULT STDMETHODCALLTYPE run(WinrtObject*, IUnknown* source_unknown) {
    if (!source_unknown) return E_INVALIDARG;
    timeBeginPeriod(1); // titles sleep for a millisecond and mean it; Windows would make that a sixtieth of a second
    void* source = nullptr;
    HRESULT hr = source_unknown->QueryInterface(iid_view_source, &source);
    if (FAILED(hr)) return hr;
    IUnknown* framework_view = nullptr;
    hr = call<HRESULT>(source, 6, &framework_view); // CreateView
    static_cast<IUnknown*>(source)->Release();
    if (FAILED(hr)) return hr;
    void* fv = nullptr;
    hr = framework_view->QueryInterface(iid_framework_view, &fv);
    framework_view->Release();
    if (FAILED(hr)) return hr;

    std::wstring entry;
    HSTRING entry_point = nullptr;
    if (SUCCEEDED(hr)) hr = start_title_input();
    if (SUCCEEDED(hr)) hr = title_entry_point(entry);
    if (SUCCEEDED(hr)) hr = WindowsCreateString(entry.c_str(), static_cast<UINT32>(entry.size()), &entry_point);
    bool initialized = false;
    if (SUCCEEDED(hr)) {
        note("xone-era: view Initialize\n");
        hr = call<HRESULT>(fv, 6, &view());
        initialized = SUCCEEDED(hr);
    }
    if (SUCCEEDED(hr)) hr = create_window();
    if (SUCCEEDED(hr)) { note("xone-era: view SetWindow\n"); hr = call<HRESULT>(fv, 7, &core_window()); }
    if (SUCCEEDED(hr)) { note("xone-era: view Load\n"); hr = call<HRESULT>(fv, 8, entry_point); }
    if (SUCCEEDED(hr)) {
        note("xone-era: view Activated\n");
        for (IUnknown* handler : view_activated.snapshot()) {
            // TypedEventHandler<CoreApplicationView, IActivatedEventArgs>::Invoke
            const HRESULT h = call<HRESULT>(handler, 3, &view(), &launch_args());
            handler->Release();
            if (FAILED(h) && SUCCEEDED(hr)) hr = h;
        }
    }
    // The local session owns visibility even when a title never calls Activate.
    if (SUCCEEDED(hr)) hr = activate_window(&core_window());
    if (SUCCEEDED(hr)) { note("xone-era: view Run\n"); hr = call<HRESULT>(fv, 9); }
    if (initialized) { // Uninitialize pairs with a successful Initialize, also after a later failure.
        note("xone-era: view Uninitialize\n");
        const HRESULT un = call<HRESULT>(fv, 10);
        if (SUCCEEDED(hr)) hr = un;
    }
    window_visibility.clear();
    pending_window_events.clear();
    window_activated.clear();
    window_key_down.clear();window_key_up.clear();
    static_cast<IUnknown*>(fv)->Release();
    stop_title_input();
    suspend_window = nullptr;
    window_thread = 0;
    if (window) { DestroyWindow(window); window = nullptr; }
    WindowsDeleteString(entry_point);
    char line[100];
    std::snprintf(line, sizeof line, "xone-era: CoreApplication::Run -> 0x%08lX\n", static_cast<unsigned long>(hr));
    note(line);
    return hr;
}

// Suspending is raised when the system UI closes the title (process lifetime
// management, as on console); the process is then terminated, so Resuming is
// stored and never raised.
WinrtEvent suspending, resuming;

// SuspendingEventArgs / SuspendingOperation / SuspendingDeferral, public SDK layouts:
// ISuspendingEventArgs 6 get_SuspendingOperation; ISuspendingOperation 6 GetDeferral,
// 7 get_Deadline; ISuspendingDeferral 6 Complete.
constexpr GUID iid_suspending_args{0x96061c05, 0x2dba, 0x4d08, {0xb0, 0xbd, 0x2b, 0x30, 0xa1, 0x31, 0xc6, 0xaa}};
constexpr GUID iid_suspending_operation{0x9da4ca41, 0x20e1, 0x4e9b, {0x9f, 0x65, 0xa9, 0xf4, 0x35, 0x34, 0x0c, 0x3a}};
constexpr GUID iid_suspending_deferral{0x59140509, 0x8bc9, 0x4eb4, {0xb6, 0x36, 0xda, 0xbd, 0xc4, 0xf4, 0x6f, 0x66}};
std::atomic<int> open_deferrals{0};
std::atomic<bool> suspend_delivered{false};
std::atomic<std::int64_t> suspend_deadline{0}; // Windows.Foundation.DateTime (FILETIME ticks).

struct Deferral : WinrtObject { std::atomic<bool> completed{false}; };
HRESULT STDMETHODCALLTYPE complete_deferral(Deferral* self) {
    if (!self->completed.exchange(true)) --open_deferrals;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE get_deferral(WinrtObject*, IInspectable** out) {
    if (!out) return E_POINTER;
    static const auto vt = [] { auto t = winrt_vtable(); t[6] = reinterpret_cast<const void*>(&complete_deferral); return t; }();
    // Process-wide lifetime like every title-layer object; the process ends after suspension.
    auto* deferral = new (std::nothrow) Deferral;
    if (!deferral) return E_OUTOFMEMORY;
    static_cast<WinrtObject&>(*deferral) = {vt.data(), L"Windows.ApplicationModel.SuspendingDeferral", iid_suspending_deferral, &self_query};
    ++open_deferrals;
    *out = reinterpret_cast<IInspectable*>(deferral);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE get_deadline(WinrtObject*, std::int64_t* out) {
    if (!out) return E_POINTER;
    *out = suspend_deadline;
    return S_OK;
}
WinrtObject& suspending_operation() {
    static const auto vt = [] {
        auto t = winrt_vtable();
        t[6] = reinterpret_cast<const void*>(&get_deferral);
        t[7] = reinterpret_cast<const void*>(&get_deadline);
        return t;
    }();
    static WinrtObject object{vt.data(), L"Windows.ApplicationModel.SuspendingOperation", iid_suspending_operation, &self_query};
    return object;
}
HRESULT STDMETHODCALLTYPE get_suspending_operation(WinrtObject*, IInspectable** out) {
    if (!out) return E_POINTER;
    *out = reinterpret_cast<IInspectable*>(&suspending_operation());
    return S_OK;
}
WinrtObject& suspending_args() {
    static const auto vt = [] { auto t = winrt_vtable(); t[6] = reinterpret_cast<const void*>(&get_suspending_operation); return t; }();
    static WinrtObject object{vt.data(), L"Windows.ApplicationModel.SuspendingEventArgs", iid_suspending_args, &self_query};
    return object;
}
WinrtObject& statics();

// Runs on the title's window thread, where the console delivers Suspending.
void raise_suspending() {
    note("xone-era: raising Suspending\n");
    for (IUnknown* handler : suspending.snapshot()) {
        // EventHandler<SuspendingEventArgs>::Invoke(sender, args)
        const HRESULT hr = call<HRESULT>(handler, 3, &statics(), &suspending_args());
        handler->Release();
        if (FAILED(hr)) {
            char line[80];
            std::snprintf(line, sizeof line, "xone-era: Suspending handler -> 0x%08lX\n", static_cast<unsigned long>(hr));
            note(line);
        }
    }
    suspend_delivered = true;
}
HRESULT STDMETHODCALLTYPE add_suspending(WinrtObject*, IUnknown* h, std::int64_t* t) { return suspending.add(h, t); }
HRESULT STDMETHODCALLTYPE remove_suspending(WinrtObject*, std::int64_t t) { return suspending.remove(t); }
HRESULT STDMETHODCALLTYPE add_resuming(WinrtObject*, IUnknown* h, std::int64_t* t) { return resuming.add(h, t); }
HRESULT STDMETHODCALLTYPE remove_resuming(WinrtObject*, std::int64_t t) { return resuming.remove(t); }

// --- Factory -------------------------------------------------------------------
HRESULT query(WinrtObject*, REFIID iid, void** out);
std::atomic<boolean> kinect_gpu_reservation_disabled{false}; // Requested policy only; no physical Kinect reservation or processing is implemented.
HRESULT STDMETHODCALLTYPE get_kinect_reservation_disabled(WinrtObject*,boolean* value) {
    if(!value)return E_POINTER;
    *value=kinect_gpu_reservation_disabled.load();return S_OK;
}
HRESULT STDMETHODCALLTYPE set_kinect_reservation_disabled(WinrtObject*,boolean value) {
    static std::atomic<UINT> observations{0};
    if(observations.fetch_add(1)<8)std::fprintf(stderr,"xone-era: Kinect GPU reservation disable request=%u\n",UINT(value));
    kinect_gpu_reservation_disabled=value!=FALSE;
    return S_OK;
}
WinrtObject& gpu_policy() {
    static const auto vt=[] {auto t=winrt_vtable();t[6]=reinterpret_cast<const void*>(&get_kinect_reservation_disabled);
        t[7]=reinterpret_cast<const void*>(&set_kinect_reservation_disabled);return t;}();
    static WinrtObject object{vt.data(),class_name,iid_gpu_policy,&query};return object;
}

WinrtObject& activation() {
    static const auto vt = winrt_vtable();
    static WinrtObject object{vt.data(), class_name, __uuidof(IActivationFactory), &query};
    return object;
}

WinrtObject& statics() {
    static const auto vt = [] {
        auto t = winrt_vtable();
        t[7] = reinterpret_cast<const void*>(&add_suspending);
        t[8] = reinterpret_cast<const void*>(&remove_suspending);
        t[9] = reinterpret_cast<const void*>(&add_resuming);
        t[10] = reinterpret_cast<const void*>(&remove_resuming);
        t[13] = reinterpret_cast<const void*>(&run);
        return t;
    }();
    static WinrtObject object{vt.data(), class_name, iid_core_application, &query};
    return object;
}

// The title always runs in the foreground with full resources here, so the
// availability never changes and handlers are never raised.
WinrtEvent availability_changed;
HRESULT STDMETHODCALLTYPE add_availability(WinrtObject*, IUnknown* h, std::int64_t* t) { return availability_changed.add(h, t); }
HRESULT STDMETHODCALLTYPE remove_availability(WinrtObject*, std::int64_t t) { return availability_changed.remove(t); }

WinrtObject& resource_availability() {
    static const auto vt = [] {
        auto t = winrt_vtable();
        t[7] = reinterpret_cast<const void*>(&add_availability);
        t[8] = reinterpret_cast<const void*>(&remove_availability);
        return t;
    }();
    static WinrtObject object{vt.data(), class_name, iid_resource_availability, &query};
    return object;
}

HRESULT query(WinrtObject*, REFIID iid, void** out) {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(IActivationFactory))
        *out = &activation();
    else if (iid == iid_core_application)
        *out = &statics();
    else if (iid == iid_resource_availability)
        *out = &resource_availability();
    else if(iid==iid_gpu_policy)*out=&gpu_policy();
    else
        return E_NOINTERFACE;
    return S_OK;
}

} // namespace

SuspendOutcome suspend_title(DWORD budget_ms) {
    const HWND target = suspend_window;
    if (!target || !suspending.size()) return SuspendOutcome::no_handler;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    suspend_deadline = ((static_cast<std::int64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime) +
                       static_cast<std::int64_t>(budget_ms) * 10000;
    suspend_delivered = false;
    if (!PostMessageW(target, suspend_message, 0, 0)) return SuspendOutcome::no_handler;
    const auto end = GetTickCount64() + budget_ms;
    while (GetTickCount64() < end) {
        if (suspend_delivered && open_deferrals <= 0) return SuspendOutcome::suspended;
        Sleep(5);
    }
    return SuspendOutcome::deadline;
}

namespace {
DWORD WINAPI suspend_watch(void* event) {
    WaitForSingleObject(static_cast<HANDLE>(event), INFINITE);
    note("xone-era: system UI requested suspend\n");
    // shortcut: fixed budget like the desktop PLM default; use the console's figure once measured.
    switch (suspend_title(5000)) {
    case SuspendOutcome::suspended: note("xone-era: title suspended\n"); break;
    case SuspendOutcome::deadline: note("xone-era: suspend deadline reached; terminating title\n"); break;
    case SuspendOutcome::no_handler: note("xone-era: title has no Suspending handler; terminating\n"); break;
    }
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
} // namespace

bool start_suspend_watch() {
    // Created by the session supervisor (session_supervisor.cpp) before this process resumes.
    wchar_t name[64];
    std::swprintf(name, std::size(name), L"Local\\xone-era-suspend-%lu", GetCurrentProcessId());
    HANDLE event = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
    if (!event) return false; // Not supervised: nothing can ask for suspension.
    HANDLE thread = CreateThread(nullptr, 0, suspend_watch, event, 0, nullptr);
    if (!thread) { CloseHandle(event); return false; }
    CloseHandle(thread);
    suspend_event = event;
    return true;
}

HWND title_window() { return window; }
HWND core_window_hwnd(const void* object) {
    // Reference 14004c5c0 accepts NULL for the runtime's current local window.
    if (!object && GetCurrentThreadId() == window_thread) return window;
    return object == &core_window() ? window : nullptr;
}

static HRESULT window_factory_query(WinrtObject*, REFIID iid, void** out) { return core_window_factory(iid,out); }
static HRESULT STDMETHODCALLTYPE current_window(WinrtObject*, IInspectable** out) {
    if (!out) return E_POINTER;
    *out = window && GetCurrentThreadId() == window_thread ? reinterpret_cast<IInspectable*>(&core_window()) : nullptr;
    if (*out) (*out)->AddRef();
    return S_OK;
}
HRESULT core_window_factory(REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    constexpr GUID iid_static{0x4d239005,0x3c2a,0x41b1,{0x90,0x22,0x53,0x6b,0xb9,0xcf,0x93,0xb1}};
    static const auto activation_table = winrt_vtable();
    static const auto static_table = [] {
        auto t = winrt_vtable(); t[6] = reinterpret_cast<const void*>(&current_window); return t;
    }();
    static WinrtObject activation{activation_table.data(), window_class, __uuidof(IActivationFactory), &window_factory_query};
    static WinrtObject statics{static_table.data(), window_class, iid_static, &window_factory_query};
    if (iid == iid_static) *out = &statics;
    else if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(IActivationFactory)) *out = &activation;
    else return E_NOINTERFACE;
    return S_OK;
}

HRESULT core_application_factory(REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    return query(nullptr, iid, out);
}

} // namespace xboxone::era
