// SPDX-License-Identifier: BSD-3-Clause
// The console's registry for the original library (xbox.shell.api.dll) inside an application. A console
// keeps its settings in keys Windows does not have, and the library writes its first values itself. Those
// keys live in a private hive file in the application's own data folder; the user's registry is never written.
#include "provider_state.h"

#include <cwchar>

namespace provider_state {
namespace {
constexpr const wchar_t* console_keys[] = {L"XBOX\\", L"Software\\Microsoft\\Durango\\", L"System\\XConfig\\"};
HKEY hive = nullptr;

bool console_key(HKEY root, LPCWSTR name) {
    if (root != HKEY_LOCAL_MACHINE || !name) return false;
    for (const auto* prefix : console_keys) if (!_wcsnicmp(name, prefix, wcslen(prefix))) return true;
    return false;
}
bool windows_root(HKEY key) { return reinterpret_cast<ULONG_PTR>(key) & 0x80000000u; } // HKEY_LOCAL_MACHINE and the like
HKEY place(HKEY root, LPCWSTR name) { return hive && console_key(root, name) ? hive : root; }
bool refused(HKEY key, LPCWSTR name) {
    if (!windows_root(key)) return false;
    log("refused: registry key %ls", name ? name : L"");
    return true;
}

LSTATUS WINAPI open_key(HKEY key, LPCWSTR name, DWORD options, REGSAM access, PHKEY out) {
    return RegOpenKeyExW(place(key, name), name, options, access, out);
}
LSTATUS WINAPI open_key_simply(HKEY key, LPCWSTR name, PHKEY out) { return RegOpenKeyW(place(key, name), name, out); }
LSTATUS WINAPI get_value(HKEY key, LPCWSTR name, LPCWSTR value, DWORD flags, LPDWORD type, PVOID data, LPDWORD size) {
    return RegGetValueW(place(key, name), name, value, flags, type, data, size);
}
LSTATUS WINAPI create_key(HKEY key, LPCWSTR name, DWORD, LPWSTR, DWORD options, REGSAM access, const SECURITY_ATTRIBUTES*, PHKEY out, LPDWORD disposition) {
    const HKEY root = place(key, name);
    return refused(root, name) ? ERROR_ACCESS_DENIED : RegCreateKeyExW(root, name, 0, nullptr, options, access, nullptr, out, disposition);
}
LSTATUS WINAPI create_key_simply(HKEY key, LPCWSTR name, PHKEY out) { return create_key(key, name, 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, out, nullptr); }
LSTATUS WINAPI set_value(HKEY key, LPCWSTR name, LPCWSTR value, DWORD type, LPCVOID data, DWORD size) {
    const HKEY root = place(key, name);
    return refused(root, name) ? ERROR_ACCESS_DENIED : RegSetKeyValueW(root, name, value, type, data, size);
}
LSTATUS WINAPI delete_key(HKEY key, LPCWSTR name) {
    const HKEY root = place(key, name);
    return refused(root, name) ? ERROR_ACCESS_DENIED : RegDeleteKeyW(root, name);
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
