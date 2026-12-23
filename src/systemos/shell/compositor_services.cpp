// SPDX-License-Identifier: BSD-3-Clause
// The console services around the compositor. On a console several system processes host them; here
// the original libraries run in this process and find each other here. Stand-ins are named as such.
#ifdef _M_X64
#include "compositor_internal.h"
#include "console_state.h"

#include <activation.h>
#include <appmodel.h>
#include <roapi.h>
#include <winstring.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <intrin.h>

namespace xboxone::shell::compositor {
namespace {
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;
using GetFactory = HRESULT(WINAPI*)(HSTRING, IActivationFactory**);

std::mutex guard; // the small tables below
const wchar_t* raw(HSTRING text) { return WindowsGetStringRawBuffer(text, nullptr); }

// --- Files and devices: read only -------------------------------------------------------
std::set<HANDLE> hypervisor; // stand-in for \\.\XVmCtrl: requests succeed with an empty answer

// \\.\XboxGIP_Admin, where the console's controller driver reports the Xbox button. The compositor's own
// NexusHandler keeps 32 requests waiting there and decides what a short, long or double press does.
// Here the answers come from xbox_button().
constexpr DWORD next_button_event = 0x40001D90;
#pragma pack(push, 1)
struct ButtonEvent { Byte down; Word controller, unused; };
#pragma pack(pop)
static_assert(sizeof(ButtonEvent) == 17);
struct ButtonRequest { ButtonEvent* out; OVERLAPPED* state; };
std::map<HANDLE, std::deque<ButtonRequest>> controllers; // each opening of the device, its oldest request first

HANDLE WINAPI create_file(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security, DWORD mode, DWORD flags, HANDLE like) {
    if (!_wcsicmp(name, L"\\\\.\\XVmCtrl")) {
        const HANDLE device = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const std::lock_guard lock(guard);
        hypervisor.insert(device);
        return device;
    }
    if (!_wcsicmp(name, L"\\\\.\\XboxGIP_Admin") && (flags & FILE_FLAG_OVERLAPPED)) {
        const std::lock_guard lock(guard);
        const HANDLE device = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        controllers[device];
        return device;
    }
    if ((access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | DELETE)) || mode != OPEN_EXISTING) {
        log("refused: writing to %ls", name);
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    return CreateFileW(name, access, share, security, mode, flags, like);
}
BOOL WINAPI device_control(HANDLE device, DWORD code, LPVOID, DWORD, LPVOID out, DWORD size, LPDWORD returned, LPOVERLAPPED state) {
    {
        const std::lock_guard lock(guard);
        const auto controller = controllers.find(device);
        if (controller != controllers.end() && code == next_button_event && state && size >= sizeof(ButtonEvent)) {
            state->Internal = STATUS_PENDING;
            controller->second.push_back({static_cast<ButtonEvent*>(out), state});
            SetLastError(ERROR_IO_PENDING);
            return FALSE;
        }
        if (!hypervisor.contains(device)) {
            static std::set<DWORD> reported;
            if (reported.insert(code).second) log("refused: device request 0x%lx", code);
            SetLastError(ERROR_NOT_SUPPORTED);
            return FALSE;
        }
    }
    if (out) memset(out, 0, size);
    if (returned) *returned = size;
    return TRUE;
}
BOOL WINAPI system_parameters(UINT action, UINT value, PVOID data, UINT notify) { // SPI_GET* are even
    return notify || (action & 1) ? FALSE : SystemParametersInfoW(action, value, data, 0);
}
BOOL WINAPI terminate_process(HANDLE process, UINT code) {
    log("the compositor ends process %lu with 0x%x", GetProcessId(process), code);
    if (GetProcessId(process) == GetCurrentProcessId()) return TerminateProcess(process, code);
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}
BOOL WINAPI register_shell_hook(HWND) { return TRUE; } // the user's shell keeps this role

// --- Registry ---------------------------------------------------------------------------
// The console lists its composers in its registry, which the image does not include. The list and
// the compositor's own settings live in a private hive file that only this process loads.
constexpr wchar_t composers[] = L"Software\\Microsoft\\CoreShell\\Composer", sizing[] = L"Software\\Microsoft\\Phone\\ShellUI\\WindowSizing";
std::set<HKEY> own_keys;

HKEY hive() {
    static const HKEY key = [] {
        HKEY root = nullptr, list = nullptr;
        if (const LSTATUS status = RegLoadAppKeyW((folder / L"composer.hiv").c_str(), &root, KEY_ALL_ACCESS, 0, 0)) { log("no private registry: Win32 %ld", status); return root; }
        if (RegCreateKeyExW(root, composers, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &list, nullptr)) return root;
        const auto text = [&](const wchar_t* key_name, const wchar_t* name, const wchar_t* value) {
            RegSetKeyValueW(list, key_name, name, REG_SZ, value, static_cast<DWORD>((wcslen(value) + 1) * sizeof *value));
        };
        text(nullptr, L"DefaultClassId", L"XboxUI"); // the names are ours; the value must be a composer without its own host
        text(L"XboxUI", L"", L"XboxUI");
        text(L"XboxUI", L"ActivationType", L"NonHosted");
        RegCloseKey(list);
        return root;
    }();
    return key;
}
bool starts(LPCWSTR text, const wchar_t* prefix) { return text && !_wcsnicmp(text, prefix, wcslen(prefix)); }
bool own(HKEY key) { const std::lock_guard lock(guard); return own_keys.contains(key); }

LSTATUS WINAPI open_key(HKEY key, LPCWSTR name, DWORD options, REGSAM access, PHKEY out) {
    if (const auto shared = console_state::registry_key(key, name); !shared.empty()) {
        const LSTATUS status = RegOpenKeyExW(console_registry(), shared.c_str(), options, access, out);
        if (!status) { const std::lock_guard lock(guard); own_keys.insert(*out); }
        return status;
    }
    return RegOpenKeyExW(key == HKEY_LOCAL_MACHINE && starts(name, composers) ? hive() : key, name, options, access, out);
}
LSTATUS WINAPI create_key(HKEY key, LPCWSTR name, DWORD, LPWSTR, DWORD, REGSAM, LPSECURITY_ATTRIBUTES, PHKEY out, LPDWORD disposition) {
    const auto shared = console_state::registry_key(key, name);
    const HKEY root = !shared.empty() ? console_registry() : own(key) ? key : key == HKEY_CURRENT_USER && starts(name, sizing) ? hive() : nullptr;
    if (!root) { log("refused: registry key %ls", name ? name : L""); return ERROR_ACCESS_DENIED; }
    const LSTATUS status = RegCreateKeyExW(root, shared.empty() ? name : shared.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, out, disposition);
    if (!status) { const std::lock_guard lock(guard); own_keys.insert(*out); }
    return status;
}
LSTATUS WINAPI set_value(HKEY key, LPCWSTR name, DWORD, DWORD type, const BYTE* data, DWORD size) {
    return own(key) ? RegSetValueExW(key, name, 0, type, data, size) : ERROR_ACCESS_DENIED;
}
LSTATUS WINAPI get_value(HKEY key, LPCWSTR name, LPCWSTR value, DWORD flags, LPDWORD type, PVOID data, LPDWORD size) {
    // Console settings, inferred from the code that reads them: this device is an Xbox, its interface
    // is on, and the view service runs as a component of this host.
    const bool on = (name && wcsstr(name, L"XConfig\\ReenableUXDefaults")) ||
                    (value && (!wcscmp(value, L"IDKOnXbox") || !wcscmp(value, L"RunAsServiceHostComponent")));
    if (!on || !data || !size || *size < sizeof(DWORD)) {
        const auto shared = console_state::registry_key(key, name);
        return shared.empty() ? RegGetValueW(key, name, value, flags, type, data, size) : RegGetValueW(console_registry(), shared.c_str(), value, flags, type, data, size);
    }
    *static_cast<DWORD*>(data) = 1;
    *size = sizeof(DWORD);
    if (type) *type = REG_DWORD;
    return ERROR_SUCCESS;
}
void WINAPI device_family(Word* version, ULONG* family, ULONG* form) {
    if (version) *version = 0x000A000055F00B10; // 10.0.22000.2832
    if (family) *family = 5;                   // Xbox
    if (form) *form = 0x13;                    // Xbox One
}

// --- State notices ----------------------------------------------------------------------
// Windows' own notices are subscribed, read only. Those only a console has never fire here, except
// the boot stage, which is told to its subscribers by announce_boot_complete.
constexpr Word boot_stage = 0x19890c35a3bd1875;
using Notice = LONG(NTAPI*)(Word name, DWORD stamp, void* type, void* context, const void* data, DWORD size);
std::vector<std::pair<Notice, void*>> boot_watchers;
char missing_notice;

LONG NTAPI subscribe(void** out, Word name, DWORD stamp, Notice callback, void* context, void* type, DWORD size, DWORD flags) {
    if (name == boot_stage) { const std::lock_guard lock(guard); boot_watchers.push_back({callback, context}); }
    static const auto real = reinterpret_cast<decltype(&subscribe)>(windows_export(L"ntdll.dll", "RtlSubscribeWnfStateChangeNotification"));
    if (const LONG status = real(out, name, stamp, callback, context, type, size, flags); status >= 0) return status;
    *out = &missing_notice;
    return 0;
}
LONG NTAPI unsubscribe(void* subscription) {
    static const auto real = reinterpret_cast<LONG(NTAPI*)(void*)>(windows_export(L"ntdll.dll", "RtlUnsubscribeWnfNotificationWaitForCompletion"));
    return subscription == &missing_notice ? 0 : real(subscription);
}
// Stand-ins: accepted, but suspend and resume notices of the console never arrive.
char power_client, lifetime_server, lifetime_activity;
LONG WINAPI register_power(Word, void*, void*, void** out) { if (out) *out = &power_client; return 0; }
LONG WINAPI accept_power(Word, Word, Word) { return 0; }
HRESULT WINAPI connect_lifetime(void*, void** out) { *out = &lifetime_server; return S_OK; }
HRESULT WINAPI create_lifetime(void*, void*, void*, void*, void** out) { *out = &lifetime_activity; return S_OK; }
void WINAPI fail_fast(PEXCEPTION_RECORD record, PCONTEXT context, DWORD flags) {
    log("the compositor stops itself: 0x%08lx 0x%08llx", record ? record->ExceptionCode : 0,
        record && record->NumberParameters > 1 ? static_cast<Word>(record->ExceptionInformation[1]) : 0);
    RaiseFailFastException(record, context, flags);
}

// --- Objects that accept every call -----------------------------------------------------
struct Accepting { void** table; long references; };
constexpr int accepting_slots = 80;
HRESULT STDMETHODCALLTYPE accept_query(Accepting* self, REFIID, void** out) { InterlockedIncrement(&self->references); *out = self; return S_OK; }
ULONG STDMETHODCALLTYPE accept_add(Accepting* self) { return InterlockedIncrement(&self->references); }
ULONG STDMETHODCALLTYPE accept_release(Accepting* self) { return InterlockedDecrement(&self->references); } // lives as long as the process
HRESULT STDMETHODCALLTYPE accept_call(Accepting*) { return S_OK; }
void** accepting_table() {
    static void* table[accepting_slots];
    static std::once_flag once;
    std::call_once(once, [] {
        std::fill(std::begin(table), std::end(table), address(accept_call));
        table[0] = address(accept_query); table[1] = address(accept_add); table[2] = address(accept_release);
    });
    return table;
}
void* accepting() { return new Accepting{accepting_table(), 1}; }
HRESULT STDMETHODCALLTYPE get_focus_manager(Accepting*, Word, void** out) { *out = accepting(); return S_OK; }
HRESULT STDMETHODCALLTYPE create_hot_keys(Accepting*, Word, Word, void** out) { *out = accepting(); return S_OK; }
// Stand-in for the console's package state library, which needs the console's own package database: the full
// name of an application's package, from the packages registered for this user.
HRESULT STDMETHODCALLTYPE package_name(Accepting*, HSTRING id, HSTRING* out) {
    wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1], relative[PACKAGE_RELATIVE_APPLICATION_ID_MAX_LENGTH + 1];
    UINT32 family_size = static_cast<UINT32>(std::size(family)), relative_size = static_cast<UINT32>(std::size(relative));
    LONG error = ParseApplicationUserModelId(raw(id), &family_size, family, &relative_size, relative);
    if (error) return HRESULT_FROM_WIN32(error);
    PWSTR names[4];
    wchar_t text[4 * (PACKAGE_FULL_NAME_MAX_LENGTH + 1)];
    UINT32 count = static_cast<UINT32>(std::size(names)), size = static_cast<UINT32>(std::size(text));
    error = GetPackagesByPackageFamily(family, &count, names, &size, text);
    if (error || !count) return HRESULT_FROM_WIN32(error ? error : ERROR_NOT_FOUND);
    return WindowsCreateString(names[0], static_cast<UINT32>(wcslen(names[0])), out);
}
void* accepting_factory(void* create, int slot = 6) { // its one own method creates the accepting object
    auto** table = new void*[accepting_slots];
    std::copy_n(accepting_table(), accepting_slots, table);
    table[slot] = create;
    return new Accepting{table, 1};
}

// --- Windows Runtime classes ------------------------------------------------------------
GetFactory provider = nullptr;
using SetFocused = void(WINAPI*)(const wchar_t* id);
SetFocused tell_provider = nullptr;
std::map<std::wstring, PFNGETACTIVATIONFACTORY> served; // registered by the compositor itself

bool public_class(const wchar_t* name) { // Windows' own implementation is right for these
    if (!starts(name, L"Windows.")) return false;
    for (const auto* part : {L"Windows.Xbox", L"Windows.Internal", L"Windows.UI.Internal", L"Windows.System.Internal", L".Private.",
                             L"Windows.Media.Import", L"Windows.UI.Notifications", L"Windows.System.User"})
        if (wcsstr(name, part)) return false;
    return true;
}
PFNGETACTIVATIONFACTORY own_class(HSTRING name) {
    const std::lock_guard lock(guard);
    const auto found = served.find(raw(name));
    return found != served.end() ? found->second : nullptr;
}
HRESULT console_factory(HSTRING name, IActivationFactory** out) {
    if (const auto create = own_class(name)) return create(name, out);
    const auto from = [&](Library which) {
        const auto get = reinterpret_cast<GetFactory>(exported(which, "DllGetActivationFactory"));
        return get && SUCCEEDED(get(name, out));
    };
    if (!public_class(raw(name)) && from(Library::core_shell)) return S_OK;
    struct Owner { const wchar_t* prefix; Library library; };
    static constexpr Owner owners[] = {
        {L"Windows.Internal.Shell.UwpWindow", Library::lifecycle}, {L"Windows.Internal.ApplicationModel.Window", Library::window_service},
        {L"Windows.Internal.ApplicationModel.Window", Library::window_api}, {L"Windows.ApplicationModel.Activation.Private", Library::activation},
        {L"Windows.Internal.ComposableShell.", Library::core_api}};
    for (const auto& owner : owners) if (starts(raw(name), owner.prefix) && from(owner.library)) return S_OK;
    return provider(name, out);
}

// Windows created the dashboard's window, so the console's window service does not know it. Such
// windows are looked up in Windows' own service.
constexpr wchar_t window_class[] = L"Windows.Internal.ApplicationModel.WindowManagement.Window";
constexpr int find_window_slot = 10;
using FindWindowById = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, void**);
FindWindowById find_in_console;
GUID find_interface;
HRESULT STDMETHODCALLTYPE find_window(void* self, DWORD id, void** out) {
    const HRESULT hr = find_in_console(self, id, out);
    if (SUCCEEDED(hr)) return hr;
    static IUnknown* const windows = [] {
        IUnknown* factory = nullptr;
        if (const HRESULT found = RoGetActivationFactory(HStringReference(window_class).Get(), find_interface, reinterpret_cast<void**>(&factory)); FAILED(found))
            log("Windows' window service: 0x%08lx", found);
        return factory;
    }();
    return windows ? invoke(windows, find_window_slot, id, out) : hr;
}

