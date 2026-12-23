// SPDX-License-Identifier: BSD-3-Clause
// The console's own library of settings, utilities and state notices (xbox.shell.api.dll), running inside an
// original application. The library is unchanged; what it asks for and Windows lacks is answered here and in
// provider_settings.cpp. Console-only states come from the compositor (console_state.h), Windows' own ones
// are read, and nothing is published.
#include "console_state.h"
#include "provider_state.h"

#include <roapi.h>

#include <condition_variable>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace provider_state {
namespace {
using Byte = unsigned char;
using Name = unsigned long long;
using Callback = LONG(NTAPI*)(Name, DWORD stamp, void* type, void* context, const void* data, DWORD size);
constexpr LONG too_small = static_cast<LONG>(0xC0000023);
constexpr Name network_status = 0x19890c35a3bd6075;
std::wstring folder; // of the files

struct State { DWORD stamp = 0; std::vector<Byte> data; };
State read(Name name) { // a state nobody has written is empty, with change number zero
    State state;
    const HANDLE file = CreateFileW((folder + console_state::file(name)).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return state;
    Byte content[sizeof(DWORD) + console_state::largest];
    DWORD size = 0;
    if (ReadFile(file, content, sizeof content, &size, nullptr) && size >= sizeof(DWORD)) {
        memcpy(&state.stamp, content, sizeof(DWORD));
        state.data.assign(content + sizeof(DWORD), content + size);
    }
    CloseHandle(file);
    return state;
}

struct Watcher { Name name; Callback callback; void *type, *context; DWORD stamp; std::thread::id calling; bool ended; };
std::mutex guard;
std::condition_variable called;
std::vector<std::shared_ptr<Watcher>> watchers;

void deliver() {
    std::vector<std::shared_ptr<Watcher>> now;
    { const std::lock_guard lock(guard); now = watchers; }
    for (const auto& watcher : now) {
        const State state = read(watcher->name);
        {
            const std::lock_guard lock(guard);
            if (watcher->ended || !state.stamp || state.stamp == watcher->stamp) continue;
            watcher->stamp = state.stamp;
            watcher->calling = std::this_thread::get_id();
        }
        log("state %016llx, change %lu, %zu bytes", watcher->name, state.stamp, state.data.size());
        watcher->callback(watcher->name, state.stamp, watcher->type, watcher->context, state.data.data(), static_cast<DWORD>(state.data.size()));
        { const std::lock_guard lock(guard); watcher->calling = {}; }
        called.notify_all();
    }
}
HANDLE changed = INVALID_HANDLE_VALUE, added = nullptr;
DWORD WINAPI watch(void*) {
    RoInitialize(RO_INIT_MULTITHREADED);
    const HANDLE either[] = {added, changed};
    for (;;) {
        const DWORD which = WaitForMultipleObjects(2, either, FALSE, INFINITE);
        if (which == WAIT_FAILED || (which == WAIT_OBJECT_0 + 1 && !FindNextChangeNotification(changed))) break;
        deliver();
    }
    log("console states are no longer watched: %lu", GetLastError());
    return 0;
}

template <class F> F real(F, const char* name) { return reinterpret_cast<F>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name)); }

