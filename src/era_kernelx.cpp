// SPDX-License-Identifier: BSD-3-Clause
#include "xboxone_native/era_loader.h"
#include "era_memory.h"
#include "era_audio.h"
#include "era_display.h"
#include "era_winrt_classes.h"
#include "xboxone_native/appmodel.h"
#include "file_path.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <climits>
#include <iterator>
#include <map>
#include <set>
#include <mutex>
#include <new>
#include <string>
#include <string_view>

namespace xboxone::era {
namespace {

// Same-name Win32 exports with identical ABI and semantics for a title process.
// Memory (Virtual*), device, file-deletion and Xbox-only exports are absent on
// purpose: they need title-memory/storage contracts, not a host forward.
constexpr std::string_view forwarded[]{
    "GetProcessAffinityMask", "SetProcessAffinityMask", "SetThreadIdealProcessorEx", "SuspendThread",
    "CreateFiber", "DeleteFiber", "ConvertThreadToFiber", "ConvertFiberToThread", "SwitchToFiber",
    "FindFirstFileExA", "FindNextFileA", "FindClose", "GetDiskFreeSpaceExW",
    "CompareFileTime", "CreateEventA", "CreateEventExW", "CreateIoCompletionPort", "CreateMutexA",
    "CreateSemaphoreExW", "DebugBreak", "FileTimeToLocalFileTime", "GetFileAttributesExA",
    "GetFileAttributesExW", "GetFileInformationByHandleEx", "GetFileSizeEx", "GetOverlappedResultEx",
    "GetQueuedCompletionStatus", "GetThreadPriority", "GetThreadTimes", "LocaleNameToLCID",
    "MultiByteToWideChar", "OpenThread", "PostQueuedCompletionStatus", "RaiseException",
    "SetFilePointer", "SetFilePointerEx", "WaitForMultipleObjectsEx", "WideCharToMultiByte",
    "AcquireSRWLockExclusive", "AcquireSRWLockShared", "CloseHandle", "CreateEventW", "CreateMutexW",
    "CreateSemaphoreW", "CreateThread", "DecodePointer", "DeleteCriticalSection", "DuplicateHandle",
    "EncodePointer", "EnterCriticalSection", "EventRegister", "EventUnregister", "EventWrite", "ExitProcess",
    "ExitThread", "FileTimeToSystemTime", "FlsAlloc", "FlsFree", "FlsGetValue", "FlsSetValue", "FormatMessageW",
    "FreeLibrary", "GetCurrentProcess", "GetCurrentProcessId", "GetCurrentThread", "GetCurrentThreadId",
    "GetDateFormatEx", "GetExitCodeThread", "GetLastError", "GetLocalTime", "GetProcAddress", "GetProcessHeap",
    "GetStartupInfoW", "GetSystemTime", "GetSystemTimeAsFileTime", "GetTickCount", "GetTickCount64",
    "GetTimeFormatEx", "GetUserDefaultLocaleName", "HeapAlloc", "HeapFree", "HeapReAlloc", "HeapSize",
    "InitializeConditionVariable", "InitializeCriticalSection", "InitializeCriticalSectionAndSpinCount",
    "InitializeCriticalSectionEx", "InitializeSListHead", "InitializeSRWLock", "IsDebuggerPresent",
    "IsProcessorFeaturePresent", "LeaveCriticalSection", "LoadLibraryExW", "OutputDebugStringA",
    "OutputDebugStringW", "QueryPerformanceCounter", "QueryPerformanceFrequency", "ReleaseMutex",
    "ReleaseSRWLockExclusive", "ReleaseSRWLockShared", "ReleaseSemaphore", "ResetEvent", "ResumeThread",
    "RtlCaptureContext", "RtlLookupFunctionEntry", "RtlVirtualUnwind", "SetEvent", "SetLastError",
    "SetThreadAffinityMask", "SetThreadPriority", "SetUnhandledExceptionFilter", "Sleep",
    "SleepConditionVariableCS", "SleepConditionVariableSRW", "SleepEx", "SwitchToThread", "SystemTimeToFileTime",
    "TerminateProcess", "TlsAlloc", "TlsFree", "TlsGetValue", "TlsSetValue", "TryEnterCriticalSection",
    "UnhandledExceptionFilter", "WaitForMultipleObjects", "WaitForSingleObject", "WaitForSingleObjectEx",
    "WakeAllConditionVariable", "WakeConditionVariable"};

std::atomic<HMODULE> title_module{nullptr};
std::mutex storage_mutex;
std::recursive_mutex memory_mutex;
std::condition_variable_any memory_changed;
thread_local void(*batch_drain)(void*)=nullptr;
thread_local void* batch_context=nullptr;
void drain_current_gpu_batch() {if(batch_drain)batch_drain(batch_context);}
using WatchKey = std::pair<std::uintptr_t,SIZE_T>;
struct WatchedPage;
struct BufferInputProof {
    std::vector<BYTE> bytes;
    ID3D12Device* device=nullptr; // Identity only; the cache never retains a device.
    bool published=false;
};
struct GpuWindow {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    unsigned owners = 0;
    TitleGpuResource* active = nullptr;
    std::atomic<bool>* batch_request=nullptr;
    void(*batch_notify)(void*)=nullptr;
    void* batch_notify_context=nullptr;
    void request_batch() const {
        if(batch_request && !batch_request->exchange(true) && batch_notify)batch_notify(batch_notify_context);
    }
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> recording_uploads;
    std::weak_ptr<BufferInputProof> input_proof; // Eviction only loses an optimization, never native ownership.
    TitleGpuResource* cpu = nullptr;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    std::vector<D3D12_RESOURCE_STATES> subresource_states;
    bool copied_back = false;
    bool read_only = false;
    bool preparing = false, completing = false;
    TitleTextureLayout texture;
    Microsoft::WRL::ComPtr<ID3D12Resource> upload, readback;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> rows;
    UINT64 staging_bytes = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> sample_array;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> sample_srv, sample_rtv, sample_dsv;
    std::unique_ptr<SampleTransfer> sample_transfer;
    UINT sample_srv_step = 0, sample_rtv_step = 0;
    std::vector<unsigned char> sample_linear;
    bool staged_buffer = false;
    std::unique_ptr<TextureLayoutTransfer> layout_transfer;
    std::unique_ptr<TextureLayoutTransfer> sample_layout_transfer;
    bool gpu_sample_layout_active=false,sample_layout_refused=false;
    bool gpu_layout_active = false, gpu_layout_refused = false;
    std::array<bool, 512> physical_pages{};
    bool tracked = false, resident = false, pending_cpu = false, reuse = false;
    bool sealed = false, sealed_noaccess = false; // Aggregate invalidated by any watched-page protection change.
    UINT first_mip=0; // Lowest mip covered by the tracked resident image.
    UINT resident_mip=0;
    UINT64 resident_generation=UINT64_MAX;
    // The resident image was written by the GPU; its publication stores expanded HTILE, so
    // decoding it with or without the depth block yields the same image.
    bool htile_neutral = false;
    UINT64 pending_sequence = 0; // Publication order of overlapping pending GPU images.
    std::set<WatchKey> superseded; // Shared ESRAM pages a newer image already published to CPU.
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> ordered_queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> queued_fence;
    UINT64 queued_value=0;
    bool upload_snapshot=false;
    DWORD active_thread = 0;
    TitleGpuResource tracked_resource;
    TitleGpuClearState resident_clear, active_clear;
    std::vector<WatchKey> watch_keys;
    std::vector<WatchedPage*> watch_pages; // Parallel to watch_keys; map nodes are stable while watched.
    std::vector<std::pair<std::uintptr_t,WatchedPage*>> watch_aliases;
    // coherent_aliases() result, valid while no window attaches to or detaches from watched pages.
    std::vector<GpuWindow*> alias_cache; UINT64 alias_generation = UINT64_MAX;
    // Snapshot uploads still referenced by in-flight submissions, reused once their fence passes.
    struct SpareUpload { Microsoft::WRL::ComPtr<ID3D12Resource> resource; Microsoft::WRL::ComPtr<ID3D12Fence> fence; UINT64 value = 0; };
    std::vector<SpareUpload> spare_uploads;
    struct Segment { std::shared_ptr<void> view; SIZE_T offset, length, logical; };
    std::vector<Segment> segments;
};
using GpuWindows = std::multimap<std::pair<SIZE_T, SIZE_T>, GpuWindow>;
struct CoherenceReadback {
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> timestamps;
    Microsoft::WRL::ComPtr<ID3D12Resource> timing_readback;
    UINT64 timestamp_frequency=0;
    bool timing_attempted=false;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::Wrappers::Event completed{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
    UINT64 value = 0;
};
struct GpuBacking {
    SIZE_T size;
    UINT64 residency_generation=0; // Commit, decommit or ESRAM remap invalidates the resident-mip cache.
    DWORD guest_protection = 0;
    bool retiring = false;
    UINT esram_page = UINT_MAX;
    unsigned gpu_pins = 0;
    Microsoft::WRL::ComPtr<ID3D12Heap> heap;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    Microsoft::WRL::ComPtr<IUnknown> device;
    Microsoft::WRL::Wrappers::FileHandle mapping{};
    std::shared_ptr<void> mirror;
    std::unique_ptr<CoherenceReadback> coherence;
    D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON;
    GpuWindows windows; // Canonical range; independent native aliases share ownership gates.
    // Windows that took GPU or CPU ownership since the last scan; a superset of every active/CPU
    // window, so ownership gates scan these instead of every registered window.
    std::vector<std::pair<std::pair<SIZE_T,SIZE_T>,GpuWindow*>> engaged;
    void engage(SIZE_T offset,SIZE_T bytes,GpuWindow* window) {
        for(const auto& entry:engaged)if(entry.second==window)return;
        engaged.push_back({{offset,bytes},window});
    }
    auto& engaged_windows() {
        std::erase_if(engaged,[](const auto& entry){return !entry.second->active && !entry.second->cpu;});
        return engaged;
    }
};
struct TitleRegion : GpuBacking {
    SIZE_T physical_bytes = 0;
    bool graphics;
    bool xmem = false;
    ULONGLONG attributes = 0;
    std::map<std::uintptr_t, GpuBacking> commits;
    TitleRegion(SIZE_T bytes, bool gpu) : GpuBacking{bytes}, graphics(gpu) {}
};
std::map<std::uintptr_t, TitleRegion> title_regions;
constexpr SIZE_T esram_page_bytes = 65536, esram_bytes = 32u << 20;
struct PhysicalGate {
    TitleGpuResource* gpu = nullptr; TitleGpuResource* cpu = nullptr; DWORD gpu_thread = 0;
    std::vector<TitleGpuResource*> readers; // Read-only co-owners in gpu's list; gpu stays set while any remain.
};
struct EsramPool {
    Microsoft::WRL::Wrappers::FileHandle mapping;
    std::array<PhysicalGate, 512> pages{};
} esram;
HRESULT reset_gpu_tracking(std::uintptr_t start=0,SIZE_T size=SIZE_MAX);
HRESULT reset_esram_tracking(const std::vector<UINT>& pages);
HRESULT cpu_memory_access(const void* address,SIZE_T size,bool write,bool wait=true,bool drain_batch=true);
HRESULT flush_gpu_window(GpuWindow& window,const char* reason="retire");
HRESULT drain_pending_gpu_range(std::uintptr_t start,SIZE_T size);
void detach_gpu_tracking(GpuWindow& window);
void forget_tracked_addresses(std::uintptr_t start,SIZE_T size);
constexpr UINT64 title_budget = 0x140000000ull;
UINT64 title_committed = 0; // Guarded by memory_mutex, including retiring allocations.

bool memory_capacity(UINT64 extra, UINT64* total = nullptr, UINT64* available = nullptr) {
    MEMORYSTATUSEX host{};
    host.dwLength = sizeof host;
    if (!GlobalMemoryStatusEx(&host)) return false;
    const auto limit = (std::min)(title_budget, host.ullTotalPhys);
    const auto remaining = title_committed < limit ? limit - title_committed : 0;
    const auto free = (std::min)(remaining, (std::min)(host.ullAvailPhys, host.ullAvailPageFile));
    if (total) *total = limit;
    if (available) *available = free;
    if (extra > free) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return false; }
    return true;
}

// Query only owned ordinary virtual ranges; the OS tracks partial commits/recommits.
bool committed_in_range(std::uintptr_t start, SIZE_T bytes, SIZE_T& committed) {
    committed = 0;
    const auto end = start + bytes;
    for (auto cursor = start; cursor < end;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(cursor), &info, sizeof info)) return false;
        const auto next = (std::min)(end, reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize);
        if (next <= cursor) { SetLastError(ERROR_INVALID_ADDRESS); return false; }
        if (info.State == MEM_COMMIT) committed += next - cursor;
        cursor = next;
    }
    return true;
}

struct TitleMemoryStatus {
    DWORD length, reserved;
    UINT64 total, available, legacy_used, legacy_peak, legacy_available, used, title_available;
};
static_assert(sizeof(TitleMemoryStatus) == 64 && offsetof(TitleMemoryStatus, used) == 48);
BOOL WINAPI era_TitleMemoryStatus(TitleMemoryStatus* status) {
    DWORD length = 0;
    SIZE_T read = 0;
    if (!status || !ReadProcessMemory(GetCurrentProcess(), status, &length, sizeof length, &read) ||
        read != sizeof length || length != sizeof(TitleMemoryStatus)) {
        SetLastError(ERROR_INVALID_PARAMETER); return FALSE;
    }
    std::lock_guard lock(memory_mutex);
    TitleMemoryStatus result{};
    result.length = sizeof result;
    if (!memory_capacity(0, &result.total, &result.available)) return FALSE;
    result.used = title_committed;
    result.title_available = result.available;
    SIZE_T written = 0;
    if (!WriteProcessMemory(GetCurrentProcess(), status, &result, sizeof result, &written) || written != sizeof result)
        return FALSE;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}
void* WINAPI era_XMemAllocDefault(SIZE_T size, ULONGLONG attributes);
void WINAPI era_XMemFreeDefault(void* address, ULONGLONG attributes);
using XAlloc = void* (WINAPI*)(SIZE_T, ULONGLONG);
using XFree = void (WINAPI*)(void*, ULONGLONG);
std::recursive_mutex allocation_hook_mutex;
XAlloc allocation_hook = nullptr;
XFree free_hook = nullptr;

void WINAPI era_XMemSetAllocationHooks(XAlloc allocate, XFree release) {
    std::lock_guard lock(allocation_hook_mutex);
    allocation_hook = allocate;
    free_hook = release;
}

void* WINAPI era_XMemAlloc(SIZE_T size, ULONGLONG attributes) {
    std::lock_guard lock(allocation_hook_mutex);
    if (allocation_hook) return allocation_hook(size, attributes);
    return era_XMemAllocDefault(size, attributes);
}

void WINAPI era_XMemFree(void* address, ULONGLONG attributes) {
    std::lock_guard lock(allocation_hook_mutex);
    if (free_hook) { free_hook(address, attributes); return; }
    era_XMemFreeDefault(address, attributes);
}

LPVOID WINAPI era_VirtualAlloc(LPVOID address, SIZE_T size, DWORD type, DWORD protection);
BOOL WINAPI era_VirtualFree(LPVOID address, SIZE_T size, DWORD type);

bool destroy_region(std::map<std::uintptr_t, TitleRegion>::iterator region) {
    if(region->second.graphics) {
        region->second.xmem=false;
        if(era_VirtualFree(reinterpret_cast<void*>(region->first),0,MEM_RELEASE))return true;
        region->second.xmem=true;return false;
    }
    region->second.buffer.Reset();
    region->second.heap.Reset();
    region->second.device.Reset();
    region->second.commits.clear();
    if (!VirtualFree(reinterpret_cast<void*>(region->first), 0, MEM_RELEASE)) return false;
    title_committed -= region->second.physical_bytes;
    title_regions.erase(region);
    return true;
}

void* WINAPI era_XMemAllocDefault(SIZE_T size, ULONGLONG attributes) {
    // XALLOC_ATTRIBUTES ABI: object:14, page:2, allocator:8, alignment:5, type:4.
    const auto page = (attributes >> 14) & 3;
    const auto alignment = (attributes >> 24) & 31;
    const auto type = (attributes >> 29) & 15;
    const bool audio = attributes == 0xec810000ull; // AcpHal 11295 XMem layout.
    if (!size || (attributes >> 33) || page > 1 || (type > 6 && !audio)) {
        SetLastError(ERROR_NOT_SUPPORTED); return nullptr;
    }
    constexpr SIZE_T granularity = 65536;
    if (size > SIZE_MAX - (granularity - 1)) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    const SIZE_T bytes = (size + granularity - 1) & ~(granularity - 1);
    MEM_ADDRESS_REQUIREMENTS address{};
    address.Alignment = SIZE_T{1} << (alignment < 16 ? 16 : alignment);
    if (audio) {
        // Software ACP uses real 32-bit CPU VAs as its address space. These
        // are not fabricated physical ACP addresses or a second memory pool.
        address.LowestStartingAddress = reinterpret_cast<void*>(65536);
        address.HighestEndingAddress = reinterpret_cast<void*>(ULONG_PTR(UINT32_MAX));
    } else if (type) {
        // ERA graphics virtual addresses occupy the low 40-bit window above 4 GiB.
        address.LowestStartingAddress = reinterpret_cast<void*>(0x100000000ull);
        address.HighestEndingAddress = reinterpret_cast<void*>(0xffffffffffull);
    }
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &address;
    using Allocate = decltype(&VirtualAlloc2);
    const HMODULE host = GetModuleHandleW(L"kernelbase.dll");
    const auto allocate = reinterpret_cast<Allocate>(host ? GetProcAddress(host, "VirtualAlloc2") : nullptr);
    if (!allocate) { SetLastError(ERROR_NOT_SUPPORTED); return nullptr; }
    std::lock_guard lock(memory_mutex);
    if (!memory_capacity(bytes)) return nullptr;
    // Reference 14009f370 -> 14009e4d0: graphics XMem shares the graphics/coherence registry.
    const bool graphics=type && !audio;
    void* result = allocate(GetCurrentProcess(), nullptr, bytes,
        graphics ? MEM_RESERVE | MEM_RESERVE_PLACEHOLDER : MEM_RESERVE | MEM_COMMIT,
        graphics ? PAGE_NOACCESS : PAGE_READWRITE, &parameter, 1);
    if (!result) return nullptr;
    TitleRegion region{bytes, type != 0 && !audio};
    region.physical_bytes = graphics ? 0 : bytes;
    region.xmem = true;
    region.attributes = attributes;
    try {
        title_regions.emplace(reinterpret_cast<std::uintptr_t>(result), std::move(region));
    } catch (const std::bad_alloc&) {
        VirtualFree(result, 0, MEM_RELEASE);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr;
    }
    if(graphics) {
        if(!era_VirtualAlloc(result,bytes,0x30001000,PAGE_READWRITE)) {
            const auto error=GetLastError();destroy_region(title_regions.find(reinterpret_cast<std::uintptr_t>(result)));
            SetLastError(error);return nullptr;
        }
    } else title_committed += bytes;
    return result;
}

void WINAPI era_XMemFreeDefault(void* address, ULONGLONG attributes) {
    if (!address) return;
    std::lock_guard lock(memory_mutex);
    auto region = title_regions.find(reinterpret_cast<std::uintptr_t>(address));
    // Allocation layout must match; object/allocator tags do not change backing.
    constexpr ULONGLONG layout = (3ull << 14) | (511ull << 24);
    if (region == title_regions.end() || !region->second.xmem || region->second.retiring ||
        ((attributes ^ region->second.attributes) & layout)) {
        SetLastError(ERROR_INVALID_PARAMETER); return;
    }
    if (region->second.gpu_pins || std::any_of(region->second.commits.begin(),region->second.commits.end(),
        [](const auto& entry){return entry.second.gpu_pins!=0;})) region->second.retiring = true;
    else (void)destroy_region(region);
}

void memory_error(LPVOID address, SIZE_T size, DWORD type, DWORD protection, DWORD error) {
    static std::atomic<unsigned> reports{0};
    if (reports.fetch_add(1) < 8) {
        char text[256];
        const int n = std::snprintf(text, sizeof text,
            "xone-era: VirtualAlloc address=%p size=0x%llX type=0x%lX protection=0x%lX failed Win32 %lu\n",
            address, static_cast<unsigned long long>(size), type, protection, error);
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(n), &written, nullptr);
        if (error == ERROR_INVALID_ADDRESS && address && size <= UINTPTR_MAX - reinterpret_cast<std::uintptr_t>(address)) {
            const auto end = reinterpret_cast<std::uintptr_t>(address) + size;
            auto at = reinterpret_cast<std::uintptr_t>(address);
            for (unsigned i = 0; i != 16 && at < end; ++i) {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof info)) break;
                if (info.State != MEM_FREE) {
                    const int detail = std::snprintf(text, sizeof text,
                        "xone-era: reservation conflict base=%p allocation=%p bytes=0x%llX state=0x%lX type=0x%lX\n",
                        info.BaseAddress, info.AllocationBase, static_cast<unsigned long long>(info.RegionSize), info.State, info.Type);
                    WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(detail), &written, nullptr);
                    MEMORY_BASIC_INFORMATION stack{};
                    if (VirtualQuery(&stack, &stack, sizeof stack) && stack.AllocationBase == info.AllocationBase) {
                        constexpr char message[] = "xone-era: reservation conflicts with the current host thread stack\n";
                        WriteFile(GetStdHandle(STD_ERROR_HANDLE), message, sizeof message - 1, &written, nullptr);
                    }
                    break;
                }
                const auto next = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
                if (next <= at) break;
                at = next;
            }
        }
    }
    SetLastError(error);
}

auto host_allocate2() {
    return reinterpret_cast<decltype(&VirtualAlloc2)>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2"));
}
auto host_map3() {
    return reinterpret_cast<decltype(&MapViewOfFile3)>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "MapViewOfFile3"));
}
auto host_unmap2() {
    return reinterpret_cast<decltype(&UnmapViewOfFile2)>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "UnmapViewOfFile2"));
}
bool coalesce_placeholder(void* address, SIZE_T size) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof info)) return false;
    if (info.RegionSize == size && info.BaseAddress == address) return true;
    return VirtualFree(address, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) != FALSE;
}
bool unmap_graphics_backing(std::uintptr_t address, GpuBacking& backing) {
    const HRESULT synchronized=reset_gpu_tracking(address,backing.size);
    if(FAILED(synchronized)){SetLastError(ERROR_BUSY);return false;}
    backing.buffer.Reset(); backing.heap.Reset(); backing.device.Reset();
    const auto unmap = host_unmap2();
    if (!unmap) { SetLastError(ERROR_NOT_SUPPORTED); return false; }
    if (!unmap(GetCurrentProcess(), reinterpret_cast<void*>(address), MEM_PRESERVE_PLACEHOLDER)) return false;
    forget_tracked_addresses(address,backing.size);
    backing.mapping.Close();
    backing.mirror.reset();
    return true;
}