HRESULT WINAPI get_factory(HSTRING name, REFIID iid, void** out) {
    const auto* text = raw(name);
    *out = nullptr;
    // Stand-ins: the user's Windows keeps deciding about focus and hot keys.
    if (!wcscmp(text, L"Windows.UI.Internal.Input.ForegroundManager")) { *out = accepting_factory(address(get_focus_manager)); return S_OK; }
    if (!wcscmp(text, L"Windows.UI.Internal.Text.HotKeyClient")) { *out = accepting_factory(address(create_hot_keys)); return S_OK; }
    if (!wcscmp(text, L"Windows.Xbox.ApplicationModel.State.Internal.StateHelperCache")) { *out = accepting_factory(address(package_name), 7); return S_OK; }
    if (!wcscmp(text, window_class) && called_from(_ReturnAddress(), Library::core_shell, 0x17a50e) && SUCCEEDED(RoGetActivationFactory(name, iid, out))) return S_OK;
    ComPtr<IActivationFactory> factory;
    HRESULT hr = REGDB_E_CLASSNOTREG;
    if (SUCCEEDED(console_factory(name, &factory))) hr = factory->QueryInterface(iid, out);
    else if (public_class(text)) hr = RoGetActivationFactory(name, iid, out);
    if (SUCCEEDED(hr) && iid.Data1 == 0x5e75aba7 && wcsstr(text, L"WindowInProc")) {
        const std::lock_guard lock(guard);
        void** slot = *static_cast<void***>(*out) + find_window_slot;
        if (*slot != address(find_window)) {
            find_interface = iid;
            find_in_console = reinterpret_cast<FindWindowById>(*slot);
            replace_slot(slot, address(find_window));
        }
    }
    if (SUCCEEDED(hr) && is_title_activation(name, iid) && inside(_ReturnAddress(), Library::chrome)) {
        ComPtr<IUnknown> original;
        original.Attach(static_cast<IUnknown*>(std::exchange(*out, nullptr)));
        hr = wrap_title_activation(original.Get(), out);
    }
    if (FAILED(hr)) log("class not available: %ls 0x%08lx", text, hr);
    return hr;
}
HRESULT WINAPI activate_instance(HSTRING name, IInspectable** out) {
    *out = nullptr;
    ComPtr<IActivationFactory> factory;
    if (SUCCEEDED(console_factory(name, &factory))) return factory->ActivateInstance(out);
    return public_class(raw(name)) ? RoActivateInstance(name, out) : REGDB_E_CLASSNOTREG;
}
HRESULT WINAPI register_factories(HSTRING* names, PFNGETACTIVATIONFACTORY* factories, UINT32 count, RO_REGISTRATION_COOKIE* cookie) {
    const std::lock_guard lock(guard);
    for (UINT32 i = 0; i < count; ++i) {
        served[raw(names[i])] = factories[i];
        log("publishes %ls", raw(names[i]));
    }
    if (cookie) *cookie = reinterpret_cast<RO_REGISTRATION_COOKIE>(1);
    return S_OK;
}

