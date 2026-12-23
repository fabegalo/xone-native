// SPDX-License-Identifier: BSD-3-Clause
// Start of the console's system compositor in this process.
#ifdef _M_X64
#include "compositor_internal.h"

#include <roapi.h>
#include <winstring.h>
#include <wrl/wrappers/corewrappers.h>

#include <cstdarg>
#include <cstdio>

namespace xboxone::shell::compositor {
std::filesystem::path folder;
HWND screen = nullptr;

namespace {
std::filesystem::path log_path;
std::atomic<HRESULT> failure{S_OK};

using Create = HRESULT (*)(void**);
constexpr std::size_t prepare_display = 0xf7394, create_compositor = 0xdcd0;
int report(const EXCEPTION_POINTERS* cause) {
    const auto& record = *cause->ExceptionRecord;
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = L"";
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(record.ExceptionAddress), &module);
    GetModuleFileNameW(module, name, MAX_PATH);
    log("the compositor failed: 0x%08lx at %ls+0x%llx", record.ExceptionCode, name, reinterpret_cast<Word>(record.ExceptionAddress) - reinterpret_cast<Word>(module));
    return EXCEPTION_EXECUTE_HANDLER;
}
HRESULT create(Byte* chrome, void** out) {
    __try {
        reinterpret_cast<HRESULT (*)()>(chrome + prepare_display)(); // may fail: it asks the console's video driver
        return reinterpret_cast<Create>(chrome + create_compositor)(out);
    } __except (report(GetExceptionInformation())) { return static_cast<HRESULT>(GetExceptionCode()); }
}
DWORD WINAPI run(void* parameter) {
    auto* const chrome = static_cast<Byte*>(parameter);
    RoInitialize(RO_INIT_MULTITHREADED);
    void* compositor = nullptr;
    HRESULT hr = start_navigation_server() && create_message_session() ? S_OK : E_FAIL;
    if (SUCCEEDED(hr)) hr = create(chrome, &compositor);
    log("compositor: 0x%08lx", hr);
    if (SUCCEEDED(hr)) {
        hr = offer_classes();
        log("classes offered: 0x%08lx", hr);
    }
    if (SUCCEEDED(hr)) {
        Sleep(500); // it finishes its first scene on its own threads
        announce_boot_complete(); // its own start-up sequence waits for this, then opens Home
    }
    if (FAILED(hr)) failure = hr;
    Sleep(INFINITE); // this thread's message session belongs to the compositor
    return 0;
}
} // namespace

void log(const char* format, ...) {
    static const HANDLE file = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    static std::atomic<int> lines{0};
    if (file == INVALID_HANDLE_VALUE || lines++ > 4000) return;
    const DWORD error = GetLastError();
    char text[1024];
    int used = sprintf_s(text, "%llu ", GetTickCount64());
    va_list arguments;
    va_start(arguments, format);
    const int body = _vsnprintf_s(text + used, sizeof text - used - 1, _TRUNCATE, format, arguments);
    va_end(arguments);
    used = body < 0 ? static_cast<int>(strlen(text)) : used + body;
    text[used++] = '\n';
    DWORD written = 0;
    WriteFile(file, text, static_cast<DWORD>(used), &written, nullptr);
    SetLastError(error);
}

bool isolate(std::string& error) {
    using Route = HRESULT(WINAPI*)(const GUID*, const GUID*);
    using Initialize = HRESULT(WINAPI*)(int, const GUID*, const GUID*);
    const auto route = reinterpret_cast<Route>(windows_export(L"CoreMessaging.dll", "CoreUIRouteToTestRegistrar"));
    const auto initialize = reinterpret_cast<Initialize>(windows_export(L"CoreMessaging.dll", "CoreUIInitializeTestService"));
    GUID name;
    if (route && initialize && SUCCEEDED(CoCreateGuid(&name)) && SUCCEEDED(route(&name, nullptr)) && SUCCEEDED(initialize(2, &name, nullptr))) { // in this order
        Sleep(300); // its thread starts to answer
        return true;
    }
    error = "this version of Windows does not offer the private messaging the console compositor needs";
    return false;
}

bool start(const std::filesystem::path& source, const std::filesystem::path& log_file, HWND window, const Titles& titles, std::string& error) {
    set_titles(titles);
    folder = source;
    screen = window;
    log_path = log_file;
    if (!SetCurrentDirectoryW(folder.c_str()) || !open_provider()) { error = "cannot load the compositor's class provider"; return false; }
    Byte* const chrome = library(Library::chrome);
    if (!chrome) { error = "cannot load the console compositor"; return false; }
    watch_windows();
    const HANDLE thread = CreateThread(nullptr, 0, run, chrome, 0, nullptr);
    if (!thread) { error = "cannot start the console compositor"; return false; }
    CloseHandle(thread);
    return true;
}
void xbox_button(bool down, DWORD controller) { answer_button(down, controller); }
bool running(std::string& error) {
    if (SUCCEEDED(failure)) return true;
    char text[96];
    sprintf_s(text, "the console compositor did not start: 0x%08lX", static_cast<unsigned long>(failure.load()));
    error = text;
    return false;
}
} // namespace xboxone::shell::compositor
#endif
