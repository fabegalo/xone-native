// SPDX-License-Identifier: BSD-3-Clause
#include "driver_host.h"

#include "../../content/sha256.h"
#include "../../era/loader/title_modules.h"
#include "../../era/memory/era_memory.h"
#include "../../platform/file_path.h"
#include "command_processor.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <span>
#include <vector>

#include <intrin.h>

namespace xboxone::era::graphics::original {
namespace {
constexpr std::string_view driver_files[]{"d3d11_x.dll", "umd.dll", "sc_dll.dll", "xg_x.dll", "msmmd.dll"};
std::atomic<bool> wanted{false};

// ---- \\.\VdKmd, the console's graphics kernel driver
HANDLE const graphics_device = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x7D00)); // a name for it; only compared, never given to Windows
constexpr DWORD request(DWORD number) { return 0x7900C000 | number; }

std::uint8_t* gpu_memory(SIZE_T bytes) { // graphics memory the kernel owns: outside the title's budget
    constexpr UINT64 graphics_64k = (3ull << 29) | (16ull << 24);
    auto* const out = static_cast<std::uint8_t*>(allocate_title_gpu_input_storage(bytes, graphics_64k));
    if (out) std::memset(out, 0, bytes);
    return out;
}
std::uint8_t* esram_window(SIZE_T bytes, SIZE_T alignment) {
    constexpr SIZE_T page = 65536, pages = 512;
    if (bytes != page * pages || alignment & (alignment - 1)) return nullptr;
    alignment = (std::max)(alignment, page);
    static const auto reserve = reinterpret_cast<decltype(&VirtualAlloc)>(resolve_kernelx({"kernelx.dll", "VirtualAlloc", 0}));
    void* const room = reserve ? reserve(nullptr, bytes + alignment, 0x30002000, PAGE_READWRITE) : nullptr;
    if (!room) return nullptr;
    const auto at = (reinterpret_cast<std::uintptr_t>(room) + alignment - 1) & ~(alignment - 1);
    UINT32 all[pages];
    for (UINT32 i = 0; i < pages; ++i) all[i] = i;
    return SUCCEEDED(map_title_esram(1, reinterpret_cast<void*>(at), pages, all)) ? reinterpret_cast<std::uint8_t*>(at) : nullptr;
}
// The driver counts how often it presents a buffer; the buffer is free again when the kernel's number gets there.
UINT32* display_counters() {
    static UINT32* const counters = reinterpret_cast<UINT32*>(gpu_memory(0x10000));
    return counters;
}
BOOL WINAPI device_control(HANDLE device, DWORD code, LPVOID in, DWORD in_bytes, LPVOID out, DWORD out_bytes, LPDWORD returned, LPOVERLAPPED overlapped) {
    if (device != graphics_device) return DeviceIoControl(device, code, in, in_bytes, out, out_bytes, returned, overlapped);
    DWORD written = 0;
    auto* const words = static_cast<UINT64*>(out);
    const auto fail = [](DWORD error) { SetLastError(error); return FALSE; };
    switch (code) {
    case request(0x190): case request(0x194): case request(0x19C): case request(0x1C4): break; // open, close, debugging, idle
    case request(0x198): { // memory for the driver itself: GPU address, CPU address, status
        struct Wanted { UINT64 bytes, unused; UINT32 kind, rest; UINT64 alignment; };
        static_assert(sizeof(Wanted) == 0x20);
        if (in_bytes < sizeof(Wanted) || out_bytes < 0x18) return fail(ERROR_INSUFFICIENT_BUFFER);
        const auto& want = *static_cast<const Wanted*>(in);
        // What it asks for without an address for the processor is its window onto ESRAM; the rest are its rings.
        std::uint8_t* const memory = want.kind >> 31 ? esram_window(static_cast<SIZE_T>(want.bytes), static_cast<SIZE_T>(want.alignment)) : gpu_memory(static_cast<SIZE_T>(want.bytes));
        if (!memory) return fail(ERROR_NOT_ENOUGH_MEMORY);
        words[0] = words[1] = reinterpret_cast<UINT64>(memory); words[2] = 0;
        written = 0x18;
        break;
    }
    case request(0x1A8): // has the GPU stopped?
        if (out_bytes < 4) return fail(ERROR_INSUFFICIENT_BUFFER);
        *static_cast<UINT32*>(out) = 0; written = 4;
        break;
    case request(0x1AC): { // ESRAM pages behind addresses: kind, address, count, one 16-bit page number each
        struct Mapping { UINT32 kind, unused; void* address; UINT32 count; UINT16 pages[512]; };
        static_assert(offsetof(Mapping, pages) == 0x14 && sizeof(Mapping) == 0x418);
        if (in_bytes < sizeof(Mapping)) return fail(ERROR_INSUFFICIENT_BUFFER);
        const auto& map = *static_cast<const Mapping*>(in);
        if (map.count > 512) return fail(ERROR_INVALID_PARAMETER);
        UINT32 pages[512];
        std::copy_n(map.pages, map.count, pages);
        const HRESULT hr = map_title_esram(map.kind & 0x20000000 ? 1 : 2, map.address, map.count, map.kind & 1 ? nullptr : pages);
        if (FAILED(hr)) { std::fprintf(stderr, "xone-era: original driver: ESRAM mapping at %p refused 0x%08lX\n", map.address, hr); return fail(HRESULT_CODE(hr)); }
        break;
    }
    case request(0x1B0): { // two pages of GPU registers and where the driver looks in them
        static std::uint8_t* const pages[]{gpu_memory(0x100000), gpu_memory(0x100000)};
        const UINT32 page = in_bytes >= 4 ? *static_cast<const UINT32*>(in) : 2;
        if (page > 1 || out_bytes < 0x10 || !pages[page]) return fail(ERROR_INVALID_PARAMETER);
        words[0] = reinterpret_cast<UINT64>(pages[page]); words[1] = page ? 0x1850 : 0x9A050;
        written = 0x10;
        break;
    }
    case request(0x1E0): // CPU and GPU clocks at one moment
        if (out_bytes < 0x10) return fail(ERROR_INSUFFICIENT_BUFFER);
        words[0] = words[1] = __rdtsc(); written = 0x10;
        break;
    case request(0x1EC): { // buffers for the draw engine: count, 32 addresses, 32 sizes
        if (in_bytes < 8 + 32 * 12) return fail(ERROR_INSUFFICIENT_BUFFER);
        const auto* const q = static_cast<const UINT32*>(in);
        const auto* const addresses = reinterpret_cast<const UINT64*>(q + 2);
        for (UINT32 i = 0; i < (std::min)(q[0], 32u); ++i) submit({addresses[i], q[2 + 64 + i]}, {});
        break;
    }
    case request(0x1FC): // which console this is; the first model has nothing to tell
        if (out_bytes < 0x10) return fail(ERROR_INSUFFICIENT_BUFFER);
        words[0] = words[1] = 0; written = 0x10;
        break;
    case request(0x1F0): // how often each of the display's buffers has left the screen: for the GPU, for the CPU
        if (out_bytes < 0x10 || !display_counters()) return fail(ERROR_INSUFFICIENT_BUFFER);
        words[0] = words[1] = reinterpret_cast<UINT64>(display_counters()); written = 0x10;
        break;
    default:
        std::fprintf(stderr, "xone-era: original driver: unsupported kernel request 0x%08lX (%lu bytes in, %lu out)\n", code, in_bytes, out_bytes);
        return fail(ERROR_INVALID_FUNCTION);
    }
    if (returned) *returned = written;
    return TRUE;
}
HANDLE WINAPI open_file(LPCWSTR name, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) {
    if (name && !_wcsicmp(name, L"\\\\.\\VdKmd")) return graphics_device;
    SetLastError(ERROR_FILE_NOT_FOUND); // the driver opens nothing else a title needs
    return INVALID_HANDLE_VALUE;
}
BOOL WINAPI close_handle(HANDLE handle) { return handle == graphics_device || CloseHandle(handle); }
DWORD WINAPI file_attributes(LPCWSTR name) { // it looks on a development drive before the package
    const std::wstring_view path = name ? name : L"";
    const std::wstring_view system = L"c:\\windows\\system32\\";
    if (path.size() > system.size() && !_wcsnicmp(path.data(), system.data(), system.size()) && load_title_module(path.substr(system.size()))) return FILE_ATTRIBUTE_NORMAL;
    SetLastError(ERROR_FILE_NOT_FOUND);
    return INVALID_FILE_ATTRIBUTES;
}
HMODULE WINAPI load_library(LPCWSTR name, HANDLE, DWORD) {
    std::wstring_view file = name ? name : L"";
    if (const auto separator = file.find_last_of(L"\\/"); separator != file.npos) file.remove_prefix(separator + 1);
    if (const HMODULE module = load_title_module(file)) return module;
    SetLastError(ERROR_MOD_NOT_FOUND);
    return nullptr;
}
SIZE_T WINAPI query_memory(LPCVOID address, PMEMORY_BASIC_INFORMATION out, SIZE_T bytes) {
    const SIZE_T size = VirtualQuery(address, out, bytes);
    if (size && title_large_pages(address)) out->Type |= 0x80000000; // the console's mark for 4 MiB pages
    return size;
}

