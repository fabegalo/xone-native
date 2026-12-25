// SPDX-License-Identifier: BSD-3-Clause
#include "title_modules.h"

#include "../../content/sha256.h"
#include "../../graphics/original/driver_host.h"
#include "../../platform/file_path.h"
#include "../services/era_winrt_classes.h"
#include "xboxone_native/appmodel.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>

#include <activation.h>
#include <winstring.h>
#include <winver.h>

namespace xboxone::era {
namespace {
// Libraries known to need nothing but the runtime's contracts. The others stay out because they reach the
// console's drivers or services (audio, network, graphics), which kernelx.dll cannot answer yet.
constexpr std::string_view reviewed[]{"msvcr110.dll", "msvcp110.dll", "vccorlib110.dll", "ucrtbase.dll", "vcruntime140.dll",
                                      "msvcp140.dll", "concrt140.dll", "vccorlib140.dll", "msvcrt.dll", "etwplus.dll"};
constexpr std::string_view kernel = "kernelx.dll";
struct Module {
    std::string name;
    std::filesystem::path file;
    Image image;
    bool usable = false, started = false;
};
std::recursive_mutex guard; // mapping a library maps the ones it imports
std::filesystem::path folder;
std::atomic<bool> has_kernel{false}; // asked with every graphics allocation
// Never unloaded: threads of the title may still run in them while the process ends.
std::vector<std::unique_ptr<Module>>& modules() { static auto* const all = new std::vector<std::unique_ptr<Module>>; return *all; }
std::vector<Module*> order; // a library comes after the ones it imports

Module* module_for(std::string_view library, const std::filesystem::path& directory) {
    const std::lock_guard lock(guard);
    for (const auto& known : modules()) if (same_library(known->name, library)) return known.get();
    auto* const module = modules().emplace_back(std::make_unique<Module>()).get(); // before loading: ends a circular import
    module->name = library;
    std::transform(module->name.begin(), module->name.end(), module->name.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; });
    module->file = directory / module->name;
    std::ifstream in(detail::file_path(module->file), std::ios::binary);
    const std::vector<std::uint8_t> file{std::istreambuf_iterator<char>(in), {}};
    LoadResult result;
    detail::Sha256 hash;
    hash.update(file);
    const std::string identity = hash.finish();
    const bool driver = graphics::original::driver_library(module->name);
    const Resolver resolver = module->name == kernel ? Resolver(resolve_title_kernel_import) : driver ? Resolver([](const ImportRequest& request) {
        void* const answer = graphics::original::resolve_driver_import(request);
        return answer ? answer : resolve_title_import(request);
    }) : Resolver(resolve_title_import);
    module->usable = module->image.load(file, resolver, result, ImageKind::module) &&
                     (!driver || graphics::original::bind_driver_image(module->name, identity, module->image.base(), module->image.size()));
    std::fprintf(stderr, "xone-era: original %s of the title (sha256 %.16s) %s\n", module->name.c_str(), identity.c_str(), module->usable ? "mapped" : "blocked");
    for (const auto& missing : result.unresolved)
        std::fprintf(stderr, "xone-era:   %s needs %s!%s ordinal=%u\n", module->name.c_str(), missing.library.c_str(), missing.name.c_str(), missing.ordinal);
    for (const auto& error : result.errors) std::fprintf(stderr, "xone-era:   %s: %s\n", module->name.c_str(), error.c_str());
    if (module->usable) order.push_back(module);
    return module;
}
Module* module_of(HMODULE handle) {
    const std::lock_guard lock(guard);
    for (const auto& module : modules()) if (module->usable && reinterpret_cast<HMODULE>(module->image.base()) == handle) return module.get();
    return nullptr;
}
} // namespace

void bind_title_modules(const std::wstring& system32) {
    const std::lock_guard lock(guard);
    folder = system32;
    has_kernel = !folder.empty() && GetFileAttributesW(detail::file_path(folder / kernel).c_str()) != INVALID_FILE_ATTRIBUTES;
}

SystemVersion title_system_version() {
    const std::lock_guard lock(guard);
    static SystemVersion version{};
    if (version.major) return version;
    const std::wstring file = folder.empty() ? L"ntdll.dll" : detail::file_path(folder / L"ntdll.dll").wstring();
    std::vector<std::uint8_t> data(GetFileVersionInfoSizeW(file.c_str(), nullptr));
    VS_FIXEDFILEINFO* fixed = nullptr;
    UINT size = 0;
    if (!data.empty() && GetFileVersionInfoW(file.c_str(), 0, static_cast<DWORD>(data.size()), data.data()) &&
        VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&fixed), &size) && size >= sizeof *fixed)
        version = {HIWORD(fixed->dwFileVersionMS), LOWORD(fixed->dwFileVersionMS), HIWORD(fixed->dwFileVersionLS)};
    return version;
}

bool uses_title_module(std::string_view library) {
    const auto name = std::find_if(std::begin(reviewed), std::end(reviewed), [&](std::string_view known) { return same_library(known, library); });
    if (name == std::end(reviewed) && !(graphics::original::enabled() && graphics::original::driver_library(library))) return false;
    const std::lock_guard lock(guard);
    return !folder.empty() && GetFileAttributesW(detail::file_path(folder / std::string(library)).c_str()) != INVALID_FILE_ATTRIBUTES;
}

