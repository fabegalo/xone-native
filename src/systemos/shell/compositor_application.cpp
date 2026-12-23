// SPDX-License-Identifier: BSD-3-Clause
// Presents the original applications, which Windows starts and hosts, to the console's shell core as
// console applications. Windows leaves out some notices a console sends; the stand-ins below write
// them, for these alone. No other application of the user reaches the shell core.
#ifdef _M_X64
#include "compositor_internal.h"

#include <appmodel.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace xboxone::shell::compositor {
Application applications[application_count] = {
    {console_applications[0].family, console_applications[0].id, console_applications[0].label, 0x00010000000000da, 0x7d000001},
    {console_applications[1].family, console_applications[1].id, console_applications[1].label, 0x00010000000000db, 0x7d000002},
    {console_applications[2].family, console_applications[2].id, console_applications[2].label, 0x00010000000000dc, 0x7d000003}};
const wchar_t* Application::kind() const {
    return this == &applications[guide_index] ? L"Windows.Internal.ShellExperience.ModalWindow" : L"Windows.Internal.ShellExperience.TopLevelApplication";
}

std::atomic<Application*> focus{nullptr};

Application* find_application(const wchar_t* id) {
    for (auto& application : applications) if (id && !wcscmp(id, application.id)) return &application;
    return nullptr;
}
namespace {
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

Application* in_family(const wchar_t* family) {
    for (auto& application : applications) if (!_wcsicmp(family, application.family)) return &application;
    return nullptr;
}
std::atomic<Byte*> lifecycle{nullptr}; // the lifecycle manager, known once it hears of a window
std::atomic<Application*> opening{nullptr}; // the last one that was activated
std::atomic_bool closing{false};
std::atomic_bool opened{false}; // an ordinary application, which takes the screen from a title

HANDLE own_token() {
    HANDLE token = nullptr;
    OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &token);
    return token;
}

// --- Users: the application runs as the user signed in here, but Windows does not mark its token so.
LONG NTAPI token_host(HANDLE token, Word* number) {
    wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1];
    UINT32 length = static_cast<UINT32>(std::size(family));
    static const auto family_of = reinterpret_cast<LONG(WINAPI*)(HANDLE, UINT32*, PWSTR)>(windows_export(L"kernelbase.dll", "GetPackageFamilyNameFromToken"));
    if (family_of && !family_of(token, &length, family))
        if (const auto* application = in_family(family)) { *number = application->host; return 0; }
    static const auto real = reinterpret_cast<decltype(&token_host)>(windows_export(L"ntdll.dll", "RtlQueryTokenHostIdAsUlong64"));
    static std::atomic<Word> signed_in{0};
    const LONG status = real(token, number);
    if (status >= 0 && *number) signed_in = *number;
    else if (const Word known = signed_in) { *number = known; return 0; }
    return status;
}
LONG WINAPI process_token(DWORD id, HANDLE* token) {
    static const auto real = reinterpret_cast<decltype(&process_token)>(windows_export(L"usermgrcli.dll", "UMgrOpenProcessTokenForQuery"));
    return real ? real(id, token) : E_NOTIMPL;
}
// The launch server answers packages that declare shellExperience. The original applications do, but
// their registered copies cannot: Windows keeps that capability for packages it signed. Their declaration counts here.
HRESULT WINAPI application_capabilities(LPCWSTR package, PSID** sids, DWORD* count, void* a, void* b, void* c, void* d, void* e, void* f) {
    wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1];
    UINT32 length = static_cast<UINT32>(std::size(family));
    if (package && PackageFamilyNameFromFullName(package, &length, family) == ERROR_SUCCESS && in_family(family)) {
        PSID* groups = nullptr;
        DWORD group_count = 0;
        static const auto derive = reinterpret_cast<decltype(&DeriveCapabilitySidsFromName)>(windows_export(L"kernelbase.dll", "DeriveCapabilitySidsFromName"));
        if (!derive) return E_NOTIMPL;
        if (!derive(L"shellExperience", &groups, &group_count, sids, count)) return HRESULT_FROM_WIN32(GetLastError());
        for (DWORD i = 0; i < group_count; ++i) LocalFree(groups[i]);
        LocalFree(groups);
        return S_OK; // the caller frees the list with LocalFree
    }
    static const auto real = reinterpret_cast<decltype(&application_capabilities)>(windows_export(L"capauthz.dll", "QueryApplicationCapabilities"));
    return real ? real(package, sids, count, a, b, c, d, e, f) : E_NOTIMPL;
}
LONG WINAPI user_token(Word user, HANDLE* token) {
    static const auto real = reinterpret_cast<decltype(&user_token)>(windows_export(L"usermgrcli.dll", "UMgrQueryUserToken"));
    const LONG status = real ? real(user, token) : E_NOTIMPL;
    if (status >= 0) return status;
    *token = own_token();
    return *token ? 0 : status;
}
HRESULT WINAPI clear_importance(DWORD* record) { *record = 0; return S_OK; } // the caller fills it in

