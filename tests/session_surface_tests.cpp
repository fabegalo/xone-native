// SPDX-License-Identifier: BSD-3-Clause
// Synthetic integration: the production supervisor, CoreWindow and session channel.
// No original system UI or gameplay is claimed.
#include "xboxone_native/session_supervisor.h"
#include "xboxone_native/era_loader.h"
#include "../src/era/session/era_session.h"
#include "../src/era/services/era_winrt_classes.h"
#include <activation.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

using namespace xboxone;
namespace fs = std::filesystem;
namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) { ++failures; std::cerr << "FAIL: " << message << std::endl; }
}
template<class R, class... A> R call(void* object, unsigned slot, A... args) {
    return reinterpret_cast<R(STDMETHODCALLTYPE*)(void*, A...)>((*static_cast<void***>(object))[slot])(object, args...);
}
void pump() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
}
template<class F> bool until(F ready) {
    const auto end = GetTickCount64() + 6000;
    do { pump(); if (ready()) return true; Sleep(5); } while (GetTickCount64() < end);
    return false;
}

// The title's Activated handler, as a console reports it: 0 activated, 1 deactivated.
struct Activation : IUnknown {
    std::vector<int> states;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    virtual HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, IInspectable* args) {
        INT32 state = -1;
        const HRESULT hr = call<HRESULT>(args, 6, &state);
        states.push_back(state);
        return hr;
    }
} activation;

