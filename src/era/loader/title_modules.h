// SPDX-License-Identifier: BSD-3-Clause
// The title's own system libraries. A console title brings the libraries it was built and tested with in
// its package (EmbeddedXvd/Windows/System32). They are plain x64 code down to kernelx.dll, so they run here
// unchanged; what they ask of ntdll.dll and combase.dll, and the parts of kernelx.dll that need the title's
// memory and modules, are answered by the runtime.
#pragma once
#include "xboxone_native/era_loader.h"

#include <hstring.h>

namespace xboxone::era {
// True when the package brings this library and the runtime uses the original one. Its imports then never
// go to a Windows library of the same name, even if the original cannot be loaded.
bool uses_title_module(std::string_view library);
void* resolve_title_module(const ImportRequest& request); // maps the library and what it needs on first use
HMODULE load_title_module(std::wstring_view name);        // maps and starts one of the graphics driver's files; nullptr for others

// The title's own kernelx.dll, for the functions the runtime does not answer itself (resolve_kernelx).
bool uses_title_kernel();
void* resolve_title_kernel(std::string_view name); // nullptr when the original has no such function
bool title_kernel_answers(std::string_view name);  // false for the few that must stay with Windows
void* resolve_title_kernel_import(const ImportRequest& request);
bool title_kernel_file_function(std::string_view name); // the original's, under the storage rules (title_files.cpp)
void* resolve_title_file_call(std::string_view name);     // ntdll.dll functions that carry those rules
bool prepare_title_kernel(const std::wstring& system32); // before its DllMain

// Classes the package declares in its manifest, served by the libraries next to the title's executable.
// REGDB_E_CLASSNOTREG when it declares no such class.
HRESULT package_class_factory(HSTRING class_id, REFIID iid, void** factory);

struct SystemVersion { DWORD major, minor, build; };
SystemVersion title_system_version(); // of the console system in the package, or of Windows without one

// Windows does not know images mapped by the runtime, so these answer for them (the title included).
HMODULE title_module_at(const void* address);
HMODULE title_module_named(std::wstring_view name); // file name, with or without folder and extension
std::wstring title_module_path(HMODULE module);     // empty for the title and for Windows' modules
void* title_module_export(HMODULE module, const char* name);
void* resolve_module_call(std::string_view name); // kernelx.dll/ntdll.dll functions that need the above
void* mapped_title_module(); // base of the title image, kept by the kernelx contract
// Storage rules of the kernelx contract; each sets the last error when it refuses.
std::wstring title_host_path(LPCWSTR path); // empty when refused
bool title_writable_handle(HANDLE file);
} // namespace xboxone::era