// --- Service host -----------------------------------------------------------------------
// The original libraries register their COM classes for other system processes. They stay in this
// process, and the finder below is the console's service broker: it asks every one of them.
constexpr GUID service_registry = {0x0f4accb1, 0xd8f9, 0x4011, {0xba, 0x37, 0x25, 0x57, 0x92, 0x5a, 0x78, 0xcf}};
constexpr GUID window_component = {0xf557fea8, 0x0f82, 0x4db5, {0x8d, 0x73, 0x88, 0x02, 0x89, 0x25, 0xf0, 0xa1}};
constexpr GUID lifecycle_component = {0xd125448d, 0x7f5f, 0x403c, {0x91, 0x95, 0x34, 0x04, 0xf9, 0x99, 0x8a, 0x9f}};
constexpr unsigned lifecycle_service = 0x8a91e569, message_service = 0xf0bf63d6;
struct Published { CLSID id; IUnknown* object; };
std::vector<Published> published;
Byte* window_object = nullptr; // the console's window service, once the shell core has created it
IUnknown* navigation_session = nullptr;

// Finds, in an object with several interfaces, the one whose table holds the method at `offset`.
void* interface_with(Library which, void* object, std::size_t offset, int& slot) {
    const auto* wanted = library(which) + offset;
    auto** words = static_cast<Byte***>(object);
    for (int i = -32; i < 48; ++i) {
        if (!inside(words[i], which)) continue;
        for (slot = 0; slot < 12; ++slot) if (words[i][slot] == wanted) return words + i;
    }
    return nullptr;
}
// Objects that outlive every caller.
struct Resident : IUnknown {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
};
struct MessageSession : Resident {
    virtual HRESULT STDMETHODCALLTYPE Find(const GUID* service, const GUID* iid, void** out) {
        return service->Data1 == message_service && navigation_session ? navigation_session->QueryInterface(*iid, out) : E_NOTIMPL;
    }
} message_session;
struct ComponentRegistrar : Resident {
    virtual HRESULT STDMETHODCALLTYPE Offer(void*, void*) { return S_OK; }
} component_registrar;