// --- Objects that forward to one of Windows', except for the methods replaced here ------------
constexpr GUID framed_application = {0x43c44496, 0x73a7, 0x4b25, {0xb8, 0x76, 0x1d, 0xf2, 0x70, 0x8e, 0x3e, 0x45}};
constexpr int proxy_slots = 48;
struct Proxy { void** table; long references; IUnknown* real; const Application* about; Proxy *window, *application; }; // lives as long as the process
Proxy* make_proxy(IUnknown* real, const Application* about = nullptr);

HRESULT STDMETHODCALLTYPE proxy_query(Proxy* self, REFIID iid, void** out) {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(IAgileObject)) {
        InterlockedIncrement(&self->references);
        *out = self;
        return S_OK;
    }
    *out = nullptr;
    // This interface says that Windows' own frame shows the window; the lifecycle manager skips such windows.
    if (iid == framed_application) return E_NOINTERFACE;
    if (self->real && SUCCEEDED(self->real->QueryInterface(iid, out))) return S_OK;
    if (iid.Data1 != 0x2be44690) return E_NOINTERFACE; // the application's mode, which only a console offers
    static Proxy* const mode = make_proxy(nullptr);
    InterlockedIncrement(&mode->references);
    *out = mode;
    return S_OK;
}
ULONG STDMETHODCALLTYPE proxy_add(Proxy* self) { return InterlockedIncrement(&self->references); }
ULONG STDMETHODCALLTYPE proxy_release(Proxy* self) { return InterlockedDecrement(&self->references); }
template <int Slot> HRESULT STDMETHODCALLTYPE proxy_forward(Proxy* self, Word a, Word b, Word c, Word d) {
    return self->real ? invoke(self->real, Slot, a, b, c, d) : E_NOTIMPL;
}
template <int... Slot> void fill_proxy(void** table, std::integer_sequence<int, Slot...>) { ((table[Slot] = address(proxy_forward<Slot>)), ...); }
Proxy* make_proxy(IUnknown* real, const Application* about) {
    auto** table = new void*[proxy_slots];
    fill_proxy(table, std::make_integer_sequence<int, proxy_slots>{});
    table[0] = address(proxy_query); table[1] = address(proxy_add); table[2] = address(proxy_release);
    if (real) real->AddRef();
    return new Proxy{table, 1, real, about, nullptr, nullptr};
}

// --- "The application is being activated": a console says it before the window exists ------------
void* activating_original;
using Notify = Word (*)(Byte* manager, void** sender, void** arguments, Word);

HRESULT STDMETHODCALLTYPE accept(Proxy*) { return S_OK; } // view placement, view mode and marks: only stored on a console
HRESULT STDMETHODCALLTYPE get_number(Proxy* self, Word* out) { *out = self->about->activation; return S_OK; }
HRESULT STDMETHODCALLTYPE get_application(Proxy* self, HSTRING* out) { return WindowsCreateString(self->about->id, static_cast<UINT32>(wcslen(self->about->id)), out); }
HRESULT STDMETHODCALLTYPE get_no_flags(Proxy*, DWORD* out) { *out = 0; return S_OK; }
HRESULT STDMETHODCALLTYPE get_identifier(Proxy*, GUID* out) { return CoCreateGuid(out); }
HRESULT STDMETHODCALLTYPE get_properties(Proxy*, IInspectable** out) { return RoActivateInstance(HStringReference(L"Windows.Foundation.Collections.ValueSet").Get(), out); }
HRESULT STDMETHODCALLTYPE get_contract(Proxy*, HSTRING* out) { constexpr wchar_t launch[] = L"Windows.Launch"; return WindowsCreateString(launch, static_cast<UINT32>(std::size(launch) - 1), out); }
HRESULT STDMETHODCALLTYPE get_host(Proxy* self, Word* out) { *out = self->about->host; return S_OK; }
HRESULT STDMETHODCALLTYPE get_user(Proxy*, Word* out) {
    static const auto query = reinterpret_cast<LONG(WINAPI*)(HANDLE, Word*)>(windows_export(L"usermgrcli.dll", "UMgrQueryUserContext"));
    *out = 0;
    if (const HANDLE token = own_token()) {
        if (query) query(token, out);
        CloseHandle(token);
    }
    return S_OK;
}
void announce_activating(Application& application) {
    Byte* const manager = lifecycle;
    opening = &application;
    if (!manager || !activating_original) return;
    auto* notice = make_proxy(nullptr, &application);
    const std::pair<int, void*> members[] = {{6, address(get_number)}, {7, address(get_application)}, {9, address(get_no_flags)}, {10, address(get_identifier)},
        {11, address(get_properties)}, {12, address(get_contract)}, {13, address(get_host)}, {14, address(get_no_flags)}, {16, address(get_user)},
        {17, address(accept)}, {18, address(accept)}, {19, address(accept)}};
    for (const auto& [slot, function] : members) notice->table[slot] = function;
    void *sender = nullptr, *arguments = notice;
    reinterpret_cast<Notify>(activating_original)(manager, &sender, &arguments, 0);
}