struct View : IInspectable {
    void* dispatcher = nullptr;
    // A title sees window events when it runs its dispatcher; 3 is ProcessAllIfPresent.
    template<class F> bool dispatch_until(F ready) {
        return until([&] { check(call<HRESULT>(dispatcher, 7, 3) == S_OK, "the title's dispatcher runs"); return ready(); });
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel*) override { return E_NOTIMPL; }
    virtual HRESULT STDMETHODCALLTYPE Initialize(IInspectable*) { return S_OK; }
    virtual HRESULT STDMETHODCALLTYPE SetWindow(IInspectable* window) {
        check(GetParent(era::core_window_hwnd(window)) == era::session_parent(), "CoreWindow belongs to the persistent session frame");
        INT64 token = 0;
        check(call<HRESULT>(window, 15, static_cast<IUnknown*>(&activation), &token) == S_OK && token, "the title listens to Activated");
        check(call<HRESULT>(window, 7, &dispatcher) == S_OK && dispatcher, "the title has a dispatcher");
        return call<HRESULT>(window, 11);
    }
    virtual HRESULT STDMETHODCALLTYPE Load(HSTRING) { return S_OK; }
    virtual HRESULT STDMETHODCALLTYPE Run() {
        session::SurfaceChannel screen;
        check(screen.connect(GetCurrentProcessId(), era::session_parent(), false) && screen.mode() == session::SurfaceMode::title,
              "the title owns the screen when it starts");
        // Windows may keep another program in front of an unattended test; then nothing may be reported as active.
        const bool front = GetForegroundWindow() == era::session_parent();
        std::cout << (front ? "session window in front" : "session window not in front: activation order not covered") << std::endl;
        using States = std::vector<int>;
        const auto heard = [&](const States& states) { return activation.states == (front ? states : States{}); };
        check(dispatch_until([&] { return heard({0}); }), "the title in front is told that it is active");
        std::cout << "SESSION_READY" << std::endl;
        check(dispatch_until([&] { return screen.mode() == session::SurfaceMode::system_ui; }), "Home took the screen");
        check(dispatch_until([&] { return heard({0, 1}); }), "the title is told once that Home took its place");
        check(!era::session_title_input(), "Home blocks game input");
        std::cout << "HOME_SHOWN" << std::endl;
        check(dispatch_until([&] { return screen.mode() == session::SurfaceMode::title; }), "the title got the screen back");
        check(until([&] { return IsWindowVisible(FindWindowExW(era::session_parent(), nullptr, L"xone-era-core-window", nullptr)) != FALSE; }),
              "the same title window is visible again");
        check(dispatch_until([&] { return heard({0, 1, 0}); }), "the title is told that it is active again");
        std::cout << "title entry returned" << std::endl;
        return failures ? E_FAIL : S_OK;
    }
    virtual HRESULT STDMETHODCALLTYPE Uninitialize() { return S_OK; }
} view;
// IFrameworkViewSource has CreateView directly after IInspectable.
struct Factory : IInspectable {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel*) override { return E_NOTIMPL; }
    virtual HRESULT STDMETHODCALLTYPE CreateView(IInspectable** out) { *out = &view; return S_OK; }
} factory;
std::string contents(const fs::path& path) {
    std::ifstream in(path); return {std::istreambuf_iterator<char>(in), {}};
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc > 2 && std::wstring(argv[1]) == L"run") {
        HWND parent = nullptr; std::wstring storage;
        for (int i = 3; i < argc; ++i) {
            if (std::wstring(argv[i]) == L"--session-window" && i + 1 < argc)
                parent = reinterpret_cast<HWND>(std::wcstoull(argv[++i], nullptr, 10));
            else if (std::wstring(argv[i]) == L"--storage" && i + 1 < argc) storage = argv[++i];
        }
        if (!era::bind_session_surface(parent)) return 2;
        era::set_title_package_root(fs::path(argv[2]).parent_path().wstring());
        era::set_title_storage_root(storage);
        constexpr GUID iid{0x0aacf7a4, 0x5e1d, 0x49df, {0x80, 0x34, 0xfb, 0x6a, 0x68, 0xbc, 0x5e, 0xd1}};
        void* app = nullptr;
        if (FAILED(era::core_application_factory(iid, &app))) return 3;
        const auto hr = call<HRESULT>(app, 13, static_cast<IUnknown*>(&factory));
        return FAILED(hr) || failures ? 1 : 0;
    }
    if (argc != 4) return 2;
    const auto scratch = fs::temp_directory_path() / ("xone-session-surface-" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(scratch);
    struct Cleanup { fs::path p; ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); } } cleanup{scratch};
    HWND parent = CreateWindowExW(0, L"STATIC", L"xone session regression", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        0, 0, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!parent) return 3;
    ShowWindow(parent, SW_SHOW);
    SetForegroundWindow(parent);
    wchar_t self[32768]{}; GetModuleFileNameW(nullptr, self, 32768);
    {
        const auto package = scratch / "package";
        fs::create_directories(package / "storage");
        fs::copy_file(argv[1], package / "AppxManifest.xml");
        const unsigned char profile[32]{'X','O','N','E','U','S','R','1',1,0,0,0,0,0,0,0,0x11,0x22};
        std::ofstream(package / "storage" / ".xone-local-profile", std::ios::binary).write(reinterpret_cast<const char*>(profile), 32);
        auto host = session::create_host();
        session::Request request{session::Mode::run, self, package / "AppxManifest.xml", package / "storage", package / "run.log"};
        request.session_window = reinterpret_cast<std::uintptr_t>(parent);
        std::string error;
        check(!host->select_surface(session::SurfaceMode::title), "no session, no screen to give");
        check(host->start(request, error), "start supervised title fixture");
        check(until([&] { return contents(request.log).find("SESSION_READY") != std::string::npos; }), "child reached its real CoreWindow");
        HWND child = FindWindowExW(parent, nullptr, L"xone-era-core-window", nullptr);
        check(child != nullptr, "title uses the session child window");
        SetWindowPos(parent, nullptr, 0, 0, 480, 270, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        session::Result pending;
        host->poll(pending);
        check(until([&] {
            RECT frame{}, title{}; GetClientRect(parent, &frame); GetClientRect(child, &title);
            return frame.right == title.right && frame.bottom == title.bottom;
        }), "title follows persistent window resize");
        check(host->select_surface(session::SurfaceMode::system_ui), "select Home");
        check(!IsWindowVisible(child), "Home hides the title surface");
        check(until([&] { return contents(request.log).find("HOME_SHOWN") != std::string::npos; }), "child saw Home");
        check(host->select_surface(session::SurfaceMode::title), "return to the title");
        session::Result result;
        const bool ended = until([&] { return host->poll(result); });
        check(ended && result.exit_code == 0, "session ends with real child outcome");
        if (!ended || result.exit_code) std::cerr << contents(request.log);
        if (contents(request.log).find("not in front") != std::string::npos) std::cout << "activation order not covered: another program kept the front" << std::endl;
    }
    // The actual ERA CLI must accept the same surface binding; it is not a
    // separate test-only execution route. This owned title has no graphics.
    auto real = session::create_host();
    session::Request request{session::Mode::run, fs::absolute(argv[2]), fs::absolute(argv[3]),
        scratch / "storage", scratch / "real-era.log"};
    request.session_window = reinterpret_cast<std::uintptr_t>(parent);
    std::string error;
    check(real->start(request, error), "start actual ERA with session surface");
    session::Result result;
    check(until([&] { return real->poll(result); }) && result.normal, "actual ERA accepts the session binding and reports title return");
    check(!era::bind_session_surface(parent), "a process without a supervised channel cannot attach to a session");
    DestroyWindow(parent);
    return failures ? 1 : 0;
}
