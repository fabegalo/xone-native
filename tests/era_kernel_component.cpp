// SPDX-License-Identifier: BSD-3-Clause
// Owned stand-in for a title's kernelx.dll: imports ntdll.dll only, and its distinctive answers prove which
// library a name came from. The console names are given by the linker options in cmake/Era.cmake.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>

extern "C" __declspec(dllimport) LONG NTAPI RtlGetLocaleFileMappingAddress(void** address, LCID* locale, LARGE_INTEGER* size);

static DWORD started = 0;
static const DWORD answer = 0x4B58;
static const DWORD* const volatile relocated = &answer; // a real relocation, so the image can go anywhere
extern "C" DWORD WINAPI era_kernel_answer() { return *relocated; }
// 1 when the language tables were in place before DllMain, as the console's system leaves them.
extern "C" DWORD WINAPI era_kernel_started() { return started; }
extern "C" BOOL WINAPI era_kernel_main(HINSTANCE, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    void* table = nullptr;
    const auto process = __readgsqword(0x60);
    if (RtlGetLocaleFileMappingAddress(&table, nullptr, nullptr) >= 0 && *static_cast<const char*>(table) == 'o' &&
        *reinterpret_cast<void**>(process + 0xA0) && *reinterpret_cast<void**>(process + 0xA8) && *reinterpret_cast<void**>(process + 0xB0)) ++started;
    return TRUE;
}
