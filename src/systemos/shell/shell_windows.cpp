// SPDX-License-Identifier: BSD-3-Clause
// Windows adapter for the original dashboard: the prepared stage is registered as a development
// package of the current user and runs in its own app container, without network or user files.
// The console's own compositor (compositor.h) opens it and draws it in the session's one window,
// where titles are drawn too. It also holds the console's launch server, through which the dashboard starts titles.
#include "xboxone_native/original_shell.h"
#include "compositor.h"
#include "console_proxy.h"
#include "console_state.h"
#include "../../platform/file_path.h"

#include <dwmapi.h>
#include <roapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windows.foundation.h>
#include <windows.management.deployment.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <xinput.h>
#include <appmodel.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace xboxone::shell {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HString;
using Microsoft::WRL::Wrappers::HStringReference;
namespace {
constexpr auto session_mutex = L"Local\\xone-native-original-dashboard";
constexpr wchar_t screen_class[] = L"xone-native-screen";
std::atomic_bool stop_requested{false};
BOOL WINAPI on_console(DWORD) { stop_requested = true; Sleep(8000); return TRUE; } // the main thread closes the session

struct Failure : std::runtime_error { using runtime_error::runtime_error; };

std::wstring wide(const std::string& utf8) {
    std::wstring out(utf8.size(), L'\0');
    out.resize(static_cast<std::size_t>(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), static_cast<int>(out.size()))));
    return out;
}

std::string utf8(const std::wstring& text) {
    std::string out(text.size() * 3, '\0');
    out.resize(static_cast<std::size_t>(WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr)));
    return out;
}

double seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE h) : value(h) {}
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept { std::swap(value, other.value); return *this; }
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

std::string hex(HRESULT value) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08lX", static_cast<unsigned long>(value));
    return text;
}
void require(HRESULT hr, const char* action) { if (FAILED(hr)) throw Failure(std::string(action) + ": " + hex(hr)); }

struct Apartment {
    Apartment() { require(RoInitialize(RO_INIT_MULTITHREADED), "cannot start the Windows Runtime"); }
    ~Apartment() { RoUninitialize(); }
};

using Deployment = __FIAsyncOperationWithProgress_2_Windows__CManagement__CDeployment__CDeploymentResult_Windows__CManagement__CDeployment__CDeploymentProgress;
HRESULT finish(Deployment* operation) {
    ComPtr<IAsyncInfo> info;
    if (const HRESULT hr = operation->QueryInterface(IID_PPV_ARGS(&info)); FAILED(hr)) return hr;
    AsyncStatus status = AsyncStatus::Started;
    for (const auto until = seconds() + 90; SUCCEEDED(info->get_Status(&status)) && status == AsyncStatus::Started && seconds() < until;) Sleep(10);
    if (status == AsyncStatus::Completed) return S_OK;
    HRESULT code = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if (status == AsyncStatus::Error) info->get_ErrorCode(&code);
    return code;
}