constexpr std::size_t offer_services = 0x1eac0, start_services = 0x1f580, find_window_service = 0xc8240, find_lifecycle_service = 0xf9d0;
// The console's session host finishes both stages before the shell core exists.
DWORD WINAPI run_window_service(void* done) {
    RoInitialize(RO_INIT_MULTITHREADED);
    int slot = 0;
    void* component = window_object ? interface_with(Library::window_service, window_object, offer_services, slot) : nullptr;
    HRESULT hr = component ? invoke(component, slot, static_cast<void*>(&message_session), static_cast<void*>(&component_registrar)) : E_NOINTERFACE;
    if (SUCCEEDED(hr)) hr = invoke(component, slot + 1);
    if (FAILED(hr)) log("the window service did not start: 0x%08lx", hr);
    SetEvent(done);
    return 0;
}
void start_window_service() {
    const HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CloseHandle(CreateThread(nullptr, 0, run_window_service, done, 0, nullptr));
    WaitForSingleObject(done, 15000); // left open: the thread may still signal it
}
// The builder runs the same stages again later; the service must start once.
void *offer_original, *start_original;
HRESULT offer_once(void* self, void** provider_slot, void** registrar_slot) {
    static std::atomic_flag done;
    return done.test_and_set() ? S_OK : reinterpret_cast<decltype(&offer_once)>(offer_original)(self, provider_slot, registrar_slot);
}
HRESULT start_once(void* self) {
    static std::atomic_flag done;
    return done.test_and_set() ? S_OK : reinterpret_cast<decltype(&start_once)>(start_original)(self);
}

