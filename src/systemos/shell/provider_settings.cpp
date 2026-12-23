// SPDX-License-Identifier: BSD-3-Clause
// The console's registry for the original library (xbox.shell.api.dll) inside an application. A console
// keeps its settings in keys Windows does not have, and the library writes its first values itself. All the
// session's applications open those keys in the same hive (console_state.h); the user's registry is never written.
#include "console_state.h"
#include "provider_state.h"

namespace provider_state {
namespace {
HKEY hive = nullptr;

struct Place { // where a key really is
    HKEY root;
    std::wstring own;
    LPCWSTR name;
    Place(HKEY key, LPCWSTR asked) : root(key), name(asked) {
        if (hive) own = console_state::registry_key(key, asked);
        if (!own.empty()) { root = hive; name = own.c_str(); }
    }
    Place(const Place&) = delete;
};
bool starts_configuration(LPCWSTR name) { return name && !_wcsnicmp(name, L"System\\XConfig\\", 15); }
bool windows_root(HKEY key) { return reinterpret_cast<ULONG_PTR>(key) & 0x80000000u; } // HKEY_LOCAL_MACHINE and the like
bool refused(HKEY key, LPCWSTR name) {
    if (!windows_root(key)) return false;
    log("refused: registry key %ls", name ? name : L"");
    return true;
}

LSTATUS WINAPI open_key(HKEY key, LPCWSTR name, DWORD options, REGSAM access, PHKEY out) {
    const Place at(key, name);
    return RegOpenKeyExW(at.root, at.name, options, access, out);
}
LSTATUS WINAPI open_key_simply(HKEY key, LPCWSTR name, PHKEY out) { const Place at(key, name); return RegOpenKeyW(at.root, at.name, out); }
LSTATUS WINAPI get_value(HKEY key, LPCWSTR name, LPCWSTR value, DWORD flags, LPDWORD type, PVOID data, LPDWORD size) {
    const Place at(key, name);
    const DWORD room = size ? *size : 0;
    const LSTATUS status = RegGetValueW(at.root, at.name, value, flags, type, data, size);
    // A console's hardware configuration has every value, zero until something sets it. A missing text stays missing.
    const DWORD numbers = RRF_RT_REG_BINARY | RRF_RT_REG_DWORD;
    if (status != ERROR_FILE_NOT_FOUND || at.root != hive || !starts_configuration(at.name) || !(flags & numbers) || (flags & 0xffff & ~numbers) || !data || !room) return status;
    memset(data, 0, room);
    if (size) *size = room;
    if (type) *type = flags & RRF_RT_REG_DWORD ? REG_DWORD : REG_BINARY;
    return ERROR_SUCCESS;
}
LSTATUS WINAPI create_key(HKEY key, LPCWSTR name, DWORD, LPWSTR, DWORD options, REGSAM access, const SECURITY_ATTRIBUTES*, PHKEY out, LPDWORD disposition) {
    const Place at(key, name);
    return refused(at.root, name) ? ERROR_ACCESS_DENIED : RegCreateKeyExW(at.root, at.name, 0, nullptr, options, access, nullptr, out, disposition);
}
LSTATUS WINAPI create_key_simply(HKEY key, LPCWSTR name, PHKEY out) { return create_key(key, name, 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, out, nullptr); }
LSTATUS WINAPI set_value(HKEY key, LPCWSTR name, LPCWSTR value, DWORD type, LPCVOID data, DWORD size) {
    const Place at(key, name);
    return refused(at.root, name) ? ERROR_ACCESS_DENIED : RegSetKeyValueW(at.root, at.name, value, type, data, size);
}
LSTATUS WINAPI delete_key(HKEY key, LPCWSTR name) {
    const Place at(key, name);
    return refused(at.root, name) ? ERROR_ACCESS_DENIED : RegDeleteKeyW(at.root, at.name);
}
} // namespace

const Redirect registry_calls[registry_call_count] = {
    {"RegOpenKeyExW", reinterpret_cast<void*>(open_key)}, {"RegOpenKeyW", reinterpret_cast<void*>(open_key_simply)},
    {"RegGetValueW", reinterpret_cast<void*>(get_value)}, {"RegCreateKeyExW", reinterpret_cast<void*>(create_key)},
    {"RegCreateKeyW", reinterpret_cast<void*>(create_key_simply)}, {"RegSetKeyValueW", reinterpret_cast<void*>(set_value)},
    {"RegDeleteKeyW", reinterpret_cast<void*>(delete_key)}};

void open_registry(const std::wstring& file) {
    if (const LSTATUS status = RegLoadAppKeyW(file.c_str(), &hive, KEY_ALL_ACCESS, 0, 0)) {
        hive = nullptr;
        log("the console's settings cannot be kept: Win32 %ld", status);
    }
}
} // namespace provider_state
