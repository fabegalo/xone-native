// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// What a console keeps once for all its programs: the registry of its settings and its state notices, such as
// "open the Guide at this page" or "the narrator changed". Windows has neither, so both live in a folder that
// only the session's applications and the compositor reach: a private hive file, and one file for each notice.
// Nothing is written to the user's registry or published to the user's Windows.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace console_state {
// Next to the prepared stage, so that an application finds it from its own package folder.
inline constexpr wchar_t folder_name[] = L"console", registry_file[] = L"settings.hiv", extension[] = L".state";
inline constexpr unsigned long largest = 4096; // the kernel's own limit
// The high half of a state's plain name says who owns it; those of "XBOX" and "XBSY" exist on consoles only.
constexpr bool console_only(std::uint64_t name) {
    const auto owner = (name ^ 0x41C64E6DA3BC0074) >> 32;
    return owner == 0x584F4258 || owner == 0x59534258;
}
inline std::wstring file(std::uint64_t name) {
    wchar_t text[24];
    swprintf_s(text, L"%016llx%ls", static_cast<unsigned long long>(name), extension);
    return text;
}

// The place in the shared hive of a key that only a console has, or empty for one of Windows. The console's
// programs reach the Durango settings by two names of the same keys: the narrator, for one, writes by the
// short name and is watched by the other.
inline std::wstring registry_key(HKEY root, const wchar_t* name) {
    if (root != HKEY_LOCAL_MACHINE || !name) return {};
    const auto below = [&](const wchar_t* prefix) {
        const std::size_t length = wcslen(prefix);
        return !_wcsnicmp(name, prefix, length) && (!name[length] || name[length] == L'\\');
    };
    if (below(L"Software\\Microsoft\\Durango")) return std::wstring(L"XBOX\\") + name;
    return below(L"XBOX") || below(L"System\\XConfig") ? name : std::wstring{};
}

struct State { DWORD change = 0; std::vector<unsigned char> data; }; // a file holds the number of the change, then the data
inline State read(const std::wstring& path) { // a state nobody has written is empty, with change number zero
    State state;
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return state;
    unsigned char content[sizeof(DWORD) + largest];
    DWORD size = 0;
    if (ReadFile(file, content, sizeof content, &size, nullptr) && size >= sizeof(DWORD)) {
        memcpy(&state.change, content, sizeof(DWORD));
        state.data.assign(content + sizeof(DWORD), content + size);
    }
    CloseHandle(file);
    return state;
}
// Any of the session's programs may write. The result is the number of the change, zero if it failed.
inline DWORD write(const std::wstring& folder, std::uint64_t name, const void* data, DWORD size) {
    if (!console_only(name) || size > largest) { SetLastError(ERROR_ACCESS_DENIED); return 0; }
    const std::wstring place = folder + L"\\" + file(name), draft = place + L".new";
    HANDLE out = INVALID_HANDLE_VALUE; // others may read, not write: one writer at a time
    for (int attempt = 0; out == INVALID_HANDLE_VALUE && attempt < 200; ++attempt) {
        out = CreateFileW(draft.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (out == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_SHARING_VIOLATION && GetLastError() != ERROR_ACCESS_DENIED) return 0;
            Sleep(1);
        }
    }
    if (out == INVALID_HANDLE_VALUE) return 0;
    DWORD change = read(place).change + 1, written = 0;
    if (!change) change = 1;
    std::vector<unsigned char> content(sizeof change + size);
    memcpy(content.data(), &change, sizeof change);
    if (size) memcpy(content.data() + sizeof change, data, size);
    // Renamed as a whole while still held, so that no reader sees half of it and no other writer comes between.
    std::vector<unsigned char> rename(sizeof(FILE_RENAME_INFO) + place.size() * sizeof(wchar_t));
    auto* const to = reinterpret_cast<FILE_RENAME_INFO*>(rename.data());
    to->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS; // also while it is being read
    to->FileNameLength = static_cast<DWORD>(place.size() * sizeof(wchar_t));
    memcpy(to->FileName, place.c_str(), (place.size() + 1) * sizeof(wchar_t));
    const bool done = WriteFile(out, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) && written == content.size() &&
                      SetFileInformationByHandle(out, FileRenameInfoEx, to, static_cast<DWORD>(rename.size()));
    const DWORD error = GetLastError();
    CloseHandle(out);
    SetLastError(error);
    return done ? change : 0;
}
} // namespace console_state