HRESULT ask(Library which, void* object, std::size_t method, const GUID* service, const GUID* iid, void** out) {
    int slot = 0;
    void* finder = object ? interface_with(which, object, method, slot) : nullptr;
    return finder ? invoke(finder, slot, service, iid, out) : E_NOINTERFACE;
}
struct ServiceBroker : Resident {
    virtual HRESULT STDMETHODCALLTYPE Find(const GUID* service, const GUID* iid, void** out) {
        *out = nullptr;
        static std::once_flag once;
        std::call_once(once, start_window_service);
        std::vector<Published> all;
        { const std::lock_guard lock(guard); all = published; }
        for (const auto& item : all) {
            ComPtr<IClassFactory> factory;
            void* registry = nullptr;
            if (SUCCEEDED(item.object->QueryInterface(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->CreateInstance(nullptr, service_registry, &registry)) &&
                SUCCEEDED(invoke(registry, 3, service, iid, out))) return S_OK;
        }
        if (service->Data1 == lifecycle_service) {
            static IUnknown* const component = [] {
                IUnknown* created = nullptr;
                if (const HRESULT hr = class_object(Library::lifecycle, lifecycle_component, IID_PPV_ARGS(&created)); FAILED(hr)) log("window lifecycle service: 0x%08lx", hr);
                return created;
            }();
            if (SUCCEEDED(ask(Library::lifecycle, component, find_lifecycle_service, service, iid, out))) return S_OK;
        }
        return ask(Library::window_service, window_object, find_window_service, service, iid, out);
    }
} service_broker;

HRESULT WINAPI register_class(REFCLSID id, IUnknown* object, DWORD, DWORD, LPDWORD cookie) {
    object->AddRef();
    const std::lock_guard lock(guard);
    published.push_back({id, object});
    if (cookie) *cookie = static_cast<DWORD>(published.size());
    return S_OK;
}
HRESULT WINAPI revoke_class(DWORD) { return S_OK; }

HRESULT WINAPI create_instance(REFCLSID id, IUnknown*, DWORD context, REFIID iid, void** out) {
    *out = nullptr;
    if (id == CLSID_StdGlobalInterfaceTable || id.Data1 == 0x317D06E8 || id.Data1 == 0x34B) return CoCreateInstance(id, nullptr, context, iid, out); // imaging and marshaling
    if (id.Data1 == 0x0134A8B2) { *out = accepting(); return S_OK; } // stand-in: Xbox Live sign-in, which stays offline
    if (id.Data1 == 0x3480A401) { *out = &service_broker; return S_OK; }
    if (id.Data1 == 0xDC28A608) return activation_service(id, iid, out);
    if (id == window_component) {
        const HRESULT hr = class_object(Library::window_service, id, iid, out);
        if (SUCCEEDED(hr)) window_object = static_cast<Byte*>(*out);
        return hr;
    }
    if (id.Data1 == 0x5FAFD868 || id.Data1 == 0xAED5B1AA) return class_object(Library::host_builder, id, iid, out);
    IUnknown* object = nullptr;
    {
        const std::lock_guard lock(guard);
        for (const auto& item : published) if (item.id == id) object = item.object;
    }
    if (object) {
        if (const HRESULT hr = object->QueryInterface(iid, out); SUCCEEDED(hr)) return hr;
        ComPtr<IClassFactory> factory;
        const HRESULT hr = object->QueryInterface(IID_PPV_ARGS(&factory));
        return FAILED(hr) ? hr : factory->CreateInstance(nullptr, iid, out);
    }
    log("refused: COM class {%08lx-%04x-%04x}", id.Data1, id.Data2, id.Data3);
    return REGDB_E_CLASSNOTREG;
}

// --- Navigation server ------------------------------------------------------------------
// The compositor itself shares its message session with Windows' input library, which already uses
// Windows' component there; every other console library uses the console's.
HRESULT WINAPI core_ui_factory(void** out) {
    static const auto windows = reinterpret_cast<HRESULT(WINAPI*)(void**)>(windows_export(L"CoreUIComponents.dll", "CoreUIFactoryCreate"));
    static const auto original = reinterpret_cast<HRESULT(WINAPI*)(void**)>(exported(Library::core_ui, "CoreUIFactoryCreate"));
    const auto create = inside(_ReturnAddress(), Library::chrome) ? windows : original;
    return create ? create(out) : E_FAIL;
}
struct ServerEvents { std::wstring ready, stop; HANDLE ready_event, stop_event; };
DWORD WINAPI run_navigation_server(void* parameter) {
    const auto& events = *static_cast<ServerEvents*>(parameter);
    RoInitialize(RO_INIT_MULTITHREADED);
    navigation_session = create_message_session();
    const auto create_factory = reinterpret_cast<HRESULT(WINAPI*)(IUnknown**)>(exported(Library::core_ui, "CoreUIFactoryCreate"));
    const auto create_server = reinterpret_cast<HRESULT(WINAPI*)(IUnknown**)>(exported(Library::core_ui, "CoreUIServerCreate"));
    IUnknown *factory = nullptr, *server = nullptr;
    HRESULT hr = navigation_session && create_factory && create_server ? create_factory(&factory) : E_FAIL;
    if (SUCCEEDED(hr)) hr = create_server(&server);
    if (SUCCEEDED(hr)) hr = invoke(server, 3, events.ready.c_str(), events.stop.c_str()); // returns when the server ends
    log("the navigation server ended: 0x%08lx", hr);
    return static_cast<DWORD>(hr);
}

const Binding bindings[] = {
    {"CreateFileW", address(create_file)}, {"DeviceIoControl", address(device_control)}, {"SystemParametersInfoW", address(system_parameters)},
    {"TerminateProcess", address(terminate_process)}, {"RegisterShellHookWindow", address(register_shell_hook)},
    {"RegOpenKeyExW", address(open_key)}, {"RegCreateKeyExW", address(create_key)}, {"RegSetValueExW", address(set_value)},
    {"RegGetValueW", address(get_value)}, {"RtlGetDeviceFamilyInfoEnum", address(device_family)},
    {"RtlPublishWnfStateData", address(publish_state)}, {"RtlSubscribeWnfStateChangeNotification", address(subscribe)}, {"RtlUnsubscribeWnfNotificationWaitForCompletion", address(unsubscribe)},
    {"PdcNotificationClientRegister", address(register_power)}, {"PdcNotificationClientUnregister", address(accept_power)},
    {"PdcNotificationClientAcknowledge", address(accept_power)}, {"HamConnectToServer", address(connect_lifetime)},
    {"HamCreateActivityForProcess", address(create_lifetime)}, {"RaiseFailFastException", address(fail_fast)},
    {"RoGetActivationFactory", address(get_factory)}, {"RoActivateInstance", address(activate_instance)},
    {"RoRegisterActivationFactories", address(register_factories)}, {"CoCreateInstance", address(create_instance)},
    {"CoRegisterClassObject", address(register_class)}, {"CoRevokeClassObject", address(revoke_class)}, {"CoreUIFactoryCreate", address(core_ui_factory)}};
} // namespace