// --- "A window was added" --------------------------------------------------------------------
void* added_original;
HRESULT STDMETHODCALLTYPE get_window(Proxy* self, void** out) { *out = self->window; proxy_add(self->window); return S_OK; }
HRESULT STDMETHODCALLTYPE get_window_application(Proxy* self, void** out) { *out = self->application; proxy_add(self->application); return S_OK; }
// Windows leaves it empty for windows in its own frame.
HRESULT STDMETHODCALLTYPE get_kind(Proxy* self, HSTRING* out) { return WindowsCreateString(self->about->kind(), static_cast<UINT32>(wcslen(self->about->kind())), out); }
Word on_added(Byte* manager, void* sender, IUnknown** arguments, Word last) {
    const auto original = reinterpret_cast<Word (*)(Byte*, void*, void*, Word)>(added_original);
    lifecycle = manager;
    IUnknown* const notice = *arguments;
    ComPtr<IUnknown> window, application;
    Microsoft::WRL::Wrappers::HString name, kind;
    if (!notice || FAILED(invoke(notice, 6, window.GetAddressOf())) || !window || FAILED(invoke(window.Get(), 6, application.GetAddressOf())) || !application ||
        FAILED(invoke(application.Get(), 6, name.GetAddressOf())))
        return original(manager, sender, arguments, last);
    Application* const known = find_application(name.GetRawBuffer(nullptr));
    if (!known) return original(manager, sender, arguments, last);
    DWORD id = 0;
    invoke(window.Get(), 14, &id);
    known->process = id;
    invoke(window.Get(), 9, kind.GetAddressOf());
    log("Windows announces %s, process %lu", known->label, id);
    auto* announcement = make_proxy(notice);
    auto* const shown = announcement->window = make_proxy(window.Get(), known);
    shown->application = make_proxy(application.Get());
    announcement->table[6] = address(get_window);
    shown->table[6] = address(get_window_application);
    if (!kind.Get()) shown->table[9] = address(get_kind);
    void* replaced = announcement;
    return original(manager, sender, &replaced, last);
}

