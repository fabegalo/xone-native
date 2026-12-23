// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// Shared by the parts of the compositor host. Offsets belong to the exact console build whose
// SHA-256 tools/systemos_shell.py checks before preparing it.
#include "compositor.h"

#include <activation.h>
#include <unknwn.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <span>

namespace xboxone::shell::compositor {
using Word = unsigned long long;
using Byte = unsigned char;

// The console applications this host opens. Windows starts and hosts them; no other one reaches the shell core.
struct Application {
    const wchar_t *family, *id;
    const char* label;
    // Windows gives every application host the same number; a console gives each its own, new at every start, and
    // tells windows and activations apart by it. These are ours.
    std::atomic<Word> host, activation;
    [[nodiscard]] const wchar_t* kind() const; // of its window, for the shell core
    std::atomic<DWORD> process{0};
    std::atomic_bool activating{false}; // Windows has not answered yet; the shell core still opens its view
    std::atomic<Byte*> view{nullptr}; // the shell core's view of it
};
extern Application applications[application_count]; // in the order of console_applications
extern std::atomic<Application*> focus; // the one the console's focus manager chose
Application* find_application(const wchar_t* id);
Application* window_owner(HWND);
void renew(Application& application); // its next start is another one for the shell core

void log(const char* format, ...); // bounded, any thread
extern std::filesystem::path folder;
extern HWND screen; // the one window everything is drawn in

// --- compositor_modules.cpp: console libraries with their calls to the system redirected
enum class Library { chrome, core_ui, core_shell, host_builder, window_service, window_api, lifecycle, activation, core_api, count };
Byte* library(Library);         // loads it on first use; null when that fails
bool called_from(const void* address, Library, std::size_t offset);
bool inside(const void* address, Library);
HRESULT class_object(Library, REFCLSID, REFIID, void** out); // an instance from the library's own class factory
FARPROC exported(Library, const char* name);
FARPROC windows_export(const wchar_t* library, const char* name); // from System32 only
// Sends a function to `replacement`; the result calls the original. `length` covers whole,
// position-independent instructions of at least 14 bytes.
void* detour(Byte* function, std::size_t length, void* replacement);
void replace_slot(void** slot, void* function);
template <class F> void* address(F* function) { return reinterpret_cast<void*>(function); }
// Method `slot` of a COM object, called with its real ABI.
template <class... A> HRESULT invoke(void* object, int slot, A... arguments) {
    return reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(void*, A...)>((*static_cast<void***>(object))[slot])(object, arguments...);
}

struct Binding { const char* name; void* function; };
std::span<const Binding> service_bindings();     // compositor_services.cpp
std::span<const Binding> application_bindings(); // compositor_application.cpp
std::span<const Binding> picture_bindings();     // compositor_picture.cpp
void adjust_services(Library, Byte* base);       // after a library is loaded, before it runs
void adjust_application(Library, Byte* base);
void adjust_picture(Library, Byte* base);

// --- compositor_services.cpp
bool open_provider();
void tell_focus(const Application&); // for the launch server, which serves the application in front
void answer_button(bool down, DWORD controller);
bool start_navigation_server();
IUnknown* create_message_session(); // for the calling thread
void announce_boot_complete();
// Windows' application activation service, open for these applications only (compositor_application.cpp).
HRESULT activation_service(REFCLSID, REFIID, void** out);
// The factory of a class the compositor has registered, such as its launch server.
HRESULT registered_factory(HSTRING name, IActivationFactory** out);

// --- compositor_server.cpp
void set_titles(const Titles&);
HRESULT offer_classes(); // after the compositor has registered them
HKEY console_registry(); // the console's own settings, shared with the applications; null when share_console failed
LONG NTAPI publish_state(Word name, void* type, const void* data, DWORD size, const void* scope); // to the applications alone
bool is_title_activation(HSTRING name, REFIID);
HRESULT wrap_title_activation(IUnknown* original, void** out);

// --- compositor_picture.cpp
void watch_windows(); // on the window's thread, before the compositor starts
} // namespace xboxone::shell::compositor
