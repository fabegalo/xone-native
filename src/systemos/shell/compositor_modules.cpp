// SPDX-License-Identifier: BSD-3-Clause
// Loads the prepared console libraries and redirects what they import. Calls that would change the
// user's Windows are refused here; the others are answered by the two binding tables.
#ifdef _M_X64
#include "compositor_internal.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <utility>

namespace xboxone::shell::compositor {
namespace {
struct Module { const wchar_t* file; Byte* base; DWORD size; };
std::array<Module, static_cast<std::size_t>(Library::count)> modules{{
    {L"XboxUI.Chrome.dll", nullptr, 0},
    {L"ConsoleCoreUI.dll", nullptr, 0}, // CoreUIComponents.dll: another name, because Windows' libraries must keep finding theirs
    {L"CoreShell.dll", nullptr, 0},
    {L"Windows.Shell.ServiceHostBuilder.dll", nullptr, 0},
    {L"WindowManagement.dll", nullptr, 0},
    {L"WindowManagementAPI.dll", nullptr, 0},
    {L"Windows.Internal.ShellCommon.dll", nullptr, 0},
    {L"ActivationClient.dll", nullptr, 0},
    {L"CoreShellAPI.dll", nullptr, 0},
}};
std::recursive_mutex loading;

// Requests about the whole machine, the user's session or other processes. The compositor accepts
// these results as "not available"; nothing reaches Windows.
struct Refusal { const char* name; Word result; };
constexpr Word denied = 0x80070005, status_denied = 0xC0000022;
constexpr Refusal refusals[] = {
    {"InitiateSystemShutdownExW", 0}, {"DisplayConfigSetDeviceInfo", ERROR_ACCESS_DENIED}, {"NtSetThreadExecutionState", 0},
    {"RegSetKeyValueW", ERROR_ACCESS_DENIED}, {"RegDeleteKeyW", ERROR_ACCESS_DENIED}, {"RegDeleteValueW", ERROR_ACCESS_DENIED},
    {"SHCopyKeyW", ERROR_ACCESS_DENIED}, {"MoveFileExW", 0}, {"DeleteFileW", 0},
    {"NtDeleteWnfStateName", status_denied},
    {"UMgrChangeSessionActiveShellUser", denied}, {"UMgrOpenProcessHandleForAccess", denied}, {"LogonUserExExW", 0},
    {"AdjustTokenPrivileges", 0}, {"SetThreadToken", 0}, {"InjectKeyboardInput", 0}, {"#2638", 0},
    // Process lifetime: Windows keeps deciding about its own processes.
    {"HamStartActivityAsync", 0}, {"HamStopActivity", 0}, {"HamConnectForStateChangeNotifications", 0}, {"HamCreateActivity", 0},
    {"HamDisconnectForStateChangeNotifications", 0}, {"HamInitializeStateChangeFlags", 0}, {"HamSetCommitProperties", 0},
    {"HamTerminateActivityHost", 0}, {"HamTerminateActivityHostEx", 0}, {"HamCloseActivity", 0}, {"HamPopulateActivityPropertiesByClass", 0},
    {"HamDisconnectFromServer", 0}, {"HamInitializeActivityDynamicProperties", 0}, {"HamPendDiagnosticsToWaitTimeout", 0},
    {"HamQueryActivityPendDiagnostics", 0}, {"HamUpdateActivityProperties", 0},
    {"RmGameModeRegisterProcess", denied}, {"RmGameModeInitializeResourceRequest", denied}, {"D3DKMTEscape", status_denied},
    // Telemetry and crash reports.
    {"XerSendHangReport", denied}, {"EventWriteTransfer", 0}};

template <int Index> Word refuse() {
    static std::atomic_flag reported;
    if (!reported.test_and_set()) log("refused: %s", refusals[Index].name);
    SetLastError(ERROR_ACCESS_DENIED);
    return refusals[Index].result;
}
template <int... Index> void* refusal(std::size_t index, std::integer_sequence<int, Index...>) {
    static void* const functions[] = {address(refuse<Index>)...};
    return functions[index];
}

void* replacement(const char* name) {
    for (const auto table : {service_bindings(), application_bindings(), picture_bindings()})
        for (const auto& binding : table) if (!strcmp(binding.name, name)) return binding.function;
    for (std::size_t i = 0; i < std::size(refusals); ++i)
        if (!strcmp(refusals[i].name, name)) return refusal(i, std::make_integer_sequence<int, static_cast<int>(std::size(refusals))>{});
    return nullptr;
}

void redirect_imports(Byte* base) {
    const auto* headers = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto* directories = headers->OptionalHeader.DataDirectory;
    const auto walk = [&](DWORD names, DWORD addresses) {
        const auto* name = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + names);
        auto* slot = reinterpret_cast<void**>(base + addresses);
        for (; name->u1.AddressOfData; ++name, ++slot) {
            char ordinal[16];
            const char* text = reinterpret_cast<const char*>(base + name->u1.AddressOfData + 2);
            if (IMAGE_SNAP_BY_ORDINAL64(name->u1.Ordinal)) {
                sprintf_s(ordinal, "#%u", static_cast<unsigned>(IMAGE_ORDINAL64(name->u1.Ordinal)));
                text = ordinal;
            }
            if (void* function = replacement(text)) replace_slot(slot, function);
        }
    };
    if (const DWORD at = directories[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress)
        for (const auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + at); d->Name; ++d) walk(d->OriginalFirstThunk, d->FirstThunk);
    if (const DWORD at = directories[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress)
        for (const auto* d = reinterpret_cast<IMAGE_DELAYLOAD_DESCRIPTOR*>(base + at); d->DllNameRVA; ++d) walk(d->ImportNameTableRVA, d->ImportAddressTableRVA);
}
void write_code(Byte* at, const void* bytes, std::size_t size) {
    DWORD protection;
    VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &protection);
    memcpy(at, bytes, size);
    VirtualProtect(at, size, protection, &protection);
    FlushInstructionCache(GetCurrentProcess(), at, size);
}
std::array<Byte, 14> jump(const void* target) { // jmp [rip+0]; address
    std::array<Byte, 14> code{0xff, 0x25};
    memcpy(code.data() + 6, &target, sizeof target);
    return code;
}
} // namespace