std::span<const Binding> service_bindings() { return bindings; }

HRESULT registered_factory(HSTRING name, IActivationFactory** out) {
    const auto create = own_class(name);
    return create ? create(name, out) : REGDB_E_CLASSNOTREG;
}

void adjust_services(Library which, Byte* base) {
    if (which == Library::window_service) {
        offer_original = detour(base + offer_services, 19, address(offer_once));
        start_original = detour(base + start_services, 15, address(start_once));
    } else if (which == Library::core_shell) {
        // The table of components the shell core starts: {flags, class id, two callbacks} each. The
        // window service, which the console's session host starts, is listed right after the broker.
        struct Component { Word flags; GUID id; Word callbacks[2]; };
        static_assert(sizeof(Component) == 40);
        constexpr int count = 28, optional_entry = 25;
        auto* table = reinterpret_cast<Component*>(base + 0x23C270);
        DWORD protection;
        VirtualProtect(table, count * sizeof *table, PAGE_READWRITE, &protection);
        memmove(table + 2, table + 1, (optional_entry - 1) * sizeof *table);
        table[1] = {0, window_component, {}};
        VirtualProtect(table, count * sizeof *table, protection, &protection);
    }
}

void answer_button(bool down, DWORD controller) {
    const std::lock_guard lock(guard);
    int told = 0;
    for (auto& [device, requests] : controllers) {
        if (requests.empty()) continue;
        const auto request = requests.front();
        requests.pop_front();
        *request.out = {static_cast<Byte>(down), controller + 1, 0}; // zero would mean no controller
        request.state->InternalHigh = sizeof(ButtonEvent);
        request.state->Internal = 0;
        SetEvent(request.state->hEvent);
        ++told;
    }
    log("Xbox button %s, %d listening", down ? "down" : "up", told);
}