LONG NTAPI subscribe(void** out, Name name, DWORD stamp, Callback callback, void* context, void* type, DWORD size, DWORD flags) {
    if (!console_state::console_only(name)) {
        const LONG status = real(subscribe, "RtlSubscribeWnfStateChangeNotification")(out, name, stamp, callback, context, type, size, flags);
        if (status >= 0) return status;
        log("Windows does not offer the state %016llx: 0x%08lx", name, status); // it never changes here
    }
    const auto watcher = std::make_shared<Watcher>(Watcher{name, callback, type, context, stamp, {}, false});
    { const std::lock_guard lock(guard); watchers.push_back(watcher); }
    *out = watcher.get();
    SetEvent(added);
    return 0;
}
bool forget(void* subscription) { // returns after the last call to it has ended
    std::unique_lock lock(guard);
    for (auto at = watchers.begin(); at != watchers.end(); ++at) if (at->get() == subscription) {
        const auto watcher = *at;
        watchers.erase(at);
        watcher->ended = true;
        called.wait(lock, [&] { return watcher->calling == std::thread::id{} || watcher->calling == std::this_thread::get_id(); });
        return true;
    }
    return false;
}
LONG NTAPI unsubscribe(void* subscription) {
    return forget(subscription) ? 0 : real(unsubscribe, "RtlUnsubscribeWnfNotificationWaitForCompletion")(subscription);
}
LONG NTAPI unsubscribe_later(void* subscription) {
    return forget(subscription) ? 0 : real(unsubscribe_later, "RtlUnsubscribeWnfStateChangeNotification")(subscription);
}
LONG NTAPI query(const Name* name, void* type, const void* scope, DWORD* stamp, void* buffer, DWORD* size) {
    if (!console_state::console_only(*name)) {
        const DWORD room = *size;
        const LONG status = real(query, "NtQueryWnfStateData")(name, type, scope, stamp, buffer, size);
        if (status >= 0 || status == too_small) return status;
        *size = room;
    }
    const State state = read(*name);
    const DWORD needed = static_cast<DWORD>(state.data.size()), room = std::exchange(*size, needed);
    *stamp = state.stamp;
    if (*name == network_status && !state.stamp && room) { // a console has always written it; all zeros is "not connected"
        *stamp = 1;
        memset(buffer, 0, *size = room);
        return 0;
    }
    if (needed > room) return too_small;
    if (needed) memcpy(buffer, state.data.data(), needed);
    return 0;
}
LONG NTAPI query_with(DWORD* stamp, Name name, Callback callback, void* context, void* type) {
    if (!console_state::console_only(name)) {
        const LONG status = real(query_with, "RtlQueryWnfStateData")(stamp, name, callback, context, type);
        if (status >= 0) return status;
    }
    const State state = read(name);
    *stamp = state.stamp;
    return callback(name, state.stamp, type, context, state.data.data(), static_cast<DWORD>(state.data.size()));
}
LONG NTAPI publish(Name name, void*, const void*, DWORD size, const void*) {
    log("not published: state %016llx, %lu bytes", name, size);
    return 0;
}

// The library serves applications that declare shellExperience. The original dashboard and Guide do, but
// their registered copies cannot: Windows keeps that capability for packages it signed. Their declaration counts here.
HRESULT WINAPI application_capabilities(LPCWSTR, PSID** sids, DWORD* count, void*, void*, void*, void*, void*, void*) {
    PSID* groups = nullptr;
    DWORD group_count = 0;
    static const auto derive = reinterpret_cast<decltype(&DeriveCapabilitySidsFromName)>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "DeriveCapabilitySidsFromName"));
    if (!derive) return E_NOTIMPL;
    if (!derive(L"shellExperience", &groups, &group_count, sids, count)) return HRESULT_FROM_WIN32(GetLastError());
    for (DWORD i = 0; i < group_count; ++i) LocalFree(groups[i]);
    LocalFree(groups);
    return S_OK; // the caller frees the list with LocalFree
}

// Its services run on a console only. Windows has some of the same name, which hold the user's own games and
// Xbox account, so the library reaches no other process: just helpers that load into this one.
HRESULT WINAPI create_instance(REFCLSID id, IUnknown* outer, DWORD, REFIID iid, void** out) {
    const HRESULT hr = CoCreateInstance(id, outer, CLSCTX_INPROC_SERVER, iid, out);
    if (FAILED(hr)) log("service not reached: %08lx-%04x -> 0x%08lx", id.Data1, id.Data2, hr);
    return hr;
}

// The library reads the console's region from its security processor. Without that device it asks the
// class ConsoleRegion instead, if the console's compatibility option 10 is on.
BOOL WINAPI compatibility(DWORD option) {
    static const auto real = reinterpret_cast<decltype(&compatibility)>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "QuirkIsEnabled"));
    return option == 10 || (real && real(option));
}

