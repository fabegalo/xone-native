// SPDX-License-Identifier: BSD-3-Clause
// The console's launch server (ApplicationManagementServer), which the compositor creates and
// registers itself. Here it is offered to the dashboard alone, and its platform activation of a
// library title starts that title in this runtime.
#ifdef _M_X64
#include "compositor_internal.h"
#include "console_proxy.h"
#include "console_state.h"

#include <aclapi.h>
#include <roapi.h>
#include <sddl.h>
#include <userenv.h>
#include <winstring.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <atomic>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

namespace xboxone::shell::compositor {
namespace {
using Microsoft::WRL::ComPtr;
Titles titles;

// --- Platform activation ----------------------------------------------------------
constexpr wchar_t activation_name[] = L"Windows.ApplicationModel.Activation.Private.ApplicationActivation";
constexpr GUID activation_iid = {0x193d1b8e, 0xe23f, 0x4e26, {0xb4, 0x0f, 0x3b, 0x91, 0xa9, 0x9b, 0x38, 0x3f}};
constexpr int activate_slot = 11, activation_slots = 40;

struct Activation { void** vtable; volatile long references; IUnknown* windows; };
struct Activated { void** vtable; volatile long references; };

template <class T> HRESULT STDMETHODCALLTYPE query(T* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    const bool known = iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(IAgileObject) ||
                       (std::is_same_v<T, Activation> && iid == activation_iid);
    *out = known ? self : nullptr;
    if (known) InterlockedIncrement(&self->references);
    return known ? S_OK : E_NOINTERFACE;
}
template <class T> ULONG STDMETHODCALLTYPE add_ref(T* self) { return static_cast<ULONG>(InterlockedIncrement(&self->references)); }
template <class T> ULONG STDMETHODCALLTYPE release(T* self) {
    const auto left = InterlockedDecrement(&self->references);
    if (!left) {
        if constexpr (std::is_same_v<T, Activation>) if (self->windows) self->windows->Release();
        delete self;
    }
    return static_cast<ULONG>(left);
}
HRESULT STDMETHODCALLTYPE get_iids(void*, ULONG* count, IID** iids) { *count = 0; *iids = nullptr; return S_OK; }
HRESULT STDMETHODCALLTYPE get_name(void*, HSTRING* name) { *name = nullptr; return S_OK; }
HRESULT STDMETHODCALLTYPE get_trust(void*, TrustLevel* level) { *level = BaseTrust; return S_OK; }

// The title belongs to the host session, which does not tell its process.
HRESULT STDMETHODCALLTYPE get_process(void*, unsigned* process) { *process = 0; return S_OK; }
void* activated_vtable[] = {reinterpret_cast<void*>(query<Activated>), reinterpret_cast<void*>(add_ref<Activated>),
    reinterpret_cast<void*>(release<Activated>), reinterpret_cast<void*>(get_iids), reinterpret_cast<void*>(get_name),
    reinterpret_cast<void*>(get_trust), reinterpret_cast<void*>(get_process)};

template <int Slot> HRESULT STDMETHODCALLTYPE forward(Activation* self, Word a1, Word a2, Word a3, Word a4, Word a5, Word a6, Word a7, Word a8) {
    if (!self->windows) return CLASS_E_CLASSNOTAVAILABLE;
    using Method = HRESULT(STDMETHODCALLTYPE*)(void*, Word, Word, Word, Word, Word, Word, Word, Word);
    return reinterpret_cast<Method>((*reinterpret_cast<void***>(self->windows))[Slot])(self->windows, a1, a2, a3, a4, a5, a6, a7, a8);
}
HRESULT STDMETHODCALLTYPE activate(Activation* self, HSTRING user, HSTRING aumid, HSTRING arguments, IInspectable* properties, IInspectable** result) {
    const auto* id = WindowsGetStringRawBuffer(aumid, nullptr);
    if (!result) return E_POINTER;
    *result = nullptr;
    if (find_application(id))
        return forward<activate_slot>(self, reinterpret_cast<Word>(user), reinterpret_cast<Word>(aumid), reinterpret_cast<Word>(arguments),
                                      reinterpret_cast<Word>(properties), reinterpret_cast<Word>(result), 0, 0, 0);
    if (!titles.known(id)) { // a console application of the same name as one in the user's Windows is not that one
        log("%ls is not installed", id);
        return HRESULT_FROM_WIN32(ERROR_INSTALL_PACKAGE_NOT_FOUND);
    }
    auto* item = new (std::nothrow) Activated{activated_vtable, 1};
    if (!item) return E_OUTOFMEMORY;
    const HRESULT hr = titles.launch(id);
    log("title activation of %ls -> 0x%08lx", id, hr);
    if (FAILED(hr)) release(item);
    else *result = reinterpret_cast<IInspectable*>(item);
    return hr;
}
template <int... Slot> void** activation_vtable(std::integer_sequence<int, Slot...>) {
    static void* table[] = {reinterpret_cast<void*>(query<Activation>), reinterpret_cast<void*>(add_ref<Activation>),
        reinterpret_cast<void*>(release<Activation>), reinterpret_cast<void*>(get_iids), reinterpret_cast<void*>(get_name),
        reinterpret_cast<void*>(get_trust), reinterpret_cast<void*>(&forward<6 + Slot>)...};
    table[activate_slot] = reinterpret_cast<void*>(activate);
    return table;
}

} // namespace

bool is_title_activation(HSTRING name, REFIID iid) { return iid == activation_iid && !wcscmp(WindowsGetStringRawBuffer(name, nullptr), activation_name); }
HRESULT wrap_title_activation(IUnknown* original, void** out) {
    static void** const table = activation_vtable(std::make_integer_sequence<int, activation_slots - 6>{});
    auto* item = new (std::nothrow) Activation{table, 1, original};
    if (!item) return E_OUTOFMEMORY;
    if (original) original->AddRef();
    *out = item;
    return S_OK;
}
void set_titles(const Titles& value) { titles = value; }

// --- Offering the compositor's classes --------------------------------------------
namespace {
HRESULT offer(const console_proxy::Class& shared) {
    const Microsoft::WRL::Wrappers::HStringReference name(shared.name, static_cast<unsigned>(wcslen(shared.name)));
    ComPtr<IActivationFactory> server;
    HRESULT hr = registered_factory(name.Get(), &server);
    ComPtr<IStream> stream;
    if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    // A table reference: an application may take it any number of times while this process lives.
    if (SUCCEEDED(hr)) hr = CoMarshalInterface(stream.Get(), shared.interfaces[0], server.Get(), MSHCTX_LOCAL, nullptr, MSHLFLAGS_TABLESTRONG);
    STATSTG size{};
    HGLOBAL memory = nullptr;
    if (SUCCEEDED(hr)) hr = stream->Stat(&size, STATFLAG_NONAME);
    if (SUCCEEDED(hr)) hr = GetHGlobalFromStream(stream.Get(), &memory);
    if (FAILED(hr)) return hr;
    const auto* const bytes = static_cast<const char*>(GlobalLock(memory));
    for (const auto& exchange : titles.exchanges) {
        std::ofstream out(exchange / shared.file, std::ios::binary | std::ios::trunc);
        out.write(bytes, static_cast<std::streamsize>(size.cbSize.QuadPart));
        out.close();
        if (!out) hr = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    }
    GlobalUnlock(memory);
    return hr;
}
} // namespace
HRESULT offer_classes() {
    HRESULT hr = console_proxy::register_library((folder / console_proxy::library_name).c_str());
    for (const auto& shared : console_proxy::shared) {
        if (SUCCEEDED(hr)) hr = offer(shared);
        if (FAILED(hr)) { log("offering %ls: 0x%08lx", shared.name, hr); break; }
    }
    return hr;
}

namespace {
constexpr Word dashboard_activation = 0x19890c35a3bf5875; // the address the dashboard is to open
std::atomic<bool> home_wanted{false};
} // namespace
void hide_guide() {
    if (!guide_open()) return;
    constexpr wchar_t name[] = L"Windows.Xbox.ApplicationModel.GuideManager";
    constexpr int hide_slot = 11; // IGuideManagerStatics.HideGuide
    ComPtr<IActivationFactory> manager;
    ComPtr<IUnknown> guide;
    HRESULT hr = registered_factory(Microsoft::WRL::Wrappers::HStringReference(name).Get(), &manager);
    for (const auto& shared : console_proxy::shared)
        if (SUCCEEDED(hr) && !wcscmp(shared.name, name)) hr = manager->QueryInterface(shared.interfaces[0], reinterpret_cast<void**>(guide.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = guide ? invoke(guide.Get(), hide_slot) : E_NOINTERFACE;
    log("hiding the Guide: 0x%08lx", hr);
}
namespace {
HRESULT ask_server(const wchar_t* aumid) {
    const auto& server = console_proxy::shared[0];
    constexpr int activate = 6; // the server's side of ApplicationManagement.ActivateApplicationEx
    ComPtr<IActivationFactory> factory;
    ComPtr<IUnknown> management;
    UINT32 event = 0;
    HRESULT hr = registered_factory(Microsoft::WRL::Wrappers::HStringReference(server.name, static_cast<unsigned>(wcslen(server.name))).Get(), &factory);
    if (SUCCEEDED(hr)) hr = factory->QueryInterface(server.interfaces[0], reinterpret_cast<void**>(management.GetAddressOf()));
    const Microsoft::WRL::Wrappers::HStringReference wanted(aumid, static_cast<unsigned>(wcslen(aumid)));
    if (SUCCEEDED(hr)) hr = invoke(management.Get(), activate, wanted.Get(), HSTRING{}, 0, static_cast<IUnknown*>(nullptr), 0u, HSTRING{}, &event);
    return hr;
}
} // namespace
void leave(std::size_t application) {
    renew(applications[application]);
    if (focus != &applications[application]) return;
    log("%s is gone, back to the dashboard: 0x%08lx", applications[application].label, ask_server(applications[dashboard_index].id));
}
void open_title(std::wstring aumid) { // the server returns once the title runs, which the host's own thread sees to
    std::thread([aumid = std::move(aumid)] {
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            hr = ask_server(aumid.c_str());
            RoUninitialize();
        }
        log("opening %ls for the launcher: 0x%08lx", aumid.c_str(), hr);
    }).detach();
}
bool take_home() { return home_wanted.exchange(false); }
LONG NTAPI publish_state(Word name, void*, const void* data, DWORD size, const void*) {
    if (const DWORD change = console_state::write(titles.console.wstring(), name, data, size)) log("state %016llx, change %lu, %lu bytes", name, change, size);
    else log("refused: state %016llx: %lu", name, GetLastError());
    if (name == dashboard_activation) home_wanted = true;
    return 0;
}

namespace {
HRESULT for_containers(const wchar_t* rule, std::wstring& out) { // the same access rule for each application's container
    for (const auto& application : applications) {
        PSID package = nullptr;
        LPWSTR text = nullptr;
        if (const HRESULT hr = DeriveAppContainerSidFromAppContainerName(application.family, &package); FAILED(hr)) return hr;
        const bool named = ConvertSidToStringSidW(package, &text) != FALSE;
        FreeSid(package);
        if (!named) return HRESULT_FROM_WIN32(GetLastError());
        out += rule + std::wstring(text) + L")";
        LocalFree(text);
    }
    return S_OK;
}
HKEY shared_registry = nullptr;
} // namespace
HKEY console_registry() { return shared_registry; }
bool share_console(const std::filesystem::path& place, std::string& error) {
    std::error_code failed;
    std::filesystem::create_directories(place, failed);
    for (const auto& entry : std::filesystem::directory_iterator(place, failed))
        if (entry.path().extension() != L".hiv" && entry.path().native().find(console_state::extension) != std::wstring::npos) std::filesystem::remove(entry.path(), failed);
    // Windows lets every container use the keys of such a hive, so who may open the file decides. The containers run
    // at the low integrity level, which the folder carries as well.
    std::wstring packages, rules = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)";
    LSTATUS status = HRESULT_CODE(for_containers(L"(A;OICI;0x1301bf;;;", packages));
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!status && !ConvertStringSecurityDescriptorToSecurityDescriptorW((rules + packages + L"S:(ML;OICI;NW;;;LW)").c_str(), SDDL_REVISION_1, &descriptor, nullptr)) status = static_cast<LSTATUS>(GetLastError());
    if (!status) {
        BOOL present = FALSE, defaulted = FALSE;
        PACL access = nullptr, label = nullptr;
        GetSecurityDescriptorDacl(descriptor, &present, &access, &defaulted);
        GetSecurityDescriptorSacl(descriptor, &present, &label, &defaulted);
        status = static_cast<LSTATUS>(SetNamedSecurityInfoW(const_cast<wchar_t*>(place.c_str()), SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, nullptr, nullptr, access, label));
        LocalFree(descriptor);
    }
    if (!status) status = RegLoadAppKeyW((place / console_state::registry_file).c_str(), &shared_registry, KEY_ALL_ACCESS, 0, 0);
    const DWORD done = 1; // the console's first set-up is done; otherwise the compositor would open that application
    if (!status) status = RegSetKeyValueW(shared_registry, L"System\\XConfig\\OOBEState", L"Version1", REG_DWORD, &done, sizeof done);
    if (status) error = "cannot open the console's shared settings: Win32 " + std::to_string(status);
    return !status;
}