void* resolve_title_module(const ImportRequest& request) {
    const Module* const module = module_for(request.library, folder);
    return module->image.find_export(request.name, request.ordinal); // nullptr while or when it is not mapped
}

HMODULE load_title_module(std::wstring_view name) {
    std::string library;
    for (const wchar_t c : name) { if (c > 0x7e) return nullptr; library += static_cast<char>(c); }
    if (!graphics::original::driver_library(library) || !uses_title_module(library)) return nullptr;
    const Module* const module = module_for(library, folder);
    return module->usable && initialize_title_modules() ? reinterpret_cast<HMODULE>(module->image.base()) : nullptr;
}

bool uses_title_kernel() { return has_kernel; }

void* resolve_title_kernel(std::string_view name) {
    const Module* const module = module_for(kernel, folder);
    return module->usable ? module->image.find_export(name) : nullptr;
}

bool initialize_title_modules() {
    const std::lock_guard lock(guard);
    for (Module* const module : order) if (!module->started) {
        if ((module->name == kernel && !prepare_title_kernel(folder.wstring())) || !module->image.attach_module()) {
            std::fprintf(stderr, "xone-era: original %s refused to start\n", module->name.c_str());
            return false;
        }
        module->started = true;
    }
    return true;
}

HRESULT package_class_factory(HSTRING class_id, REFIID iid, void** factory) {
    UINT32 length = 0;
    const wchar_t* const name = WindowsGetStringRawBuffer(class_id, &length);
    std::string wanted;
    for (UINT32 i = 0; i < length; ++i) wanted += name[i] <= 0x7e ? static_cast<char>(name[i]) : '?';
    const std::lock_guard lock(guard);
    static std::vector<appmodel::PackageClass> classes;
    static std::filesystem::path package;
    static bool read = false;
    if (!read) {
        appmodel::Manifest manifest;
        std::wstring root;
        std::string revision;
        if (FAILED(title_package_metadata(manifest, root, revision))) return REGDB_E_CLASSNOTREG;
        classes = std::move(manifest.package_classes);
        package = root;
        read = true;
    }
    const auto declared = std::find_if(classes.begin(), classes.end(), [&](const auto& known) { return known.id == wanted; });
    std::filesystem::path relative;
    if (declared == classes.end() || !appmodel::package_relative_path(declared->path, relative)) return REGDB_E_CLASSNOTREG;
    Module* const module = module_for(relative.filename().string(), package / relative.parent_path());
    if (!module->usable || !initialize_title_modules()) return HRESULT_FROM_WIN32(ERROR_DLL_INIT_FAILED);
    const auto get = reinterpret_cast<HRESULT(WINAPI*)(HSTRING, IActivationFactory**)>(module->image.find_export("DllGetActivationFactory"));
    if (!get) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    IActivationFactory* activation = nullptr;
    HRESULT hr = get(class_id, &activation);
    if (SUCCEEDED(hr)) { hr = activation->QueryInterface(iid, factory); activation->Release(); }
    return hr;
}

HMODULE title_module_at(const void* address) {
    const auto inside = [&](const std::uint8_t* base, std::size_t size) {
        return base && address >= base && static_cast<const std::uint8_t*>(address) < base + size;
    };
    if (auto* const title = static_cast<std::uint8_t*>(mapped_title_module())) {
        const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(title + reinterpret_cast<const IMAGE_DOS_HEADER*>(title)->e_lfanew);
        if (inside(title, headers->OptionalHeader.SizeOfImage)) return reinterpret_cast<HMODULE>(title);
    }
    const std::lock_guard lock(guard);
    for (const auto& module : modules()) if (module->usable && inside(module->image.base(), module->image.size())) return reinterpret_cast<HMODULE>(module->image.base());
    return nullptr;
}

const char* title_module_containing(const void* address, std::uintptr_t& offset) {
    const HMODULE base = title_module_at(address);
    const Module* const module = base ? module_of(base) : nullptr;
    if (!module) return nullptr;
    offset = reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(base);
    return module->name.c_str();
}

HMODULE title_module_named(std::wstring_view name) {
    if (const auto separator = name.find_last_of(L"\\/"); separator != name.npos) name.remove_prefix(separator + 1);
    std::string library;
    for (const wchar_t c : name) { if (c > 0x7e) return nullptr; library += static_cast<char>(c); }
    if (library.find('.') == library.npos) library += ".dll";
    const std::lock_guard lock(guard);
    for (const auto& module : modules()) if (module->usable && same_library(module->name, library)) return reinterpret_cast<HMODULE>(module->image.base());
    return nullptr;
}

std::wstring title_module_path(HMODULE handle) { const Module* const module = module_of(handle); return module ? module->file.wstring() : std::wstring{}; }

void* title_module_export(HMODULE handle, const char* name) {
    const Module* const module = module_of(handle);
    if (!module) return nullptr;
    const auto ordinal = reinterpret_cast<std::uintptr_t>(name);
    // Looked up by name, kernelx.dll gives what an import would: the runtime's own functions come first.
    if (module->name == kernel) return ordinal <= 0xffff ? nullptr : resolve_title_import({std::string(kernel), name, 0});
    return ordinal <= 0xffff ? module->image.find_export({}, static_cast<std::uint16_t>(ordinal)) : module->image.find_export(name);
}
} // namespace xboxone::era