using CreateDevice = HRESULT(*)(void*, const void*, const void*, void**, void**, void**);
CreateDevice create_device = nullptr;
HRESULT recorded_device(void* module, const void* parameters, const void* chain_desc, void** chain, void** device, void** context) {
    const HRESULT hr = create_device(module, parameters, chain_desc, chain, device, context);
    if (SUCCEEDED(hr) && device && *device) record_shaders(*device);
    std::fprintf(stderr, "xone-era: original graphics driver device 0x%08lX\n", hr);
    return hr;
}
FARPROC WINAPI procedure(HMODULE module, LPCSTR name) {
    void* const found = title_module_export(module, name);
    if (found && reinterpret_cast<std::uintptr_t>(name) > 0xffff && !std::strcmp(name, "UMDCreateDevice")) {
        create_device = reinterpret_cast<CreateDevice>(found);
        return reinterpret_cast<FARPROC>(&recorded_device);
    }
    if (!found) SetLastError(ERROR_PROC_NOT_FOUND);
    return reinterpret_cast<FARPROC>(found);
}
LONG WINAPI no_physical_pages() { return static_cast<LONG>(0xC0000002); } // STATUS_NOT_IMPLEMENTED: the driver then allocates
void* WINAPI map_physical_pages() { SetLastError(ERROR_NOT_SUPPORTED); return nullptr; } // only follows the call above
HMODULE WINAPI load_library_now(LPCWSTR name) { return load_library(name, nullptr, 0); }
UINT32 WINAPI console_type() { return 1; } // the first Xbox One, as the request above tells
BOOL WINAPI keep_affinity() { return TRUE; } // console cores have no fixed counterpart here