bool open_provider() {
    const HMODULE module = LoadLibraryExW((folder / L"xone_shell_provider.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    provider = module ? reinterpret_cast<GetFactory>(GetProcAddress(module, "DllGetActivationFactory")) : nullptr;
    tell_provider = module ? reinterpret_cast<SetFocused>(GetProcAddress(module, "SetFocusedApplication")) : nullptr;
    return provider && tell_provider;
}
void tell_focus(const Application& application) { if (tell_provider) tell_provider(application.id); }
IUnknown* create_message_session() {
    static const auto create = reinterpret_cast<HRESULT(WINAPI*)(IUnknown**)>(windows_export(L"CoreMessaging.dll", "CoreUICreate"));
    IUnknown* session = nullptr;
    const HRESULT hr = create ? create(&session) : E_NOTIMPL;
    if (FAILED(hr)) log("no message session: 0x%08lx", hr);
    return session;
}
bool start_navigation_server() { // under names of this process, so Windows' own server is never touched
    const auto name = [](const wchar_t* what) { return L"Local\\xone-navigation-" + std::to_wstring(GetCurrentProcessId()) + what; };
    auto* events = new ServerEvents{name(L"-ready"), name(L"-stop"), nullptr, nullptr}; // lives with the server
    events->ready_event = CreateEventW(nullptr, TRUE, FALSE, events->ready.c_str());
    events->stop_event = CreateEventW(nullptr, TRUE, FALSE, events->stop.c_str());
    const HANDLE wait[] = {events->ready_event, CreateThread(nullptr, 0, run_navigation_server, events, 0, nullptr)};
    return WaitForMultipleObjects(2, wait, FALSE, 8000) == WAIT_OBJECT_0;
}
void announce_boot_complete() {
    const DWORD ready[] = {0xB, 1}; // shell and applications may start
    std::vector<std::pair<Notice, void*>> all;
    { const std::lock_guard lock(guard); all = boot_watchers; }
    for (const auto& [callback, context] : all) callback(boot_stage, 1, nullptr, context, ready, sizeof ready);
}
} // namespace xboxone::shell::compositor
#endif
