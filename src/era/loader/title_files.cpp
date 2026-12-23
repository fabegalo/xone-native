// SPDX-License-Identifier: BSD-3-Clause
// The storage rules of the title, applied under its own kernelx.dll. Every file function of that library turns
// a path into a system name through three ntdll.dll functions and changes files through a few system calls, so
// translating the first and checking the second covers all of them: a title reads its package and writes only
// inside its storage, never through a link, a stream or another name of a device.
#include "title_modules.h"

#include "../memory/era_memory.h"
#include "../services/era_winrt_classes.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <winternl.h>

namespace xboxone::era {
namespace {
constexpr NTSTATUS access_denied = static_cast<NTSTATUS>(0xC0000022);
// The status whose Win32 error is the given one; kernelx.dll turns it back when it sets the last error.
NTSTATUS status_of(DWORD error) { return static_cast<NTSTATUS>(0xC0070000u | ((error ? error : ERROR_GEN_FAILURE) & 0xFFFF)); }
NTSTATUS denied_status() { return status_of(GetLastError()); }

template<class Function> Function* host(const char* name) {
    const auto address = reinterpret_cast<Function*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
    if (!address) { std::fprintf(stderr, "xone-era: this Windows has no ntdll.dll!%s\n", name); __fastfail(FAST_FAIL_FATAL_APP_EXIT); }
    return address;
}

// Paths: T:\, GAME:\ and /folder name the title's own volumes; any other path goes on as it is.
using ToName = NTSTATUS NTAPI(PCWSTR, PUNICODE_STRING, PWSTR*, void*);
template<class Convert> NTSTATUS convert(PCWSTR path, Convert&& next) {
    if (!path || !*path) return next(path);
    const std::wstring translated = title_host_path(path);
    return translated.empty() ? denied_status() : next(translated.c_str());
}
NTSTATUS NTAPI relative_name(PCWSTR path, PUNICODE_STRING name, PWSTR* file, void* relative) {
    static const auto next = host<ToName>("RtlDosPathNameToRelativeNtPathName_U_WithStatus");
    return convert(path, [&](PCWSTR own) { return next(own, name, file, relative); });
}
NTSTATUS NTAPI full_name(PCWSTR path, PUNICODE_STRING name, PWSTR* file, void* relative) {
    static const auto next = host<ToName>("RtlDosPathNameToNtPathName_U_WithStatus");
    return convert(path, [&](PCWSTR own) { return next(own, name, file, relative); });
}
BOOLEAN NTAPI full_name_or_false(PCWSTR path, PUNICODE_STRING name, PWSTR* file, void* relative) { return full_name(path, name, file, relative) >= 0; }

// The Win32 path of a system name, only for the two forms that name a file by drive or by share. Names such as
// \??\GLOBALROOT\... look like a relative path to Win32, so nothing else may ever count as inside the storage.
std::wstring win32_path(std::wstring_view name) {
    constexpr std::wstring_view prefix = L"\\??\\", share = L"UNC\\";
    if (!name.starts_with(prefix) || name.find(L'\0') != name.npos) return {};
    name.remove_prefix(prefix.size());
    if (name.size() > share.size() && _wcsnicmp(name.data(), share.data(), share.size()) == 0) return L"\\\\" + std::wstring(name.substr(share.size()));
    const bool drive = name.size() >= 3 && ((name[0] >= L'A' && name[0] <= L'Z') || (name[0] >= L'a' && name[0] <= L'z')) && name[1] == L':' && name[2] == L'\\';
    return drive ? std::wstring(name) : std::wstring{};
}
std::wstring opened_path(HANDLE file) {
    std::wstring path(32768, L'\0');
    const DWORD length = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    path.resize(length < path.size() ? length : 0);
    return path.starts_with(L"\\\\?\\") ? win32_path(L"\\??\\" + path.substr(4)) : std::wstring{};
}
std::wstring target_path(const OBJECT_ATTRIBUTES* attributes, ULONG options) {
    if (!attributes || !attributes->ObjectName || (options & FILE_OPEN_BY_FILE_ID)) return {}; // an identifier says no place
    const std::wstring_view name(attributes->ObjectName->Buffer, attributes->ObjectName->Length / sizeof(wchar_t));
    if (!attributes->RootDirectory) return win32_path(name);
    const std::wstring folder = opened_path(attributes->RootDirectory);
    if (folder.empty() || name.empty()) return folder;
    return name.front() == L'\\' || name.find(L'\0') != name.npos ? std::wstring{} : folder + L"\\" + std::wstring(name);
}
// The rules read a path as Win32 does, which drops a dot or space at the end of a name and turns / into \; the
// system opens the name as it is, so a name that the two would read differently is refused.
bool same_for_both(std::wstring_view path) {
    for (std::size_t at = 0; at < path.size(); ++at)
        if (path[at] == L'/' || ((path[at] == L'.' || path[at] == L' ') && (at + 1 == path.size() || path[at + 1] == L'\\'))) return false;
    return true;
}
bool may_write(const std::wstring& path) {
    if (path.empty() || !same_for_both(path)) { SetLastError(ERROR_ACCESS_DENIED); return false; }
    return title_writable_path(path);
}

bool changes_files(ACCESS_MASK access, ULONG disposition, ULONG options) {
    constexpr ACCESS_MASK mutation = GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED | DELETE | WRITE_DAC | WRITE_OWNER | FILE_WRITE_DATA |
                                     FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD;
    return (access & mutation) || disposition != FILE_OPEN || (options & FILE_DELETE_ON_CLOSE);
}
// The other end of an anonymous pipe is opened by the handle of the first and names no file.
bool pipe_end(const OBJECT_ATTRIBUTES* attributes) {
    return attributes && attributes->RootDirectory && (!attributes->ObjectName || !attributes->ObjectName->Length) &&
        GetFileType(attributes->RootDirectory) == FILE_TYPE_PIPE;
}
void report_open(const OBJECT_ATTRIBUTES* attributes, ACCESS_MASK access, ULONG disposition, NTSTATUS status) {
    static const bool trace = [] { wchar_t value[2]{}; return GetEnvironmentVariableW(L"XONE_ERA_TRACE_IO", value, 2) == 1 && value[0] == L'1'; }();
    const bool missing = status == static_cast<NTSTATUS>(0xC0000034) || status == static_cast<NTSTATUS>(0xC000003A); // name, path not found
    static std::atomic<unsigned> traced{0}, late{0}, absent{0};
    const bool shown = trace && (traced.fetch_add(1) < 256 || (status < 0 && late.fetch_add(1) < 64));
    if (!shown && !(missing && stop_on_missing_service() && absent.fetch_add(1) < 8)) return;
    const auto* const name = attributes ? attributes->ObjectName : nullptr;
    std::fprintf(stderr, "xone-era: content open access=0x%lX disposition=%lu status=0x%08lX path=%.*ls\n", access, disposition,
                 static_cast<unsigned long>(status), name ? static_cast<int>(name->Length / sizeof(wchar_t)) : 0, name ? name->Buffer : L"");
}

NTSTATUS NTAPI create_file(PHANDLE file, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes, PIO_STATUS_BLOCK io, PLARGE_INTEGER size,
                           ULONG flags, ULONG share, ULONG disposition, ULONG options, PVOID extended, ULONG extended_size) {
    static const auto next = host<decltype(NtCreateFile)>("NtCreateFile");
    const NTSTATUS status = changes_files(access, disposition, options) && !may_write(target_path(attributes, options)) ? denied_status() :
        next(file, access, attributes, io, size, flags, share, disposition, options, extended, extended_size);
    report_open(attributes, access, disposition, status);
    return status;
}
NTSTATUS NTAPI open_file(PHANDLE file, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes, PIO_STATUS_BLOCK io, ULONG share, ULONG options) {
    static const auto next = host<decltype(NtOpenFile)>("NtOpenFile");
    const NTSTATUS status = changes_files(access, FILE_OPEN, options) && !pipe_end(attributes) && !may_write(target_path(attributes, options)) ? denied_status() :
        next(file, access, attributes, io, share, options);
    report_open(attributes, access, FILE_OPEN, status);
    return status;
}

// The system writes these buffers itself, so title memory shared with the GPU must be ready before the call.
NTSTATUS prepare(const void* address, std::size_t size, bool write) {
    const HRESULT hr = address && size ? prepare_title_cpu_access(address, size, write) : S_OK;
    if (SUCCEEDED(hr)) return 0;
    return status_of(hr == E_PENDING ? ERROR_BUSY : HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : ERROR_GEN_FAILURE);
}
using Transfer = NTSTATUS NTAPI(HANDLE, HANDLE, void*, void*, PIO_STATUS_BLOCK, void*, ULONG, PLARGE_INTEGER, PULONG);
NTSTATUS NTAPI read_file(HANDLE file, HANDLE event, void* routine, void* context, PIO_STATUS_BLOCK io, void* buffer, ULONG size, PLARGE_INTEGER offset, PULONG key) {
    static const auto next = host<Transfer>("NtReadFile");
    if (const NTSTATUS status = prepare(buffer, size, true)) return status;
    if (const NTSTATUS status = prepare(io, sizeof *io, true)) return status;
    return next(file, event, routine, context, io, buffer, size, offset, key);
}
NTSTATUS NTAPI write_file(HANDLE file, HANDLE event, void* routine, void* context, PIO_STATUS_BLOCK io, void* buffer, ULONG size, PLARGE_INTEGER offset, PULONG key) {
    static const auto next = host<Transfer>("NtWriteFile");
    if (!title_writable_handle(file)) return denied_status();
    if (const NTSTATUS status = prepare(buffer, size, false)) return status;
    if (const NTSTATUS status = prepare(io, sizeof *io, true)) return status;
    return next(file, event, routine, context, io, buffer, size, offset, key);
}
NTSTATUS NTAPI flush_file(HANDLE file, PIO_STATUS_BLOCK io) {
    static const auto next = host<NTSTATUS NTAPI(HANDLE, PIO_STATUS_BLOCK)>("NtFlushBuffersFile");
    return title_writable_handle(file) ? next(file, io) : denied_status();
}

// A renamed file must stay in the storage: the new name is another path there, or a plain name in the same folder.
bool rename_stays(const void* data, ULONG size) {
    struct Rename { ULONG flags; HANDLE folder; ULONG length; WCHAR name[1]; };
    const auto* const rename = static_cast<const Rename*>(data);
    if (!data || size < offsetof(Rename, name) || rename->folder || rename->length > size - offsetof(Rename, name)) return false;
    const std::wstring_view name(rename->name, rename->length / sizeof(wchar_t));
    if (name.empty() || name.find(L'\0') != name.npos) return false;
    return name.find_first_of(L"\\/:") == name.npos || may_write(win32_path(name));
}
NTSTATUS NTAPI set_information(HANDLE file, PIO_STATUS_BLOCK io, void* data, ULONG size, ULONG kind) {
    static const auto next = host<NTSTATUS NTAPI(HANDLE, PIO_STATUS_BLOCK, void*, ULONG, ULONG)>("NtSetInformationFile");
    // These belong to the handle and change no file: position, completion port and its modes, status blocks, priority.
    constexpr ULONG handle_only[]{14, 30, 41, 42, 43};
    if (std::find(std::begin(handle_only), std::end(handle_only), kind) == std::end(handle_only)) {
        if (!title_writable_handle(file)) return denied_status();
        if ((kind == 10 || kind == 65) && !rename_stays(data, size)) return access_denied; // rename
        if (kind == 11 || kind == 72) return access_denied;                                // hard link
    }
    return next(file, io, data, size, kind);
}
NTSTATUS NTAPI file_control(HANDLE file, HANDLE event, void* routine, void* context, PIO_STATUS_BLOCK io, ULONG code, void* in, ULONG in_size, void* out, ULONG out_size) {
    static const auto next = host<NTSTATUS NTAPI(HANDLE, HANDLE, void*, void*, PIO_STATUS_BLOCK, ULONG, void*, ULONG, void*, ULONG)>("NtFsControlFile");
    constexpr ULONG pipes = 0x11, query_reparse_point = 0x900A8; // device type of every pipe control; no other one is known to be harmless
    if (code >> 16 != pipes && code != query_reparse_point) return access_denied;
    return next(file, event, routine, context, io, code, in, in_size, out, out_size);
}
struct Answer { std::string_view name; void* function; };
const Answer answers[]{
    {"RtlDosPathNameToRelativeNtPathName_U_WithStatus", reinterpret_cast<void*>(relative_name)},
    {"RtlDosPathNameToNtPathName_U_WithStatus", reinterpret_cast<void*>(full_name)}, {"RtlDosPathNameToNtPathName_U", reinterpret_cast<void*>(full_name_or_false)},
    {"NtCreateFile", reinterpret_cast<void*>(create_file)}, {"NtOpenFile", reinterpret_cast<void*>(open_file)}, {"NtReadFile", reinterpret_cast<void*>(read_file)},
    {"NtWriteFile", reinterpret_cast<void*>(write_file)}, {"NtFlushBuffersFile", reinterpret_cast<void*>(flush_file)},
    {"NtSetInformationFile", reinterpret_cast<void*>(set_information)}, {"NtFsControlFile", reinterpret_cast<void*>(file_control)}};
} // namespace

void* resolve_title_file_call(std::string_view name) {
    for (const auto& answer : answers) if (answer.name == name) return answer.function;
    return nullptr;
}
bool title_kernel_file_function(std::string_view name) {
    constexpr std::string_view functions[]{
        "CreateFileW", "CreateFileA", "CreateFile2", "ReadFile", "WriteFile", "FlushFileBuffers", "SetEndOfFile", "CreateDirectoryW", "CreateDirectoryA",
        "RemoveDirectoryW", "RemoveDirectoryA", "SetFileAttributesW", "SetFileAttributesA", "SetFileTime", "SetFileInformationByHandle", "MoveFileExW",
        "CopyFile2", "DeleteFileW", "DeleteFileA", "GetFileAttributesW", "GetFileAttributesA", "GetFileAttributesExW", "GetFileAttributesExA",
        "GetDiskFreeSpaceExW", "FindFirstFileW", "FindFirstFileA", "FindFirstFileExW", "FindFirstFileExA"};
    return std::find(std::begin(functions), std::end(functions), name) != std::end(functions);
}
} // namespace xboxone::era