// ---- kernel calls made without a library
UINT64 done(void*) { return 0; }
UINT64 submit_graphics(const UINT64* pair) { // draw engine, constant engine: address in 44 bits, then the size
    const auto part = [&](int i) { return Commands{pair[i] & 0xFFFFFFFFFFFull, static_cast<Word>(pair[i] >> 44)}; };
    submit(part(0), part(1));
    return 0;
}
struct PresentRecord { UINT32 enabled[2], kind[2]; UINT64 address[2]; UINT32 width[2], height[2], pitch[2], rest[2]; };
static_assert(offsetof(PresentRecord, address) == 0x10 && offsetof(PresentRecord, height) == 0x28);
template <std::size_t buffers> // where the numbers of the display's buffers are; the options and the interval are at fixed distances
UINT64 present_planes(const PresentRecord* record) {
    static std::atomic<bool> reported{false};
    if (record->enabled[0]) { // the frame before this one leaves the screen
        static std::mutex guard;
        static UINT32 shown = 32, left[32]{};
        const std::lock_guard lock(guard);
        Frame frame{record->address[0], record->width[0], record->height[0]};
        if (shown < 32) frame.replaced = {reinterpret_cast<UINT64>(display_counters() + shown), ++left[shown]};
        shown = reinterpret_cast<const UINT32*>(record)[buffers / 4];
        frame.interval = reinterpret_cast<const UINT32*>(record)[(buffers + 0x60) / 4];
        const UINT32 options = reinterpret_cast<const UINT32*>(record)[(buffers - 0x10) / 4]; // 2 and 4: 0x200000 and 0x400000 of the swap chain
        frame.srgb_to_709 = options & 2;
        static bool told = false;
        if ((options & 4) && !std::exchange(told, true)) std::fprintf(stderr, "xone-era: original driver: unsupported display option 0x400000\n");
        present(frame);
    }
    if (record->enabled[1] && !reported.exchange(true)) std::fprintf(stderr, "xone-era: original driver: unsupported second display plane\n");
    return 0;
}
template <unsigned number> UINT64 unsupported_call() {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true)) std::fprintf(stderr, "xone-era: original driver: unsupported kernel call 0x%X\n", number);
    return 0xC0000002;
}
struct CopyRecord { UINT64 commands, reserved; UINT32 words, unused, engine; };
UINT64 submit_copy_engine(const CopyRecord* record) {
    submit_copies(record->engine, {record->commands & 0xFFFFFFFFFFFull, record->words});
    return 0;
}
// The kernel's numbers change from one revision of the driver to the next; what they ask for stays.
struct Answer { UINT32 number; void* answer; };
#define UNSUPPORTED(n) Answer{n, reinterpret_cast<void*>(&unsupported_call<n>)}
const Answer first_answers[]{
    {0x1000, reinterpret_cast<void*>(&done)}, {0x1002, reinterpret_cast<void*>(&done)}, {0x1012, reinterpret_cast<void*>(&done)}, // address space choice, device set-up and end
    {0x100F, reinterpret_cast<void*>(&done)}, // compute queue set-up
    {0x1007, reinterpret_cast<void*>(&submit_graphics)}, {0x1008, reinterpret_cast<void*>(&submit_copy_engine)}, {0x1011, reinterpret_cast<void*>(&present_planes<0x48>)},
    UNSUPPORTED(0x1001), UNSUPPORTED(0x1003), UNSUPPORTED(0x1004), UNSUPPORTED(0x1005), UNSUPPORTED(0x1006), UNSUPPORTED(0x1009), UNSUPPORTED(0x100A), UNSUPPORTED(0x100D), UNSUPPORTED(0x100E), UNSUPPORTED(0x1010)};
