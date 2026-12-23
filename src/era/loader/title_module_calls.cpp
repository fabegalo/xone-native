// SPDX-License-Identifier: BSD-3-Clause
// The part of kernelx.dll that speaks about loaded modules, the process image and the machine. Windows answers
// it for the launcher; a title and its own libraries (title_modules.h) must get the title's view.
#include "title_modules.h"

#include "../services/era_winrt_classes.h"

#include <cwchar>
#include <winternl.h>

namespace xboxone::era {
namespace {
// _CxxThrowException finds the thrower's type data through this. Windows only knows modules it loaded itself.
PVOID WINAPI pc_to_file_header(PVOID address, PVOID* base) {
    if (const HMODULE module = title_module_at(address)) return *base = module;
    return RtlPcToFileHeader(address, base);
}

HMODULE WINAPI module_handle(LPCWSTR name) {
    if (!name) if (void* const title = mapped_title_module()) return static_cast<HMODULE>(title);
    if (name) if (const HMODULE module = title_module_named(name)) return module;
    return GetModuleHandleW(name);
}
std::wstring wide(LPCSTR text) {
    std::wstring out(static_cast<std::size_t>(MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0)), L'\0');
    if (!out.empty()) { MultiByteToWideChar(CP_ACP, 0, text, -1, out.data(), static_cast<int>(out.size())); out.pop_back(); }
    return out;
}
HMODULE WINAPI module_handle_a(LPCSTR name) { return name ? module_handle(wide(name).c_str()) : module_handle(nullptr); }
BOOL WINAPI module_handle_ex(DWORD flags, LPCWSTR name, HMODULE* out) {
    if (out) {
        const HMODULE module = flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS ? title_module_at(name) :
            name ? title_module_named(name) : static_cast<HMODULE>(mapped_title_module());
        if (module) { *out = module; return TRUE; } // stays mapped for the whole session: there is no count to keep
    }
    return GetModuleHandleExW(flags, name, out);
}
HMODULE WINAPI load_library_ex(LPCWSTR name, HANDLE file, DWORD flags) {
    if (name) if (const HMODULE module = title_module_named(name)) return module;
    return LoadLibraryExW(name, file, flags);
}
HMODULE WINAPI load_library_ex_a(LPCSTR name, HANDLE file, DWORD flags) {
    if (!name) { SetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    return load_library_ex(wide(name).c_str(), file, flags);
}
bool mapped(HMODULE module) { return module && title_module_at(module) == module; }
BOOL WINAPI free_library(HMODULE module) { return mapped(module) || FreeLibrary(module); }
[[noreturn]] void WINAPI free_library_and_exit(HMODULE module, DWORD code) {
    if (mapped(module)) ExitThread(code);
    FreeLibraryAndExitThread(module, code);
}
void WINAPI free_library_after_callback(PTP_CALLBACK_INSTANCE callback, HMODULE module) {
    if (!mapped(module)) FreeLibraryWhenCallbackReturns(callback, module);
}
BOOL WINAPI disable_thread_calls(HMODULE module) { return mapped(module) || DisableThreadLibraryCalls(module); }

DWORD WINAPI module_file_name(HMODULE module, LPWSTR out, DWORD size) {
    std::wstring path;
    if (!module || module == mapped_title_module()) path = title_executable_path();
    else path = title_module_path(module);
    if (path.empty()) return GetModuleFileNameW(module, out, size);
    if (!size) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    const DWORD copied = path.size() < size ? static_cast<DWORD>(path.size()) : size - 1;
    wmemcpy(out, path.c_str(), copied);
    out[copied] = 0;
    SetLastError(copied == path.size() ? ERROR_SUCCESS : ERROR_INSUFFICIENT_BUFFER);
    return copied == path.size() ? copied : size;
}
DWORD WINAPI module_file_name_a(HMODULE module, LPSTR out, DWORD size) {
    std::wstring path(32768, L'\0');
    path.resize(module_file_name(module, path.data(), static_cast<DWORD>(path.size())));
    if (path.empty()) return 0;
    const int needed = WideCharToMultiByte(CP_ACP, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 0 || static_cast<DWORD>(needed) > size) { if (size) *out = 0; SetLastError(ERROR_INSUFFICIENT_BUFFER); return size; }
    return static_cast<DWORD>(WideCharToMultiByte(CP_ACP, 0, path.c_str(), -1, out, needed, nullptr, nullptr)) - 1;
}

// A title starts without arguments; the launcher's own command line is not the title's.
LPWSTR WINAPI command_line() {
    static std::wstring line = [] {
        const auto path = title_executable_path();
        return path.empty() ? std::wstring(GetCommandLineW()) : L"\"" + path + L"\"";
    }();
    return line.data();
}
LPSTR WINAPI command_line_a() {
    static std::string line = [] {
        std::string out(static_cast<std::size_t>(WideCharToMultiByte(CP_ACP, 0, command_line(), -1, nullptr, 0, nullptr, nullptr)), '\0');
        WideCharToMultiByte(CP_ACP, 0, command_line(), -1, out.data(), static_cast<int>(out.size()), nullptr, nullptr);
        return out;
    }();
    return line.data();
}
DWORD WINAPI temporary_folder(DWORD size, LPWSTR out) { // the title's own temporary volume, kept in its storage
    constexpr wchar_t volume[] = L"T:\\";
    if (size < _countof(volume)) return _countof(volume);
    wmemcpy(out, volume, _countof(volume));
    return _countof(volume) - 1;
}

// The C runtime of an older console system refuses to start on any other version than its own.
void WINAPI version_numbers(DWORD* major, DWORD* minor, DWORD* build) {
    const SystemVersion version = title_system_version();
    if (major) *major = version.major;
    if (minor) *minor = version.minor;
    if (build) *build = version.build | 0xF0000000; // a release build
}
BOOL WINAPI version_information(OSVERSIONINFOW* out) {
    if (!out || (out->dwOSVersionInfoSize != sizeof(OSVERSIONINFOW) && out->dwOSVersionInfoSize != sizeof(OSVERSIONINFOEXW))) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    const DWORD size = out->dwOSVersionInfoSize;
    ZeroMemory(out, size);
    const SystemVersion version = title_system_version();
    out->dwOSVersionInfoSize = size;
    out->dwMajorVersion = version.major;
    out->dwMinorVersion = version.minor;
    out->dwBuildNumber = version.build;
    out->dwPlatformId = VER_PLATFORM_WIN32_NT;
    if (size == sizeof(OSVERSIONINFOEXW)) reinterpret_cast<OSVERSIONINFOEXW*>(out)->wProductType = VER_NT_WORKSTATION;
    return TRUE;
}

// A title never starts programs on the user's Windows or changes its clock.
BOOL refuse() { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
BOOL WINAPI create_process(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION) { return refuse(); }
BOOL WINAPI create_process_a(LPCSTR, LPSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID, LPCSTR, LPSTARTUPINFOA, LPPROCESS_INFORMATION) { return refuse(); }
BOOL WINAPI set_local_time(const SYSTEMTIME*) { return refuse(); }

// The pipes a title's libraries look for belong to console services that do not run here. The tracing library
// then drops its events, as it does on a console whose uploader is not running.
NTSTATUS NTAPI open_file(PHANDLE file, ACCESS_MASK, void*, void*, ULONG, ULONG) {
    if (file) *file = nullptr;
    return static_cast<NTSTATUS>(0xC0000034); // STATUS_OBJECT_NAME_NOT_FOUND
}
NTSTATUS NTAPI file_control(HANDLE, HANDLE, void*, void*, void*, ULONG, void*, ULONG, void*, ULONG) {
    return static_cast<NTSTATUS>(0xC0000008); // STATUS_INVALID_HANDLE: open_file never gives one
}

struct Call { std::string_view name; void* function; };
const Call calls[]{
    {"RtlPcToFileHeader", reinterpret_cast<void*>(pc_to_file_header)}, {"GetModuleHandleW", reinterpret_cast<void*>(module_handle)},
    {"GetModuleHandleA", reinterpret_cast<void*>(module_handle_a)}, {"GetModuleHandleExW", reinterpret_cast<void*>(module_handle_ex)},
    {"LoadLibraryExW", reinterpret_cast<void*>(load_library_ex)}, {"LoadLibraryExA", reinterpret_cast<void*>(load_library_ex_a)},
    {"FreeLibrary", reinterpret_cast<void*>(free_library)}, {"FreeLibraryAndExitThread", reinterpret_cast<void*>(free_library_and_exit)},
    {"FreeLibraryWhenCallbackReturns", reinterpret_cast<void*>(free_library_after_callback)},
    {"DisableThreadLibraryCalls", reinterpret_cast<void*>(disable_thread_calls)}, {"GetModuleFileNameW", reinterpret_cast<void*>(module_file_name)},
    {"GetModuleFileNameA", reinterpret_cast<void*>(module_file_name_a)}, {"GetCommandLineW", reinterpret_cast<void*>(command_line)},
    {"GetCommandLineA", reinterpret_cast<void*>(command_line_a)}, {"GetTempPathW", reinterpret_cast<void*>(temporary_folder)},
    {"CreateProcessW", reinterpret_cast<void*>(create_process)}, {"CreateProcessA", reinterpret_cast<void*>(create_process_a)},
    {"RtlGetNtVersionNumbers", reinterpret_cast<void*>(version_numbers)}, {"GetVersionExW", reinterpret_cast<void*>(version_information)},
    {"NtOpenFile", reinterpret_cast<void*>(open_file)}, {"NtFsControlFile", reinterpret_cast<void*>(file_control)},
    {"SetLocalTime", reinterpret_cast<void*>(set_local_time)}};
} // namespace

void* resolve_module_call(std::string_view name) {
    for (const auto& call : calls) if (call.name == name) return call.function;
    return nullptr;
}
} // namespace xboxone::era
