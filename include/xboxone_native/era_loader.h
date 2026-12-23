// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <hstring.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// In-process GameOS/ERA image loader: the original AMD64 title image is mapped
// into the launcher process and its imports are bound to host implementations
// supplied by a resolver (kernelx, WinRT, D3D11.X, ...). Nothing is executed by
// load(); calling entry() is the caller's decision.
namespace xboxone::era {

struct ImportRequest {
    std::string library; // As written in the import descriptor, original case.
    std::string name;    // Empty when imported by ordinal.
    std::uint16_t ordinal = 0;
};

// Returns the host address bound to the import, or nullptr when no audited
// implementation exists. A nullptr is reported, never replaced by a stub.
using Resolver = std::function<void*(const ImportRequest&)>;

// Bounded failure diagnostics, including loader-registered AMD64 unwind tables (at most 32 frames).
std::size_t capture_registered_stack(void** frames,std::size_t capacity);

struct LoadResult {
    std::vector<std::string> errors;
    std::vector<ImportRequest> unresolved;
    std::size_t resolved = 0;
};
enum class ImageKind { title, module };

class Image {
public:
    Image() = default;
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    ~Image();

    // Maps, relocates, binds and protects the image; registers .pdata unwind data.
    // On failure the image is released and result explains every blocker found.
    bool load(const std::vector<std::uint8_t>& file, const Resolver& resolver, LoadResult& result,
              ImageKind kind = ImageKind::title);
    // Runs the title's TLS callbacks for DLL_PROCESS_ATTACH on the calling thread.
    // Static TLS data is bound by load(); thread attach/detach is forwarded by
    // the xone-era-tls helpers deployed next to the launcher. TLS images must be
    // initialized/released on their loading thread with guest execution stopped.
    void process_attach() const;
    // Explicit DLL initialization, never called by load/check. TLS callbacks
    // precede DllMain; module slots are independent of the title's static TLS.
    bool attach_module();
    void* find_export(std::string_view name, std::uint16_t ordinal = 0) const;
    void* entry() const { return entry_; }
    std::uint8_t* base() const { return base_; }
    std::size_t size() const { return size_; }

private:
    void release();
    std::uint8_t* base_ = nullptr;
    std::size_t size_ = 0;
    void* entry_ = nullptr;
    void* function_table_ = nullptr;
    void* tls_attach_ = nullptr;
    void* tls_unbind_ = nullptr;
    ImageKind kind_ = ImageKind::title;
    bool attached_ = false;
    std::uint32_t export_base_ = 0;
    std::vector<std::uint32_t> export_rvas_;
    std::vector<std::pair<std::string, std::uint32_t>> named_exports_;
    std::vector<std::pair<std::uint32_t, void*>> forwarded_exports_;
};

// kernelx.dll contract. Reviewed exports come from the original in the title's package, or from the
// same-named Win32 API without one; GetModuleHandleW(NULL) names the title image;
// Owned VirtualAlloc/VirtualFree, XMem callbacks and writable-root file APIs
// are handled here; unsupported physical/GPU memory and services stay explicit.
void* resolve_kernelx(const ImportRequest& request);
// d3d11_x.dll: D3D11.X objects with the title-visible Xbox layout over D3D12.
// Unimplemented vtable slots call the trap handler (interface, slot); without
// one they report and fail fast. A handler exists for tests only.
using D3D11XTrapHandler = std::uintptr_t (*)(const char* interface_name, unsigned slot);
void* resolve_d3d11x(const ImportRequest& request);
void set_d3d11x_trap_handler(D3D11XTrapHandler handler);
// Bind the graphics object ABI from the original package's system module,
// without loading or executing that DLL. Unknown revisions stay unsupported.
HRESULT bind_d3d11x_abi(const std::wstring& original_combase);
// Reviewed original CPU layout helper, pinned to the supplied 6.2.11295 snapshot.
// Binding maps/verifies it; initialization remains separate so check executes no original code.
HRESULT bind_xg_module(const std::wstring& original_xg);
HRESULT initialize_xg_module();
void* resolve_xg_module(const ImportRequest& request);
// The package's own kernelx.dll and C/C++ runtimes (EmbeddedXvd/Windows/System32), used unchanged in place of Windows'.
// Binding only remembers the folder; loading the title maps what it imports; starting runs their DllMain.
void bind_title_modules(const std::wstring& system32);
bool initialize_title_modules();
const char* title_module_containing(const void* address, std::uintptr_t& offset); // nullptr outside them
// RoGetActivationFactory for title code: the title activation boundary, which logs and forwards to the host.
void* title_activation_entry();
// Redirects a loaded host module's RoGetActivationFactory import (vccorlib110/140)
// to the title activation boundary, which logs and forwards to the host.
bool hook_winrt_activation(void* module_base);
// Title activation: title-layer classes first, then the host (real result).
HRESULT get_title_activation_factory(HSTRING class_id, REFIID iid, void** factory);
// Opt-in launcher diagnostic: stop on an unregistered class instead of retry loops.
void set_stop_on_missing_activation(bool stop);
bool stop_on_missing_service(); // Shared diagnostic policy for fatal WinRT slots.
// Package directory holding the title's AppxManifest.xml; read once per process.
void set_title_package_root(const std::wstring& root, const std::string& executable = {}, const std::string& sha256 = {});
// EtwPlus.dll telemetry: offline semantics, events dropped, nothing uploaded.
void* resolve_etwplus(const ImportRequest& request);
// Writable title storage root for file mutation APIs. Empty (the
// default) means no writable storage: mutations fail with ERROR_ACCESS_DENIED,
// as for the read-only package. Paths outside the root fail the same way.
HRESULT set_title_storage_root(const std::wstring& root);
// Matching CRT/CX versions, UCRT, combase and audited Winsock/crypto exports,
// loaded from System32 only; unknown symbols/ordinals remain unresolved.
void* resolve_host_module(const ImportRequest& request);
// Full title resolver: kernelx first, then audited host modules.
void* resolve_title_import(const ImportRequest& request);
// Records the mapped title image (one per process); set by Image::load.
void set_title_module(void* base);
bool same_library(std::string_view a, std::string_view b); // ASCII case-insensitive.

} // namespace xboxone::era