void replace_slot(void** slot, void* function) {
    DWORD protection;
    VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &protection);
    *slot = function;
    VirtualProtect(slot, sizeof *slot, protection, &protection);
}

void* detour(Byte* function, std::size_t length, void* target) {
    auto* original = static_cast<Byte*>(VirtualAlloc(nullptr, length + 14, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!original) return nullptr;
    memcpy(original, function, length);
    memcpy(original + length, jump(function + length).data(), 14);
    DWORD protection;
    VirtualProtect(original, length + 14, PAGE_EXECUTE_READ, &protection);
    write_code(function, jump(target).data(), 14);
    return original;
}

Byte* library(Library which) {
    const std::lock_guard lock(loading);
    auto& module = modules[static_cast<std::size_t>(which)];
    if (module.base) return module.base;
    auto* base = reinterpret_cast<Byte*>(LoadLibraryExW((folder / module.file).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS));
    if (!base) { log("cannot load %ls: Win32 %lu", module.file, GetLastError()); return nullptr; }
    module.size = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew)->OptionalHeader.SizeOfImage;
    module.base = base;
    redirect_imports(base);
    adjust_services(which, base);
    adjust_application(which, base);
    adjust_picture(which, base);
    return base;
}
bool inside(const void* at, Library which) {
    const auto& module = modules[static_cast<std::size_t>(which)];
    const auto* byte = static_cast<const Byte*>(at);
    return module.base && byte >= module.base && byte < module.base + module.size;
}
bool called_from(const void* at, Library which, std::size_t offset) {
    return inside(at, which) && static_cast<const Byte*>(at) == modules[static_cast<std::size_t>(which)].base + offset;
}
FARPROC exported(Library which, const char* name) {
    auto* base = library(which);
    return base ? GetProcAddress(reinterpret_cast<HMODULE>(base), name) : nullptr;
}
FARPROC windows_export(const wchar_t* file, const char* name) {
    const HMODULE module = LoadLibraryExW(file, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return module ? GetProcAddress(module, name) : nullptr;
}
HRESULT class_object(Library which, REFCLSID id, REFIID iid, void** out) {
    const auto get = reinterpret_cast<HRESULT(WINAPI*)(REFCLSID, REFIID, void**)>(exported(which, "DllGetClassObject"));
    if (!get) return E_FAIL;
    IClassFactory* factory = nullptr;
    HRESULT hr = get(id, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    hr = factory->CreateInstance(nullptr, iid, out);
    factory->Release();
    return hr;
}
} // namespace xboxone::shell::compositor
#endif