// MEM_TITLE selects title ownership; keep the requested address/protection.
// GPU commitments retain the reservation and bind each committed span to the
// same shared CPU/GPU registry, including mapped ESRAM physical aliases.
LPVOID WINAPI era_VirtualAlloc(LPVOID address, SIZE_T size, DWORD type, DWORD protection) {
    constexpr DWORD mem_title = 0x40000000;
    constexpr DWORD mem_graphics = 0x10000000;
    constexpr DWORD supported = MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN | MEM_RESET | MEM_RESET_UNDO | MEM_WRITE_WATCH;
    const bool graphics = (type & mem_graphics) != 0;
    // Xbox's large graphics pages are 64 KiB; reservations round to that size.
    // Null addresses select a free address in the same 40-bit graphics window.
    const bool graphics_reserve = graphics && (type & MEM_LARGE_PAGES) &&
        (type & ~(mem_graphics | MEM_LARGE_PAGES)) == MEM_RESERVE &&
        !(reinterpret_cast<std::uintptr_t>(address) & 65535) &&
        (protection == PAGE_READWRITE || protection == (PAGE_READWRITE | 0x10000));
    const bool graphics_commit = address && type == (mem_graphics | MEM_LARGE_PAGES | MEM_COMMIT) &&
        !(reinterpret_cast<std::uintptr_t>(address) & 65535) &&
        (protection == PAGE_READWRITE || protection == (PAGE_READWRITE | 0x10000));
    // Combined graphics reserve+commit is the Win32 two-step on one 64 KiB-aligned reservation.
    if (graphics && size && (type & ~(mem_graphics | MEM_LARGE_PAGES)) == (MEM_RESERVE | MEM_COMMIT) && (type & MEM_LARGE_PAGES)) {
        void* reserved = era_VirtualAlloc(address, size, type & ~MEM_COMMIT, protection);
        if (reserved && !era_VirtualAlloc(reserved, size, mem_graphics | MEM_LARGE_PAGES | MEM_COMMIT, protection)) {
            const DWORD error = GetLastError(); era_VirtualFree(reserved, 0, MEM_RELEASE); SetLastError(error); return nullptr;
        }
        return reserved;
    }
    if (!size || (!graphics_reserve && !graphics_commit && (type & ~(supported | mem_title)))) {
        memory_error(address, size, type, protection, ERROR_NOT_SUPPORTED); return nullptr;
    }
    if (graphics_commit) {
        if (size > SIZE_MAX - 65535) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
        size = (size + 65535) & ~SIZE_T{65535};
    }
    std::lock_guard lock(memory_mutex);
    TitleRegion* ordinary = nullptr;
    SIZE_T extra = 0;
    if (address && !(type & MEM_RESERVE)) {
        const auto at = reinterpret_cast<std::uintptr_t>(address);
        auto region = title_regions.upper_bound(at);
        if (region == title_regions.begin()) { SetLastError(ERROR_INVALID_ADDRESS); return nullptr; }
        --region;
        const auto offset = at - region->first;
        if (offset >= region->second.size || size > region->second.size - offset) {
            SetLastError(ERROR_INVALID_ADDRESS); return nullptr;
        }
        if (graphics_commit && region->second.graphics) {
            auto& commits = region->second.commits;
            auto next = commits.lower_bound(at);
            if (next != commits.end() && next->first == at && next->second.size == size) {
                if (next->second.esram_page != UINT_MAX) { SetLastError(ERROR_INVALID_ADDRESS); return nullptr; }
                if (next->second.gpu_pins) { SetLastError(ERROR_BUSY); return nullptr; }
                if (next->second.guest_protection != protection) { SetLastError(ERROR_NOT_SUPPORTED); return nullptr; }
                return address; // The same span is already committed; preserve its bytes.
            }
            if ((next != commits.end() && size > next->first - at) ||
                (next != commits.begin() && std::prev(next)->second.size > at - std::prev(next)->first)) {
                SetLastError(ERROR_INVALID_ADDRESS); return nullptr;
            }
            if (!memory_capacity(size)) return nullptr;
            try {
                auto [entry, inserted] = commits.emplace(at, GpuBacking{size});
                if (!inserted) { SetLastError(ERROR_INVALID_ADDRESS); return nullptr; }
                entry->second.guest_protection = protection;
                const auto fail = [&]() -> void* {
                    const DWORD error = GetLastError();
                    commits.erase(entry); memory_error(address, size, type, protection, error); return nullptr;
                };
                const auto map = host_map3();
                if (!map) { SetLastError(ERROR_NOT_SUPPORTED); return fail(); }
                // Coalesce the free gap before splitting an exact placeholder.
                const auto gap_start = entry == commits.begin() ? region->first :
                    std::prev(entry)->first + std::prev(entry)->second.size;
                const auto after = std::next(entry);
                const auto gap_end = after == commits.end() ? region->first + region->second.size : after->first;
                if (!coalesce_placeholder(reinterpret_cast<void*>(gap_start), gap_end - gap_start)) return fail();
                if (at != gap_start && !VirtualFree(reinterpret_cast<void*>(gap_start), at - gap_start,
                                                    MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return fail();
                if (size != gap_end - at && !VirtualFree(address, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return fail();
                entry->second.mapping.Attach(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                    static_cast<DWORD>(static_cast<UINT64>(size) >> 32), static_cast<DWORD>(size), nullptr));
                if (!entry->second.mapping.IsValid()) return fail();
                void* result = map(entry->second.mapping.Get(), GetCurrentProcess(), address, 0, size,
                                   MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
                if (!result) return fail();
                region->second.physical_bytes += size;
                title_committed += size;
                ++region->second.residency_generation;
                return result;
            } catch (const std::bad_alloc&) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
        }
        if (region->second.graphics || graphics_commit) {
            memory_error(address, size, type, protection, ERROR_NOT_SUPPORTED); return nullptr;
        }
        if (region->second.xmem) { SetLastError(ERROR_NOT_SUPPORTED); return nullptr; }
        ordinary = &region->second;
    }
    if (!graphics_reserve && !graphics_commit && (type & MEM_COMMIT)) {
        const auto at = reinterpret_cast<std::uintptr_t>(address);
        const SIZE_T prefix = at & ((type & MEM_RESERVE) ? 65535 : 4095);
        if (size > SIZE_MAX - prefix - 4095) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
        const SIZE_T bytes = (size + prefix + 4095) & ~SIZE_T{4095};
        SIZE_T already = 0;
        if (ordinary && !committed_in_range(at - prefix, bytes, already)) return nullptr;
        extra = bytes - already;
        if (extra && !memory_capacity(extra)) return nullptr;
    }
    void* result = nullptr;
    if (graphics_reserve) {
        const auto allocate = host_allocate2();
        if (!allocate || !host_map3() || !host_unmap2()) { SetLastError(ERROR_NOT_SUPPORTED); return nullptr; }
        if (size > SIZE_MAX - 65535) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
        MEM_ADDRESS_REQUIREMENTS requirements{};
        requirements.Alignment = 65536;
        requirements.LowestStartingAddress = reinterpret_cast<void*>(0x100000000ull);
        requirements.HighestEndingAddress = reinterpret_cast<void*>(0xffffffffffull);
        MEM_EXTENDED_PARAMETER parameter{};
        parameter.Type = MemExtendedParameterAddressRequirements; parameter.Pointer = &requirements;
        result = allocate(GetCurrentProcess(), address, (size + 65535) & ~SIZE_T{65535}, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                          PAGE_NOACCESS, address ? nullptr : &parameter, address ? 0 : 1);
    } else result = VirtualAlloc(address, size, type & ~mem_title, protection);
    if (!result) memory_error(address, size, type, protection, GetLastError());
    if (result && ((type & MEM_RESERVE) || !address)) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(result, &info, sizeof info)) {
            const DWORD error = GetLastError();
            VirtualFree(result, 0, MEM_RELEASE); SetLastError(error); return nullptr;
        }
        try {
            auto [entry, inserted] = title_regions.emplace(reinterpret_cast<std::uintptr_t>(info.AllocationBase), TitleRegion{info.RegionSize, graphics});
            if (!inserted) { SetLastError(ERROR_INVALID_ADDRESS); return nullptr; }
            entry->second.physical_bytes = extra;
        } catch (const std::bad_alloc&) {
            VirtualFree(result, 0, MEM_RELEASE);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr;
        }
    }
    if (result) {
        if (ordinary) {ordinary->physical_bytes += extra;++ordinary->residency_generation;}
        title_committed += extra;
    }
    return result;
}

BOOL WINAPI era_VirtualFree(LPVOID address, SIZE_T size, DWORD type) {
    drain_current_gpu_batch();
    if(type==MEM_DECOMMIT) {
        const auto drained=drain_pending_gpu_range(reinterpret_cast<std::uintptr_t>(address),size);
        if(FAILED(drained)){SetLastError(HRESULT_CODE(drained));return FALSE;}
    }
    std::lock_guard lock(memory_mutex);
    const auto at = reinterpret_cast<std::uintptr_t>(address);
    auto region = title_regions.upper_bound(at);
    if (region == title_regions.begin()) { SetLastError(ERROR_INVALID_ADDRESS); return FALSE; }
    --region;
    const bool graphics_decommit=type==MEM_DECOMMIT && region->second.graphics;
    if ((region->second.gpu_pins && !graphics_decommit) || region->second.xmem) { SetLastError(ERROR_BUSY); return FALSE; }
    const auto offset = at - region->first;
    if ((type == MEM_RELEASE && (offset || size)) ||
        (type == MEM_DECOMMIT && (offset >= region->second.size || size > region->second.size - offset)) ||
        (type != MEM_RELEASE && type != MEM_DECOMMIT)) {
        SetLastError(ERROR_INVALID_PARAMETER); return FALSE;
    }
    if(graphics_decommit)for(const auto& [range,window]:region->second.engaged_windows()) {
        if(offset<range.first+range.second && range.first<offset+size &&
            (window->active || window->cpu || window->preparing || window->completing)) {
            SetLastError(ERROR_BUSY);return FALSE;
        }
    }
    if (!region->second.commits.empty()) {
        auto& commits = region->second.commits;
        if (type == MEM_DECOMMIT) {
            auto commit = commits.find(at);
            if (commit == commits.end() || commit->second.size != size) { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
            if (commit->second.gpu_pins) { SetLastError(ERROR_BUSY); return FALSE; }
            if (!unmap_graphics_backing(at, commit->second)) return FALSE;
            ++region->second.residency_generation;
            if (commit->second.esram_page == UINT_MAX) {
                region->second.physical_bytes -= commit->second.size;
                title_committed -= commit->second.size;
            }
            commits.erase(commit);
            return TRUE;
        }
        for (const auto& [base, commit] : commits)
            if (commit.gpu_pins) { SetLastError(ERROR_BUSY); return FALSE; }
        while (!commits.empty()) {
            auto commit = commits.begin();
            if (!unmap_graphics_backing(commit->first, commit->second)) return FALSE;
            ++region->second.residency_generation;
            if (commit->second.esram_page == UINT_MAX) {
                region->second.physical_bytes -= commit->second.size;
                title_committed -= commit->second.size;
            }
            commits.erase(commit);
        }
    }
    if (type == MEM_RELEASE && region->second.graphics && !coalesce_placeholder(address, region->second.size)) return FALSE;
    SIZE_T released = region->second.physical_bytes;
    if (type == MEM_DECOMMIT) {
        if (region->second.graphics) { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
        if (!size && offset) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        const auto start = at & ~std::uintptr_t{4095};
        const auto bytes = size ? ((size + (at - start) + 4095) & ~SIZE_T{4095}) : region->second.size;
        if (!committed_in_range(start, bytes, released)) return FALSE;
    }
    const BOOL ok = VirtualFree(address, size, type);
    if (ok) {
        title_committed -= released;
        region->second.physical_bytes -= released;
        ++region->second.residency_generation;
    }
    if (ok && type == MEM_RELEASE) {forget_tracked_addresses(region->first,region->second.size);title_regions.erase(region);}
    return ok;
}
std::wstring storage_root; // Full path ending in '\'; empty = no writable storage.

std::wstring full_path(LPCWSTR path) {
    if (!path || !*path) { SetLastError(ERROR_INVALID_PARAMETER); return {}; }
    std::wstring normalized = path;
    if (normalized.starts_with(L"\\\\?\\UNC\\")) normalized = L"\\\\" + normalized.substr(8);
    else if (normalized.starts_with(L"\\\\?\\")) normalized.erase(0, 4);
    path = normalized.c_str();
    DWORD n = GetFullPathNameW(path, 0, nullptr, nullptr);
    if (!n) return {};
    std::wstring out(n, L'\0');
    n = GetFullPathNameW(path, n, out.data(), nullptr);
    if (!n || n >= out.size()) { SetLastError(ERROR_INVALID_NAME); return {}; }
    out.resize(n);
    // Handle names are normalized to long names, while TEMP may contain 8.3 aliases.
    // Expand the existing prefix only; creation may target a missing leaf.
    std::size_t end = out.size();
    while (end > 3 && end != std::wstring::npos) {
        const auto prefix = out.substr(0, end);
        const std::wstring extended = prefix.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + prefix.substr(2) : L"\\\\?\\" + prefix;
        const DWORD capacity = GetLongPathNameW(extended.c_str(), nullptr, 0);
        if (capacity) {
            std::wstring expanded(capacity, L'\0');
            const DWORD length = GetLongPathNameW(extended.c_str(), expanded.data(), capacity);
            if (!length || length >= capacity) return {};
            expanded.resize(length);
            if (expanded.starts_with(L"\\\\?\\UNC\\")) expanded = L"\\\\" + expanded.substr(8);
            else if (expanded.starts_with(L"\\\\?\\")) expanded.erase(0, 4);
            out = expanded + out.substr(end);
            break;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return {};
        end = out.rfind(L'\\', end - 1);
    }
    return out;
}

DWORD path_attributes(const std::wstring& path) {
    const std::wstring extended = path.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + path.substr(2) : L"\\\\?\\" + path;
    return GetFileAttributesW(extended.c_str());
}

// Title file mutations stay inside the writable title root. Outside it (the
// read-only package or any host path) they fail like a read-only volume.
// Reparse points under the root are refused so a junction cannot escape it.
bool inside_storage(const std::wstring& full) {
    std::wstring root;
    {
        std::lock_guard lock(storage_mutex);
        root = storage_root;
    }
    if (root.empty() || full.size() <= root.size() ||
        CompareStringOrdinal(full.c_str(), static_cast<int>(root.size()), root.c_str(),
                             static_cast<int>(root.size()), TRUE) != CSTR_EQUAL)
        return false;
    // Reject streams and reparse points, including the configured root itself.
    if (full.find(L':', 2) != std::wstring::npos) return false;
    for (std::size_t at = full.find(L'\\', 3); at != std::wstring::npos; at = full.find(L'\\', at + 1)) {
        const DWORD attributes = path_attributes(full.substr(0, at));
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            // Reference save recovery distinguishes an unpublished/missing path
            // from denied access. Let the real file API report missing parents.
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
        } else if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return false;
    }
    const DWORD attributes = path_attributes(full);
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    return true;
}

std::wstring wide_path(LPCSTR path) {
    if (!path) { SetLastError(ERROR_INVALID_PARAMETER); return {}; }
    const int n = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    if (!n) return {};
    std::wstring out(n, L'\0');
    if (!MultiByteToWideChar(CP_ACP, 0, path, -1, out.data(), n)) return {};
    out.resize(n - 1);
    return out;
}

bool writable_path(LPCWSTR path) {
    const auto full = full_path(path);
    if (full.empty()) return false;
    if (inside_storage(full)) return true;
    SetLastError(ERROR_ACCESS_DENIED);
    return false;
}

bool writable_handle(HANDLE handle) {
    DWORD n = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n) return false;
    std::wstring path(n, L'\0');
    n = GetFinalPathNameByHandleW(handle, path.data(), n, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= path.size()) return false;
    path.resize(n);
    return writable_path(path.c_str());
}

// The guest temporary volume belongs to the session, never the host's T: drive.
std::wstring title_path(LPCWSTR path) {
    if (!path || !*path) { SetLastError(ERROR_INVALID_PARAMETER); return {}; }
    std::wstring guest = path;
    // XAML content URIs such as /Media/UI/Videos/... are package-rooted,
    // not paths at the root of the host's current drive.
    if(guest.front()==L'/' && !guest.starts_with(L"//")) {
        const auto root=title_package_root();
        if(root.empty()){SetLastError(ERROR_ACCESS_DENIED);return {};}
        try {
            const auto name=std::filesystem::path(guest.substr(1)).generic_u8string();
            std::filesystem::path relative;
            if(!appmodel::package_relative_path(std::string(name.begin(),name.end()),relative)) {
                SetLastError(ERROR_INVALID_NAME);return {};
            }
            auto full=std::filesystem::path(root);
            for(const auto& component:relative) {
                full/=component;
                const auto attributes=GetFileAttributesW(detail::file_path(full).c_str());
                if(attributes!=INVALID_FILE_ATTRIBUTES && (attributes&FILE_ATTRIBUTE_REPARSE_POINT)) {
                    SetLastError(ERROR_ACCESS_DENIED);return {};
                }
            }
            return detail::file_path(full).wstring();
        } catch(const std::filesystem::filesystem_error&) {SetLastError(ERROR_INVALID_NAME);return {};}
    }
    if (guest.starts_with(L"\\\\?\\")) guest.erase(0, 4);
    if (guest.size() < 2 || (guest[0] != L'T' && guest[0] != L't') || guest[1] != L':') return path;
    if (guest.size() < 3 || (guest[2] != L'\\' && guest[2] != L'/')) {
        SetLastError(ERROR_INVALID_NAME); return {};
    }
    std::wstring root;
    { std::lock_guard lock(storage_mutex); root = storage_root; }
    if (root.empty()) { SetLastError(ERROR_ACCESS_DENIED); return {}; }
    const auto volume = root + L"temp";
    const auto candidate = volume + L"\\" + guest.substr(3);
    std::wstring full;
    const auto wildcard = candidate.find_first_of(L"*?");
    if (wildcard != std::wstring::npos) {
        const auto separator = candidate.find_last_of(L"\\/");
        if (wildcard < separator) { SetLastError(ERROR_INVALID_NAME); return {}; }
        full = full_path(candidate.substr(0, separator).c_str());
        if (!full.empty()) full += L"\\" + candidate.substr(separator + 1);
    } else full = full_path(candidate.c_str());
    if (full.empty()) return {};
    while (full.size() > volume.size() && full.back() == L'\\') full.pop_back();
    if (full.size() < volume.size() ||
        CompareStringOrdinal(full.c_str(), static_cast<int>(volume.size()), volume.c_str(),
                             static_cast<int>(volume.size()), TRUE) != CSTR_EQUAL ||
        (full.size() > volume.size() && full[volume.size()] != L'\\') || !inside_storage(volume)) {
        SetLastError(ERROR_ACCESS_DENIED); return {};
    }
    if (!CreateDirectoryW(volume.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    if (!inside_storage(full)) { SetLastError(ERROR_ACCESS_DENIED); return {}; }
    return full;
}

HANDLE WINAPI era_CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                              DWORD disposition, DWORD flags, HANDLE template_file) {
    struct OpenTrace {
        LPCWSTR path; DWORD access,disposition; void* caller; HANDLE file=INVALID_HANDLE_VALUE;
        ~OpenTrace() {
            const DWORD error=GetLastError();
            static const bool enabled=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TRACE_IO",value,2)==1 && value[0]==L'1';}();
            static std::atomic<UINT> observations{0};
            static std::atomic<UINT> late_observations{0};
            if(enabled && (observations.fetch_add(1)<256 ||
                ((file==INVALID_HANDLE_VALUE || (path && std::wstring_view(path).ends_with(L".bk2"))) && late_observations.fetch_add(1)<64)))
                std::fprintf(stderr,"xone-era: content open caller=%p access=0x%lX disposition=%lu handle=%p error=%lu path=%ls\n",caller,access,disposition,file,error,path ? path : L"<null>");
            SetLastError(error);
        }
    } trace{path,access,disposition,_ReturnAddress()};
    const auto translated = title_path(path);
    if (translated.empty()) return INVALID_HANDLE_VALUE;
    path = translated.c_str();
    constexpr DWORD mutation = GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED | DELETE | WRITE_DAC | WRITE_OWNER |
                               FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;
    if (((access & mutation) || disposition != OPEN_EXISTING || (flags & FILE_FLAG_DELETE_ON_CLOSE)) &&
        !writable_path(path)) return INVALID_HANDLE_VALUE;
    const HANDLE file=CreateFileW(path, access, share, security, disposition, flags, template_file);
    trace.file=file;
    const DWORD error=GetLastError();
    if(file==INVALID_HANDLE_VALUE && stop_on_missing_service() && (error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND)) {
        static std::atomic<UINT> missing_files{0};
        if(missing_files.fetch_add(1)<8) std::fprintf(stderr,"xone-era: content open failed Win32 %lu path %ls\n",error,path ? path : L"<null>");
    }
    SetLastError(error);
    return file;
}

HANDLE WINAPI era_CreateFileA(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                              DWORD disposition, DWORD flags, HANDLE template_file) {
    const auto wide = wide_path(path);
    if (wide.empty()) return INVALID_HANDLE_VALUE;
    return era_CreateFileW(wide.c_str(), access, share, security, disposition, flags, template_file);
}
FARPROC WINAPI era_GetProcAddress(HMODULE module,LPCSTR name) {
    if (const auto audio = resolve_xaudio2_export(module,name)) return audio;
    return GetProcAddress(module,name);
}

HANDLE WINAPI era_CreateFile2(LPCWSTR path, DWORD access, DWORD share, DWORD disposition,
                              LPCREATEFILE2_EXTENDED_PARAMETERS parameters) {
    if (parameters && parameters->dwSize != sizeof(*parameters)) {
        SetLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE;
    }
    return era_CreateFileW(path, access, share, parameters ? parameters->lpSecurityAttributes : nullptr,
        disposition, parameters ? parameters->dwFileAttributes | parameters->dwFileFlags | parameters->dwSecurityQosFlags : 0,
        parameters ? parameters->hTemplateFile : nullptr);
}

BOOL WINAPI era_WriteFile(HANDLE file, LPCVOID buffer, DWORD size, LPDWORD written, LPOVERLAPPED operation) {
    if (!writable_handle(file)) return FALSE;
    auto hr=cpu_memory_access(buffer,size,false);
    if(SUCCEEDED(hr) && written)hr=cpu_memory_access(written,sizeof *written,true);
    if(SUCCEEDED(hr) && operation)hr=cpu_memory_access(operation,sizeof *operation,true);
    if(FAILED(hr)){SetLastError(hr==E_PENDING ? ERROR_BUSY : HRESULT_FACILITY(hr)==FACILITY_WIN32 ? HRESULT_CODE(hr) : ERROR_GEN_FAILURE);return FALSE;}
    return WriteFile(file, buffer, size, written, operation);
}
BOOL WINAPI era_ReadFile(HANDLE file,LPVOID buffer,DWORD size,LPDWORD read,LPOVERLAPPED operation) {
    auto hr=cpu_memory_access(buffer,size,true);
    if(SUCCEEDED(hr) && read)hr=cpu_memory_access(read,sizeof *read,true);
    if(SUCCEEDED(hr) && operation)hr=cpu_memory_access(operation,sizeof *operation,true);
    if(FAILED(hr)){SetLastError(hr==E_PENDING ? ERROR_BUSY : HRESULT_FACILITY(hr)==FACILITY_WIN32 ? HRESULT_CODE(hr) : ERROR_GEN_FAILURE);return FALSE;}
    return ReadFile(file,buffer,size,read,operation);
}

BOOL WINAPI era_FlushFileBuffers(HANDLE file) {
    return writable_handle(file) ? FlushFileBuffers(file) : FALSE;
}

BOOL WINAPI era_SetEndOfFile(HANDLE file) {
    return writable_handle(file) ? SetEndOfFile(file) : FALSE;
}

BOOL WINAPI era_CreateDirectoryW(LPCWSTR path, LPSECURITY_ATTRIBUTES security) {
    const auto translated = title_path(path);
    return !translated.empty() && writable_path(translated.c_str()) && CreateDirectoryW(translated.c_str(), security);
}

BOOL WINAPI era_CreateDirectoryA(LPCSTR path, LPSECURITY_ATTRIBUTES security) {
    const auto wide = wide_path(path);
    return !wide.empty() && era_CreateDirectoryW(wide.c_str(), security);
}

BOOL WINAPI era_RemoveDirectoryA(LPCSTR path) {
    const auto wide = wide_path(path);
    const auto translated = wide.empty() ? std::wstring{} : title_path(wide.c_str());
    return !translated.empty() && writable_path(translated.c_str()) && RemoveDirectoryW(translated.c_str());
}

BOOL WINAPI era_MoveFileExW(LPCWSTR source, LPCWSTR destination, DWORD flags) {
    const auto from = title_path(source);
    if (from.empty()) return FALSE;
    const auto to = title_path(destination);
    if (to.empty()) return FALSE;
    source = from.c_str(); destination = to.c_str();
    if (!writable_path(source) || !writable_path(destination)) return FALSE;
    // Deferred moves escape the session's storage lifetime.
    if (flags & MOVEFILE_DELAY_UNTIL_REBOOT) { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
    return MoveFileExW(source, destination, flags);
}

BOOL WINAPI era_DeleteFileW(LPCWSTR path) {
    if (!path || !*path) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const auto translated = title_path(path);
    if (translated.empty()) return FALSE;
    const std::wstring full = full_path(translated.c_str());
    if (full.empty()) return FALSE; // GetFullPathNameW set the error.
    if (!inside_storage(full)) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    return DeleteFileW(full.c_str());
}

BOOL WINAPI era_DeleteFileA(LPCSTR path) {
    const auto wide = wide_path(path);
    return !wide.empty() && era_DeleteFileW(wide.c_str());
}

BOOL WINAPI era_GetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID data) {
    const auto translated = title_path(path);
    return !translated.empty() && GetFileAttributesExW(translated.c_str(), level, data);
}
BOOL WINAPI era_GetFileAttributesExA(LPCSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID data) {
    const auto wide = wide_path(path);
    return !wide.empty() && era_GetFileAttributesExW(wide.c_str(), level, data);
}
BOOL WINAPI era_GetDiskFreeSpaceExW(LPCWSTR path, PULARGE_INTEGER available, PULARGE_INTEGER total, PULARGE_INTEGER free) {
    if (!path) return GetDiskFreeSpaceExW(path, available, total, free);
    const auto translated = title_path(path);
    return !translated.empty() && GetDiskFreeSpaceExW(translated.c_str(), available, total, free);
}
HANDLE WINAPI era_FindFirstFileExA(LPCSTR path, FINDEX_INFO_LEVELS level, LPVOID data,
                                  FINDEX_SEARCH_OPS search, LPVOID filter, DWORD flags) {
    const auto wide = wide_path(path);
    const auto translated = wide.empty() ? std::wstring{} : title_path(wide.c_str());
    if (translated.empty()) return INVALID_HANDLE_VALUE;
    if (!data || (level != FindExInfoStandard && level != FindExInfoBasic)) {
        SetLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE;
    }
    WIN32_FIND_DATAW found{};
    const HANDLE handle = FindFirstFileExW(translated.c_str(), level, &found, search, filter, flags);
    if (handle == INVALID_HANDLE_VALUE) return handle;
    const DWORD error = GetLastError();
    auto* result = static_cast<WIN32_FIND_DATAA*>(data);
    static_assert(offsetof(WIN32_FIND_DATAA, cFileName) == offsetof(WIN32_FIND_DATAW, cFileName));
    std::memcpy(result, &found, offsetof(WIN32_FIND_DATAA, cFileName));
    if (!WideCharToMultiByte(CP_ACP, 0, found.cFileName, -1, result->cFileName, MAX_PATH, nullptr, nullptr) ||
        !WideCharToMultiByte(CP_ACP, 0, found.cAlternateFileName, -1, result->cAlternateFileName, 14, nullptr, nullptr)) {
        const DWORD conversion_error = GetLastError(); FindClose(handle); SetLastError(conversion_error);
        return INVALID_HANDLE_VALUE;
    }
    SetLastError(error);
    return handle;
}

// ERA semantics: the title is the process image, so NULL names the title, not
// the launcher. Named lookups are host modules.
HMODULE WINAPI era_GetModuleHandleW(LPCWSTR name) {
    if (!name) {
        if (HMODULE title = title_module.load()) return title;
    }
    return GetModuleHandleW(name);
}

} // namespace

HRESULT prepare_title_cpu_access(const void* address,std::size_t bytes,bool write) {
    drain_current_gpu_batch();
    return cpu_memory_access(address,bytes,write);
}
void set_title_gpu_batch_drain(void(*drain)(void*),void* context) {batch_drain=drain;batch_context=context;}

HRESULT map_title_esram(UINT flags, void* address, UINT pages, const UINT* page_list) {
    drain_current_gpu_batch();
    const SIZE_T unit = flags == 1 ? esram_page_bytes : flags == 2 ? SIZE_T{4} << 20 : 0;
    if (!unit || !address || !pages || pages > esram_bytes / unit || reinterpret_cast<std::uintptr_t>(address) % unit)
        return E_INVALIDARG;
    try {
        std::vector<UINT> input(pages);
        SIZE_T read = 0;
        if (page_list && (!ReadProcessMemory(GetCurrentProcess(), page_list, input.data(), input.size() * sizeof(UINT), &read) ||
            read != input.size() * sizeof(UINT))) return E_INVALIDARG;
        if (page_list && std::any_of(input.begin(), input.end(), [unit](UINT page) { return page >= esram_bytes / unit; })) return E_INVALIDARG;
        const auto at = reinterpret_cast<std::uintptr_t>(address);
        const SIZE_T bytes = pages * unit;
        std::unique_lock lock(memory_mutex);
        struct Change { std::uintptr_t address; UINT before, after; bool changed = false; };
        std::vector<Change> changes;
        std::map<std::uintptr_t, GpuBacking> staged;
        decltype(title_regions)::iterator region;
        // A GPU interval of another thread is transient; console creation does not fail for it.
        bool waitable = false;
        const auto validate = [&]() -> HRESULT {
            changes.clear(); staged.clear(); waitable = false;
            region = title_regions.upper_bound(at);
            if (region == title_regions.begin()) return HRESULT_FROM_WIN32(ERROR_INVALID_ADDRESS);
            --region;
            if (!region->second.graphics || region->second.xmem || at - region->first >= region->second.size ||
                bytes > region->second.size - (at - region->first)) return HRESULT_FROM_WIN32(ERROR_INVALID_ADDRESS);
            for (const auto& [range, window] : region->second.windows)
                if ((window.active || window.cpu) && at - region->first < range.first + range.second &&
                    range.first < at - region->first + bytes) {
                    window.request_batch();
                    waitable = !window.cpu && window.active_thread != GetCurrentThreadId();
                    return HRESULT_FROM_WIN32(ERROR_BUSY);
                }
            changes.reserve(bytes / esram_page_bytes);
            for (SIZE_T offset = 0; offset < bytes; offset += esram_page_bytes) {
                const auto target = at + offset;
                auto found = region->second.commits.upper_bound(target);
                UINT before = UINT_MAX;
                if (found != region->second.commits.begin()) {
                    --found;
                    if (target - found->first < found->second.size) {
                        if (found->first != target || found->second.size != esram_page_bytes || found->second.esram_page == UINT_MAX)
                            return HRESULT_FROM_WIN32(ERROR_INVALID_ADDRESS);
                        if (found->second.gpu_pins) return HRESULT_FROM_WIN32(ERROR_BUSY);
                        before = found->second.esram_page;
                    }
                }
                const UINT after = page_list ? UINT((SIZE_T(input[offset / unit]) * unit + offset % unit) / esram_page_bytes) : UINT_MAX;
                for (const UINT physical : {before, after})
                    if (physical != UINT_MAX && (esram.pages[physical].gpu || esram.pages[physical].cpu)) {
                        const auto* gpu=esram.pages[physical].gpu;
                        auto* owner=gpu ? static_cast<GpuWindow*>(gpu->representation):nullptr;
                        if(owner)owner->request_batch();
                        waitable = !esram.pages[physical].cpu && esram.pages[physical].gpu_thread != GetCurrentThreadId();
                        return HRESULT_FROM_WIN32(ERROR_BUSY);
                    }
                changes.push_back({target, before, after});
                if (before == UINT_MAX && after != UINT_MAX) staged.emplace(target, GpuBacking{esram_page_bytes});
            }
            std::vector<UINT> remapped;
            for (const auto& change : changes) if (change.before != change.after)
                for (const UINT physical : {change.before, change.after}) if (physical != UINT_MAX) remapped.push_back(physical);
            if (remapped.empty()) return S_OK;
            const auto reset = reset_esram_tracking(remapped);
            waitable = reset == E_PENDING;
            return reset;
        };
        HRESULT validated = validate();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (FAILED(validated) && waitable &&
            memory_changed.wait_until(lock, deadline) != std::cv_status::timeout) validated = validate();
        if (FAILED(validated)) return validated;
        const auto map = host_map3(); const auto unmap = host_unmap2();
        if (!map || !unmap) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        if (page_list && !esram.mapping.IsValid()) {
            if (!memory_capacity(esram_bytes)) return E_OUTOFMEMORY;
            const HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(esram_bytes), nullptr);
            if (!handle) return HRESULT_FROM_WIN32(GetLastError());
            esram.mapping.Attach(handle);
            // The entire retained pool is committed once; virtual aliases cost nothing.
            title_committed += esram_bytes;
        }
        DWORD failure = 0;
        for (auto& change : changes) {
            if (change.before == change.after) continue;
            if (change.before != UINT_MAX) {
                if (!unmap(GetCurrentProcess(), reinterpret_cast<void*>(change.address), MEM_PRESERVE_PLACEHOLDER)) { failure = GetLastError(); break; }
                change.changed = true;
            } else {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(reinterpret_cast<void*>(change.address), &info, sizeof info) || info.State != MEM_RESERVE) {
                    failure = ERROR_INVALID_ADDRESS; break;
                }
                const auto start = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
                if (change.address > start && !VirtualFree(info.BaseAddress, change.address - start, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                    failure = GetLastError(); break;
                }
                if (start + info.RegionSize - change.address > esram_page_bytes &&
                    !VirtualFree(reinterpret_cast<void*>(change.address), esram_page_bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                    failure = GetLastError(); break;
                }
            }
            if (change.after != UINT_MAX && !map(esram.mapping.Get(), GetCurrentProcess(), reinterpret_cast<void*>(change.address),
                UINT64(change.after) * esram_page_bytes, esram_page_bytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
                failure = GetLastError(); break;
            }
            change.changed = true;
        }
        if (failure) {
            // Restore completed remaps before exposing the failure. No bytes in
            // the physical pool are overwritten by mapping or rollback itself.
            for (auto change = changes.rbegin(); change != changes.rend(); ++change) if (change->changed) {
                MEMORY_BASIC_INFORMATION info{};
                VirtualQuery(reinterpret_cast<void*>(change->address), &info, sizeof info);
                bool restored = info.State != MEM_COMMIT || unmap(GetCurrentProcess(), reinterpret_cast<void*>(change->address), MEM_PRESERVE_PLACEHOLDER);
                if (restored && change->before != UINT_MAX)
                    restored = map(esram.mapping.Get(), GetCurrentProcess(), reinterpret_cast<void*>(change->address),
                        UINT64(change->before) * esram_page_bytes, esram_page_bytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) != nullptr;
                if (!restored) {
                    std::fputs("xone-era: ESRAM mapping rollback failed; refusing inconsistent address state\n", stderr);
                    TerminateProcess(GetCurrentProcess(), 126);
                }
            }
            return HRESULT_FROM_WIN32(failure);
        }
        for (const auto& change : changes) {
            if (change.after == UINT_MAX) region->second.commits.erase(change.address);
            else {
                if (change.before == UINT_MAX) region->second.commits.insert(staged.extract(change.address));
                if(change.before!=change.after) region->second.commits.at(change.address).mirror.reset();
                auto& commit = region->second.commits.at(change.address);
                commit.esram_page = change.after; commit.guest_protection = PAGE_READWRITE;
            }
        }
        if(!changes.empty())++region->second.residency_generation;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

// Reference 14056ada0: reuse a live native description bound to the same pinned range.
static bool same_texture_description(const TitleTextureLayout& a,const TitleTextureLayout& b) {
    if(!a.context || !b.context || a.bytes!=b.bytes || a.alignment!=b.alignment ||
        a.tile_mode!=b.tile_mode || a.demand_coherence!=b.demand_coherence || a.streaming!=b.streaming || a.copy!=b.copy ||
        a.offsets!=b.offsets || a.sample_offsets!=b.sample_offsets || a.subresource_range!=b.subresource_range ||
        a.guest_descriptor!=b.guest_descriptor || a.stencil_descriptor!=b.stencil_descriptor)return false;
    const auto& x=a.resource_desc;const auto& y=b.resource_desc;
    return x.Dimension==y.Dimension && x.Alignment==y.Alignment && x.Width==y.Width && x.Height==y.Height &&
        x.DepthOrArraySize==y.DepthOrArraySize && x.MipLevels==y.MipLevels && x.Format==y.Format &&
        x.SampleDesc.Count==y.SampleDesc.Count && x.SampleDesc.Quality==y.SampleDesc.Quality &&
        x.Layout==y.Layout && x.Flags==y.Flags;
}
static bool same_texture_storage(const TitleTextureLayout& a,const TitleTextureLayout& b) {
    // Providers without original descriptors can only identify their own retained layout instance.
    if(a.context!=b.context && !std::any_of(a.guest_descriptor.begin(),a.guest_descriptor.end(),[](UINT32 word){return word!=0;}))return false;
    return same_texture_description(a,b);
}

// Buffer uploads and native buffers of retired windows; titles recreate transient buffers every frame.
// Buffer windows refresh native contents on every claim, so a recycled resource carries no state.
// Reference 1401bdb60 retains native buffer contents across ordered submissions.
// Validate them against ordinary CPU memory, never a write-combined upload heap.
std::vector<std::shared_ptr<BufferInputProof>> input_proofs;SIZE_T input_proof_bytes=0;
void touch_input_proof(const std::shared_ptr<BufferInputProof>& proof) {
    const auto at=std::find(input_proofs.begin(),input_proofs.end(),proof);
    if(at!=input_proofs.end())input_proofs.erase(at);
    else input_proof_bytes+=proof->bytes.size();
    input_proofs.push_back(proof);
}
std::shared_ptr<BufferInputProof> capture_input_proof(ID3D12Device* device,const void* source,SIZE_T bytes) {
    if(bytes>(32u<<20))return {};
    // Bounded across every buffer/device; expired weak proofs simply upload again.
    while(!input_proofs.empty() && (input_proofs.size()>=256 || input_proof_bytes+bytes>(64u<<20))) {
        input_proof_bytes-=input_proofs.front()->bytes.size();input_proofs.erase(input_proofs.begin());
    }
    auto proof=std::make_shared<BufferInputProof>();proof->device=device;
    proof->bytes.assign(static_cast<const BYTE*>(source),static_cast<const BYTE*>(source)+bytes);
    touch_input_proof(proof);return proof;
}
std::multimap<UINT64,GpuWindow::SpareUpload> upload_pool; UINT64 upload_pool_bytes=0;
std::multimap<std::pair<UINT64,UINT>,GpuWindow::SpareUpload> buffer_pool; UINT64 buffer_pool_bytes=0;
// shortcut: each pool keeps at most 64 MiB, evicting its largest entries first; deeper transient sets allocate.
template<class Pool,class Key> void keep_pooled(Pool& pool,UINT64& pool_bytes,const Key& key,GpuWindow::SpareUpload spare) {
    const auto width=spare.resource->GetDesc().Width;
    if(width>(64u<<20))return;
    while(pool_bytes+width>(64u<<20)) {
        const auto largest=std::prev(pool.end());
        pool_bytes-=largest->second.resource->GetDesc().Width;pool.erase(largest);
    }
    pool_bytes+=width;
    pool.emplace(key,std::move(spare));
}
void recycle_buffer_uploads(GpuWindow& window) {
    const auto keep=[](GpuWindow::SpareUpload spare) {
        const auto width=spare.resource->GetDesc().Width;keep_pooled(upload_pool,upload_pool_bytes,width,std::move(spare));
    };
    if(window.upload)keep({std::move(window.upload),window.queued_fence,window.queued_value});
    for(auto& spare:window.spare_uploads)keep(std::move(spare));
    window.spare_uploads.clear();
    if(window.resource && window.resource->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER) {
        const auto desc=window.resource->GetDesc();
        keep_pooled(buffer_pool,buffer_pool_bytes,std::make_pair(desc.Width,UINT(desc.Flags)),
            GpuWindow::SpareUpload{std::move(window.resource),window.queued_fence,window.queued_value});
    }
}
void forget_title_gpu_pools(ID3D12Device* device) {
    std::lock_guard lock(memory_mutex);
    const auto forget=[device](auto& pool,UINT64& pool_bytes) {
        for(auto at=pool.begin();at!=pool.end();) {
            Microsoft::WRL::ComPtr<ID3D12Device> owner;at->second.resource->GetDevice(IID_PPV_ARGS(&owner));
            if(owner.Get()!=device){++at;continue;}
            pool_bytes-=at->second.resource->GetDesc().Width;at=pool.erase(at);
        }
    };
    forget(upload_pool,upload_pool_bytes);forget(buffer_pool,buffer_pool_bytes);
    for(auto at=input_proofs.begin();at!=input_proofs.end();) {
        if((*at)->device!=device){++at;continue;}
        input_proof_bytes-=(*at)->bytes.size();at=input_proofs.erase(at);
    }
}
// Returns a retired buffer whose last queued use has completed on this device, or null.
Microsoft::WRL::ComPtr<ID3D12Resource> take_pooled(auto& pool,UINT64& pool_bytes,const auto& key,ID3D12Device* device,UINT64 width) {
    auto ready=pool.end(); // Most recently retired wins: equal keys keep insertion order.
    for(auto [at,end]=pool.equal_range(key);at!=end;) {
        Microsoft::WRL::ComPtr<ID3D12Device> owner;at->second.resource->GetDevice(IID_PPV_ARGS(&owner));
        const auto done=owner.Get()!=device ? UINT64_MAX : at->second.fence ? at->second.fence->GetCompletedValue() : UINT64(0);
        if(done==UINT64_MAX){pool_bytes-=width;at=pool.erase(at);continue;} // Removed or foreign device.
        if(!at->second.fence || done>=at->second.value)ready=at;
        ++at;
    }
    if(ready==pool.end())return nullptr;
    auto resource=std::move(ready->second.resource);pool_bytes-=width;pool.erase(ready);return resource;
}
static HRESULT acquire_gpu_resource(void* address, std::size_t size, ID3D12Device* device, TitleGpuResource& out,
                                    D3D12_RESOURCE_FLAGS flags, bool aligned, const TitleTextureLayout* texture) {
    if (!address || !size || !device || out.resource) return E_INVALIDARG;
    if (flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) return DXGI_ERROR_UNSUPPORTED;
    std::lock_guard lock(memory_mutex);
    const auto at = reinterpret_cast<std::uintptr_t>(address);
    auto found = title_regions.upper_bound(at);
    if (found == title_regions.begin()) return E_INVALIDARG;
    --found;
    auto base = found->first;
    auto* backing = static_cast<GpuBacking*>(&found->second);
    bool composite = false;
    if(found->second.retiring)return E_INVALIDARG;
    if (!found->second.xmem || found->second.graphics) {
        const auto offset = at - found->first;
        if (!found->second.graphics || offset >= found->second.size || size > found->second.size - offset) return E_INVALIDARG;
        if (aligned) {
            auto cursor = at;
            while (cursor < at + size) {
                auto commit = found->second.commits.upper_bound(cursor);
                // Textures may be placed over reserved pages committed later; every use
                // still requires committed pages (physical_pages), as on a GPU page fault.
                const auto next = commit == found->second.commits.end() ? at + size : (std::min)(at + size, commit->first);
                if (commit == found->second.commits.begin() ||
                    cursor - std::prev(commit)->first >= std::prev(commit)->second.size) {
                    if (!texture) return E_INVALIDARG;
                    cursor = next; continue;
                }
                --commit;
                const auto inside = cursor - commit->first;
                if (commit->second.gpu_pins) return HRESULT_FROM_WIN32(ERROR_BUSY);
                cursor += (std::min)(SIZE_T(at + size - cursor), commit->second.size - inside);
            }
            composite = true;
        } else {
            if (found->second.gpu_pins) return HRESULT_FROM_WIN32(ERROR_BUSY);
            auto commit = found->second.commits.upper_bound(at);
            if (!found->second.graphics || commit == found->second.commits.begin()) return E_INVALIDARG;
            --commit;
            if (commit->second.esram_page != UINT_MAX) return DXGI_ERROR_UNSUPPORTED; // Physical aliases use the coherent aligned path.
            base = commit->first;
            backing = &commit->second;
        }
    }
    auto& region = *backing;
    const auto offset = at - base;
    if (region.retiring || offset >= region.size || size > region.size - offset) return E_INVALIDARG;
    if (region.gpu_pins && (!aligned || region.windows.empty())) return HRESULT_FROM_WIN32(ERROR_BUSY);
    Microsoft::WRL::ComPtr<IUnknown> identity;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&identity));
    if (FAILED(hr)) return hr;
    if (region.device && region.device.Get() != identity.Get()) return DXGI_ERROR_INVALID_CALL;
    const auto canonical_flags = aligned ? D3D12_RESOURCE_FLAG_NONE : flags;
    if (region.buffer && (region.buffer->GetDesc().Flags & canonical_flags) != canonical_flags) return DXGI_ERROR_UNSUPPORTED;
    if (!region.buffer && !composite) {
        Microsoft::WRL::ComPtr<ID3D12Device3> device3;
        hr = device->QueryInterface(IID_PPV_ARGS(&device3));
        if (FAILED(hr)) return hr;
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        hr = region.mapping.IsValid() ? device3->OpenExistingHeapFromFileMapping(region.mapping.Get(), IID_PPV_ARGS(&heap)) :
            device3->OpenExistingHeapFromAddress(reinterpret_cast<void*>(base), IID_PPV_ARGS(&heap));
        if (FAILED(hr)) return hr; // Never substitute a disconnected GPU allocation.
        const auto heap_desc = heap->GetDesc();
        const auto state = heap_desc.Properties.Type == D3D12_HEAP_TYPE_UPLOAD ?
            D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON;
        if (state == D3D12_RESOURCE_STATE_GENERIC_READ && (flags || aligned)) return DXGI_ERROR_UNSUPPORTED;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = region.size;
        desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = canonical_flags;
        if (heap_desc.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)
            desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        hr = device->CreatePlacedResource(heap.Get(), 0, &desc, state, nullptr, IID_PPV_ARGS(&buffer));
        if (FAILED(hr)) return hr;
        region.heap = std::move(heap);
        region.buffer = std::move(buffer);
        region.device = std::move(identity);
        region.initial_state = state;
    }
    if (aligned) {
        if (region.initial_state != D3D12_RESOURCE_STATE_COMMON) return DXGI_ERROR_UNSUPPORTED;
        try {
            const auto key = std::make_pair(static_cast<SIZE_T>(offset), static_cast<SIZE_T>(size));
            auto window = region.windows.end();
            const auto range = region.windows.equal_range(key);
            for(auto candidate=range.first;candidate!=range.second;++candidate) {
                if(texture ? same_texture_storage(candidate->second.texture,*texture) : !candidate->second.texture.context) {
                    window=candidate;break;
                }
            }
            const bool cached=window!=region.windows.end();
            if (window == region.windows.end()) {
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                if (size > UINT64_MAX - 255) return E_INVALIDARG;
                desc.Width = (size + 255) & ~UINT64{255}; // CBVs may cover a padded final 256-byte block.
                desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
                desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; desc.Flags = flags;
                GpuWindow entry;
                entry.staged_buffer = composite && !texture;
                if (texture) { entry.texture = *texture; desc = texture->resource_desc; }
                if(!texture)entry.resource=take_pooled(buffer_pool,buffer_pool_bytes,std::make_pair(desc.Width,UINT(desc.Flags)),device,desc.Width);
                if(!entry.resource) hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                    nullptr, IID_PPV_ARGS(&entry.resource));
                if (FAILED(hr)) return hr;
                window = region.windows.emplace(key, std::move(entry));
            } else if ((window->second.resource->GetDesc().Flags & flags) != flags) return DXGI_ERROR_UNSUPPORTED;
            ++window->second.owners;
            if(texture) {
                static const bool timing=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}();
                static std::atomic<UINT> observations[2]{};
                if(timing && observations[cached ? 1:0].fetch_add(1)<16)
                    std::fprintf(stderr,"xone-era: timing texture-storage cached=%u backing=%p offset=0x%llX bytes=%zu owners=%u\n",
                        UINT(cached),reinterpret_cast<void*>(base),UINT64(offset),size,window->second.owners);
            }
            ++region.gpu_pins;
            if (composite) region.device = identity;
            out.resource = window->second.resource.Get(); out.resource->AddRef();
            out.allocation = reinterpret_cast<void*>(base);
            out.representation = &window->second;
            out.canonical_offset = offset; out.size = size;
            out.composite = composite;
            return S_OK;
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    }
    ++region.gpu_pins;
    out.resource = region.buffer.Get();
    out.resource->AddRef();
    out.allocation = reinterpret_cast<void*>(base);
    out.offset = offset;
    out.initial_state = region.initial_state;
    return S_OK;
}

HRESULT acquire_title_gpu_buffer(void* address, std::size_t size, ID3D12Device* device, TitleGpuResource& out,
                                 D3D12_RESOURCE_FLAGS flags, bool aligned) {
    return acquire_gpu_resource(address, size, device, out, flags, aligned, nullptr);
}
HRESULT acquire_title_gpu_texture(void* address, const TitleTextureLayout& layout, ID3D12Device* device, TitleGpuResource& out) {
    const auto& d = layout.resource_desc;
    if (!layout.context || !layout.copy || !layout.bytes || layout.bytes > (1u << 30) || !layout.alignment ||
        (layout.alignment & (layout.alignment - 1)) || reinterpret_cast<std::uintptr_t>(address) % layout.alignment) return E_INVALIDARG;
    if ((d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D && d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) ||
        !d.Width || !d.Height || !d.DepthOrArraySize || !d.MipLevels || !d.SampleDesc.Count ||
        (d.SampleDesc.Quality && (d.SampleDesc.Count==1 || d.SampleDesc.Quality!=UINT_MAX)) ||
        (d.Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                     D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) ||
        d.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) return DXGI_ERROR_UNSUPPORTED;
    if (d.SampleDesc.Count != 1 && (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.MipLevels != 1 ||
        d.DepthOrArraySize != 1 || d.SampleDesc.Count > 8 || (d.SampleDesc.Count & (d.SampleDesc.Count - 1)) ||
        !((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
          ((d.Format==DXGI_FORMAT_R32G8X24_TYPELESS || d.Format==DXGI_FORMAT_R32_TYPELESS) && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) ||
        (d.Format != DXGI_FORMAT_R11G11B10_FLOAT && d.Format != DXGI_FORMAT_R10G10B10A2_UNORM &&
         d.Format != DXGI_FORMAT_R8G8B8A8_UNORM && d.Format!=DXGI_FORMAT_R32G8X24_TYPELESS &&
         d.Format!=DXGI_FORMAT_R16G16B16A16_TYPELESS && d.Format!=DXGI_FORMAT_R32_TYPELESS)))
        return DXGI_ERROR_UNSUPPORTED;
    return acquire_gpu_resource(address, layout.bytes, device, out, D3D12_RESOURCE_FLAG_NONE, true, &layout);
}

namespace {
GpuBacking* gpu_backing(const TitleGpuResource& buffer) {
    const auto base = reinterpret_cast<std::uintptr_t>(buffer.allocation);
    auto found = title_regions.upper_bound(base);
    if (found == title_regions.begin()) return nullptr;
    --found;
    if (buffer.composite) return found->first == base && found->second.graphics ? &found->second : nullptr;
    if (found->second.xmem && !found->second.graphics) return found->first == base ? &found->second : nullptr;
    auto commit = found->second.commits.find(base);
    return commit == found->second.commits.end() ? nullptr : &commit->second;
}
GpuWindow* gpu_window(const TitleGpuResource& buffer, GpuBacking* backing) {
    if (!backing || !buffer.representation || !buffer.resource) return nullptr;
    const auto range = backing->windows.equal_range({buffer.canonical_offset, buffer.size});
    for (auto found = range.first; found != range.second; ++found)
        if (&found->second == buffer.representation && found->second.resource.Get() == buffer.resource) return &found->second;
    return nullptr;
}
HRESULT physical_pages(const TitleGpuResource& buffer, std::array<bool, 512>& pages, bool reject_duplicates,std::span<const TitleTextureRange> access={},bool diagnose=true) {
    pages.fill(false);
    if (!buffer.composite) return S_OK;
    const auto base = reinterpret_cast<std::uintptr_t>(buffer.allocation);
    const auto region = title_regions.find(base);
    if (region == title_regions.end()) return E_INVALIDARG;
    const TitleTextureRange whole{0,buffer.size};if(access.empty())access={&whole,1};
    std::array<std::uintptr_t,512> page_source{};
    for(const auto& span:access) {
    if(!span.size || span.offset>buffer.size || span.size>buffer.size-span.offset)return E_INVALIDARG;
    auto cursor = base + buffer.canonical_offset+span.offset;
    const auto end = cursor + span.size;
    while (cursor < end) {
        auto commit = region->second.commits.upper_bound(cursor);
        if (commit == region->second.commits.begin()) {
            if(diagnose)std::fprintf(stderr,"xone-era: GPU physical gap at +0x%llX span=0x%llX next=0x%llX\n",UINT64(cursor-base),UINT64(buffer.size),
                commit==region->second.commits.end() ? UINT64(region->second.size):UINT64(commit->first-base));
            return E_INVALIDARG;
        }
        --commit;
        const auto inside = cursor - commit->first;
        if (inside >= commit->second.size) {
            const auto next=std::next(commit);
            if(diagnose)std::fprintf(stderr,"xone-era: GPU physical gap at +0x%llX span=0x%llX previous_end=0x%llX next=0x%llX\n",UINT64(cursor-base),UINT64(buffer.size),
                UINT64(commit->first-base+commit->second.size),next==region->second.commits.end() ? UINT64(region->second.size):UINT64(next->first-base));
            return E_INVALIDARG;
        }
        const UINT page = commit->second.esram_page;
        if (page != UINT_MAX) {
            if (pages[page] && reject_duplicates && page_source[page]!=commit->first) return DXGI_ERROR_UNSUPPORTED;
            pages[page] = true;
            page_source[page]=commit->first;
        }
        cursor += (std::min)(SIZE_T(end - cursor), commit->second.size - inside);
    }
    }
    return S_OK;
}
HRESULT first_resident_mip(const TitleGpuResource& texture,UINT& first_mip) {
    std::lock_guard lock(memory_mutex);
    auto* backing=gpu_backing(texture);auto* window=gpu_window(texture,backing);
    if(!window || backing->retiring || !window->texture.context)return E_INVALIDARG;
    if(window->resident_generation==backing->residency_generation) {first_mip=window->resident_mip;return S_OK;}
    const auto remember=[&](HRESULT hr) {
        if(hr==S_OK){window->resident_mip=first_mip;window->resident_generation=backing->residency_generation;}
        return hr;
    };
    const auto& layout=window->texture;const auto& desc=layout.resource_desc;
    first_mip=0;
    std::array<bool,512> pages{};
    auto hr=physical_pages(texture,pages,true,{},false);
    if(hr!=E_INVALIDARG)return remember(hr);
    if(!layout.streaming || !layout.subresource_range || desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count!=1)
        return E_INVALIDARG;
    // Reference 140210050/14047bed0: all slices must have a contiguous resident tail.
    first_mip=desc.MipLevels;
    for(UINT mip=desc.MipLevels;mip--;) {
        for(UINT slice=0;slice<desc.DepthOrArraySize;++slice) {
            TitleTextureRange range;
            hr=layout.subresource_range(layout.context.get(),slice*desc.MipLevels+mip,&range);
            if(FAILED(hr))return hr;
            hr=physical_pages(texture,pages,true,{&range,1},false);
            if(hr==E_INVALIDARG)return remember(first_mip<desc.MipLevels ? S_OK:E_INVALIDARG);
            if(FAILED(hr))return hr;
        }
        first_mip=mip;
    }
    return remember(S_OK);
}
void release_physical(GpuWindow& window, TitleGpuResource* owner, bool cpu) {
    for (UINT page = 0; page < window.physical_pages.size(); ++page) if (window.physical_pages[page]) {
        auto& physical = esram.pages[page];
        auto*& gate = cpu ? physical.cpu : physical.gpu;
        if (!cpu) {
            auto& readers = physical.readers;
            if (gate == owner && !readers.empty()) { gate = readers.back(); readers.pop_back(); continue; }
            readers.erase(std::remove(readers.begin(), readers.end(), owner), readers.end());
        }
        if (gate == owner) gate = nullptr;
    }
}
HRESULT completed_fence(GpuBacking* backing, ID3D12Fence* fence, UINT64 value) {
    if (!fence || value == UINT64_MAX) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IUnknown> device;
    const HRESULT hr = fence->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    if (device.Get() != backing->device.Get()) return DXGI_ERROR_INVALID_CALL;
    const UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    return completed < value ? E_PENDING : S_OK;
}
void gpu_transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,UINT subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, subresource, before, after};
    list->ResourceBarrier(1, &barrier);
}
struct WatchedPage {
    std::vector<std::uintptr_t> aliases;
    std::vector<GpuWindow*> windows;
    DWORD protection = PAGE_READWRITE;
};
std::map<WatchKey,WatchedPage> watched_physical;
UINT64 watch_generation=0; // Bumped whenever a window attaches to or detaches from watched pages.
std::map<std::uintptr_t,WatchKey> watched_virtual;
std::uint64_t watched_protect_calls=0;
HRESULT protect_watched(WatchedPage& page,DWORD protection) {
    if(page.protection==protection)return S_OK;
    for(auto* window:page.windows)window->sealed=false;
    for(auto address:page.aliases) {
        DWORD before=0;
        ++watched_protect_calls;
        if(!VirtualProtect(reinterpret_cast<void*>(address),4096,protection,&before)) {
            const DWORD error=GetLastError();page.protection=0;return HRESULT_FROM_WIN32(error);
        }
    }
    page.protection=protection;
    return S_OK;
}
HRESULT wait_gpu_window(GpuWindow& window,bool wait=true) {
    if(!window.queued_fence)return S_OK;
    auto completed=window.queued_fence->GetCompletedValue();
    if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
    if(completed<window.queued_value) {
        if(!wait)return E_PENDING;
        Microsoft::WRL::Wrappers::Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if(!event.IsValid())return HRESULT_FROM_WIN32(GetLastError());
        const auto hr=window.queued_fence->SetEventOnCompletion(window.queued_value,event.Get());
        if(FAILED(hr))return hr;
        if(WaitForSingleObject(event.Get(),5000)!=WAIT_OBJECT_0)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        completed=window.queued_fence->GetCompletedValue();
        if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        if(completed<window.queued_value)return E_PENDING;
    }
    window.queued_fence.Reset();window.ordered_queue.Reset();window.queued_value=0;
    return S_OK;
}
DWORD sealed_protection(const WatchedPage& page) {
    for(auto* window:page.windows)if(window->pending_cpu || (window->active && !window->read_only))return PAGE_NOACCESS;
    return PAGE_READONLY;
}
HRESULT seal_watched(WatchedPage& page) {
    return protect_watched(page,sealed_protection(page));
}
HRESULT seal_tracked_window(GpuWindow& window) {
    const bool noaccess=window.pending_cpu || (window.active && !window.read_only);
    if(window.sealed && window.sealed_noaccess==noaccess)return S_OK;
    const DWORD last_error=GetLastError();
    static const bool timing=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}();
    static unsigned observations=0;
    const auto before=watched_protect_calls;
    const auto start=timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    HRESULT hr=S_OK;
    // Reference 1401ddfa0 protects contiguous runs. A Windows run must also stay within one committed view.
    for(size_t i=0;i<window.watch_aliases.size();) {
        const auto [address,page]=window.watch_aliases[i];
        const DWORD protection=sealed_protection(*page);
        if(page->protection==protection){++i;continue;}
        MEMORY_BASIC_INFORMATION region{};
        if(!VirtualQuery(reinterpret_cast<void*>(address),&region,sizeof region)) {hr=HRESULT_FROM_WIN32(GetLastError());break;}
        const auto limit=reinterpret_cast<std::uintptr_t>(region.BaseAddress)+region.RegionSize;
        if(region.State!=MEM_COMMIT || limit<=address || limit-address<4096){hr=E_INVALIDARG;break;}
        size_t end=i+1;
        auto next=address+4096;
        while(end<window.watch_aliases.size() && next<limit) {
            const auto& alias=window.watch_aliases[end];
            if(alias.first!=next || alias.second->protection==protection || sealed_protection(*alias.second)!=protection)break;
            ++end;next+=4096;
        }
        DWORD previous=0;++watched_protect_calls;
        if(!VirtualProtect(reinterpret_cast<void*>(address),next-address,protection,&previous)){hr=HRESULT_FROM_WIN32(GetLastError());break;}
        i=end;
    }
    // Publish cached state only after every virtual alias has been protected.
    for(auto* page:window.watch_pages) {
        const auto protection=SUCCEEDED(hr) ? sealed_protection(*page) : 0;
        if(page->protection!=protection)for(auto* alias:page->windows)alias->sealed=false;
        page->protection=protection;
    }
    window.sealed=SUCCEEDED(hr);window.sealed_noaccess=noaccess;
    if(timing && watched_protect_calls>before && window.watch_keys.size()>=4096 && observations<24) {
        ++observations;
        const auto elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        std::fprintf(stderr,"xone-era: timing seal pages=%zu calls=%llu elapsed_ms=%.3f\n",window.watch_keys.size(),
            static_cast<unsigned long long>(watched_protect_calls-before),elapsed);
    }
    SetLastError(last_error);return hr;
}
HRESULT access_watched(WatchedPage& page,bool write,bool wait=true) {
    for(auto* window:page.windows) {
        const auto retired=wait_gpu_window(*window,wait);if(FAILED(retired))return retired;
        if(window->active || window->preparing || window->completing) {
            window->request_batch();
            return E_PENDING;
        }
        const HRESULT hr=flush_gpu_window(*window,write ? "cpu-write" : "cpu-read");if(FAILED(hr))return hr;
    }
    if(write) {
        for(auto* window:page.windows) window->resident=false;
    }
    return protect_watched(page,write ? PAGE_READWRITE : PAGE_READONLY);
}
LONG CALLBACK gpu_memory_fault(EXCEPTION_POINTERS* exception) {
    struct LastError {DWORD value=GetLastError();~LastError(){SetLastError(value);}} last_error;
    static thread_local bool handling=false;
    if(handling)return EXCEPTION_CONTINUE_SEARCH;
    const auto* record=exception->ExceptionRecord;
    if(record->ExceptionCode!=EXCEPTION_ACCESS_VIOLATION || record->NumberParameters<2 || record->ExceptionInformation[0]>1)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto address=std::uintptr_t(record->ExceptionInformation[1])&~std::uintptr_t(4095);
    try {
        std::unique_lock lock(memory_mutex);
        auto entry=watched_virtual.find(address);if(entry==watched_virtual.end())return EXCEPTION_CONTINUE_SEARCH;
        struct Handling {bool& value;Handling(bool& v):value(v){value=true;}~Handling(){value=false;}} guard(handling);
        const auto retired_fault=[&] {
            MEMORY_BASIC_INFORMATION info{};
            return VirtualQuery(reinterpret_cast<void*>(address),&info,sizeof info) && info.State==MEM_COMMIT &&
                (info.Protect==PAGE_READWRITE || (record->ExceptionInformation[0]==0 && info.Protect==PAGE_READONLY)) ?
                EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
        };
        // A second fault may already be queued when another thread retires the watch.
        if(!entry->second.first)return retired_fault();
        const auto ready=[&] {
            const auto current=watched_virtual.find(address);if(current==watched_virtual.end() || !current->second.first)return true;
            for(auto* window:watched_physical.at(current->second).windows)
                if(window->active || window->preparing || window->completing) {
                    window->request_batch();
                    return false;
                }
            return true;
        };
        if(!ready()) {
            for(auto* window:watched_physical.at(entry->second).windows)
                if(window->active_thread==GetCurrentThreadId())return EXCEPTION_CONTINUE_SEARCH;
            if(!memory_changed.wait_for(lock,std::chrono::seconds(5),ready))return EXCEPTION_CONTINUE_SEARCH;
            entry=watched_virtual.find(address);if(entry==watched_virtual.end())return EXCEPTION_CONTINUE_SEARCH;
            if(!entry->second.first)return retired_fault();
        }
        const HRESULT hr=access_watched(watched_physical.at(entry->second),record->ExceptionInformation[0]==1);
        if(FAILED(hr)) {
            std::fprintf(stderr,"xone-era: tracked CPU access failed 0x%08lX at %p\n",hr,reinterpret_cast<void*>(address));
            return EXCEPTION_CONTINUE_SEARCH;
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    } catch(...) { return EXCEPTION_CONTINUE_SEARCH; }
}
HRESULT initialize_gpu_tracking(TitleGpuResource& resource,GpuWindow& window,std::span<const TitleTextureRange> access) try {
    if(window.tracked)return S_OK;
    if(!window.texture.context || !window.texture.demand_coherence)return S_FALSE;
    const auto base=reinterpret_cast<std::uintptr_t>(resource.allocation);
    auto region=title_regions.upper_bound(base);if(region==title_regions.begin())return E_INVALIDARG;--region;
    if(region->second.xmem && !region->second.graphics)return S_FALSE; // Ordinary CPU/audio allocations retain the synchronous path.
    struct Handler {
        PVOID token=AddVectoredExceptionHandler(1,gpu_memory_fault);
        ~Handler(){if(token)RemoveVectoredExceptionHandler(token);}
    };
    static Handler handler;
    if(!handler.token)return HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY);
    const auto start=base+resource.canonical_offset;
    const TitleTextureRange whole{0,resource.size};if(access.empty())access={&whole,1};
    window.tracked_resource=resource;
    window.tracked=true;
    for(const auto& requested:access) {
    const auto end=start+requested.offset+requested.size;
    for(auto cursor=start+requested.offset;cursor<end;) {
        auto commit=region->second.commits.upper_bound(cursor);if(commit==region->second.commits.begin()){detach_gpu_tracking(window);return E_INVALIDARG;}--commit;
        auto& backing=commit->second;
        const SIZE_T inside=cursor-commit->first;
        if(inside>=backing.size){detach_gpu_tracking(window);return E_INVALIDARG;}
        const bool esram_backing=backing.esram_page!=UINT_MAX;
        if(!backing.mirror) {
            const UINT64 offset=esram_backing ? UINT64(backing.esram_page)*esram_page_bytes : 0;
            HANDLE mapping=esram_backing ? esram.mapping.Get() : backing.mapping.Get();
            void* view=MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,DWORD(offset>>32),DWORD(offset),backing.size);
            if(!view){const DWORD error=GetLastError();detach_gpu_tracking(window);return HRESULT_FROM_WIN32(error);}
            backing.mirror=std::shared_ptr<void>(view,[](void* p){UnmapViewOfFile(p);});
        }
        const SIZE_T length=(std::min)(SIZE_T(end-cursor),backing.size-inside);
        window.segments.push_back({backing.mirror,inside,length,SIZE_T(cursor-start)});
        for(auto page=cursor&~std::uintptr_t(4095);page<cursor+length;page+=4096) {
            const SIZE_T physical=esram_backing ? SIZE_T(backing.esram_page)*esram_page_bytes+page-commit->first : page-commit->first;
            const WatchKey key{reinterpret_cast<std::uintptr_t>(esram_backing ? static_cast<void*>(&esram) : static_cast<void*>(&backing)),physical};
            if(access.size()>1 && std::find(window.watch_keys.begin(),window.watch_keys.end(),key)!=window.watch_keys.end())continue;
            // Commit boundaries are page-aligned; physical_pages already rejects repeated ESRAM pages.
            window.watch_keys.push_back(key);
            auto& watch=watched_physical[key];
            if(watch.aliases.empty()) {
                if(esram_backing) {
                    for(auto& [reservation,parent]:title_regions) for(auto& [alias,span]:parent.commits)
                        if(span.esram_page==backing.esram_page)watch.aliases.push_back(alias+(page-commit->first));
                } else watch.aliases.push_back(page);
                for(auto alias:watch.aliases)watched_virtual.insert_or_assign(alias,key);
            }
            watch.windows.push_back(&window);
            const HRESULT hr=seal_watched(watch);if(FAILED(hr)){detach_gpu_tracking(window);return hr;}
        }
        cursor+=length;
    }
    }
    for(const auto& key:window.watch_keys) {
        auto& page=watched_physical.at(key);window.watch_pages.push_back(&page);
        for(auto address:page.aliases)window.watch_aliases.emplace_back(address,&page);
    }
    ++watch_generation;
    std::sort(window.watch_aliases.begin(),window.watch_aliases.end(),[](const auto& a,const auto& b){return a.first<b.first;});
    return S_OK;
} catch(const std::bad_alloc&) {detach_gpu_tracking(window);return E_OUTOFMEMORY;}
void detach_gpu_tracking(GpuWindow& window) {
    for(const auto& key:window.watch_keys) {
        auto found=watched_physical.find(key);if(found==watched_physical.end())continue;
        auto& page=found->second;std::erase(page.windows,&window);
        if(page.windows.empty()) {
            if(FAILED(protect_watched(page,PAGE_READWRITE)))__fastfail(FAST_FAIL_FATAL_APP_EXIT);
            for(auto alias:page.aliases)watched_virtual.at(alias)={};
            watched_physical.erase(found);
        } else if(FAILED(seal_watched(page)))__fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    ++watch_generation;window.watch_pages.clear();window.alias_cache.clear();window.alias_generation=UINT64_MAX;
    window.watch_aliases.clear();window.watch_keys.clear();window.segments.clear();window.tracked=false;window.resident=false;window.pending_cpu=false;window.sealed=false;window.superseded.clear();
}
HRESULT reset_gpu_windows(const std::vector<GpuWindow*>& affected) {
    for(auto* window:affected)if(window->active || window->preparing || window->completing)return E_PENDING;
    for(auto* window:affected){const auto hr=flush_gpu_window(*window);if(FAILED(hr))return hr;}
    for(auto* window:affected)detach_gpu_tracking(*window);
    memory_changed.notify_all();return S_OK;
}
HRESULT reset_gpu_tracking(std::uintptr_t start,SIZE_T size) try {
    // Reference 1401de820/1401deed0: invalidate only representations touching the changed range.
    std::vector<GpuWindow*> affected;
    for(auto entry=watched_virtual.lower_bound(start);entry!=watched_virtual.end() && entry->first-start<size;++entry) {
        if(!entry->second.first)continue;
        for(auto* window:watched_physical.at(entry->second).windows)
            if(std::find(affected.begin(),affected.end(),window)==affected.end())affected.push_back(window);
    }
    return reset_gpu_windows(affected);
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
// Remapping ESRAM changes the virtual aliases of its physical pages; only their watchers detach.
HRESULT reset_esram_tracking(const std::vector<UINT>& pages) try {
    std::vector<GpuWindow*> affected;
    const auto pool=reinterpret_cast<std::uintptr_t>(&esram);
    for(const auto page:pages) {
        const SIZE_T first=SIZE_T(page)*esram_page_bytes;
        for(auto entry=watched_physical.lower_bound({pool,first});entry!=watched_physical.end() &&
            entry->first.first==pool && entry->first.second<first+esram_page_bytes;++entry)
            for(auto* window:entry->second.windows)
                if(std::find(affected.begin(),affected.end(),window)==affected.end())affected.push_back(window);
    }
    // The current thread cannot wait for its own open GPU interval.
    for(auto* window:affected)if(window->active && window->active_thread==GetCurrentThreadId())return HRESULT_FROM_WIN32(ERROR_BUSY);
    return reset_gpu_windows(affected);
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}

void forget_tracked_addresses(std::uintptr_t start,SIZE_T size) {
    for(auto entry=watched_virtual.lower_bound(start);entry!=watched_virtual.end() && entry->first-start<size;)
        entry=watched_virtual.erase(entry);
}
HRESULT drain_pending_gpu_range(std::uintptr_t start,SIZE_T size) {
    if(size>UINTPTR_MAX-start)return E_INVALIDARG;
    std::unique_lock lock(memory_mutex);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    for(;;) {
        bool pending=false,own=false;
        const auto request=[&](GpuWindow& window) {
            if(!window.active || !window.batch_request)return;
            window.request_batch();pending=true;own|=window.active_thread==GetCurrentThreadId();
        };
        auto region=title_regions.upper_bound(start);
        if(region!=title_regions.begin()) {
            --region;
            for(auto& [range,window]:region->second.windows)
                if(start<region->first+range.first+range.second && region->first+range.first<start+size)request(window);
        }
        for(auto page=watched_virtual.lower_bound(start&~std::uintptr_t(4095));page!=watched_virtual.end() && page->first<start+size;++page)
            if(page->second.first)for(auto* window:watched_physical.at(page->second).windows)request(*window);
        if(!pending)return S_OK;
        if(own)return HRESULT_FROM_WIN32(ERROR_BUSY);
        if(memory_changed.wait_until(lock,deadline)==std::cv_status::timeout)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
}
HRESULT cpu_memory_access(const void* address,SIZE_T size,bool write,bool wait,bool drain_batch) {
    if(!size)return S_OK;
    const auto start=reinterpret_cast<std::uintptr_t>(address);if(size>UINTPTR_MAX-start)return E_INVALIDARG;
    if(drain_batch)drain_current_gpu_batch();
    std::unique_lock lock(memory_mutex);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    for(;;) {
    bool retry=false;
    auto current=watched_virtual.lower_bound(start&~std::uintptr_t(4095));
    for(;current!=watched_virtual.end() && current->first<start+size;++current) {
        if(!current->second.first)continue;
        auto& page=watched_physical.at(current->second);
        const auto hr=access_watched(page,write,wait);
        if(hr==E_PENDING && wait && std::any_of(page.windows.begin(),page.windows.end(),[](const auto* w){return w->batch_request && w->active_thread!=GetCurrentThreadId();})) {
            retry=true;break;
        }
        if(FAILED(hr))return hr;
    }
    if(!retry)return S_OK;
    if(memory_changed.wait_until(lock,deadline)==std::cv_status::timeout)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
}
// Reference 1401ca160/14056ada0: ESRAM storage is keyed by description and ESRAM range, and
// 140570490 keeps ESRAM GPU-resident, so distinct texture descriptions keep their own native
// contents. Shared DDR pages, buffers and equivalent ESRAM storage still publish between aliases.
bool independent_esram_alias(const GpuWindow& a,const GpuWindow& b) {
    if(!a.texture.context || !b.texture.context)return false;
    return !same_texture_description(a.texture,b.texture) || a.watch_keys.size()!=b.watch_keys.size() ||
        a.watch_keys.front()!=b.watch_keys.front() || a.segments.front().offset%4096!=b.segments.front().offset%4096;
}
const std::vector<GpuWindow*>& coherent_aliases(GpuWindow& window) {
    if(window.alias_generation==watch_generation)return window.alias_cache;
    std::vector<GpuWindow*> aliases,esram_aliases;
    // DDR pages have one virtual address: windows packed into disjoint bytes of a shared page keep
    // independent native contents. Page protection and CPU publication stay page-wide.
    const auto overlaps=[&](const GpuWindow& alias) {
        const auto a=reinterpret_cast<std::uintptr_t>(window.tracked_resource.allocation)+window.tracked_resource.canonical_offset;
        const auto b=reinterpret_cast<std::uintptr_t>(alias.tracked_resource.allocation)+alias.tracked_resource.canonical_offset;
        return a<b+alias.tracked_resource.size && b<a+window.tracked_resource.size;
    };
    for(SIZE_T i=0;i<window.watch_keys.size();++i) {
        const bool esram_page=window.watch_keys[i].first==reinterpret_cast<std::uintptr_t>(&esram);
        auto& found=esram_page ? esram_aliases : aliases;
        for(auto* alias:window.watch_pages[i]->windows)
            if(alias!=&window && (esram_page || overlaps(*alias)) && std::find(found.begin(),found.end(),alias)==found.end())found.push_back(alias);
    }
    for(auto* alias:esram_aliases)
        if(!independent_esram_alias(window,*alias) && std::find(aliases.begin(),aliases.end(),alias)==aliases.end())aliases.push_back(alias);
    window.alias_cache=std::move(aliases);window.alias_generation=watch_generation;
    return window.alias_cache;
}
void publish_pending_gpu_window(GpuWindow& window) {
    static UINT64 sequence=0;
    window.pending_cpu=true;window.pending_sequence=++sequence;window.superseded.clear();window.htile_neutral=true;
    for(auto* alias:coherent_aliases(window))alias->resident=false;
}
HRESULT prepare_gpu_tracking(TitleGpuResource& resource,GpuWindow& window,const TitleGpuClearState& clear,bool discard,std::span<const TitleTextureRange> access) {
    const auto hr=initialize_gpu_tracking(resource,window,access);if(hr!=S_OK)return hr;
    for(auto* alias:coherent_aliases(window)) {
        static const bool timing=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}();
        static std::atomic<UINT> observations{0};
        if(timing && alias->pending_cpu && alias->texture.resource_desc.Width>=1280 && observations.fetch_add(1)<16) {
            const auto& from=alias->texture.resource_desc;const auto& to=window.texture.resource_desc;
            SIZE_T shared_esram=0,shared_ddr=0;
            for(const auto& key:window.watch_keys)if(std::find(alias->watch_keys.begin(),alias->watch_keys.end(),key)!=alias->watch_keys.end())
                ++(key.first==reinterpret_cast<std::uintptr_t>(&esram) ? shared_esram : shared_ddr);
            std::fprintf(stderr,"xone-era: timing alias from=%p format=%u %llux%u samples=%u bytes=%zu to=%p format=%u %llux%u samples=%u bytes=%zu discard=%u shared_esram=%zu shared_ddr=%zu\n",
                static_cast<unsigned char*>(alias->tracked_resource.allocation)+alias->tracked_resource.canonical_offset,
                from.Format,from.Width,from.Height,from.SampleDesc.Count,alias->tracked_resource.size,
                static_cast<unsigned char*>(resource.allocation)+resource.canonical_offset,
                to.Format,to.Width,to.Height,to.SampleDesc.Count,resource.size,UINT(discard),shared_esram,shared_ddr);
        }
        const auto flushed=flush_gpu_window(*alias,"alias");if(FAILED(flushed))return flushed;
    }
    window.reuse=window.resident && window.resident_clear.depth==clear.depth && window.resident_clear.stencil==clear.stencil &&
        window.resident_clear.known==clear.known && (window.htile_neutral || window.resident_clear.bypass_htile==clear.bypass_htile);
    if(!window.reuse && !discard){const auto flushed=flush_gpu_window(window,"clear-state");if(FAILED(flushed))return flushed;}
    const auto sealed=seal_tracked_window(window);if(FAILED(sealed))return sealed;
    window.active_clear=clear;return S_OK;
}
void mirror_copy(GpuWindow& window,void* data,bool into_mirror) {
    for(const auto& span:window.segments) {
        auto* mirror=static_cast<unsigned char*>(span.view.get())+span.offset;
        auto* linear=static_cast<unsigned char*>(data)+span.logical;
        std::memcpy(into_mirror ? mirror : linear,into_mirror ? linear : mirror,span.length);
    }
}
// ESRAM aliases may hold several pending images. Publishing one marks the shared pages of older
// pending images as superseded, so CPU access keeps the newest bytes without forcing older readbacks.
void publish_mirror(GpuWindow& window,const void* data) {
    if(window.superseded.empty()){mirror_copy(window,const_cast<void*>(data),true);return;}
    const SIZE_T lead=window.segments.front().offset%4096; // Commits are page-aligned; keys follow pages.
    for(const auto& span:window.segments) for(SIZE_T at=0;at<span.length;) {
        const SIZE_T logical=span.logical+at,run=(std::min)(span.length-at,SIZE_T(4096-(lead+logical)%4096));
        if(!window.superseded.count(window.watch_keys[(lead+logical)/4096]))
            std::memcpy(static_cast<unsigned char*>(span.view.get())+span.offset+at,static_cast<const unsigned char*>(data)+logical,run);
        at+=run;
    }
}
void supersede_older_esram_images(GpuWindow& window) {
    for(SIZE_T i=0;i<window.watch_keys.size();++i) if(const auto& key=window.watch_keys[i];key.first==reinterpret_cast<std::uintptr_t>(&esram) && !window.superseded.count(key))
        for(auto* alias:window.watch_pages[i]->windows)
            if(alias!=&window && alias->pending_cpu && alias->pending_sequence<window.pending_sequence)alias->superseded.insert(key);
    window.superseded.clear();
}
}

static bool gpu_read_only(D3D12_RESOURCE_STATES state);
static HRESULT claim_gpu_window(TitleGpuResource& buffer, ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state,
                                bool texture, GpuBacking*& backing, GpuWindow*& window,ID3D12CommandQueue* ordered_queue=nullptr,std::span<const TitleTextureRange> access={},bool validate_only=false) {
    if (!list || list->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE) return E_INVALIDARG;
    if (list->GetType() == D3D12_COMMAND_LIST_TYPE_COPY && state != D3D12_RESOURCE_STATE_COMMON &&
        state != D3D12_RESOURCE_STATE_COPY_SOURCE && state != D3D12_RESOURCE_STATE_COPY_DEST) return DXGI_ERROR_UNSUPPORTED;
    backing = gpu_backing(buffer);
    window = gpu_window(buffer, backing);
    if (!window || static_cast<bool>(window->texture.context) != texture) {
        std::fprintf(stderr,"xone-era: GPU claim invalid window allocation=%p offset=0x%llX bytes=0x%zX native=%p representation=%p backing=%p window=%p requested_texture=%u\n",
            buffer.allocation,buffer.canonical_offset,buffer.size,buffer.resource,buffer.representation,backing,window,UINT(texture));
        return E_INVALIDARG;
    }
    if (texture && window->texture.resource_desc.SampleDesc.Count > 1 && list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return DXGI_ERROR_UNSUPPORTED;
    if(window->queued_fence && (!ordered_queue || window->ordered_queue.Get()!=ordered_queue || (texture && !window->tracked))) {
        const auto retired=wait_gpu_window(*window);if(FAILED(retired))return retired;
    }
    if (backing->retiring) {
        std::fprintf(stderr,"xone-era: GPU claim retiring backing allocation=%p offset=0x%llX bytes=0x%zX pins=%u\n",
            buffer.allocation,buffer.canonical_offset,buffer.size,backing->gpu_pins);
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<IUnknown> device;
    HRESULT hr = list->GetDevice(IID_PPV_ARGS(&device));
    if (FAILED(hr)) return hr;
    if (device.Get() != backing->device.Get()) return DXGI_ERROR_INVALID_CALL;
    const auto busy=[&](const char* reason,SIZE_T offset,SIZE_T bytes,const GpuWindow* alias) {
        static std::atomic<UINT> observations{0};
        if(!validate_only && observations.fetch_add(1)<64)std::fprintf(stderr,"xone-era: GPU claim busy reason=%s request=%p+0x%llX bytes=0x%llX native=%p list=%p owner_offset=0x%llX owner_bytes=0x%llX active=%p cpu=%u owner_native=%p owner_list=%p\n",
            reason,buffer.allocation,UINT64(buffer.canonical_offset),UINT64(buffer.size),buffer.resource,list,UINT64(offset),UINT64(bytes),
            alias ? alias->active : nullptr,alias ? UINT(alias->cpu != nullptr) : 0,alias ? alias->resource.Get() : nullptr,alias ? alias->list.Get() : nullptr);
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    };
    const bool resume=window->batch_request && (!texture || window->tracked) &&
        window->active==&buffer && window->list.Get()==list && window->copied_back;
    if(!resume)for (const auto& [range, engaged_alias] : backing->engaged_windows()) {
        const auto& alias=*engaged_alias;
        // Tracked textures seal whole 4-KiB pages; independent CPU ranges remain usable.
        const bool tracked_pages=texture && window->texture.demand_coherence && buffer.composite;
        const bool cpu_overlap=tracked_pages ?
            buffer.canonical_offset/4096<=(range.first+range.second-1)/4096 &&
                range.first/4096<=(buffer.canonical_offset+buffer.size-1)/4096 :
            buffer.canonical_offset<range.first+range.second && range.first<buffer.canonical_offset+buffer.size;
        if(alias.cpu && cpu_overlap)return busy("CPU",range.first,range.second,&alias);
        // The canonical parent has one D3D12 state. Independent queues/lists
        // must finish their fence before another list can transition it.
        if (alias.active && alias.list.Get() != list) return busy("other list",range.first,range.second,&alias);
        if (alias.active && buffer.canonical_offset < range.first + range.second &&
            range.first < buffer.canonical_offset + buffer.size) return busy("overlap",range.first,range.second,&alias);
    }
    if ((state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
        !(window->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return DXGI_ERROR_UNSUPPORTED;
    if ((state & D3D12_RESOURCE_STATE_RENDER_TARGET) &&
        !(window->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) return DXGI_ERROR_UNSUPPORTED;
    if ((state & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ)) &&
        !(window->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return DXGI_ERROR_UNSUPPORTED;
    if (texture && (state & ~(D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_COPY_DEST |
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_RENDER_TARGET |
        D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ |
        D3D12_RESOURCE_STATE_RESOLVE_SOURCE | D3D12_RESOURCE_STATE_RESOLVE_DEST))) return DXGI_ERROR_UNSUPPORTED;
    if(resume) {
        if(validate_only)return S_OK;
        window->state=state;window->copied_back=false;window->subresource_states.clear();
        return S_FALSE;
    }
    hr = physical_pages(buffer, window->physical_pages, true,access);
    if (FAILED(hr)) {
        std::fprintf(stderr,"xone-era: GPU claim physical pages failed 0x%08lX allocation=%p offset=0x%llX bytes=0x%zX composite=%u\n",
            hr,buffer.allocation,buffer.canonical_offset,buffer.size,UINT(buffer.composite));
        return hr;
    }
    // Reads of aliased ESRAM pages in one list may overlap: neither publishes bytes back.
    const auto shared_read=[&](UINT page) {
        const auto* owner=esram.pages[page].gpu;
        const auto* other=owner && !esram.pages[page].cpu ? static_cast<const GpuWindow*>(owner->representation) : nullptr;
        return other && other->active==owner && other->list.Get()==list && gpu_read_only(other->state) && gpu_read_only(state);
    };
    for (UINT page = 0; page < window->physical_pages.size(); ++page)
        if (window->physical_pages[page] && (esram.pages[page].gpu || esram.pages[page].cpu) && !shared_read(page)) {
            const auto* owner=esram.pages[page].gpu;const auto* owner_window=owner ? static_cast<const GpuWindow*>(owner->representation) : nullptr;
            const auto& owner_desc=owner_window ? owner_window->texture.resource_desc : D3D12_RESOURCE_DESC{};
            if(!validate_only)std::fprintf(stderr,"xone-era: ESRAM claim busy page=%u request=%p state=0x%X bytes=0x%zX owner=%p cpu=%u owner_active=%u same_list=%u owner_state=0x%X owner_bytes=0x%zX owner_format=%u %llux%u request_format=%u %llux%u\n",
                page,&buffer,UINT(state),buffer.size,owner,UINT(esram.pages[page].cpu != nullptr),UINT(owner_window && owner_window->active==owner),
                UINT(owner_window && owner_window->list.Get()==list),owner_window ? UINT(owner_window->state) : 0u,owner ? owner->size : 0,
                UINT(owner_desc.Format),UINT64(owner_desc.Width),owner_desc.Height,UINT(window->texture.resource_desc.Format),UINT64(window->texture.resource_desc.Width),window->texture.resource_desc.Height);
            return busy("ESRAM page",page,esram_page_bytes,nullptr);
        }
    if(validate_only)return S_OK;
    for (UINT page = 0; page < window->physical_pages.size(); ++page)
        if (window->physical_pages[page]) {
            if (esram.pages[page].gpu) {
                try { esram.pages[page].readers.push_back(&buffer); }
                catch (const std::bad_alloc&) { release_physical(*window, &buffer, false); return E_OUTOFMEMORY; }
            } else {esram.pages[page].gpu = &buffer;esram.pages[page].gpu_thread = GetCurrentThreadId();}
        }
    window->active = &buffer; window->list = list; window->state = state; window->copied_back = false;
    window->subresource_states.clear();
    backing->engage(buffer.canonical_offset,buffer.size,window);
    window->active_thread=GetCurrentThreadId();
    return S_OK;
}

void drain_title_gpu_batch() {drain_current_gpu_batch();}
HRESULT set_title_gpu_batch_request(TitleGpuResource& resource,std::atomic<bool>* request,void(*notify)(void*),void* context) {
    if(!request)return E_POINTER;
    std::lock_guard lock(memory_mutex);auto* window=gpu_window(resource,gpu_backing(resource));
    if(!window || window->active!=&resource)return E_INVALIDARG;
    if(window->texture.context ? (!window->tracked && !window->read_only) : (!window->read_only || !window->upload_snapshot))return DXGI_ERROR_UNSUPPORTED;
    window->batch_request=request;window->batch_notify=notify;window->batch_notify_context=context;return S_OK;
}
static HRESULT map_title_gpu_resource_impl(TitleGpuResource& buffer,void** address,bool wait,bool write,bool drain_batch);
HRESULT copy_title_gpu_batch_input(TitleGpuResource& resource,std::size_t offset,std::size_t bytes,void* destination) {
    if(!destination)return E_POINTER;
    if(offset>resource.size || bytes>resource.size-offset)return E_INVALIDARG;
    {
        std::lock_guard lock(memory_mutex);auto* backing=gpu_backing(resource);auto* window=gpu_window(resource,backing);
        if(!window || backing->retiring)return E_INVALIDARG;
        if(window->texture.context || window->cpu)return S_FALSE;
        if(window->active) {
            if(window->active!=&resource || window->active_thread!=GetCurrentThreadId() ||
                !window->batch_request || !window->read_only || !window->upload_snapshot)return S_FALSE;
            // An immutable upload cannot author canonical bytes; a window copies current input.
            std::memcpy(destination,static_cast<const BYTE*>(resource.allocation)+resource.canonical_offset+offset,bytes);
            return S_OK;
        }
    }
    // Take the existing CPU ownership path without draining unrelated draws. A conflict
    // returns to the caller's normal drain/map path before any input is copied.
    void* source=nullptr;
    const auto mapped=map_title_gpu_resource_impl(resource,&source,false,false,false);
    if(mapped==E_PENDING)return S_FALSE;
    if(FAILED(mapped))return mapped;
    std::memcpy(destination,static_cast<const BYTE*>(source)+offset,bytes);
    return unmap_title_gpu_resource(resource);
}
static HRESULT validate_texture_batch_resume(const TitleGpuResource& resource,const GpuWindow* window,
                                             D3D12_RESOURCE_STATES state,UINT first_mip,bool read_only) {
    if(!window->batch_request || !window->texture.context)return S_OK;
    if(window->active && window->texture.context && !window->tracked)return E_PENDING;
    if(window->active && window->texture.context && (first_mip<window->first_mip ||
        resource.clear.depth!=window->active_clear.depth || resource.clear.stencil!=window->active_clear.stencil ||
        resource.clear.known!=window->active_clear.known))return E_PENDING;
    if(window->active && window->texture.context && !window->htile_neutral) {
        const bool bypass=(window->texture.resource_desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
            read_only && !(state&D3D12_RESOURCE_STATE_DEPTH_READ);
        if(bypass!=window->active_clear.bypass_htile)return E_PENDING;
    }
    return S_OK;
}
HRESULT can_begin_title_gpu_resource(TitleGpuResource& resource,ID3D12GraphicsCommandList* list,
                                     D3D12_RESOURCE_STATES state,ID3D12CommandQueue* queue,UINT first_mip) {
    std::lock_guard lock(memory_mutex);auto* window=gpu_window(resource,gpu_backing(resource));
    if(!window)return E_INVALIDARG;
    const auto resumed=validate_texture_batch_resume(resource,window,state,first_mip,gpu_read_only(state));
    if(FAILED(resumed))return resumed;
    std::vector<TitleTextureRange> access;
    if(first_mip) {
        const auto& d=window->texture.resource_desc;
        if(!window->texture.subresource_range || first_mip>=d.MipLevels)return E_INVALIDARG;
        for(UINT slice=0;slice<d.DepthOrArraySize;++slice)for(UINT mip=first_mip;mip<d.MipLevels;++mip) {
            TitleTextureRange range;const auto hr=window->texture.subresource_range(window->texture.context.get(),slice*d.MipLevels+mip,&range);
            if(FAILED(hr))return hr;access.push_back(range);
        }
    }
    GpuBacking* backing=nullptr;
    return claim_gpu_window(resource,list,state,window->texture.context!=nullptr,backing,window,queue,access,true);
}
static HRESULT prepare_staged_buffer(GpuWindow& window,const void* canonical,SIZE_T bytes,bool snapshot=false,bool cache_input=true) {
    if(!bytes || bytes>(1ull<<30))return DXGI_ERROR_UNSUPPORTED;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    auto hr=window.resource->GetDevice(IID_PPV_ARGS(&device));if(FAILED(hr))return hr;
    auto desc=window.resource->GetDesc();desc.Flags=D3D12_RESOURCE_FLAG_NONE;
    desc.Width=(desc.Width+0xffff)&~UINT64(0xffff); // Committed buffers occupy 64 KiB anyway; shared pool size class.
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_UPLOAD;
    const auto completed=window.queued_fence ? window.queued_fence->GetCompletedValue() : 0;
    if(window.queued_fence && completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
    const bool in_flight=window.queued_fence && completed<window.queued_value;
    if(!window.upload || (snapshot && in_flight)) {
        Microsoft::WRL::ComPtr<ID3D12Resource> upload;
        // The in-flight upload stays retained by its submission lease; recycle one whose fence passed.
        for(auto spare=window.spare_uploads.begin();spare!=window.spare_uploads.end();++spare) {
            const auto done=spare->fence->GetCompletedValue();
            if(done==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
            if(done>=spare->value){upload=std::move(spare->resource);window.spare_uploads.erase(spare);break;}
        }
        if(!upload)upload=take_pooled(upload_pool,upload_pool_bytes,desc.Width,device.Get(),desc.Width);
        if(!upload) {
            hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&upload));
            if(FAILED(hr))return hr;
        }
        // shortcut: spares are capped at 64 per buffer and 8 MiB in total; deeper queues allocate.
        if(window.upload && in_flight && window.spare_uploads.size()<64 && desc.Width*(window.spare_uploads.size()+1)<=(8u<<20))
            window.spare_uploads.push_back({std::move(window.upload),window.queued_fence,window.queued_value});
        window.upload=std::move(upload);
    }
    if(!snapshot && !window.readback) {
        heap.Type=D3D12_HEAP_TYPE_READBACK;
        hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&window.readback));
        if(FAILED(hr))return hr;
    }
    window.staging_bytes=bytes;
    window.input_proof.reset();
    const auto proof=cache_input && snapshot ? capture_input_proof(device.Get(),canonical,bytes):nullptr;
    if(proof) {window.input_proof=proof;canonical=proof->bytes.data();}
    void* mapped=nullptr;const D3D12_RANGE no_read{0,0};
    hr=window.upload->Map(0,&no_read,&mapped);if(FAILED(hr))return hr;
    std::memcpy(mapped,canonical,bytes);
    const D3D12_RANGE written{0,bytes};window.upload->Unmap(0,&written);
    window.upload_snapshot=snapshot;
    return S_OK;
}

static bool gpu_read_only(D3D12_RESOURCE_STATES state);
HRESULT begin_title_gpu_buffer(TitleGpuResource& buffer, ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state,bool read_only,ID3D12CommandQueue* ordered_queue,bool cache_input,UINT64* uploaded_bytes) {
    if(uploaded_bytes)*uploaded_bytes=0;
    if(read_only && !gpu_read_only(state))return E_INVALIDARG;
    std::lock_guard lock(memory_mutex);
    GpuBacking* backing = nullptr; GpuWindow* window = nullptr;
    if(auto* pending=gpu_window(buffer,gpu_backing(buffer));pending && pending->active && pending->batch_request && (!read_only || !pending->read_only))return E_PENDING;
    if(ordered_queue && !read_only) {
        if(auto* previous=gpu_window(buffer,gpu_backing(buffer))) {const auto retired=wait_gpu_window(*previous);if(FAILED(retired))return retired;}
    }
    const HRESULT hr = claim_gpu_window(buffer, list, state, false, backing, window,ordered_queue);
    if (FAILED(hr)) return hr;
    const auto proof=window->input_proof.lock();
    if(cache_input && ordered_queue && read_only && window->read_only && window->upload_snapshot && proof &&
        (proof->published || hr==S_FALSE) && proof->bytes.size()==buffer.size &&
        !std::memcmp(proof->bytes.data(),static_cast<BYTE*>(buffer.allocation)+buffer.canonical_offset,buffer.size)) {
        touch_input_proof(proof);gpu_transition(list,buffer.resource,D3D12_RESOURCE_STATE_COMMON,state);return S_OK;
    }
    window->input_proof.reset(); // Writers and abandoned recordings cannot validate an older native image.
    if(hr==S_FALSE)window->recording_uploads.push_back(std::move(window->upload));
    window->read_only=read_only;
    const bool snapshot=ordered_queue && read_only;
    window->upload_snapshot=false;
    if (window->staged_buffer || snapshot) {
        const auto* canonical = static_cast<unsigned char*>(buffer.allocation) + buffer.canonical_offset;
        const HRESULT prepared = prepare_staged_buffer(*window, canonical, buffer.size,snapshot,cache_input);
        if (FAILED(prepared)) {
            release_physical(*window, &buffer, false); window->active = nullptr; window->list.Reset();
            return prepared;
        }
        gpu_transition(list, buffer.resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffer.resource, 0, window->upload.Get(), 0, buffer.size);
        if(uploaded_bytes)*uploaded_bytes=buffer.size;
        gpu_transition(list, buffer.resource, D3D12_RESOURCE_STATE_COPY_DEST, state);
        return S_OK;
    }
    gpu_transition(list, backing->buffer.Get(), backing->initial_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu_transition(list, buffer.resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(buffer.resource, 0, backing->buffer.Get(), buffer.canonical_offset, buffer.size);
    if(uploaded_bytes)*uploaded_bytes=buffer.size;
    gpu_transition(list, backing->buffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, backing->initial_state);
    gpu_transition(list, buffer.resource, D3D12_RESOURCE_STATE_COPY_DEST, state);
    return S_OK;
}

static bool gpu_read_only(D3D12_RESOURCE_STATES state) {
    constexpr UINT reads=D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER|D3D12_RESOURCE_STATE_INDEX_BUFFER|
        D3D12_RESOURCE_STATE_DEPTH_READ|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE|
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT|D3D12_RESOURCE_STATE_COPY_SOURCE|D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    return state!=D3D12_RESOURCE_STATE_COMMON && !(UINT(state)&~reads);
}
HRESULT end_title_gpu_buffer(TitleGpuResource& buffer, ID3D12GraphicsCommandList* list) {
    std::lock_guard lock(memory_mutex);
    auto* backing = gpu_backing(buffer);
    auto* window = gpu_window(buffer, backing);
    if (!window || window->texture.context || window->active != &buffer || window->list.Get() != list || window->copied_back) return E_INVALIDARG;
    if (window->read_only) {
        gpu_transition(list,buffer.resource,window->state,D3D12_RESOURCE_STATE_COMMON);
        window->copied_back=true;return S_OK;
    }
    gpu_transition(list, buffer.resource, window->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (window->staged_buffer) list->CopyBufferRegion(window->readback.Get(), 0, buffer.resource, 0, buffer.size);
    else {
        gpu_transition(list, backing->buffer.Get(), backing->initial_state, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(backing->buffer.Get(), buffer.canonical_offset, buffer.resource, 0, buffer.size);
        gpu_transition(list, backing->buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, backing->initial_state);
    }
    gpu_transition(list, buffer.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    window->copied_back = true;
    return S_OK;
}

static UINT sample_pixel_bytes(DXGI_FORMAT format) {
    return format==DXGI_FORMAT_R32G8X24_TYPELESS || format==DXGI_FORMAT_R16G16B16A16_TYPELESS ? 8 : 4;
}
static HRESULT prepare_sample_array(GpuWindow& window, ID3D12Device* device, D3D12_RESOURCE_DESC& desc) {
    const UINT samples = desc.SampleDesc.Count;
    const bool depth_stencil=desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS;
    const bool depth_only=desc.Format==DXGI_FORMAT_R32_TYPELESS;
    const bool half_float=desc.Format==DXGI_FORMAT_R16G16B16A16_TYPELESS;
    const UINT64 bytes = desc.Width * desc.Height * samples * sample_pixel_bytes(desc.Format);
    if (!bytes || bytes > (1ull << 30)) return DXGI_ERROR_UNSUPPORTED;
    auto transfer = std::make_unique<SampleTransfer>();
    HRESULT hr = transfer->initialize(device, desc.Format, samples, desc.SampleDesc.Quality);
    if (FAILED(hr)) return hr;
    desc.SampleDesc = {1, 0}; desc.DepthOrArraySize = static_cast<UINT16>(samples); desc.Alignment = 0;
    if (depth_stencil) { desc.Format=DXGI_FORMAT_R32G32_UINT; desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; }
    else if (depth_only) { desc.Format=DXGI_FORMAT_R32_UINT; desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; }
    else if (half_float) desc.Format=DXGI_FORMAT_R16G16B16A16_UINT;
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D12Resource> array;
    hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&array));
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv, rtv;
    const D3D12_DESCRIPTOR_HEAP_DESC srv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, depth_stencil ? 3u : 2u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, samples + 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (SUCCEEDED(hr)) hr = device->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(&srv));
    if (SUCCEEDED(hr)) hr = device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv));
    if (FAILED(hr)) return hr;
    const UINT srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    auto srv_handle = srv->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = desc.Format; view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; view.Texture2DArray.ArraySize = samples; view.Texture2DArray.MipLevels = 1;
    device->CreateShaderResourceView(array.Get(), &view, srv_handle);
    view = {}; view.Format = depth_stencil ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : depth_only ? DXGI_FORMAT_R32_FLOAT : desc.Format; view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS; srv_handle.ptr += srv_step;
    device->CreateShaderResourceView(window.resource.Get(), &view, srv_handle);
    if (depth_stencil) {
        srv_handle.ptr+=srv_step; view.Format=DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        device->CreateShaderResourceView(window.resource.Get(),&view,srv_handle);
    }
    auto rtv_handle = rtv->GetCPUDescriptorHandleForHeapStart();
    for (UINT sample = 0; sample < samples; ++sample) {
        D3D12_RENDER_TARGET_VIEW_DESC target{};
        target.Format = desc.Format; target.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        target.Texture2DArray.FirstArraySlice = sample; target.Texture2DArray.ArraySize = 1;
        device->CreateRenderTargetView(array.Get(), &target, rtv_handle); rtv_handle.ptr += rtv_step;
    }
    if (depth_stencil || depth_only) {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsv;
        const D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        hr=device->CreateDescriptorHeap(&dsv_desc,IID_PPV_ARGS(&dsv));
        if (FAILED(hr)) return hr;
        D3D12_DEPTH_STENCIL_VIEW_DESC target{};
        target.Format=depth_stencil ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D32_FLOAT; target.ViewDimension=D3D12_DSV_DIMENSION_TEXTURE2DMS;
        device->CreateDepthStencilView(window.resource.Get(),&target,dsv->GetCPUDescriptorHandleForHeapStart());
        window.sample_dsv=std::move(dsv);
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC target{};
        target.Format = desc.Format; target.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        device->CreateRenderTargetView(window.resource.Get(), &target, rtv_handle);
    }
    window.sample_linear.resize(static_cast<SIZE_T>(bytes));
    window.sample_array = std::move(array); window.sample_transfer = std::move(transfer);
    window.sample_srv = std::move(srv); window.sample_rtv = std::move(rtv);
    window.sample_srv_step = srv_step; window.sample_rtv_step = rtv_step;
    return S_OK;
}

// Single-sample D32S8: D3D12 copies depth (R32) and stencil (R8) as plane subresources 0/1;
// the XG copy uses the interleaved 8-byte image (depth +0, stencil +4) in sample_linear.
static bool planar_depth_stencil(const D3D12_RESOURCE_DESC& desc) {
    return desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS && desc.SampleDesc.Count==1;
}
static void split_depth_stencil(GpuWindow& window, void* mapped, bool into_planes) {
    const auto& desc = window.texture.resource_desc;
    auto* base = static_cast<unsigned char*>(mapped);
    for (UINT y = 0; y < desc.Height; ++y) for (UINT x = 0; x < desc.Width; ++x) {
        auto* linear = window.sample_linear.data() + (SIZE_T(y) * desc.Width + x) * 8;
        auto* depth = base + window.footprints[0].Offset + SIZE_T(y) * window.footprints[0].Footprint.RowPitch + SIZE_T(x) * 4;
        auto* stencil = base + window.footprints[1].Offset + SIZE_T(y) * window.footprints[1].Footprint.RowPitch + x;
        if (into_planes) { std::memcpy(depth, linear, 4); *stencil = linear[4]; }
        else { std::memcpy(linear, depth, 4); linear[4] = *stencil; std::memset(linear + 5, 0, 3); }
    }
}
static void interleave_samples(GpuWindow& window, void* mapped, bool into_array) {
    const auto& desc = window.texture.resource_desc;
    const UINT samples = desc.SampleDesc.Count;
    const UINT element=sample_pixel_bytes(desc.Format);
    for (UINT sample = 0; sample < samples; ++sample) {
        const auto& footprint = window.footprints[sample];
        for (UINT y = 0; y < desc.Height; ++y) for (UINT x = 0; x < desc.Width; ++x) {
            auto* linear = window.sample_linear.data() + ((SIZE_T(y) * desc.Width + x) * samples + sample) * element;
            auto* array = static_cast<unsigned char*>(mapped) + footprint.Offset + SIZE_T(y) * footprint.Footprint.RowPitch + x * element;
            std::memcpy(into_array ? array : linear, into_array ? linear : array, element);
        }
    }
}

namespace {
HRESULT record_texture_readback(GpuWindow* window,ID3D12GraphicsCommandList* list,D3D12_RESOURCE_STATES before,ID3D12QueryHeap* timestamps=nullptr) {
    if(window->gpu_layout_active) {
        if(timestamps)list->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,1);
        gpu_transition(list,window->resource.Get(),before,D3D12_RESOURCE_STATE_COPY_SOURCE);
        window->layout_transfer->retile(list,window->resource.Get());
        gpu_transition(list,window->resource.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        if(timestamps)list->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,2);
        return S_OK;
    }
    auto* copy_source = window->sample_array ? window->sample_array.Get() : window->resource.Get();
    if (window->sample_array) {
        gpu_transition(list, window->resource.Get(), before, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        gpu_transition(list, copy_source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto target = window->sample_rtv->GetCPUDescriptorHandleForHeapStart();
        auto source = window->sample_srv->GetGPUDescriptorHandleForHeapStart(); source.ptr += window->sample_srv_step;
        const auto& desc = window->texture.resource_desc;
        for (UINT sample = 0; sample < desc.SampleDesc.Count; ++sample) {
            const HRESULT hr = window->sample_transfer->record(list, window->sample_srv.Get(), source, target,
                UINT(desc.Width), desc.Height, sample, false);
            if (FAILED(hr)) return hr;
            target.ptr += window->sample_rtv_step;
        }
        gpu_transition(list, copy_source, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    } else gpu_transition(list, window->resource.Get(), before, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if(timestamps)list->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,1);
    if(window->gpu_sample_layout_active)window->sample_layout_transfer->retile_samples(list,copy_source);
    else for (UINT i = 0; i < window->footprints.size(); ++i) {
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = copy_source; source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        source.SubresourceIndex = i;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = window->readback.Get(); destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = window->footprints[i];
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }
    gpu_transition(list, copy_source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (window->sample_array) gpu_transition(list, window->resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if(timestamps)list->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,2);
    return S_OK;
}

HRESULT wait_coherence_copy(CoherenceReadback& copy) {
    auto completed=copy.fence->GetCompletedValue();
    if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
    if(completed>=copy.value)return S_OK;
    HRESULT hr=copy.fence->SetEventOnCompletion(copy.value,copy.completed.Get());
    if(FAILED(hr))return hr;
    if(WaitForSingleObject(copy.completed.Get(),5000)!=WAIT_OBJECT_0)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    completed=copy.fence->GetCompletedValue();
    return completed==UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : completed>=copy.value ? S_OK : E_PENDING;
}
HRESULT capture_gpu_image(GpuWindow& window) {
    auto* backing=gpu_backing(window.tracked_resource);if(!backing)return E_INVALIDARG;
    if(!backing->coherence) {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        auto hr=window.resource->GetDevice(IID_PPV_ARGS(&device));if(FAILED(hr))return hr;
        auto copy=std::make_unique<CoherenceReadback>();
        if(!copy->completed.IsValid())return HRESULT_FROM_WIN32(GetLastError());
        const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT,0,D3D12_COMMAND_QUEUE_FLAG_NONE,0};
        hr=device->CreateCommandQueue(&desc,IID_PPV_ARGS(&copy->queue));
        if(SUCCEEDED(hr))hr=device->CreateCommandAllocator(desc.Type,IID_PPV_ARGS(&copy->allocator));
        if(SUCCEEDED(hr))hr=device->CreateCommandList(0,desc.Type,copy->allocator.Get(),nullptr,IID_PPV_ARGS(&copy->list));
        if(SUCCEEDED(hr))hr=copy->list->Close();
        if(SUCCEEDED(hr))hr=device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&copy->fence));
        if(FAILED(hr))return hr;
        backing->coherence=std::move(copy);
    }
    auto& copy=*backing->coherence;
    auto hr=wait_coherence_copy(copy);if(FAILED(hr))return hr;
    static const bool timing=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}();
    static std::atomic<UINT> observations{0};
    const auto& desc=window.texture.resource_desc;
    const bool observe=timing && desc.Width>=1280 && desc.SampleDesc.Count>1 && observations.fetch_add(1)<24;
    if(observe && !copy.timing_attempted) {
        copy.timing_attempted=true;
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        HRESULT measured=window.resource->GetDevice(IID_PPV_ARGS(&device));
        const D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,3,0};
        if(SUCCEEDED(measured))measured=device->CreateQueryHeap(&query,IID_PPV_ARGS(&copy.timestamps));
        D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=3*sizeof(UINT64);
        buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
        if(SUCCEEDED(measured))measured=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&copy.timing_readback));
        if(SUCCEEDED(measured))measured=copy.queue->GetTimestampFrequency(&copy.timestamp_frequency);
        if(FAILED(measured) || !copy.timestamp_frequency) {
            copy.timestamps.Reset();copy.timing_readback.Reset();
            std::fprintf(stderr,"xone-era: coherence GPU timing unavailable 0x%08lX\n",measured);
        }
    }
    auto* timestamps=observe ? copy.timestamps.Get():nullptr;
    hr=copy.allocator->Reset();if(SUCCEEDED(hr))hr=copy.list->Reset(copy.allocator.Get(),nullptr);
    if(SUCCEEDED(hr) && timestamps)copy.list->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,0);
    if(SUCCEEDED(hr))hr=record_texture_readback(&window,copy.list.Get(),D3D12_RESOURCE_STATE_COMMON,timestamps);
    if(SUCCEEDED(hr) && timestamps)copy.list->ResolveQueryData(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,0,3,copy.timing_readback.Get(),0);
    if(SUCCEEDED(hr))hr=copy.list->Close();if(FAILED(hr))return hr;
    ID3D12CommandList* lists[]{copy.list.Get()};copy.queue->ExecuteCommandLists(1,lists);
    ++copy.value;hr=copy.queue->Signal(copy.fence.Get(),copy.value);if(FAILED(hr))return hr;
    hr=wait_coherence_copy(copy);
    if(SUCCEEDED(hr) && timestamps) {
        void* mapped=nullptr;const D3D12_RANGE read{0,3*sizeof(UINT64)};
        if(SUCCEEDED(copy.timing_readback->Map(0,&read,&mapped))) {
            UINT64 ticks[3]{};std::memcpy(ticks,mapped,sizeof ticks);
            const D3D12_RANGE no_write{0,0};copy.timing_readback->Unmap(0,&no_write);
            if(ticks[0]<=ticks[1] && ticks[1]<=ticks[2])std::fprintf(stderr,
                "xone-era: timing coherence-gpu host_ms=%llu format=%u export=%.3f transport=%.3f total=%.3f ms\n",GetTickCount64(),desc.Format,
                double(ticks[1]-ticks[0])*1000/copy.timestamp_frequency,double(ticks[2]-ticks[1])*1000/copy.timestamp_frequency,
                double(ticks[2]-ticks[0])*1000/copy.timestamp_frequency);
        }
    }
    return hr;
}
HRESULT flush_gpu_window(GpuWindow& window,const char* reason) {
    const auto retired=wait_gpu_window(window);if(FAILED(retired))return retired;
    if(!window.pending_cpu)return S_OK;
    if(window.completing)return E_PENDING;
    static const bool timing=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}();
    static std::atomic<UINT> observations{0};
    const auto& observed=window.texture.resource_desc;
    const bool measure=timing && observed.Width>=1280 && observed.SampleDesc.Count>1 && observations.fetch_add(1)<24;
    const auto started=measure ? std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto captured=started,mirrored=started;
    if(measure)
        std::fprintf(stderr,"xone-era: timing coherence reason=%s backing=%p %llux%u format=%u samples=%u bytes=%zu resident=%u\n",
            reason,static_cast<unsigned char*>(window.tracked_resource.allocation)+window.tracked_resource.canonical_offset,
            observed.Width,observed.Height,observed.Format,observed.SampleDesc.Count,window.tracked_resource.size,window.resident);
    window.completing=true;
    HRESULT hr=S_OK;
    const bool gpu_layout=window.gpu_layout_active || window.gpu_sample_layout_active;
    std::vector<unsigned char> commit;
    try {
        hr=capture_gpu_image(window);
        if(FAILED(hr)){window.completing=false;return hr;}
        if(measure)captured=std::chrono::steady_clock::now();
        if(!gpu_layout){commit.resize(window.tracked_resource.size);mirror_copy(window,commit.data(),false);}
        if(measure)mirrored=std::chrono::steady_clock::now();
    }
    catch(const std::bad_alloc&){window.completing=false;return E_OUTOFMEMORY;}
    auto* readback=window.gpu_layout_active ? window.layout_transfer->readback() :
        window.gpu_sample_layout_active ? window.sample_layout_transfer->readback() : window.readback.Get();
    const D3D12_RANGE read{0,gpu_layout ? window.tracked_resource.size : SIZE_T(window.staging_bytes)};
    void* mapped=nullptr;
    hr=readback->Map(0,&read,&mapped);
    if(SUCCEEDED(hr)) {
        try {
            // Raw GPU transport already includes canonical padding; no fallible conversion follows Map.
            if(gpu_layout)publish_mirror(window,mapped);
            else if(window.sample_array) {
                interleave_samples(window,mapped,false);
                const auto& desc=window.texture.resource_desc;
                const UINT pitch=UINT(desc.Width)*desc.SampleDesc.Count*sample_pixel_bytes(desc.Format);
                hr=window.texture.copy(window.texture.context.get(),true,window.sample_linear.data(),commit.data(),0,pitch,pitch*desc.Height,nullptr);
            } else if(planar_depth_stencil(window.texture.resource_desc)) {
                split_depth_stencil(window,mapped,false);
                const UINT row=UINT(window.texture.resource_desc.Width)*8;
                hr=window.texture.copy(window.texture.context.get(),true,window.sample_linear.data(),commit.data(),0,row,row*window.texture.resource_desc.Height,nullptr);
            } else for(UINT i=0;i<window.footprints.size();++i) {
                const auto& footprint=window.footprints[i];
                hr=window.texture.copy(window.texture.context.get(),true,static_cast<unsigned char*>(mapped)+footprint.Offset,commit.data(),i,
                    footprint.Footprint.RowPitch,footprint.Footprint.RowPitch*window.rows[i],nullptr);
                if(FAILED(hr))break;
            }
        } catch(const std::bad_alloc&){hr=E_OUTOFMEMORY;}
        const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);
    }
    if(SUCCEEDED(hr)) {
        if(!gpu_layout)publish_mirror(window,commit.data());
        supersede_older_esram_images(window);
        window.pending_cpu=false;
        hr=seal_tracked_window(window);
    }
    if(measure) {
        const auto finished=std::chrono::steady_clock::now();
        const auto ms=[](auto interval){return std::chrono::duration<double,std::milli>(interval).count();};
        std::fprintf(stderr,"xone-era: timing coherence-copy reason=%s format=%u capture=%.3f mirror=%.3f publish=%.3f total=%.3f ms gpu=%u hr=0x%08lX\n",
            reason,observed.Format,ms(captured-started),ms(mirrored-captured),ms(finished-mirrored),ms(finished-started),UINT(gpu_layout),hr);
    }
    window.completing=false;memory_changed.notify_all();return hr;
}
}
static HRESULT prepare_texture_upload(GpuWindow& window, void* canonical,const TitleGpuClearState& clear,bool discard_contents,
                                     const D3D12_SUBRESOURCE_DATA* input,bool gpu_allowed,UINT first_mip) {
    try {
        if (!window.upload) {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            HRESULT hr = window.resource->GetDevice(IID_PPV_ARGS(&device));
            if (FAILED(hr)) return hr;
            auto desc = window.resource->GetDesc();
            if (desc.SampleDesc.Count > 1) {
                hr = prepare_sample_array(window, device.Get(), desc);
                if (FAILED(hr)) return hr;
            }
            const bool planar = planar_depth_stencil(desc);
            if (planar && (desc.MipLevels != 1 || desc.DepthOrArraySize != 1)) return DXGI_ERROR_UNSUPPORTED;
            if (planar) window.sample_linear.resize(SIZE_T(desc.Width) * desc.Height * 8);
            const UINT count = (planar ? 2 : 1) * desc.MipLevels * (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize);
            window.footprints.resize(count); window.rows.resize(count);
            device->GetCopyableFootprints(&desc, 0, count, 0, window.footprints.data(), window.rows.data(), nullptr, &window.staging_bytes);
            for (UINT i = 0; i < count; ++i)
                window.staging_bytes = (std::max)(window.staging_bytes,
                    window.footprints[i].Offset + UINT64(window.footprints[i].Footprint.RowPitch) * window.rows[i] * window.footprints[i].Footprint.Depth);
            if (!window.staging_bytes || window.staging_bytes > (1ull << 30)) return DXGI_ERROR_UNSUPPORTED;
            D3D12_RESOURCE_DESC staging{};
            staging.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; staging.Width = window.staging_bytes;
            staging.Height = 1; staging.DepthOrArraySize = 1; staging.MipLevels = 1;
            staging.SampleDesc.Count = 1; staging.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            Microsoft::WRL::ComPtr<ID3D12Resource> upload, readback;
            hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &staging,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload));
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            if (SUCCEEDED(hr)) hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &staging,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
            if (FAILED(hr)) return hr;
            window.upload = std::move(upload); window.readback = std::move(readback);
        }
        window.gpu_layout_active=false;
        window.gpu_sample_layout_active=false;
        static const bool cpu_layout=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_CPU_LAYOUT",value,2)==1 && value[0]==L'1';}();
        {
            static const bool timing=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}();
            static std::atomic<UINT> observations{0};
            const auto& d=window.texture.resource_desc;
            if(timing && d.SampleDesc.Count>1 && d.Width>=1280 && observations.fetch_add(1)<8)
                std::fprintf(stderr,"xone-era: timing sample-ingress format=%u gpu_allowed=%u input=%u array=%u offsets=%u refused=%u transfer=%u discard=%u bypass=%u\n",
                    d.Format,UINT(gpu_allowed),UINT(input!=nullptr),UINT(window.sample_array!=nullptr),UINT(window.texture.sample_offsets!=nullptr),
                    UINT(window.sample_layout_refused),UINT(window.sample_layout_transfer!=nullptr),UINT(discard_contents),UINT(clear.bypass_htile));
        }
        if(gpu_allowed && !cpu_layout && !input && window.sample_array && window.texture.sample_offsets && !window.sample_layout_refused) {
            if(!window.sample_layout_transfer) {
                TitleTextureSampleOffsets offsets;
                const auto ready=window.texture.sample_offsets(window.texture.context.get(),&offsets);
                if(FAILED(ready))return ready;
                if(ready!=S_OK && [] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}())std::fprintf(stderr,"xone-era: timing sample-layout unavailable hr=0x%08lX\n",ready);
                if(ready==S_OK) {
                    Microsoft::WRL::ComPtr<ID3D12Device> device;
                    const auto bound=window.resource->GetDevice(IID_PPV_ARGS(&device));if(FAILED(bound))return bound;
                    auto transfer=std::make_unique<TextureLayoutTransfer>();
                    const auto& d=window.texture.resource_desc;
                    const auto result=transfer->initialize_samples(device.Get(),offsets,UINT(d.Width),d.Height,window.footprints,window.texture.bytes,window.texture.context);
                    if(result==S_OK)window.sample_layout_transfer=std::move(transfer);else window.sample_layout_refused=true;
                    wchar_t timing[2]{};
                    if(GetEnvironmentVariableW(L"XONE_ERA_TIMING",timing,2)==1 && timing[0]==L'1')
                        std::fprintf(stderr,"xone-era: timing sample-layout=%s %llux%u samples=%u format=%u bytes=%zu hr=0x%08lX\n",
                            result==S_OK ? "gpu" : "cpu",d.Width,d.Height,d.SampleDesc.Count,d.Format,window.texture.bytes,result);
                }
            }
            if(window.sample_layout_transfer) {
                if(!discard_contents) {
                    const auto valid=window.sample_layout_transfer->validate_samples(canonical,clear.bypass_htile);if(FAILED(valid))return valid;
                }
                const auto result=window.sample_layout_transfer->prepare(canonical);if(FAILED(result))return result;
                window.gpu_sample_layout_active=true;
                if(!discard_contents)return S_OK;
            }
        }
        if(gpu_allowed && !cpu_layout && !input && !window.sample_array && window.footprints.size()==1 &&
            window.texture.offsets && !window.gpu_layout_refused) {
            if(!window.layout_transfer) {
                const UINT32* offsets=nullptr;SIZE_T count=0;
                const auto ready=window.texture.offsets(window.texture.context.get(),&offsets,&count);
                if(FAILED(ready))return ready;
                if(ready==S_OK) {
                    Microsoft::WRL::ComPtr<ID3D12Device> device;HRESULT hr=window.resource->GetDevice(IID_PPV_ARGS(&device));
                    if(FAILED(hr))return hr;
                    auto transfer=std::make_unique<TextureLayoutTransfer>();const auto& desc=window.texture.resource_desc;
                    hr=transfer->initialize(device.Get(),{offsets,count},UINT(desc.Width),desc.Height,window.footprints[0],window.texture.bytes);
                    if(FAILED(hr))return hr;
                    if(hr==S_OK)window.layout_transfer=std::move(transfer);else window.gpu_layout_refused=true;
                    wchar_t timing[2]{};
                    if(GetEnvironmentVariableW(L"XONE_ERA_TIMING",timing,2)==1 && timing[0]==L'1')
                        std::fprintf(stderr,"xone-era: timing layout=%s width=%llu height=%u format=%u bytes=%zu\n",
                            hr==S_OK ? "gpu" : "cpu-budget",desc.Width,desc.Height,desc.Format,window.texture.bytes);
                }
            }
            if(window.layout_transfer) {
                const HRESULT hr=window.layout_transfer->prepare(canonical,discard_contents);if(FAILED(hr))return hr;
                window.gpu_layout_active=true;return S_OK;
            }
        }
        if(discard_contents) return S_OK; // Readback/sample staging is still required after a full clear.
        UINT64 input_row_bytes=0;
        if(input) {
            if(window.sample_array || !input->pData || input->RowPitch<=0 || input->SlicePitch<=0 ||
                window.rows.empty() || !window.rows[0] || !window.footprints[0].Footprint.Depth) return E_INVALIDARG;
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            HRESULT hr=window.resource->GetDevice(IID_PPV_ARGS(&device));if(FAILED(hr)) return hr;
            const auto desc=window.resource->GetDesc();
            device->GetCopyableFootprints(&desc,0,1,0,nullptr,nullptr,&input_row_bytes,nullptr);
            if(UINT64(input->RowPitch)<input_row_bytes || UINT64(input->RowPitch)>UINT64_MAX/window.rows[0] ||
                UINT64(input->SlicePitch)<UINT64(input->RowPitch)*window.rows[0] ||
                UINT64(input->SlicePitch)>SIZE_MAX/window.footprints[0].Footprint.Depth) return E_INVALIDARG;
        }
        void* mapped = nullptr;
        const D3D12_RANGE no_read{0, 0};
        HRESULT hr = window.upload->Map(0, &no_read, &mapped);
        if (FAILED(hr)) return hr;
        if (window.sample_array) {
            const auto& desc = window.texture.resource_desc;
            const UINT element=sample_pixel_bytes(desc.Format);
            const UINT row = UINT(desc.Width) * desc.SampleDesc.Count * element;
            hr = window.texture.copy(window.texture.context.get(), false, window.sample_linear.data(), canonical, 0, row, row * desc.Height,&clear);
            if (SUCCEEDED(hr) && (desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS || desc.Format==DXGI_FORMAT_R32_TYPELESS)) for (SIZE_T at=0;at<window.sample_linear.size();at+=element) {
                UINT32 bits; std::memcpy(&bits,window.sample_linear.data()+at,4);
                // SV_Depth cannot promise lossless NaN, signed-zero or denormal payloads.
                if (bits>0x3f800000u || (bits && !(bits&0x7f800000u))) { hr=DXGI_ERROR_UNSUPPORTED; break; }
            }
            if (SUCCEEDED(hr)) interleave_samples(window, mapped, true);
        } else if (planar_depth_stencil(window.texture.resource_desc)) {
            const UINT row = UINT(window.texture.resource_desc.Width) * 8;
            hr = window.texture.copy(window.texture.context.get(), false, window.sample_linear.data(), canonical, 0, row,
                row * window.texture.resource_desc.Height, &clear);
            if (SUCCEEDED(hr)) split_depth_stencil(window, mapped, true);
        } else for (UINT i = 0; i < window.footprints.size(); ++i) {
            if(i%window.texture.resource_desc.MipLevels<first_mip)continue;
            const auto& footprint = window.footprints[i];
            const UINT slice = footprint.Footprint.RowPitch * window.rows[i];
            if(i==0 && input) {
                for(UINT z=0;z<footprint.Footprint.Depth;++z) for(UINT y=0;y<window.rows[i];++y)
                    std::memcpy(static_cast<unsigned char*>(mapped)+footprint.Offset+SIZE_T(z)*slice+SIZE_T(y)*footprint.Footprint.RowPitch,
                        static_cast<const unsigned char*>(input->pData)+SIZE_T(z)*input->SlicePitch+SIZE_T(y)*input->RowPitch,SIZE_T(input_row_bytes));
            } else hr = window.texture.copy(window.texture.context.get(), false, static_cast<unsigned char*>(mapped) + footprint.Offset,
                canonical, i, footprint.Footprint.RowPitch, slice,&clear);
            if (FAILED(hr)) break;
        }
        const D3D12_RANGE written{0, static_cast<SIZE_T>(window.staging_bytes)};
        window.upload->Unmap(0, &written);
        return hr;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT title_gpu_texture_first_resident_mip(const TitleGpuResource& texture,UINT& first_mip) {
    return first_resident_mip(texture,first_mip);
}
HRESULT begin_title_gpu_texture(TitleGpuResource& texture, ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state,bool discard_contents,
                                const D3D12_SUBRESOURCE_DATA* input,bool read_only,ID3D12CommandQueue* ordered_queue,UINT first_mip) {
    if(discard_contents && input) return E_INVALIDARG;
    if(read_only && (discard_contents || input || !gpu_read_only(state)))return E_INVALIDARG;
    std::unique_lock lock(memory_mutex);
    auto* existing=gpu_window(texture,gpu_backing(texture));if(!existing)return E_INVALIDARG;
    if(existing->active && existing->batch_request && (discard_contents || input))return E_INVALIDARG;
    const auto resumed=validate_texture_batch_resume(texture,existing,state,first_mip,read_only);
    if(FAILED(resumed))return resumed;
    const auto& resource_desc=existing->texture.resource_desc;
    if(first_mip>=resource_desc.MipLevels || (first_mip && (!read_only || discard_contents || input)))return E_INVALIDARG;
    if(existing->tracked && first_mip<existing->first_mip) {
        if(existing->active || existing->preparing || existing->completing)return HRESULT_FROM_WIN32(ERROR_BUSY);
        auto expanded=wait_gpu_window(*existing);if(FAILED(expanded))return expanded;
        expanded=flush_gpu_window(*existing);if(FAILED(expanded))return expanded;
        detach_gpu_tracking(*existing);
    }
    if(existing->tracked)first_mip=(std::min)(first_mip,existing->first_mip);
    std::vector<TitleTextureRange> access;
    if(first_mip) try {
        if(!existing->texture.subresource_range || resource_desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || resource_desc.SampleDesc.Count!=1)return DXGI_ERROR_UNSUPPORTED;
        for(UINT slice=0;slice<resource_desc.DepthOrArraySize;++slice)for(UINT mip=first_mip;mip<resource_desc.MipLevels;++mip) {
            TitleTextureRange range;const auto span_hr=existing->texture.subresource_range(existing->texture.context.get(),slice*resource_desc.MipLevels+mip,&range);
            if(FAILED(span_hr))return span_hr;
            if(!range.size || range.offset>texture.size || range.size>texture.size-range.offset)return E_INVALIDARG;
            access.push_back(range);
        }
        std::sort(access.begin(),access.end(),[](const auto& a,const auto& b){return a.offset<b.offset;});
        for(SIZE_T i=1;i<access.size();) {
            auto& previous=access[i-1];const auto& next=access[i];
            if(next.offset<=previous.offset+previous.size){previous.size=(std::max)(previous.offset+previous.size,next.offset+next.size)-previous.offset;access.erase(access.begin()+i);}
            else ++i;
        }
    } catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
    GpuBacking* backing = nullptr; GpuWindow* window = nullptr;
    HRESULT hr = claim_gpu_window(texture, list, state, true, backing, window,ordered_queue,access);
    if (FAILED(hr)) {std::fprintf(stderr,"xone-era: texture ingress claim failed 0x%08lX\n",hr);return hr;}
    if(hr==S_FALSE) {
        if(discard_contents || input || !window->tracked)return E_INVALIDARG;
        window->read_only=window->read_only && read_only;
        hr=seal_tracked_window(*window);if(FAILED(hr))return hr;
        gpu_transition(list,texture.resource,D3D12_RESOURCE_STATE_COMMON,state);return S_OK;
    }
    window->read_only=read_only;
    if(!window->tracked)window->first_mip=first_mip;
    if(discard_contents) {
        const auto& desc=window->texture.resource_desc;
        const bool full_copy=state==D3D12_RESOURCE_STATE_COPY_DEST || state==D3D12_RESOURCE_STATE_RESOLVE_DEST;
        if(!full_copy && (desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels!=1 || desc.DepthOrArraySize!=1 ||
            (state!=D3D12_RESOURCE_STATE_RENDER_TARGET && state!=D3D12_RESOURCE_STATE_DEPTH_WRITE))) {
            release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();return E_INVALIDARG;
        }
    }
    window->preparing = true;
    auto* canonical = static_cast<unsigned char*>(texture.allocation) + texture.canonical_offset;
    auto clear=texture.clear;
    clear.bypass_htile=(window->texture.resource_desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
        read_only && !(state&D3D12_RESOURCE_STATE_DEPTH_READ);
    hr=prepare_gpu_tracking(texture,*window,clear,discard_contents && !input,access);
    if(FAILED(hr)){release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();window->preparing=false;memory_changed.notify_all();return hr;}
    if(window->tracked && input) {
        hr=flush_gpu_window(*window);
        if(FAILED(hr)){release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();window->preparing=false;memory_changed.notify_all();return hr;}
    }
    // Reference 14055c940/1401bdea0: a full native clear does not re-upload an unchanged resident image.
    if(window->tracked && !input && (discard_contents ? window->resident && window->upload : window->reuse)) {
        window->preparing=false;
        gpu_transition(list,texture.resource,D3D12_RESOURCE_STATE_COMMON,state);
        return S_OK;
    }
    window->htile_neutral=false; // The upload below decodes canonical bytes with this interval's HTILE mode.
    if(discard_contents) {
        // Only the staging refresh below must wait before overwriting an earlier submission's upload.
        hr=wait_gpu_window(*window);
        if(FAILED(hr)){release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();window->preparing=false;memory_changed.notify_all();return hr;}
    }
    std::vector<unsigned char> incoming;
    if(window->tracked) try {
        incoming.resize(texture.size);mirror_copy(*window,incoming.data(),false);canonical=incoming.data();
    } catch(const std::bad_alloc&) {
        release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();window->preparing=false;memory_changed.notify_all();return E_OUTOFMEMORY;
    }
    // The ownership gate keeps this range alive and exclusive while CPU layout
    // conversion runs; original helpers may call allocation hooks themselves.
    lock.unlock();
    hr = prepare_texture_upload(*window, canonical,clear,discard_contents,input,list->GetType()==D3D12_COMMAND_LIST_TYPE_DIRECT,first_mip);
    lock.lock();
    window->preparing = false;
    if (FAILED(hr)) { std::fprintf(stderr,"xone-era: texture ingress layout failed 0x%08lX\n",hr);release_physical(*window, &texture, false); window->active = nullptr; window->list.Reset(); return hr; }
    if(discard_contents) {
        // A full clear defines all samples/aspects; do not decode an undefined preimage (e.g. HTILE).
        gpu_transition(list,texture.resource,D3D12_RESOURCE_STATE_COMMON,state);
        return S_OK;
    }
    if(window->gpu_layout_active) {
        gpu_transition(list,texture.resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        window->layout_transfer->detile(list,texture.resource);
        gpu_transition(list,texture.resource,D3D12_RESOURCE_STATE_COPY_DEST,state);return S_OK;
    }
    auto* copy_target = window->sample_array ? window->sample_array.Get() : texture.resource;
    gpu_transition(list, copy_target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    if(window->gpu_sample_layout_active)window->sample_layout_transfer->detile_samples(list,copy_target);
    else for (UINT i = 0; i < window->footprints.size(); ++i) {
        if(i%resource_desc.MipLevels<first_mip)continue;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = window->upload.Get(); source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = window->footprints[i];
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = copy_target; destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = i;
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }
    if (window->sample_array) {
        gpu_transition(list, copy_target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const auto write_state=window->sample_dsv ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
        gpu_transition(list, texture.resource, D3D12_RESOURCE_STATE_COMMON, write_state);
        auto target = window->sample_rtv->GetCPUDescriptorHandleForHeapStart();
        const auto& desc = window->texture.resource_desc;
        target.ptr += SIZE_T(desc.SampleDesc.Count) * window->sample_rtv_step;
        if (window->sample_dsv) target=window->sample_dsv->GetCPUDescriptorHandleForHeapStart();
        hr = window->sample_transfer->record(list, window->sample_srv.Get(), window->sample_srv->GetGPUDescriptorHandleForHeapStart(),
            target, UINT(desc.Width), desc.Height, 0, true);
        if (FAILED(hr)) return hr;
        gpu_transition(list, copy_target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        gpu_transition(list, texture.resource, write_state, state);
    } else gpu_transition(list, texture.resource, D3D12_RESOURCE_STATE_COPY_DEST, state);
    return S_OK;
}

HRESULT transition_title_gpu_texture_subresource(TitleGpuResource& texture,ID3D12GraphicsCommandList* list,UINT subresource,D3D12_RESOURCE_STATES state) {
    std::lock_guard lock(memory_mutex);
    auto* window=gpu_window(texture,gpu_backing(texture));
    if(!window || !window->texture.context || window->active!=&texture || window->list.Get()!=list || window->copied_back)return E_INVALIDARG;
    if(window->preparing)return E_PENDING;
    const auto& desc=window->texture.resource_desc;
    const UINT count=UINT(desc.MipLevels)*(desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u:UINT(desc.DepthOrArraySize));
    if(subresource>=count || subresource%desc.MipLevels<window->first_mip)return E_INVALIDARG;
    if(desc.SampleDesc.Count!=1 || (desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))return DXGI_ERROR_UNSUPPORTED;
    if(state!=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE && state!=D3D12_RESOURCE_STATE_UNORDERED_ACCESS)return DXGI_ERROR_UNSUPPORTED;
    if(state==D3D12_RESOURCE_STATE_UNORDERED_ACCESS && (window->read_only || !(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))return E_INVALIDARG;
    try {if(window->subresource_states.empty())window->subresource_states.assign(count,window->state);}
    catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
    auto& before=window->subresource_states[subresource];
    gpu_transition(list,texture.resource,before,state,subresource);before=state;
    return S_OK;
}
HRESULT end_title_gpu_texture(TitleGpuResource& texture, ID3D12GraphicsCommandList* list) {
    std::lock_guard lock(memory_mutex);
    auto* window = gpu_window(texture, gpu_backing(texture));
    if (!window || !window->texture.context || window->active != &texture || window->list.Get() != list || window->copied_back)
        return E_INVALIDARG;
    if (window->preparing) return E_PENDING;
    for(UINT i=0;i<window->subresource_states.size();++i)
        gpu_transition(list,texture.resource,window->subresource_states[i],window->state,i);
    window->subresource_states.clear();
    if (window->read_only) {
        gpu_transition(list,texture.resource,window->state,D3D12_RESOURCE_STATE_COMMON);
        window->copied_back=true;return S_OK;
    }
    if(window->tracked) {
        gpu_transition(list,texture.resource,window->state,D3D12_RESOURCE_STATE_COMMON);
        window->copied_back=true;return S_OK;
    }
    const HRESULT hr=record_texture_readback(window,list,window->state);
    if(SUCCEEDED(hr))window->copied_back=true;
    return hr;
}

namespace {
struct QueuedGpuResources {
    std::vector<TitleGpuResource> pins;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> uploads;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 value=0;
    ~QueuedGpuResources() {
        if(fence) {
            const auto completed=fence->GetCompletedValue();
            bool retired=completed!=UINT64_MAX;
            if(retired && completed<value) {
                Microsoft::WRL::Wrappers::Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));
                retired=event.IsValid() && SUCCEEDED(fence->SetEventOnCompletion(value,event.Get())) &&
                    WaitForSingleObject(event.Get(),5000)==WAIT_OBJECT_0 && fence->GetCompletedValue()!=UINT64_MAX;
            }
            if(!retired) {
                std::fputs("xone-era: queued resource retirement failed; retaining in-flight ownership\n",stderr);
                RaiseFailFastException(nullptr,nullptr,0);std::abort();
            }
            // A retired lease is a logical owner; a later batch may already use this image.
            for(auto& pin:pins)if(FAILED(release_title_gpu_resource(pin,fence.Get(),value,true))) {
                std::fputs("xone-era: queued resource release failed\n",stderr);
                RaiseFailFastException(nullptr,nullptr,0);std::abort();
            }
        } else {
            std::lock_guard lock(memory_mutex);
            for(auto& pin:pins) {
                auto* backing=gpu_backing(pin);auto* window=gpu_window(pin,backing);
                --window->owners;--backing->gpu_pins;pin.resource->Release();
            }
        }
    }
};
}
HRESULT prepare_title_gpu_submission(std::span<TitleGpuResource* const> resources,std::shared_ptr<void>& lease) try {
    lease.reset();
    std::lock_guard lock(memory_mutex);
    for(SIZE_T i=0;i<resources.size();++i) {
        auto* resource=resources[i];
        if(!resource || std::find(resources.begin(),resources.begin()+i,resource)!=resources.begin()+i)return E_INVALIDARG;
        auto* window=gpu_window(*resource,gpu_backing(*resource));
        if(!window || window->active!=resource || !window->copied_back)return E_INVALIDARG;
        if(window->texture.context ? (!window->tracked && !window->read_only) : (!window->read_only || !window->upload_snapshot))return S_FALSE;
    }
    auto retained=std::make_shared<QueuedGpuResources>();
    retained->pins.reserve(resources.size());retained->uploads.reserve(resources.size());
    for(auto* resource:resources) {
        auto* backing=gpu_backing(*resource);auto* window=gpu_window(*resource,backing);
        retained->pins.push_back(*resource);++window->owners;++backing->gpu_pins;resource->resource->AddRef();
        if(!window->texture.context) {
            retained->uploads.push_back(window->upload);
            retained->uploads.insert(retained->uploads.end(),window->recording_uploads.begin(),window->recording_uploads.end());
        }
    }
    lease=std::move(retained);return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
HRESULT publish_title_gpu_submission(const std::shared_ptr<void>& lease,ID3D12CommandQueue* queue,ID3D12Fence* fence,UINT64 value) {
    if(!lease || !queue || !fence)return E_INVALIDARG;
    const auto retained=std::static_pointer_cast<QueuedGpuResources>(lease);
    std::lock_guard lock(memory_mutex);
    if(retained->fence)return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IUnknown> queue_device,fence_device;
    auto hr=queue->GetDevice(IID_PPV_ARGS(&queue_device));if(SUCCEEDED(hr))hr=fence->GetDevice(IID_PPV_ARGS(&fence_device));
    if(FAILED(hr))return hr;
    if(queue_device.Get()!=fence_device.Get())return DXGI_ERROR_INVALID_CALL;
    for(auto& pin:retained->pins) {
        auto* backing=gpu_backing(pin);auto* window=gpu_window(pin,backing);
        if(!window || !window->active || !window->copied_back)return E_INVALIDARG;
        if(backing->device.Get()!=queue_device.Get())return DXGI_ERROR_INVALID_CALL;
    }
    retained->fence=fence;retained->value=value;
    for(auto& pin:retained->pins) {
        auto* window=gpu_window(pin,gpu_backing(pin));
        if(!window || !window->active || !window->copied_back)return E_INVALIDARG;
        if(window->tracked) {
            window->tracked_resource=pin;
            if(!window->read_only) {
                publish_pending_gpu_window(*window);
            }
            window->resident_clear=window->active_clear;window->resident=true;
        }
        window->queued_fence=fence;window->queued_value=value;window->ordered_queue=queue;
        for(auto& upload:window->recording_uploads)if(window->spare_uploads.size()<64 &&
            upload->GetDesc().Width*(window->spare_uploads.size()+1)<=(8u<<20))
            window->spare_uploads.push_back({std::move(upload),fence,value});
        window->recording_uploads.clear();window->batch_request=nullptr;
        if(auto proof=window->input_proof.lock())proof->published=window->read_only && window->upload_snapshot;
        release_physical(*window,window->active,false);window->active=nullptr;window->list.Reset();window->copied_back=false;window->active_thread=0;
        if(window->tracked) {const auto hr=seal_tracked_window(*window);if(FAILED(hr))return hr;}
    }
    memory_changed.notify_all();return S_OK;
}

HRESULT complete_title_gpu_resource(TitleGpuResource& buffer, ID3D12Fence* fence, UINT64 value) {
    std::unique_lock lock(memory_mutex);
    auto* backing = gpu_backing(buffer);
    auto* window = gpu_window(buffer, backing);
    if (!window || window->active != &buffer) return E_INVALIDARG;
    if (!window->copied_back || window->completing) return E_PENDING;
    const HRESULT hr = completed_fence(backing, fence, value);
    if (FAILED(hr)) return hr;
    if(window->tracked) {
        window->tracked_resource=buffer;
        if(!window->read_only) {
            publish_pending_gpu_window(*window);
        }
        window->resident_clear=window->active_clear;window->resident=true;
        window->batch_request=nullptr;window->recording_uploads.clear();
        if(auto proof=window->input_proof.lock())proof->published=window->read_only && window->upload_snapshot;
        release_physical(*window,&buffer,false);window->active=nullptr;window->list.Reset();window->copied_back=false;window->active_thread=0;
        const auto sealed=seal_tracked_window(*window);if(FAILED(sealed))return sealed;
        memory_changed.notify_all();return S_OK;
    }
    if((window->gpu_layout_active || window->gpu_sample_layout_active) && !window->read_only) {
        // The GPU snapshot already contains every texel and padding byte.
        // Map may fail before publication; no fallible conversion follows it.
        window->completing=true;auto* readback=window->gpu_layout_active ? window->layout_transfer->readback() : window->sample_layout_transfer->readback();
        const D3D12_RANGE read{0,buffer.size};void* mapped=nullptr;
        lock.unlock();const HRESULT mapped_result=readback->Map(0,&read,&mapped);lock.lock();
        if(FAILED(mapped_result)){window->completing=false;return mapped_result;}
        std::memcpy(static_cast<unsigned char*>(buffer.allocation)+buffer.canonical_offset,mapped,buffer.size);
        const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);window->completing=false;
    // Read-only use retains ownership/fence retirement without redundant writeback.
    } else if ((window->texture.context || window->staged_buffer) && !window->read_only) {
        window->completing = true;
        auto* canonical = static_cast<unsigned char*>(buffer.allocation) + buffer.canonical_offset;
        lock.unlock();
        HRESULT converted = S_OK;
        std::vector<unsigned char> commit;
        try {
            commit.assign(canonical, canonical + buffer.size);
            void* mapped = nullptr;
            const D3D12_RANGE read{0,static_cast<SIZE_T>(window->staging_bytes)};
            auto* readback=window->readback.Get();
            converted = readback->Map(0, &read, &mapped);
            if (SUCCEEDED(converted)) {
                if (window->staged_buffer) std::memcpy(commit.data(), mapped, buffer.size);
                else if (window->sample_array) {
                    interleave_samples(*window, mapped, false);
                    const auto& desc = window->texture.resource_desc;
                    const UINT row = UINT(desc.Width) * desc.SampleDesc.Count * sample_pixel_bytes(desc.Format);
                    converted = window->texture.copy(window->texture.context.get(), true, window->sample_linear.data(), commit.data(),
                        0, row, row * desc.Height,nullptr);
                } else if (planar_depth_stencil(window->texture.resource_desc)) {
                    split_depth_stencil(*window, mapped, false);
                    const UINT row = UINT(window->texture.resource_desc.Width) * 8;
                    converted = window->texture.copy(window->texture.context.get(), true, window->sample_linear.data(), commit.data(),
                        0, row, row * window->texture.resource_desc.Height,nullptr);
                } else for (UINT i = 0; i < window->footprints.size(); ++i) {
                    const auto& footprint = window->footprints[i];
                    converted = window->texture.copy(window->texture.context.get(), true,
                        static_cast<unsigned char*>(mapped) + footprint.Offset, commit.data(), i,
                        footprint.Footprint.RowPitch, footprint.Footprint.RowPitch * window->rows[i],nullptr);
                    if (FAILED(converted)) break;
                }
                const D3D12_RANGE no_write{0, 0};
                readback->Unmap(0, &no_write);
            }
        } catch (const std::bad_alloc&) { converted = E_OUTOFMEMORY; }
        lock.lock();
        window->completing = false;
        if (FAILED(converted)) return converted; // Preserve the gate and canonical preimage for a retry.
        std::memcpy(canonical, commit.data(), commit.size());
    }
    window->batch_request=nullptr;window->recording_uploads.clear();
        if(auto proof=window->input_proof.lock())proof->published=window->read_only && window->upload_snapshot;
    release_physical(*window, &buffer, false);
    window->active = nullptr; window->list.Reset(); window->copied_back = false;
    window->active_thread=0;memory_changed.notify_all();
    return S_OK;
}

static HRESULT map_title_gpu_resource_impl(TitleGpuResource& buffer,void** address,bool wait,bool write,bool drain_batch) {
    if (!address) return E_INVALIDARG;
    *address = nullptr;
    if(drain_batch)drain_current_gpu_batch();
    std::unique_lock lock(memory_mutex);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    for(;;) {
        const auto attempt=[&]() -> HRESULT {
            auto* backing = gpu_backing(buffer);
            auto* window = gpu_window(buffer, backing);
            if (!window || backing->retiring) return E_INVALIDARG;
            if(window->texture.context || !window->read_only || !window->upload_snapshot) {
                const auto retired=wait_gpu_window(*window,wait);if(FAILED(retired))return retired;
            }
            const auto synchronized=cpu_memory_access(static_cast<unsigned char*>(buffer.allocation)+buffer.canonical_offset,buffer.size,write,false,drain_batch);
            if(FAILED(synchronized))return synchronized;
            for (const auto& [range, engaged_alias] : backing->engaged_windows()) {
                const auto& alias=*engaged_alias;
                if (alias.active) {alias.request_batch();return E_PENDING;}
                if (alias.cpu && buffer.canonical_offset < range.first + range.second &&
                    range.first < buffer.canonical_offset + buffer.size) return HRESULT_FROM_WIN32(ERROR_BUSY);
            }
            HRESULT hr = physical_pages(buffer, window->physical_pages, false);
            if (FAILED(hr)) return hr;
            for (UINT page = 0; page < window->physical_pages.size(); ++page) if (window->physical_pages[page]) {
                if (esram.pages[page].gpu) return E_PENDING;
                if (esram.pages[page].cpu) return HRESULT_FROM_WIN32(ERROR_BUSY);
            }
            for (UINT page = 0; page < window->physical_pages.size(); ++page)
                if (window->physical_pages[page]) esram.pages[page].cpu = &buffer;
            window->cpu = &buffer;backing->engage(buffer.canonical_offset,buffer.size,window);
            *address = static_cast<unsigned char*>(buffer.allocation) + buffer.canonical_offset;
            return S_OK;
        };
        const HRESULT hr=attempt();
        if(hr!=E_PENDING || !wait)return hr;
        // Waiting on this thread's own unsubmitted interval would deadlock.
        auto* backing=gpu_backing(buffer);
        for(const auto& [range,alias]:backing->windows)
            if(alias.active && alias.active_thread==GetCurrentThreadId())return E_PENDING;
        if(memory_changed.wait_until(lock,deadline)==std::cv_status::timeout)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
}

HRESULT map_title_gpu_resource(TitleGpuResource& buffer,void** address,bool wait,bool write) {
    return map_title_gpu_resource_impl(buffer,address,wait,write,true);
}

HRESULT title_gpu_resources_overlap(const TitleGpuResource& first,const TitleGpuResource& second,bool& overlap) {
    overlap=false;
    std::lock_guard lock(memory_mutex);
    auto* a=gpu_backing(first);auto* b=gpu_backing(second);
    if(!gpu_window(first,a) || !gpu_window(second,b))return E_INVALIDARG;
    if(a==b && first.canonical_offset<second.canonical_offset+second.size && second.canonical_offset<first.canonical_offset+first.size) {
        overlap=true;return S_OK;
    }
    std::array<bool,512> left{},right{};
    auto hr=physical_pages(first,left,false);if(SUCCEEDED(hr))hr=physical_pages(second,right,false);
    if(FAILED(hr))return hr;
    for(UINT page=0;page<left.size();++page)if(left[page] && right[page]){overlap=true;break;}
    return S_OK;
}
HRESULT unmap_title_gpu_resource(TitleGpuResource& buffer) {
    std::lock_guard lock(memory_mutex);
    auto* window = gpu_window(buffer, gpu_backing(buffer));
    if (!window || window->cpu != &buffer) return E_INVALIDARG;
    release_physical(*window, &buffer, true);
    window->cpu = nullptr;
    if(window->tracked){const auto hr=seal_tracked_window(*window);if(FAILED(hr))return hr;}
    memory_changed.notify_all();
    return S_OK;
}
HRESULT set_title_gpu_clear(TitleGpuResource& resource,UINT aspects,UINT32 depth,UINT8 stencil,bool native_write) {
    FLOAT value=0;std::memcpy(&value,&depth,sizeof value);
    if(!aspects || (aspects&~3u) || ((aspects&1) && !(value>=0.f && value<=1.f))) return E_INVALIDARG;
    drain_current_gpu_batch();
    std::lock_guard lock(memory_mutex);
    auto* backing=gpu_backing(resource);auto* window=gpu_window(resource,backing);
    if(!window || !window->texture.context || backing->retiring ||
        !(window->resource->GetDesc().Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return E_INVALIDARG;
    if(window->active) return E_PENDING;
    if(window->cpu) return HRESULT_FROM_WIN32(ERROR_BUSY);
    if(aspects&1) resource.clear.depth=depth;
    if(aspects&2) resource.clear.stencil=stencil;
    resource.clear.known|=UINT8(aspects);
    // A recorded native clear changes the resident image as well as its logical clear register.
    if(native_write && window->tracked && window->resident)window->resident_clear=resource.clear;
    return S_OK;
}

HRESULT release_title_gpu_resource(TitleGpuResource& buffer, ID3D12Fence* fence, UINT64 value,bool retained_owner) {
    if (!buffer.resource || !fence) return E_INVALIDARG;
    std::shared_ptr<void> allocation_owner; // Release callbacks only after pins and tracked views have retired.
    GpuWindows::node_type retired_window; // Destroy original layout helpers after releasing the registry lock.
    std::lock_guard lock(memory_mutex);
    const auto base = reinterpret_cast<std::uintptr_t>(buffer.allocation);
    auto found = title_regions.upper_bound(base);
    if (found == title_regions.begin()) return E_INVALIDARG;
    --found;
    if (buffer.composite && (found->first != base || !found->second.graphics)) return E_INVALIDARG;
    auto* backing = static_cast<GpuBacking*>(&found->second);
    if ((!found->second.xmem || found->second.graphics) && !buffer.composite) {
        const auto commit = found->second.commits.find(base);
        if (commit == found->second.commits.end()) return E_INVALIDARG;
        backing = &commit->second;
    }
    if (!backing->gpu_pins) return E_INVALIDARG;
    auto* window = gpu_window(buffer, backing);
    if (buffer.representation ? !window : backing->buffer.Get() != buffer.resource) return E_INVALIDARG;
    // A cached logical owner can retire without canceling another alias's active use.
    const bool shared_use=retained_owner && window && window->owners>1 && (window->active || window->cpu) &&
        window->active!=&buffer && window->cpu!=&buffer;
    if (window && window->cpu && !shared_use) return E_PENDING;
    if (window && (window->texture.context || window->staged_buffer) && window->active && !shared_use) return E_PENDING;
    if (window && window->active && (window->active != &buffer || !window->copied_back) && !shared_use) return E_PENDING;
    const HRESULT hr = completed_fence(backing, fence, value);
    if(FAILED(hr) && !(hr==E_PENDING && retained_owner && window && window->owners>1 && window->queued_fence))return hr;
    if (window) {
        if(window->owners==1) {const auto synchronized=flush_gpu_window(*window);if(FAILED(synchronized))return synchronized;}
        if(!shared_use){window->active=nullptr;window->list.Reset();window->copied_back=false;}
        if (!--window->owners) {
            detach_gpu_tracking(*window);
            const auto range = backing->windows.equal_range({buffer.canonical_offset, buffer.size});
            for (auto at = range.first; at != range.second; ++at)
                if (&at->second == window) { std::erase_if(backing->engaged,[window](const auto& entry){return entry.second==window;});
                    if(!window->texture.context)recycle_buffer_uploads(*window);
                    retired_window = backing->windows.extract(at); break; }
        }
    }
    buffer.resource->Release();
    allocation_owner=std::move(buffer.allocation_owner);
    buffer = {};
    --backing->gpu_pins;
    if (found->second.retiring && !found->second.gpu_pins &&
        std::none_of(found->second.commits.begin(),found->second.commits.end(),[](const auto& entry){return entry.second.gpu_pins!=0;}) &&
        !destroy_region(found))
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

bool same_library(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
        return (x >= 'A' && x <= 'Z' ? x + 32 : x) == (y >= 'A' && y <= 'Z' ? y + 32 : y);
    });
}

HRESULT pin_title_audio_memory(void* address, std::size_t bytes) {
    std::lock_guard lock(memory_mutex);
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    auto found = title_regions.upper_bound(start);
    if (found == title_regions.begin()) return E_INVALIDARG;
    --found;
    auto& region = found->second;
    const auto offset = start - found->first;
    if (!bytes || !region.xmem || region.graphics || region.retiring ||
        offset > region.size || bytes > region.size - offset) return E_INVALIDARG;
    if (region.gpu_pins || !region.windows.empty()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    ++region.gpu_pins; // Shared backing lifetime pin; no GPU resource is created.
    return S_OK;
}
void unpin_title_audio_memory(void* address) {
    std::lock_guard lock(memory_mutex);
    auto found = title_regions.upper_bound(reinterpret_cast<std::uintptr_t>(address));
    if (found == title_regions.begin()) return;
    --found;
    if (reinterpret_cast<std::uintptr_t>(address) - found->first >= found->second.size || !found->second.gpu_pins) return;
    if (!--found->second.gpu_pins && found->second.retiring) (void)destroy_region(found);
}

void set_title_module(void* base) { title_module.store(static_cast<HMODULE>(base)); }

[[noreturn]] void WINAPI era_ExitProcess(UINT code) {
    std::fprintf(stderr,"xone-era: title ExitProcess code=0x%X caller=%p\n",code,_ReturnAddress());std::fflush(stderr);
    const HRESULT result=close_connected_storage();
    if(FAILED(result))std::fprintf(stderr,"xone-era: storage close failed before ExitProcess: 0x%08lX\n",static_cast<unsigned long>(result));
    ::ExitProcess(code);
}

HRESULT set_title_storage_root(const std::wstring& root) {
    std::wstring full = root.empty() ? std::wstring{} : full_path(root.c_str());
    if(!root.empty() && full.empty()){const DWORD error=GetLastError();return HRESULT_FROM_WIN32(error?error:ERROR_INVALID_NAME);}
    const HRESULT closed=close_connected_storage();if(FAILED(closed))return closed;
    if (!full.empty() && full.back() != L'\\') full += L'\\';
    {
        std::lock_guard lock(storage_mutex);
        storage_root = std::move(full);
    }
    reset_title_users();
    return begin_connected_storage(!root.empty());
}
std::wstring title_storage_root() { std::lock_guard lock(storage_mutex); return storage_root; }
bool title_writable_path(const std::wstring& path) { return writable_path(path.c_str()); }

// Reference 140183bd0: the title's own CRT (FMOD's default file system) opens title paths with the
// CreateFile translation and storage-only writes; the FILE stays owned by that CRT for fread/fclose.
HMODULE title_crt() {
    static const HMODULE module = LoadLibraryExW(L"msvcr110.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return module;
}
errno_t open_title_stream(FILE** out, const char* path, const char* mode) {
    if (!out) return EINVAL;
    *out = nullptr;
    if (!path || !*path || !mode || !*mode) return EINVAL;
    constexpr std::string_view modes[]{"r", "rb", "rt", "r+", "r+b", "rb+", "r+t", "rt+", "w", "wb", "wt", "w+", "w+b", "wb+",
                                       "w+t", "wt+", "a", "ab", "at", "a+", "a+b", "ab+", "a+t", "at+"};
    if (std::find(std::begin(modes), std::end(modes), std::string_view(mode)) == std::end(modes)) {
        std::fprintf(stderr, "xone-era: CRT fopen unsupported mode=%s\n", mode);
        if (stop_on_missing_service()) ExitProcess(125);
        RaiseFailFastException(nullptr, nullptr, 0);
    }
    const int length = MultiByteToWideChar(CP_ACP, 0, path, -1, nullptr, 0);
    if (length <= 1) return EINVAL;
    std::wstring wide(size_t(length), L'\0');
    MultiByteToWideChar(CP_ACP, 0, path, -1, wide.data(), length);
    wide.resize(size_t(length) - 1);
    const auto translated = title_path(wide.c_str());
    if (translated.empty()) {
        std::fprintf(stderr, "xone-era: CRT open %s has no title path\n", path);
        return GetLastError() == ERROR_ACCESS_DENIED ? EACCES : ENOENT;
    }
    if ((mode[0] != 'r' || std::strchr(mode, '+')) && !writable_path(translated.c_str())) return EACCES;
    using Open = errno_t(__cdecl*)(FILE**, const wchar_t*, const wchar_t*);
    const auto open = title_crt() ? reinterpret_cast<Open>(GetProcAddress(title_crt(), "_wfopen_s")) : nullptr;
    if (!open) return ENOSYS;
    const std::wstring wide_mode(mode, mode + std::strlen(mode));
    const errno_t error = open(out, translated.c_str(), wide_mode.c_str());
    static std::atomic<unsigned> reported{0};
    if (reported.fetch_add(1) < 16) std::fprintf(stderr, "xone-era: CRT open %s mode=%s -> errno %d\n", path, mode, error);
    return error;
}
FILE* __cdecl era_fopen(const char* path, const char* mode) {
    FILE* file = nullptr;
    if (const errno_t error = open_title_stream(&file, path, mode)) {
        using Errno = int*(__cdecl*)();
        if (const auto location = title_crt() ? reinterpret_cast<Errno>(GetProcAddress(title_crt(), "_errno")) : nullptr) *location() = error;
        return nullptr;
    }
    return file;
}
errno_t __cdecl era_fopen_s(FILE** file, const char* path, const char* mode) { return open_title_stream(file, path, mode); }

// Reference 1401889c0: title paths are translated before desktop Media Foundation opens them.
HRESULT WINAPI era_MFCreateSourceReaderFromURL(LPCWSTR url, IUnknown* attributes, void** reader) {
    if (!reader) return E_POINTER;
    *reader = nullptr;
    if (!url || !*url) return E_INVALIDARG;
    const auto translated = title_path(url);
    if (translated.empty()) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    using Create = HRESULT(WINAPI*)(LPCWSTR, IUnknown*, void**);
    const HMODULE module = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = module ? reinterpret_cast<Create>(GetProcAddress(module, "MFCreateSourceReaderFromURL")) : nullptr;
    if (!create) { std::fprintf(stderr, "xone-era: desktop Media Foundation reader unavailable\n"); __fastfail(FAST_FAIL_FATAL_APP_EXIT); }
    const HRESULT hr = create(translated.c_str(), attributes, reader);
    static std::atomic<unsigned> reported{0};
    if (reported.fetch_add(1) < 16) std::fprintf(stderr, "xone-era: Media Foundation reader %ls -> 0x%08lX\n", translated.c_str(), hr);
    return hr;
}

void* resolve_kernelx(const ImportRequest& request) {
    if (same_library(request.library, "msvcr110.dll")) {
        if (request.name == "fopen") return reinterpret_cast<void*>(&era_fopen);
        if (request.name == "fopen_s") return reinterpret_cast<void*>(&era_fopen_s);
        return nullptr;
    }
    if (same_library(request.library, "mfreadwrite.dll"))
        return request.name == "MFCreateSourceReaderFromURL" ? reinterpret_cast<void*>(&era_MFCreateSourceReaderFromURL) : nullptr;
    if (!same_library(request.library, "kernelx.dll") || request.name.empty()) return nullptr;
    if(request.name=="ExitProcess")return reinterpret_cast<void*>(&era_ExitProcess);
    if (request.name == "GetFileAttributesExA") return reinterpret_cast<void*>(&era_GetFileAttributesExA);
    if (request.name == "GetFileAttributesExW") return reinterpret_cast<void*>(&era_GetFileAttributesExW);
    if (request.name == "GetDiskFreeSpaceExW") return reinterpret_cast<void*>(&era_GetDiskFreeSpaceExW);
    if (request.name == "FindFirstFileExA") return reinterpret_cast<void*>(&era_FindFirstFileExA);
    if (request.name == "GetModuleHandleW") return reinterpret_cast<void*>(&era_GetModuleHandleW);
    if (request.name == "VirtualAlloc") return reinterpret_cast<void*>(&era_VirtualAlloc);
    if (request.name == "TitleMemoryStatus") return reinterpret_cast<void*>(&era_TitleMemoryStatus);
    if (request.name == "VirtualFree") return reinterpret_cast<void*>(&era_VirtualFree);
    if (request.name == "XMemSetAllocationHooks") return reinterpret_cast<void*>(&era_XMemSetAllocationHooks);
    if (request.name == "XMemAlloc") return reinterpret_cast<void*>(&era_XMemAlloc);
    if (request.name == "XMemFree") return reinterpret_cast<void*>(&era_XMemFree);
    if (request.name == "XMemAllocDefault") return reinterpret_cast<void*>(&era_XMemAllocDefault);
    if (request.name == "XMemFreeDefault") return reinterpret_cast<void*>(&era_XMemFreeDefault);
    if (request.name == "DeleteFileW") return reinterpret_cast<void*>(&era_DeleteFileW);
    if (request.name == "DeleteFileA") return reinterpret_cast<void*>(&era_DeleteFileA);
    if (request.name == "CreateFileW") return reinterpret_cast<void*>(&era_CreateFileW);
    if (request.name == "GetProcAddress") return reinterpret_cast<void*>(&era_GetProcAddress);
    if (request.name == "CreateFileA") return reinterpret_cast<void*>(&era_CreateFileA);
    if (request.name == "CreateFile2") return reinterpret_cast<void*>(&era_CreateFile2);
    if (request.name == "WriteFile") return reinterpret_cast<void*>(&era_WriteFile);
    if (request.name == "ReadFile") return reinterpret_cast<void*>(&era_ReadFile);
    if (request.name == "FlushFileBuffers") return reinterpret_cast<void*>(&era_FlushFileBuffers);
    if (request.name == "SetEndOfFile") return reinterpret_cast<void*>(&era_SetEndOfFile);
    if (request.name == "CreateDirectoryW") return reinterpret_cast<void*>(&era_CreateDirectoryW);
    if (request.name == "CreateDirectoryA") return reinterpret_cast<void*>(&era_CreateDirectoryA);
    if (request.name == "RemoveDirectoryA") return reinterpret_cast<void*>(&era_RemoveDirectoryA);
    if (request.name == "MoveFileExW") return reinterpret_cast<void*>(&era_MoveFileExW);
    if (std::find(std::begin(forwarded), std::end(forwarded), request.name) == std::end(forwarded)) return nullptr;
    // ETW provider APIs live in advapi32; everything else in kernel32.
    for (const wchar_t* host : {L"kernel32.dll", L"advapi32.dll"}) {
        const HMODULE module = LoadLibraryExW(host, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (auto* address = module ? reinterpret_cast<void*>(GetProcAddress(module, request.name.c_str())) : nullptr)
            return address;
    }
    return nullptr;
}

} // namespace xboxone::era