// --- "Activate this window" --------------------------------------------------------------------
// A console noted the activation in the manager's table when it was "being activated". For the
// window of these applications the note is written here, with the number of the real request. The shell core
// ignores the first request, which it takes for the one that showed the application.
constexpr std::size_t hold_context = 0x1c160, insert_activation = 0x1e608;
constexpr GUID activation_arguments = {0x30240936, 0x5df4, 0x51d0, {0xb3, 0x5f, 0xc8, 0x6b, 0x5b, 0x7a, 0xaf, 0x22}};
constexpr GUID window_arguments = {0x754cf58a, 0x00db, 0x5c0c, {0x9a, 0x7b, 0x35, 0x3c, 0x82, 0xb5, 0x97, 0x7c}};
void* asked_original;

} // namespace
Application* window_owner(HWND window) {
    DWORD id = 0;
    GetWindowThreadProcessId(window, &id);
    const HANDLE owner = id ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id) : nullptr;
    if (!owner) return nullptr;
    wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1];
    UINT32 length = static_cast<UINT32>(std::size(family));
    Application* const match = GetPackageFamilyName(owner, &length, family) ? nullptr : in_family(family);
    CloseHandle(owner);
    return match;
}
namespace {
HWND window_of(DWORD id) { return reinterpret_cast<HWND>(static_cast<Word>(id)); }

Word on_asked(Byte* manager, Word sender, IUnknown** arguments, Word last) {
    const auto original = reinterpret_cast<Word (*)(Byte*, Word, IUnknown**, Word)>(asked_original);
    Word number = 0;
    DWORD window = 0;
    ComPtr<IUnknown> part;
    if (*arguments && SUCCEEDED((*arguments)->QueryInterface(activation_arguments, reinterpret_cast<void**>(part.GetAddressOf())))) invoke(part.Get(), 8, &number);
    if (*arguments && SUCCEEDED((*arguments)->QueryInterface(window_arguments, reinterpret_cast<void**>(part.ReleaseAndGetAddressOf())))) invoke(part.Get(), 6, &window);
    Byte* context = nullptr;
    auto** const end = *reinterpret_cast<Byte***>(manager + 0x108);
    for (auto** at = *reinterpret_cast<Byte***>(manager + 0x100); window && at && at < end; ++at)
        if (*reinterpret_cast<DWORD*>(*at + 0x1c) == window) context = *at;
    if (!context || !window_owner(window_of(window))) return original(manager, sender, arguments, last);
    Byte* const base = library(Library::lifecycle);
    const auto note = [&] {
        struct { Word key; void* arguments; Byte* context; Word user, active, reserved; } entry{number, nullptr, context, *reinterpret_cast<Word*>(context + 0x30), 1, 0};
        Word result[2]{};
        reinterpret_cast<void (*)(Byte*)>(base + hold_context)(context); // the table releases it
        reinterpret_cast<Word (*)(Byte*, Word*, void*)>(base + insert_activation)(manager + 0x118, result, &entry);
    };
    note();
    original(manager, sender, arguments, last);
    note();
    return original(manager, sender, arguments, last);
}

// --- Shell core ----------------------------------------------------------------------------------
void* context_original;
HRESULT on_context(Byte* core, Word argument, DWORD id) { // a lifecycle context appeared
    ComPtr<IUnknown> context;
    DWORD window = 0;
    if (SUCCEEDED(invoke(*reinterpret_cast<IUnknown**>(core + 0x390), 13, id, context.GetAddressOf())) && context) invoke(context.Get(), 7, &window);
    if (!window_owner(window_of(window)) && (window || !opening)) return S_OK;
    return reinterpret_cast<decltype(&on_context)>(context_original)(core, argument, id);
}

// A console's window manager tells the shell core when a window has drawn its first picture. An application's
// view hears it from its owner; the Guide's, a "shell experience", listens to the window itself.
constexpr std::size_t window_has_drawn = 0x124c10, experience_has_drawn = 0x7b6b0, window_interface = 0x1eeaa0;
constexpr GUID drawn_interface = {0x7357c375, 0x0d63, 0x4d6c, {0xa2, 0x2a, 0xd2, 0xd4, 0xfc, 0x1c, 0x01, 0x2e}};
struct Drawing { ComPtr<IUnknown> window; Application* application; };
HRESULT STDMETHODCALLTYPE get_yes(Proxy*, boolean* out) { *out = true; return S_OK; }
constexpr std::size_t view_window = 0x208, window_source = 0x20;
HRESULT tell_drawn(const Application& application) {
    Byte *const view = application.view, *const core = library(Library::core_shell);
    if (&application != &applications[guide_index])
        return reinterpret_cast<HRESULT (*)(Byte*, Word, Word)>(core + window_has_drawn)(view, *reinterpret_cast<Word*>(view + view_window), 1);
    ComPtr<IUnknown> window;
    const HRESULT hr = (*reinterpret_cast<IUnknown**>(view + 0x168))->QueryInterface(*reinterpret_cast<GUID*>(core + window_interface), reinterpret_cast<void**>(window.GetAddressOf()));
    if (FAILED(hr)) return hr;
    static Proxy* const drawn = make_proxy(nullptr);
    drawn->table[6] = address(get_yes);
    return reinterpret_cast<HRESULT (*)(Byte*, IUnknown*, Proxy*)>(core + experience_has_drawn)(view, window.Get(), drawn);
}
// `source` is the shell core's record of a window, which keeps the number of the application's host.
constexpr std::size_t source_host = 0xa0;
Application* source_owner(const Byte* source) {
    for (auto& application : applications) if (source && *reinterpret_cast<const Word*>(source + source_host) == application.host) return &application;
    return nullptr;
}
// The views of ordinary applications, in the order the compositor makes them. A view knows its window only later,
// so its owner is found when it is needed. An application that was opened again has a new view: the last one counts.
std::mutex views_guard;
std::vector<Byte*> views;
Application* view_owner(const Byte* view) {
    __try {
        const Byte* const window = *reinterpret_cast<Byte* const*>(view + view_window);
        return window ? source_owner(*reinterpret_cast<Byte* const*>(window + window_source)) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; } // a view that is gone
}
bool find_view(Application& application) {
    if (&application == &applications[guide_index]) return application.view != nullptr;
    const std::lock_guard lock(views_guard);
    for (Byte* const view : views) if (view_owner(view) == &application) application.view = view;
    return application.view != nullptr;
}
DWORD WINAPI report_drawn(void* parameter) {
    const std::unique_ptr<Drawing> drawing(static_cast<Drawing*>(parameter));
    auto& [window, application] = *drawing;
    RoInitialize(RO_INIT_MULTITHREADED);
    for (int i = 0; i < 600; ++i, Sleep(100)) {
        boolean drawn = false;
        if (FAILED(invoke(window.Get(), 9, &drawn)) || !drawn || application->activating || !find_view(*application)) continue;
        Sleep(700); // the shell core drops the notice while it still opens the view
        log("%s has drawn: 0x%08lx", application->label, tell_drawn(*application));
        return 0;
    }
    log("%s did not draw", application->label);
    return 0;
}
void await_drawing(Byte* source) {
    static std::mutex guard;
    static std::map<Byte*, Word> known; // with the host: the shell core may use the place of an old record again
    Application* const application = source_owner(source);
    ComPtr<IUnknown> window;
    const std::lock_guard lock(guard);
    if (!application || known[source] == application->host || FAILED(reinterpret_cast<IUnknown*>(source)->QueryInterface(drawn_interface, reinterpret_cast<void**>(window.GetAddressOf())))) return;
    known[source] = application->host;
    CloseHandle(CreateThread(nullptr, 0, report_drawn, new Drawing{window, application}, 0, nullptr));
}
void* drawn_original;
Word on_drawn_question(Byte* window) {
    const Word answer = reinterpret_cast<decltype(&on_drawn_question)>(drawn_original)(window);
    await_drawing(*reinterpret_cast<Byte**>(window + 0x20));
    return answer;
}

// --- Compositor ----------------------------------------------------------------------------------
void *wrap_original, *created_original;
Word on_wrap(Byte* wrapper, Word a, Word b, Word c, Word d, Word e, Word f, Word g, Word h, Word i) { // a wrapper for an application's view is made
    const Word result = reinterpret_cast<decltype(&on_wrap)>(wrap_original)(wrapper, a, b, c, d, e, f, g, h, i);
    Byte* const view = result ? nullptr : *reinterpret_cast<Byte**>(wrapper + 0x58);
    const std::lock_guard lock(views_guard);
    std::erase(views, view);
    if (view) views.push_back(view);
    return result;
}
void* focus_original;
HRESULT on_focus(Byte* manager, HSTRING id, HSTRING package, int reason, DWORD view_id, Byte flag) {
    if (Application* const application = find_application(WindowsGetStringRawBuffer(id, nullptr)); focus.exchange(application) != application && application) {
        log("%s has the focus", application->label);
        tell_focus(*application);
    }
    return reinterpret_cast<decltype(&on_focus)>(focus_original)(manager, id, package, reason, view_id, flag);
}
Word on_guide_created(Byte* manager, Byte* created, Word c, Word d) {
    Byte* const view = created - 0x10;
    const Word result = reinterpret_cast<decltype(&on_guide_created)>(created_original)(manager, created, c, d);
    applications[guide_index].view = view;
    await_drawing(*reinterpret_cast<Byte**>(view + 0x168));
    return result;
}

// --- Activation service ----------------------------------------------------------------------------
struct Activation { void** table; long references; IUnknown* real; };
HRESULT STDMETHODCALLTYPE activation_query(Activation* self, REFIID iid, void** out) {
    if (iid != __uuidof(IUnknown) && iid.Data1 != 0x8690F4AC) return self->real->QueryInterface(iid, out);
    InterlockedIncrement(&self->references);
    *out = self;
    return S_OK;
}
ULONG STDMETHODCALLTYPE activation_add(Activation* self) { return InterlockedIncrement(&self->references); }
ULONG STDMETHODCALLTYPE activation_release(Activation* self) { return InterlockedDecrement(&self->references); }

// The members take the application's name as an HSTRING or as plain text, among other arguments.
bool names(Word argument, const wchar_t* id) {
    if (argument < 0x10000) return false;
    __try {
        const std::size_t length = wcslen(id);
        const auto* header = reinterpret_cast<const DWORD*>(argument); // HSTRING: flags, length, padding, text
        const auto* text = header[0] < 16 && header[1] == length ? *reinterpret_cast<const wchar_t* const*>(argument + 16) : reinterpret_cast<const wchar_t*>(argument);
        return !wcsncmp(text, id, length + 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
Application* named(std::initializer_list<Word> arguments) {
    for (const Word argument : arguments) for (auto& application : applications) if (names(argument, application.id)) return &application;
    return nullptr;
}
constexpr int launch_slot = 3, protocol_slot = 5;
bool opens(int slot) { return slot == launch_slot || slot == protocol_slot; }
template <int Slot> HRESULT STDMETHODCALLTYPE activate(Activation* self, Word a, Word b, Word c, Word d, Word e, Word f, Word g, Word h, Word i) {
    Application* const application = named({a, b, c});
    if (!opens(Slot) || !application) {
        log("refused: activation of another application (member %d)", Slot);
        return E_ACCESSDENIED;
    }
    if (closing) return E_ABORT;
    // Windows gives no frame, and so no picture, to an application that was only loaded ahead of time. The
    // compositor loads the Guide that way and shows it later without asking again. It also asks for a modal window
    // for it, which Windows leaves without a frame as well.
    constexpr DWORD ahead_of_time = 0x2200000;
    struct Options { DWORD flags, others[2]; } options = *reinterpret_cast<const Options*>(e);
    options.flags &= ~ahead_of_time;
    e = reinterpret_cast<Word>(&options);
    if (application == &applications[guide_index]) d = 0;
    if (application > &applications[guide_index]) opened = true;
    application->activating = true;
    announce_activating(*application);
    // The prepared packages do not declare the console's own protocols, so a plain launch opens them.
    constexpr Word keep = Slot == launch_slot ? ~Word{0} : 0;
    const HRESULT hr = invoke(self->real, launch_slot, a, b, c & keep, d, e, f, g, h, i);
    application->activating = false;
    log("Windows opens %s: 0x%08lx", application->label, hr);
    return hr;
}

} // namespace

HRESULT activation_service(REFCLSID id, REFIID iid, void** out) {
    static void* table[] = {address(activation_query), address(activation_add), address(activation_release), address(activate<3>), address(activate<4>),
                            address(activate<5>), address(activate<6>), address(activate<7>), address(activate<8>), address(activate<9>), address(activate<10>)};
    IUnknown* real = nullptr;
    const HRESULT hr = CoCreateInstance(id, nullptr, CLSCTX_LOCAL_SERVER, iid, reinterpret_cast<void**>(&real));
    if (FAILED(hr)) { log("Windows' activation service: 0x%08lx", hr); return hr; }
    *out = new Activation{table, 1, real};
    return S_OK;
}
void close() { closing = true; }
void renew(Application& application) { // its process ended; the shell core still knows the old window by its number
    application.host += application_count;
    application.activation += application_count;
    application.view = nullptr;
}
bool take_opened() { return opened.exchange(false); }
DWORD process(std::size_t application) { return applications[application].process; }

std::span<const Binding> application_bindings() {
    static const Binding table[] = {
        {"RtlQueryTokenHostIdAsUlong64", address(token_host)}, {"UMgrOpenProcessTokenForQuery", address(process_token)},
        {"QueryApplicationCapabilities", address(application_capabilities)},
        {"UMgrQueryUserToken", address(user_token)}, {"RmActivityImportanceInitialize", address(clear_importance)}};
    return table;
}
void adjust_application(Library which, Byte* base) {
    if (which == Library::chrome) focus_original = detour(base + 0x4b008, 15, address(on_focus));
    if (which == Library::chrome) created_original = detour(base + 0x572c8, 16, address(on_guide_created));
    if (which == Library::chrome) wrap_original = detour(base + 0x42134, 15, address(on_wrap));
    else if (which == Library::core_shell) {
        drawn_original = detour(base + 0x113848, 14, address(on_drawn_question));
        context_original = detour(base + 0x1700d0, 18, address(on_context));
    } else if (which == Library::lifecycle) {
        added_original = detour(base + 0x157f0, 14, address(on_added));
        asked_original = detour(base + 0x14e90, 14, address(on_asked));
        activating_original = base + 0x16d20;
    }
}
} // namespace xboxone::shell::compositor
#endif
