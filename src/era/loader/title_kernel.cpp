// SPDX-License-Identifier: BSD-3-Clause
// The title's own kernelx.dll over Windows' ntdll.dll. The library is a thin layer that imports ntdll.dll and
// nothing else, so it runs unchanged; this file answers what it expects of the console's system instead.
// The package's ntdll.dll is not an option: its system call numbers belong to the console's kernel.
#include "title_modules.h"

#include "../../platform/file_path.h"

#include <cstdio>
#include <filesystem>
#include <intrin.h>
#include <iterator>
#include <string>
#include <winternl.h>

namespace xboxone::era {
namespace {
constexpr NTSTATUS access_denied = static_cast<NTSTATUS>(0xC0000022), not_found = static_cast<NTSTATUS>(0xC0000034);

// Functions that share state with a part of Windows this runtime still uses; the title gets Windows' there.
// Fls/fiber: the original reads the thread block directly, and newer Windows versions changed that layout.
// Unhandled exceptions: the original would replace the process' filter and call the console's error service.
constexpr std::string_view windows_only[]{
    "FlsAlloc", "FlsFree", "FlsGetValue", "FlsSetValue", "CreateFiber", "DeleteFiber", "ConvertThreadToFiber", "ConvertFiberToThread",
    "SwitchToFiber", "SetUnhandledExceptionFilter", "UnhandledExceptionFilter"};

const void* locale_table = nullptr;

const void* map_table(const std::filesystem::path& file) {
    const HANDLE handle = CreateFileW(detail::file_path(file).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return nullptr;
    const HANDLE section = CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const void* const view = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0) : nullptr; // for the whole session
    if (section) CloseHandle(section);
    CloseHandle(handle);
    return view;
}

NTSTATUS NTAPI locale_mapping(void** address, LCID* locale, LARGE_INTEGER* size) {
    if (!locale_table) return not_found;
    *address = const_cast<void*>(locale_table);
    // A locale the user customized has no number of its own, so the console's table cannot know it.
    if (locale) { *locale = GetUserDefaultLCID(); if (*locale == LOCALE_CUSTOM_DEFAULT || *locale == LOCALE_CUSTOM_UNSPECIFIED) *locale = 0x409; }
    if (size) size->QuadPart = 0;
    return 0;
}

// A title is alone in its system, where \BaseNamedObjects is its own. Here that directory is shared by every
// user, so named objects go where Windows puts those of any program of this session.
NTSTATUS NTAPI open_directory(PHANDLE directory, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes) {
    using Open = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
    static const auto open = reinterpret_cast<Open>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenDirectoryObject"));
    constexpr std::wstring_view shared = L"\\BaseNamedObjects";
    DWORD session = 0;
    if (!attributes || !attributes->ObjectName || attributes->RootDirectory ||
        std::wstring_view(attributes->ObjectName->Buffer, attributes->ObjectName->Length / sizeof(wchar_t)) != shared ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session) return open(directory, access, attributes);
    std::wstring name = L"\\Sessions\\" + std::to_wstring(session) + std::wstring(shared);
    const auto bytes = static_cast<USHORT>(name.size() * sizeof(wchar_t));
    UNICODE_STRING text{bytes, bytes, name.data()};
    OBJECT_ATTRIBUTES own = *attributes;
    own.ObjectName = &text;
    return open(directory, access, &own);
}

// Memory the original asks for on the title's behalf carries the console's own type bits. It belongs to the title's
// memory, which the runtime keeps (era_memory.h); anything else is an ordinary request to Windows.
template<class Function> Function memory_function(const char* name) { return reinterpret_cast<Function>(resolve_kernelx({"kernelx.dll", name, 0})); }
NTSTATUS memory_status() { return GetLastError() == ERROR_NOT_ENOUGH_MEMORY ? static_cast<NTSTATUS>(0xC0000017) : static_cast<NTSTATUS>(0xC000000D); }
NTSTATUS NTAPI allocate_memory(HANDLE process, void** address, ULONG_PTR zero_bits, SIZE_T* size, ULONG type, ULONG protection) {
    using Allocate = NTSTATUS(NTAPI*)(HANDLE, void**, ULONG_PTR, SIZE_T*, ULONG, ULONG);
    static const auto windows = reinterpret_cast<Allocate>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtAllocateVirtualMemory"));
    static const auto title = memory_function<decltype(&VirtualAlloc)>("VirtualAlloc");
    if (!(type & 0x40000000)) return windows(process, address, zero_bits, size, type, protection);
    void* const memory = title(*address, *size, type, protection);
    if (!memory) return memory_status();
    const SIZE_T page = type & 0x80000000 ? SIZE_T{4} << 20 : type & MEM_LARGE_PAGES ? 65536 : 4096;
    *address = memory;
    *size = (*size + page - 1) & ~(page - 1);
    return 0;
}
NTSTATUS NTAPI free_memory(HANDLE process, void** address, SIZE_T* size, ULONG type) {
    using Free = NTSTATUS(NTAPI*)(HANDLE, void**, SIZE_T*, ULONG);
    static const auto windows = reinterpret_cast<Free>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtFreeVirtualMemory"));
    static const auto title = memory_function<decltype(&VirtualFree)>("VirtualFree");
    if (title(*address, *size, type)) return 0;
    return GetLastError() == ERROR_INVALID_ADDRESS ? windows(process, address, size, type) : memory_status();
}
void NTAPI keep_exception_filter(void*) {} // Windows' filter stays: see windows_only
// Starting programs, reaching Windows' services and changing the machine are never a title's to do.
NTSTATUS NTAPI refuse() { return access_denied; }
[[noreturn]] void absent() {
    std::fputs("xone-era: kernelx.dll called a system function this Windows does not have\n", stderr);
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}
struct Answer { std::string_view name; void* function; };
const Answer answers[]{
    {"RtlGetLocaleFileMappingAddress", reinterpret_cast<void*>(locale_mapping)}, {"NtOpenDirectoryObject", reinterpret_cast<void*>(open_directory)},
    {"RtlSetUnhandledExceptionFilter", reinterpret_cast<void*>(keep_exception_filter)}, {"NtCreateUserProcess", reinterpret_cast<void*>(refuse)},
    {"NtAllocateVirtualMemory", reinterpret_cast<void*>(allocate_memory)}, {"NtFreeVirtualMemory", reinterpret_cast<void*>(free_memory)},
    {"NtAlpcConnectPort", reinterpret_cast<void*>(refuse)}, {"NtSetSystemInformation", reinterpret_cast<void*>(refuse)}};
} // namespace

bool title_kernel_answers(std::string_view name) {
    for (const auto known : windows_only) if (known == name) return false;
    return true;
}

void* resolve_title_kernel_import(const ImportRequest& request) {
    if (request.name.empty() || (!same_library(request.library, "ntdll.dll") && !same_library(request.library, "ntdll"))) return nullptr;
    for (const auto& answer : answers) if (answer.name == request.name) return answer.function;
    if (void* const call = resolve_title_file_call(request.name)) return call;
    if (request.name == "RtlPcToFileHeader" || request.name == "RtlGetNtVersionNumbers") return resolve_module_call(request.name);
    if (auto* const address = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), request.name.c_str()))) return address;
    std::fprintf(stderr, "xone-era:   this Windows has no ntdll.dll!%s; the kernelx.dll function that needs it is unavailable\n", request.name.c_str());
    return reinterpret_cast<void*>(absent);
}