// Registers the folder in place, for this user only. Nothing is copied or signed.
void register_package(const std::wstring& name, const fs::path& folder) {
    const auto told = [&](const char* action) { return std::string(action) + " " + utf8(name); };
    namespace deployment = ABI::Windows::Management::Deployment;
    ComPtr<IInspectable> instance;
    ComPtr<deployment::IPackageManager> manager;
    ComPtr<ABI::Windows::Foundation::IUriRuntimeClassFactory> uris;
    ComPtr<ABI::Windows::Foundation::IUriRuntimeClass> uri;
    ComPtr<Deployment> operation;
    require(RoActivateInstance(HStringReference(RuntimeClass_Windows_Management_Deployment_PackageManager).Get(), &instance), "cannot open the package manager");
    require(instance.As(&manager), "cannot open the package manager");

    // Leaves the current registration; the application's own settings stay.
    const auto leave = [&] {
        ComPtr<deployment::IPackageManager2> remover;
        ComPtr<Deployment> removal;
        require(manager.As(&remover), told("cannot renew").c_str());
        require(remover->RemovePackageWithOptionsAsync(HStringReference(name.c_str()).Get(), deployment::RemovalOptions_PreserveApplicationData, &removal),
                told("cannot renew").c_str());
        require(finish(removal.Get()), told("cannot renew").c_str());
    };
    // Windows keeps an equal version where it was and still reports success.
    wchar_t current[32768];
    UINT32 length = 32768;
    std::error_code ec;
    if (GetPackagePathByFullName(name.c_str(), &length, current) == ERROR_SUCCESS && !fs::equivalent(current, folder, ec)) leave();

    require(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Foundation_Uri).Get(), IID_PPV_ARGS(&uris)), "cannot create a package address");
    require(uris->CreateUri(HStringReference((folder / "AppxManifest.xml").c_str()).Get(), &uri), "cannot create a package address");
    const auto enter = [&] {
        require(manager->RegisterPackageAsync(uri.Get(), nullptr, deployment::DeploymentOptions_DevelopmentMode, operation.ReleaseAndGetAddressOf()),
                told("cannot register").c_str());
        return finish(operation.Get());
    };
    HRESULT code = enter();
    if (code == HRESULT_FROM_WIN32(ERROR_PACKAGE_ALREADY_EXISTS)) { // prepared again with another manifest
        leave();
        code = enter();
    }
    if (code == HRESULT_FROM_WIN32(ERROR_INSTALL_POLICY_FAILURE))
        throw Failure("turn on Developer Mode in Windows Settings; the original dashboard runs as a development package");
    if (code == HRESULT_FROM_WIN32(ERROR_INSTALL_RESOLVE_DEPENDENCY_FAILED))
        throw Failure("Windows lacks a Microsoft framework the original dashboard needs (VCLibs 14 or .NET Native 2.2); install it from the Microsoft Store");
    require(code, told("Windows did not register").c_str());
}

// The lifetime of one console application, which the compositor opens.
class Resident {
public:
    explicit Resident(std::size_t application) : package_(compositor::console_applications[application].package), application_(application) {
        require(CoCreateInstance(CLSID_PackageDebugSettings, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&settings_)), "cannot control the console's applications");
        settings_->TerminateAllProcesses(package_.c_str()); // left by an interrupted session
    }
    Resident(const Resident&) = delete;
    Resident& operator=(const Resident&) = delete;
    ~Resident() {
        settings_->TerminateAllProcesses(package_.c_str());
        settings_->DisableDebugging(package_.c_str());
    }
    // The console never suspends its Home and its Guide; debug mode gives the same lifetime here.
    void keep_resident() { require(settings_->EnableDebugging(package_.c_str(), nullptr, nullptr), "cannot keep the console's applications resident"); }
    // Exit code once the process that the compositor opened has ended.
    [[nodiscard]] std::optional<DWORD> ended() {
        const DWORD id = compositor::process(application_);
        if (id && id != id_) {
            id_ = id;
            process_ = Handle(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, id));
            // Its window is out of sight, so it must never outlive this process, however that ends.
            job_ = Handle(CreateJobObjectW(nullptr, nullptr));
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
            limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
            tied_ = process_.value && SetInformationJobObject(job_.value, JobObjectExtendedLimitInformation, &limit, sizeof limit) && AssignProcessToJobObject(job_.value, process_.value);
        }
        DWORD code = 0;
        if (!process_.value || WaitForSingleObject(process_.value, 0) == WAIT_TIMEOUT) return std::nullopt;
        GetExitCodeProcess(process_.value, &code);
        return code;
    }
    [[nodiscard]] bool tied() const { return tied_; }

private:
    std::wstring package_;
    std::size_t application_;
    ComPtr<IPackageDebugSettings> settings_;
    Handle process_, job_;
    DWORD id_ = 0;
    bool tied_ = false;
};

// The console's symbol fonts, available while the session is open; nothing is installed.
class Fonts {
public:
    explicit Fonts(const fs::path& folder) {
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
            if (AddFontResourceExW(it->path().c_str(), 0, nullptr)) files_.push_back(it->path());
    }
    Fonts(const Fonts&) = delete;
    Fonts& operator=(const Fonts&) = delete;
    ~Fonts() { for (const auto& file : files_) RemoveFontResourceExW(file.c_str(), 0, nullptr); }
private:
    std::vector<fs::path> files_;
};