const Answer later_answers[]{
    {0x1000, reinterpret_cast<void*>(&done)}, {0x1002, reinterpret_cast<void*>(&done)}, {0x1005, reinterpret_cast<void*>(&done)}, {0x100A, reinterpret_cast<void*>(&done)}, {0x1021, reinterpret_cast<void*>(&done)},
    {0x101B, reinterpret_cast<void*>(&done)},
    {0x100D, reinterpret_cast<void*>(&submit_graphics)}, {0x100E, reinterpret_cast<void*>(&submit_copy_engine)}, {0x1020, reinterpret_cast<void*>(&present_planes<0x50>)},
    UNSUPPORTED(0x1001), UNSUPPORTED(0x1003), UNSUPPORTED(0x1004), UNSUPPORTED(0x100B), UNSUPPORTED(0x100C), UNSUPPORTED(0x100F), UNSUPPORTED(0x1010), UNSUPPORTED(0x1011), UNSUPPORTED(0x1012), UNSUPPORTED(0x1015), UNSUPPORTED(0x101A)};
#undef UNSUPPORTED
struct Caller { std::string_view sha256; std::span<const Answer> answers; }; // a file that calls the kernel directly
const Caller callers[]{
    {"bca2d2d3dff9bd88926e5a2603bacbbcc203e67af77ce092db654ad7daa772f1", first_answers}, {"77a8812416b63ab0ba12390452519f4a4b00005561e31e43213bc8a2555a9d30", first_answers},
    {"7c8073e090b018990e59423253383563c0f30be16b81efef60929cee3f82c678", later_answers}, {"ff5bcb016200f22bf23b7adc5a6027564c83a45d89eb389b38db9ac41ef4b588", later_answers}};
} // namespace

void choose(const std::filesystem::path& system32) {
    wchar_t value[2]{};
    if (GetEnvironmentVariableW(L"XONE_ERA_ORIGINAL_DRIVER", value, 2) == 1 && (value[0] == L'0' || value[0] == L'1')) { wanted = value[0] == L'1'; return; }
    for (const std::string_view name : {"d3d11_x.dll", "umd.dll", "sc_dll.dll"}) { // the files whose contract changes with the revision
        std::ifstream in(detail::file_path(system32 / name), std::ios::binary);
        if (!in) return; // a package without this driver
        const std::vector<std::uint8_t> file{std::istreambuf_iterator<char>(in), {}};
        detail::Sha256 hash;
        hash.update(file);
        const std::string identity = hash.finish();
        if (name == "sc_dll.dll" ? compiler_revision(identity) : std::ranges::find(callers, identity, &Caller::sha256) != std::end(callers)) continue;
        std::fprintf(stderr, "xone-era: original driver: %.*s (sha256 %.16s) is not a verified revision; the runtime's own Direct3D binding serves this title\n",
                     int(name.size()), name.data(), identity.c_str());
        return;
    }
    wanted = true;
}
bool enabled() { return wanted; }

bool driver_library(std::string_view library) {
    return std::any_of(std::begin(driver_files), std::end(driver_files), [&](std::string_view known) { return same_library(known, library); });
}