// Navigation sounds: inside an application container the library only asks the console's system interface,
// a process that does not run here, to play them. Outside one it plays them itself, so that is its answer,
// and its "Windows folder" is the package, which has the console's Media\Audio.
BOOL WINAPI token_information(HANDLE token, TOKEN_INFORMATION_CLASS kind, void* data, DWORD size, DWORD* needed) {
    if (!GetTokenInformation(token, kind, data, size, needed)) return FALSE;
    if (kind == TokenIsAppContainer) *static_cast<DWORD*>(data) = 0;
    return TRUE;
}
std::wstring package; // folder of the library, without a final separator
UINT WINAPI windows_folder(LPWSTR out, UINT size) {
    if (size <= package.size()) return static_cast<UINT>(package.size() + 1);
    memcpy(out, package.c_str(), (package.size() + 1) * sizeof(wchar_t));
    return static_cast<UINT>(package.size());
}

bool redirect(HMODULE module) {
    std::vector<Redirect> functions(std::begin(registry_calls), std::end(registry_calls));
    functions.insert(functions.end(), {{"QueryApplicationCapabilities", reinterpret_cast<void*>(application_capabilities)}, {"CoCreateInstance", reinterpret_cast<void*>(create_instance)}, {"QuirkIsEnabled", reinterpret_cast<void*>(compatibility)},
        {"GetTokenInformation", reinterpret_cast<void*>(token_information)}, {"GetSystemWindowsDirectoryW", reinterpret_cast<void*>(windows_folder)},
        {"RtlSubscribeWnfStateChangeNotification", reinterpret_cast<void*>(subscribe)}, {"RtlUnsubscribeWnfNotificationWaitForCompletion", reinterpret_cast<void*>(unsubscribe)},
        {"RtlUnsubscribeWnfStateChangeNotification", reinterpret_cast<void*>(unsubscribe_later)}, {"NtQueryWnfStateData", reinterpret_cast<void*>(query)},
        {"RtlQueryWnfStateData", reinterpret_cast<void*>(query_with)}, {"RtlPublishWnfStateData", reinterpret_cast<void*>(publish)}});
    auto* const base = reinterpret_cast<Byte*>(module);
    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto* directories = headers->OptionalHeader.DataDirectory;
    std::size_t found = 0;
    bool writable = true;
    const auto replace = [&](DWORD names, DWORD slots) {
        const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + names);
        auto* slot = reinterpret_cast<void**>(base + slots);
        for (; name->u1.AddressOfData; ++name, ++slot) for (const auto& [wanted, function] : functions) {
            if (IMAGE_SNAP_BY_ORDINAL64(name->u1.Ordinal) || strcmp(reinterpret_cast<const char*>(base + name->u1.AddressOfData + 2), wanted)) continue;
            DWORD protection;
            if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &protection)) { writable = false; return; }
            *slot = function;
            VirtualProtect(slot, sizeof *slot, protection, &protection);
            ++found;
        }
    };
    for (const auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directories[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress); d->Name; ++d) replace(d->OriginalFirstThunk, d->FirstThunk);
    for (const auto* d = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base + directories[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress); d->DllNameRVA; ++d) replace(d->ImportNameTableRVA, d->ImportAddressTableRVA);
    return writable && found == functions.size();
}
} // namespace

HRESULT original_class(HSTRING name, const std::wstring& library, const std::wstring& exchange, IActivationFactory** out) {
    static const HMODULE module = [&]() -> HMODULE {
        folder = exchange;
        package = library.substr(0, library.find_last_of(L'\\'));
        open_registry(exchange + L"..\\..\\LocalState\\console-settings.hiv");
        added = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        changed = FindFirstChangeNotificationW(folder.c_str(), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
        const HMODULE loaded = LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        const HANDLE thread = loaded && added && changed != INVALID_HANDLE_VALUE && redirect(loaded) ? CreateThread(nullptr, 0, watch, nullptr, 0, nullptr) : nullptr;
        if (!thread) { log("the console's state library is not usable: %lu", GetLastError()); return nullptr; }
        CloseHandle(thread);
        return loaded;
    }();
    const auto get = module ? reinterpret_cast<HRESULT(WINAPI*)(HSTRING, IActivationFactory**)>(GetProcAddress(module, "DllGetActivationFactory")) : nullptr;
    return get ? get(name, out) : CLASS_E_CLASSNOTAVAILABLE;
}
} // namespace provider_state