// Windows lets the process behind the last input choose the window in front. F24 does nothing else.
void claim_foreground() {
    INPUT input[2]{};
    for (auto& i : input) { i.type = INPUT_KEYBOARD; i.ki.wVk = VK_F24; }
    input[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, input, sizeof *input);
}

void show(HWND window) {
    if (!window || GetForegroundWindow() == window) return;
    claim_foreground();
    if (IsIconic(window)) ShowWindow(window, SW_RESTORE);
    SetForegroundWindow(window);
}

// The console's one screen: the compositor draws the system UI in this window, and a title is a
// child window above it. The dashboard's own window is out of sight and holds the keyboard and
// controller focus while no title is shown. It also has the session's only taskbar and Alt+Tab
// entry: Windows always lists it, and would switch between the two if this one were listed as well.
class Screen {
public:
    explicit Screen(fs::path marker) : marker_(std::move(marker)) {
        std::error_code ec;
        fs::remove(marker_, ec);
        WNDCLASSEXW type{sizeof type};
        type.lpfnWndProc = procedure;
        type.hInstance = GetModuleHandleW(nullptr);
        type.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        type.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        type.lpszClassName = screen_class;
        RegisterClassExW(&type);
        MONITORINFO monitor{sizeof monitor};
        GetMonitorInfoW(MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY), &monitor);
        const RECT& area = monitor.rcMonitor;
        window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, type.lpszClassName, L"xone-native", WS_POPUP | WS_CLIPCHILDREN, area.left, area.top,
                                  area.right - area.left, area.bottom - area.top, nullptr, nullptr, type.hInstance, this);
        if (!window_) throw Failure("cannot create the console screen: Win32 " + std::to_string(GetLastError()));
        ShowWindow(window_, SW_SHOWNORMAL);
        show(window_);
    }
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;
    ~Screen() { // the window stays until the process ends, because the compositor draws in it
        ShowWindow(window_, SW_HIDE);
        std::error_code ec;
        fs::remove(marker_, ec);
    }
    [[nodiscard]] HWND window() const { return window_; }
    [[nodiscard]] bool closed() const { return closed_; }

    // Called before the dashboard receives the launch result.
    void show_title(session::Host& titles) {
        title_ = true;
        std::ofstream{marker_};
        titles.select_surface(session::SurfaceMode::title);
    }
    void show_home(session::Host& titles) {
        std::error_code ec;
        title_ = false;
        fs::remove(marker_, ec);
        titles.select_surface(session::SurfaceMode::system_ui);
    }
    // True once after the user asks for Home from the keyboard, as the Guide button does.
    bool take_home_request() { return std::exchange(home_requested_, false); }

    void update(session::Host& titles) {
        const HWND home = compositor::dashboard(), wanted = compositor::focused(), front = GetForegroundWindow();
        const bool ours = front && (front == window_ || compositor::owns(front)), guide_open = compositor::guide_open(), away = guide_open || (!title_ && compositor::application_open());
        if (guide_open) covered_until_ = seconds() + 0.5; // the compositor still draws the Guide going away
        compositor::cover_title(title_ && seconds() < covered_until_);
        if ((title_ || away) && front == home && home) {
            if (std::exchange(switching_, false)) leaving_until_ = seconds() + 0.5;
            if (seconds() < leaving_until_) { // refused until Windows counts an input of ours
                if (leave()) leaving_until_ = 0;
                else claim();
                return;
            }
            if (away && !IsWindowVisible(wanted)) {} // it opens in a moment
            else if (!SetForegroundWindow(away ? wanted : window_)) claim();
            else if (!away) titles.focus_title();
        } else if (title_ && front == window_ && front_ != window_) titles.focus_title(); // the user came back
        else if (title_ && !guide_open && ours && front != window_) {
            if (!SetForegroundWindow(window_)) claim();
        } else if ((!title_ || away) && ours && front != wanted && IsWindowVisible(wanted)) {
            if (IsIconic(wanted)) ShowWindow(wanted, SW_RESTORE);
            if (!SetForegroundWindow(wanted)) claim();
        }
        if (front == home && home && front_ != home && IsIconic(window_)) ShowWindow(window_, SW_SHOWNOACTIVATE);
        // Above the taskbar while in front, behind the window the user chose otherwise.
        const bool above = (GetWindowLongPtrW(window_, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        constexpr UINT order_only = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
        if (ours && !above) SetWindowPos(window_, HWND_TOPMOST, 0, 0, 0, 0, order_only);
        else if (front && !ours && above) {
            SetWindowPos(window_, HWND_NOTOPMOST, 0, 0, 0, 0, order_only);
            // Placing it after a topmost window would make it topmost again.
            if (!(GetWindowLongPtrW(front, GWL_EXSTYLE) & WS_EX_TOPMOST)) SetWindowPos(window_, front, 0, 0, 0, 0, order_only);
        }
        if (front == window_) switching_ = false;
        else if (front) switching_ = (title_ || away) && task_switcher(front) && (switching_ || front_ == window_ || (away && front_ == wanted));
        front_ = front;
    }

private:
    // The user switched away from a title, the Guide or Settings. Windows knows the session by the dashboard's window, which
    // it offers first then, so the next application's window takes its place.
    bool leave() const {
        for (HWND next = GetTopWindow(nullptr); next; next = GetWindow(next, GW_HWNDNEXT)) {
            DWORD cloaked = 0;
            if (next == window_ || compositor::owns(next) || !IsWindowVisible(next) || IsIconic(next) || GetWindow(next, GW_OWNER) ||
                (GetWindowLongPtrW(next, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) || !GetWindowTextLengthW(next) || next == GetShellWindow() ||
                FAILED(DwmGetWindowAttribute(next, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) || cloaked) continue;
            return SetForegroundWindow(next) != FALSE;
        }
        return false;
    }
    static bool task_switcher(HWND window) {
        wchar_t kind[64]{};
        GetClassNameW(window, kind, static_cast<int>(std::size(kind)));
        return !wcscmp(kind, L"ForegroundStaging") || !wcscmp(kind, L"XamlExplorerHostIslandWindow") || !wcscmp(kind, L"MultitaskingViewFrame");
    }
    void claim() {
        if (seconds() < next_claim_) return;
        next_claim_ = seconds() + 0.1;
        claim_foreground();
    }
    static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
        if (message == WM_NCCREATE)
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
        auto* self = reinterpret_cast<Screen*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        // xone-era forwards these keys from the title's window.
        if (message == WM_KEYDOWN && (w == VK_HOME || w == VK_F1) && self) { self->home_requested_ = true; return 0; }
        if (message == WM_SYSCOMMAND && (w & 0xfff0) == SC_KEYMENU) return 0; // no menu to take the key after Alt
        if (message == WM_CLOSE && self) { self->closed_ = true; return 0; } // serve() ends the session
        return DefWindowProcW(window, message, w, l);
    }
    HWND window_ = nullptr, front_ = nullptr;
    bool title_ = false, home_requested_ = false, closed_ = false, switching_ = false;
    double next_claim_ = 0, leaving_until_ = 0, covered_until_ = 0;
    fs::path marker_;
};

// The Guide button is reported only by XInputGetStateEx (xinput1_4 ordinal 100).
class GuideButton {
public:
    GuideButton() = default;
    GuideButton(const GuideButton&) = delete;
    GuideButton& operator=(const GuideButton&) = delete;
    ~GuideButton() { if (module_) FreeLibrary(module_); }
    // Reports each change to the console's own handler. True when a controller's button went down.
    bool report() {
        bool pressed = false;
        for (DWORD i = 0; read_ && i < XUSER_MAX_COUNT; ++i) {
            XINPUT_STATE pad{};
            const bool now = read_(i, &pad) == ERROR_SUCCESS && (pad.Gamepad.wButtons & 0x0400);
            if (std::exchange(held_[i], now) == now) continue;
            compositor::xbox_button(now, i);
            pressed |= now;
        }
        return pressed;
    }

private:
    using GetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
    HMODULE module_ = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    GetState read_ = module_ ? reinterpret_cast<GetState>(GetProcAddress(module_, reinterpret_cast<LPCSTR>(100))) : nullptr;
    bool held_[XUSER_MAX_COUNT] = {};
};

void pump() {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
}

// Carries a launch from the launch server's threads to the session's loop and its result back.
class Launches {
public:
    HRESULT launch(const wchar_t* aumid) {
        std::unique_lock lock(guard_);
        if (busy_) return static_cast<HRESULT>(activation_failed);
        busy_ = true;
        wanted_ = aumid;
        const bool answered = done_.wait_for(lock, std::chrono::seconds(25), [&] { return result_.has_value(); }); // covers closing the previous title
        const auto result = answered ? static_cast<HRESULT>(*result_) : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        busy_ = false;
        wanted_.reset();
        result_.reset();
        return result;
    }
    std::optional<std::wstring> take() {
        const std::lock_guard lock(guard_);
        return std::exchange(wanted_, std::nullopt);
    }
    bool answer(std::uint32_t result) { // false when nobody waits any more
        const std::lock_guard lock(guard_);
        if (!busy_ || result_) return false;
        result_ = result;
        done_.notify_one();
        return true;
    }

private:
    std::mutex guard_;
    std::condition_variable done_;
    std::optional<std::wstring> wanted_;
    std::optional<std::uint32_t> result_;
    bool busy_ = false;
};

void serve(const std::string& wanted) {
    const auto root = console::default_root();
    std::string error, source;
    console::State state;
    if (!console::load(root, state, error)) throw Failure("console state unavailable: " + error);
    const auto* profile = console::find_profile(state, state.settings.last_profile);
    if (!profile && !state.profiles.empty()) profile = &state.profiles.front();
    if (!profile) throw Failure("create a profile first with: xone-native profile <name>");
    if (!verify_stage(root / "systemos", source, error)) throw Failure(error);
    // The launcher's choice reaches the titles this process starts. A value already in the environment wins.
    constexpr wchar_t driver[] = L"XONE_ERA_ORIGINAL_DRIVER";
    if (!state.settings.original_driver && !GetEnvironmentVariableW(driver, nullptr, 0)) SetEnvironmentVariableW(driver, L"0");

    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    const auto program = fs::path(self).parent_path(), compositor_folder = root / "systemos" / "compositor", provider = program / "shell" / "xone_shell_provider.dll";
    if (!fs::is_regular_file(provider)) throw Failure("incomplete installation: the shell folder is missing next to xone-native.exe");
    // Titles, requests and the package belong to one session at a time.
    const std::unique_ptr<void, decltype(&CloseHandle)> single(CreateMutexW(nullptr, FALSE, session_mutex), &CloseHandle);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        show(FindWindowW(screen_class, nullptr));
        throw Failure("the original dashboard is already open");
    }
    if (!compositor::isolate(error)) throw Failure(error);
    const Apartment apartment;
    if (!compositor::admit_applications(error)) throw Failure(error);
    if (wide(source) != compositor::console_applications[compositor::dashboard_index].package) throw Failure("unsupported dashboard: " + source);
    std::vector<fs::path> packages;
    std::vector<std::unique_ptr<Resident>> residents;
    for (const auto& application : compositor::console_applications) {
        residents.push_back(std::make_unique<Resident>(packages.size()));
        packages.push_back(root / "systemos" / application.folder);
    }
    auto& dashboard = *residents[compositor::dashboard_index];
    const auto opened = seconds();
    std::error_code ec;
    fs::create_directories(root / "logs");
    std::ofstream log(root / "logs" / "systemos.log", std::ios::trunc);
    const auto note = [&](const std::string& text) { log << text << std::endl; std::cout << text << std::endl; };
    const auto update = [&](const fs::path& from, const fs::path& to) {
        if (!fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec)) throw Failure("cannot update the prepared folders: " + ec.message());
    };
    for (const auto& folder : packages) update(provider, folder / provider.filename());
    update(provider, compositor_folder / provider.filename());
    std::vector<CatalogEntry> entries;
    std::vector<std::string> skipped;
    for (const auto& folder : packages) { // each application reads its own copy
        skipped.clear();
        if (!write_catalog(state, folder / "catalog", entries, skipped, error)) throw Failure(error);
    }
    update(packages.front() / "catalog" / "games.tsv", compositor_folder / "catalog" / "games.tsv"); // the launch server looks titles up too
    for (const auto& reason : skipped) note("not listed: " + reason);
    note("opening " + source + " for " + profile->name + " with " + std::to_string(entries.size()) + " games");

    for (std::size_t i = 0; i < packages.size(); ++i) register_package(compositor::console_applications[i].package, fs::canonical(packages[i]));
    PWSTR local = nullptr;
    require(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local), "cannot find the local application data");
    std::vector<fs::path> exchanges;
    for (const auto& application : compositor::console_applications) {
        exchanges.push_back(fs::path(local) / L"Packages" / application.family / L"AC" / L"Temp");
        fs::create_directories(exchanges.back(), ec);
    }
    CoTaskMemFree(local);
    const auto shared_console = root / console_state::folder_name;
    if (!compositor::share_console(shared_console, error)) throw Failure(error);
    struct References { // to classes that end with this session
        const std::vector<fs::path>& folders;
        explicit References(const std::vector<fs::path>& places) : folders(places) { remove(); }
        ~References() { remove(); }
        void remove() {
            std::error_code failed;
            for (const auto& folder : folders) {
                for (const auto& shared : console_proxy::shared) fs::remove(folder / shared.file, failed);
            }
        }
    } const references(exchanges);
    const Fonts fonts(root / "systemos" / "fonts");
    for (const auto& resident : residents) resident->keep_resident();

    Screen screen(exchanges.front() / L"title.on");
    struct Closing { ~Closing() { compositor::close(); } } closing; // before the dashboard ends, or it would be opened again
    static Launches launches; // the compositor's threads outlive this function
    static const auto listed = entries;
    const compositor::Titles server{exchanges, shared_console,
        [](const wchar_t* aumid) { return std::any_of(listed.begin(), listed.end(), [&](const auto& e) { return !_wcsicmp(wide(e.aumid).c_str(), aumid); }); },
        [](const wchar_t* aumid) { return launches.launch(aumid); }};
    if (!compositor::start(compositor_folder, root / "logs" / "compositor.log", screen.window(), server, error)) throw Failure(error);
    double next_offer = 0;
    for (const auto until = seconds() + 40; !compositor::dashboard_shown() && !stop_requested && !screen.closed();) {
        if (!compositor::running(error)) throw Failure(error);
        if (const auto code = dashboard.ended()) throw Failure("the original dashboard did not open: " + hex(static_cast<HRESULT>(*code)));
        if (seconds() > until) throw Failure("the original dashboard did not open in time");
        // An application's content joins its frame, and can be shown, only once the frame has been in front.
        // Windows brings it there by itself, unless it takes the user to be busy elsewhere.
        if (const HWND home = compositor::dashboard(); home && GetForegroundWindow() == screen.window() && seconds() > next_offer) {
            next_offer = seconds() + 0.5;
            show(home);
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 15, QS_ALLINPUT);
        pump();
        compositor::update();
    }
    char took[32];
    std::snprintf(took, sizeof took, "%.1f", seconds() - opened);
    if (compositor::dashboard_shown()) note("original dashboard open after " + std::string(took) + " s");
    if (compositor::dashboard_shown() && !dashboard.tied()) note("the dashboard is not tied to this process");

    if (compositor::dashboard_shown() && !wanted.empty()) {
        const auto entry = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.title == wanted; });
        if (entry != entries.end()) compositor::open_title(wide(entry->aumid));
        else note("the title asked for is not in the library");
    }

    const auto titles = session::create_host(); // ends the title before its screen goes
    TitleSession session_model(root, program / "xone-era.exe", state, *profile, entries, *titles,
                               reinterpret_cast<std::uintptr_t>(screen.window()));
    GuideButton button;
    bool requested = false; // a launch is in progress
    const auto answer = [&](std::uint32_t result) {
        if (result == launched) {
            screen.show_title(*titles);
            compositor::hide_guide();
        }
        const bool delivered = launches.answer(result);
        note("launch result " + hex(static_cast<HRESULT>(result)) + (session_model.error.empty() ? "" : " " + session_model.error) + (delivered ? "" : " (nobody waits for it)"));
        session_model.error.clear();
        requested = false;
    };
    double next_check = 0, missing_since = 0;
    std::vector<DWORD> told(residents.size()); // processes whose end was noted
    std::string running;
    while (!stop_requested && !screen.closed()) {
        const auto now = static_cast<std::int64_t>(std::time(nullptr));
        if (!requested) {
            if (const auto aumid = launches.take()) {
                requested = true;
                if (const auto result = session_model.request(utf8(*aumid), now, seconds())) answer(*result);
            }
        }
        if (const auto result = session_model.tick(now, seconds()); result && requested) answer(*result);
        if (running != session_model.running()) {
            const auto* before = console::find_title(state, running);
            if (before) note(before->name + ": " + before->last_result);
            running = session_model.running();
            if (const auto* title = console::find_title(state, running)) note("running " + title->name);
        }
        // The console's applications read the controllers themselves; the compositor gets the Xbox button, which
        // opens the Guide over a title. Without the Guide it is the way back to the dashboard.
        const bool alone = button.report() && !compositor::guide() && !session_model.running().empty();
        if (session_model.take_returned() || screen.take_home_request() || compositor::take_home() || compositor::take_opened() || alone) screen.show_home(*titles);
        screen.update(*titles);
        compositor::update();
        if (seconds() >= next_check) {
            next_check = seconds() + 0.5;
            if (const auto code = dashboard.ended()) {
                note("the dashboard process ended: " + hex(static_cast<HRESULT>(*code)));
                break;
            }
            for (std::size_t i = 1; i < residents.size(); ++i) {
                const auto code = residents[i]->ended();
                if (const DWORD id = compositor::process(i); code && std::exchange(told[i], id) != id) {
                    note(std::string("the process of ") + compositor::console_applications[i].label + " ended: " + hex(static_cast<HRESULT>(*code)));
                    compositor::leave(i);
                }
            }
            if (compositor::dashboard()) missing_since = 0;
            else if (!missing_since) missing_since = seconds();
            else if (seconds() - missing_since > 3) break; // the user closed the dashboard
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 15, QS_ALLINPUT);
        pump();
    }
    if (titles->active()) { // closing the system UI suspends and ends the title, as turning the console off does
        titles->terminate();
        for (const auto until = seconds() + 12; titles->active() && seconds() < until; Sleep(15)) {
            pump(); // the title's window belongs to this thread's screen
            session_model.tick(static_cast<std::int64_t>(std::time(nullptr)), seconds());
        }
    }
    note("original dashboard closed");
}
} // namespace

bool session_open() {
    const std::unique_ptr<void, decltype(&CloseHandle)> open(OpenMutexW(SYNCHRONIZE, FALSE, session_mutex), &CloseHandle);
    return open != nullptr;
}

int run_host(const std::string& title) {
    DWORD processes[2];
    const bool own_console = GetConsoleProcessList(processes, 2) == 1; // Explorer double-click
    if (own_console) FreeConsole();
    else SetConsoleCtrlHandler(on_console, TRUE);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // The console's threads never end, so the process does not run its normal exit once they exist.
    const auto finish = [](int code) {
        std::cout << std::flush;
        TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
        return code;
    };
    try {
        serve(title);
        return finish(0);
    } catch (const std::exception& failure) {
        std::cerr << "xone-native: " << failure.what() << std::endl;
        if (own_console) MessageBoxW(nullptr, wide(failure.what()).c_str(), L"xone-native", MB_ICONERROR | MB_SETFOREGROUND);
        return finish(1);
    }
}
} // namespace xboxone::shell