void* resolve_driver_import(const ImportRequest& request) {
    static const std::pair<std::string_view, void*> answers[]{
        {"CreateFileW", reinterpret_cast<void*>(&open_file)}, {"CloseHandle", reinterpret_cast<void*>(&close_handle)}, {"DeviceIoControl", reinterpret_cast<void*>(&device_control)},
        {"GetFileAttributesW", reinterpret_cast<void*>(&file_attributes)}, {"LoadLibraryExW", reinterpret_cast<void*>(&load_library)}, {"GetProcAddress", reinterpret_cast<void*>(&procedure)},
        {"LoadLibraryW", reinterpret_cast<void*>(&load_library_now)}, {"GetConsoleType", reinterpret_cast<void*>(&console_type)},
        {"VirtualQuery", reinterpret_cast<void*>(&query_memory)}, {"NtQueryUserPhysicalPages", reinterpret_cast<void*>(&no_physical_pages)}, {"MapTitlePhysicalPages", reinterpret_cast<void*>(&map_physical_pages)},
        {"SetThreadAffinityMask", reinterpret_cast<void*>(&keep_affinity)}};
    for (const auto& [name, address] : answers) if (request.name == name) return address;
    if (void* const observed = resolve_compiler_import(request)) return observed;
    // Timers and file mappings of the driver's own bookkeeping mean the same on Windows.
    for (const auto name : {"RtlCreateTimerQueue", "RtlCreateTimer", "RtlUpdateTimer", "RtlDeleteTimer", "NtDelayExecution", "NtSetTimerResolution"})
        if (request.name == name) return reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
    for (const auto name : {"CreateFileMappingW", "MapViewOfFileEx", "UnmapViewOfFile", "GetFileSize", "GetSystemDirectoryW", "TerminateThread", "GetCurrentProcessorNumber", "SetNamedPipeHandleState", "K32EnumProcessModulesEx", "K32GetModuleFileNameExW"})
        if (request.name == name) return reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name));
    return nullptr;
}

bool bind_driver_image(std::string_view library, std::string_view sha256, std::uint8_t* base, std::size_t size) {
    // mov r10, rcx; mov eax, number; syscall; ret. Windows would run its own call of that number, so none may stay.
    constexpr std::uint8_t start[]{0x4C, 0x8B, 0xD1, 0xB8}, call[]{0x0F, 0x05};
    unsigned found = 0;
    if (same_library("sc_dll.dll", library) && !compiler_revision(sha256)) { std::fprintf(stderr, "xone-era: %.*s: results of this revision are not verified\n", int(library.size()), library.data()); return false; }
    const auto* const caller = std::ranges::find(callers, sha256, &Caller::sha256);
    for (std::size_t i = 0; i + 16 <= size;) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(base + i, &region, sizeof region)) return false;
        const std::size_t end = (std::min)(size, static_cast<std::size_t>(static_cast<std::uint8_t*>(region.BaseAddress) + region.RegionSize - base));
        if (region.Protect != PAGE_EXECUTE_READ && region.Protect != PAGE_EXECUTE_READWRITE) { i = end; continue; }
        for (; i + 12 <= end; ++i) {
            if (std::memcmp(base + i, start, sizeof start) || std::memcmp(base + i + 8, call, sizeof call)) continue;
            if (caller == std::end(callers)) { std::fprintf(stderr, "xone-era: %.*s: kernel calls of this revision are not verified\n", int(library.size()), library.data()); return false; }
            UINT32 number = 0;
            std::memcpy(&number, base + i + 4, 4);
            const auto known = std::ranges::find(caller->answers, number, &Answer::number);
            void* const answer = known == caller->answers.end() ? reinterpret_cast<void*>(&unsupported_call<0>) : known->answer;
            std::uint8_t jump[12]{0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0}; // mov rax, answer; jmp rax
            std::memcpy(jump + 2, &answer, 8);
            DWORD old = 0;
            if (!VirtualProtect(base + i, sizeof jump, PAGE_READWRITE, &old)) return false;
            std::memcpy(base + i, jump, sizeof jump);
            VirtualProtect(base + i, sizeof jump, old, &old);
            FlushInstructionCache(GetCurrentProcess(), base + i, sizeof jump);
            ++found;
        }
        i = end;
    }
    if (found) std::fprintf(stderr, "xone-era: %.*s: %u kernel calls answered by the runtime\n", int(library.size()), library.data(), found);
    return true;
}
} // namespace xboxone::era::graphics::original