bool admit_applications(std::string& error) {
    const auto refuse = [&](HRESULT hr) {
        char text[96];
        sprintf_s(text, "cannot let the console applications reach the compositor: 0x%08lX", static_cast<unsigned long>(hr));
        error = text;
        return false;
    };
    // Local calls (3) from this user, the system, administrators and the applications' own containers; no other one.
    std::wstring packages, rules = L"O:PSG:BUD:(A;;3;;;PS)(A;;3;;;SY)(A;;3;;;BA)";
    if (const HRESULT hr = for_containers(L"(A;;3;;;", packages); FAILED(hr)) return refuse(hr);
    rules += packages + L"S:(ML;;NX;;;LW)";
    PSECURITY_DESCRIPTOR relative = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(rules.c_str(), SDDL_REVISION_1, &relative, nullptr)) return refuse(HRESULT_FROM_WIN32(GetLastError()));
    // COM takes the absolute form. The parts live as long as the process.
    DWORD sizes[5] = {};
    MakeAbsoluteSD(relative, nullptr, &sizes[0], nullptr, &sizes[1], nullptr, &sizes[2], nullptr, &sizes[3], nullptr, &sizes[4]);
    void* parts[5];
    for (int i = 0; i < 5; ++i) parts[i] = LocalAlloc(LPTR, sizes[i] + 1);
    const bool made = MakeAbsoluteSD(relative, parts[0], &sizes[0], static_cast<PACL>(parts[1]), &sizes[1], static_cast<PACL>(parts[2]), &sizes[2], parts[3], &sizes[3], parts[4], &sizes[4]) != FALSE;
    LocalFree(relative);
    if (!made) return refuse(HRESULT_FROM_WIN32(GetLastError()));
    const HRESULT hr = CoInitializeSecurity(parts[0], -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IDENTIFY, nullptr, EOAC_NONE, nullptr);
    return SUCCEEDED(hr) || refuse(hr);
}
} // namespace xboxone::shell::compositor
#endif