bool prepare_title_kernel(const std::wstring& system32) {
    const std::filesystem::path package = system32;
    wchar_t folder[MAX_PATH]{};
    if (!GetSystemDirectoryW(folder, MAX_PATH)) return false;
    const std::filesystem::path windows = folder;
    if (!locale_table) locale_table = map_table(package / L"locale.nls");
    // The console's kernel leaves these tables in the process block and kernelx.dll reads them there. Windows
    // fills the same fields only in some versions; the files have the same format on both systems.
    const auto table = [&](std::size_t field, const std::wstring& name, const wchar_t* fallback) {
        const auto slot = reinterpret_cast<const void**>(__readgsqword(0x60) + field);
        for (const std::wstring& file : {name, std::wstring(fallback)}) {
            if (!*slot) *slot = map_table(package / file);
            if (!*slot) *slot = map_table(windows / file);
        }
        return *slot != nullptr;
    };
    const bool ready = locale_table && table(0xA0, L"c_" + std::to_wstring(GetACP()) + L".nls", L"c_1252.nls") &&
        table(0xA8, L"c_" + std::to_wstring(GetOEMCP()) + L".nls", L"c_437.nls") && table(0xB0, L"l_intl.nls", L"l_intl.nls");
    if (!ready) std::fputs("xone-era: the language tables kernelx.dll needs are missing\n", stderr);
    return ready;
}
} // namespace xboxone::era
