// SPDX-License-Identifier: BSD-3-Clause
#include "xboxone_native/era_loader.h"
#include "../memory/era_memory.h"
#include "../../graphics/synchronization/dependency_trace.h"
#include "../memory/buffer_pool.h"
#include "../audio/era_audio.h"
#include "../../graphics/presentation/era_display.h"
#include "../services/era_winrt_classes.h"
#include "../loader/title_modules.h"
#include "../../graphics/original/driver_host.h"
#include "xboxone_native/appmodel.h"
#include "../../platform/file_path.h"
#include "../../content/sha256.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <deque>
#include <unordered_map>
#include <list>
#include <atomic>
#include <bit>
#include <bitset>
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

// Reviewed functions of kernelx.dll that need nothing of the runtime. They come from the original library in the
// title's package; without one, or where the original must not be used, from the same-name Win32 export.
// Memory (Virtual*), device, file-deletion and Xbox-only exports are absent on
// purpose: they need title-memory/storage contracts, not a forward.
constexpr std::string_view forwarded[]{
    "SuspendThread",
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
    "SetThreadPriority", "SetUnhandledExceptionFilter", "Sleep",
    "SleepConditionVariableCS", "SleepConditionVariableSRW", "SleepEx", "SwitchToThread", "SystemTimeToFileTime",
    "TerminateProcess", "TlsAlloc", "TlsFree", "TlsGetValue", "TlsSetValue", "TryEnterCriticalSection",
    "UnhandledExceptionFilter", "WaitForMultipleObjects", "WaitForSingleObject", "WaitForSingleObjectEx",
    "WakeAllConditionVariable", "WakeConditionVariable",
    // Asked for by the C and C++ runtimes in the title's own package.
    "CompareStringEx", "FindNextFileW", "FreeEnvironmentStringsW", "GetACP", "GetCPInfo", "GetConsoleCP",
    "GetConsoleMode", "GetCurrentDirectoryA", "GetCurrentDirectoryW", "GetDateFormatW", "GetDiskFreeSpaceW",
    "GetDriveTypeW", "GetEnabledXStateFeatures", "GetEnvironmentStringsW", "GetExitCodeProcess",
    "GetFileInformationByHandle", "GetFileType", "GetFullPathNameA", "GetFullPathNameW", "GetLocaleInfoEx",
    "GetLogicalDrives", "GetNumberOfConsoleInputEvents", "GetOEMCP", "GetStdHandle", "GetStringTypeW",
    "GetSystemInfo", "GetNativeSystemInfo", "GetSystemTimePreciseAsFileTime", "GetTimeFormatW",
    "GetTimeZoneInformation", "GetXStateFeaturesMask", "HeapCompact", "HeapQueryInformation", "HeapValidate",
    "HeapWalk", "InterlockedFlushSList", "InterlockedPushEntrySList", "InterlockedPopEntrySList", "QueryDepthSList",
    "IsValidCodePage", "IsValidLocaleName", "EnumSystemLocalesEx", "LCMapStringEx", "LocalAlloc",
    "LocateXStateFeature", "LockFileEx", "UnlockFileEx", "PeekConsoleInputA", "PeekNamedPipe", "CreatePipe",
    "ReadConsoleInputA", "ReadConsoleInputW", "ReadConsoleW", "WriteConsoleW", "SetConsoleCtrlHandler",
    "SetConsoleMode", "SetCurrentDirectoryA", "SetCurrentDirectoryW", "SetEnvironmentVariableA",
    "SetEnvironmentVariableW", "SetErrorMode", "SetStdHandle", "SetThreadStackGuarantee",
    "SystemTimeToTzSpecificLocalTime", "TzSpecificLocalTimeToSystemTime", "LocalFileTimeToFileTime",
    "VirtualProtect", "VirtualQuery", "Beep", "CreateThreadpoolWork", "SubmitThreadpoolWork", "CloseThreadpoolWork",
    "CreateThreadpoolTimer", "SetThreadpoolTimer", "CloseThreadpoolTimer", "WaitForThreadpoolTimerCallbacks",
    "CreateThreadpoolWait", "SetThreadpoolWait", "CloseThreadpoolWait", "InitOnceExecuteOnce",
    "RtlCaptureStackBackTrace", "RtlUnwindEx", "TryAcquireSRWLockExclusive", "TryAcquireSRWLockShared",
    "FlushProcessWriteBuffers", "SignalObjectAndWait",
    "GetDriveTypeA", "HeapCreate", "HeapDestroy", "HeapSetInformation", "LockFile", "UnlockFile",
    "CompareStringW", "GetLocaleInfoA", "GetLocaleInfoW", "LCMapStringW", "IsValidLocale", "GetUserDefaultLCID",
    "EnumSystemLocalesA", "GetDateFormatA", "GetTimeFormatA"};

std::atomic<HMODULE> title_module{nullptr};
// Reference 140171750/140171860/1401719d0/140171ae0: guest placement never pins host CPUs.
constexpr DWORD_PTR title_processor_mask=0x3f; // Verified six-core ERA profile; seventh-core profiles remain unsupported.
std::mutex placement_mutex;
DWORD_PTR process_placement=title_processor_mask;
using PlacementThreadHandle=Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits>;
struct ThreadPlacement {PlacementThreadHandle lifetime;DWORD_PTR mask;BYTE ideal;};
std::unordered_map<DWORD,ThreadPlacement> thread_placements;
bool placement_memory(const void* address,SIZE_T bytes,bool write) {
    const auto hr=prepare_title_cpu_access(address,bytes,write);if(SUCCEEDED(hr))return true;
    SetLastError(hr==E_PENDING ? ERROR_BUSY:HRESULT_FACILITY(hr)==FACILITY_WIN32 ? HRESULT_CODE(hr):ERROR_GEN_FAILURE);
    return false;
}
bool own_process(HANDLE process) {
    const auto id=GetProcessId(process);if(!id)return false;
    if(id!=GetCurrentProcessId()){SetLastError(ERROR_ACCESS_DENIED);return false;}
    return true;
}
DWORD own_thread(HANDLE thread) {
    const auto id=GetThreadId(thread);if(!id)return 0;
    const auto process=GetProcessIdOfThread(thread);if(!process)return 0;
    if(process!=GetCurrentProcessId()){SetLastError(ERROR_ACCESS_DENIED);return 0;}
    return id;
}
ThreadPlacement* thread_placement(DWORD id) {
    auto found=thread_placements.find(id);
    if(found!=thread_placements.end()) {
        if(WaitForSingleObject(found->second.lifetime.Get(),0)!=WAIT_OBJECT_0)return &found->second;
        thread_placements.erase(found); // A retired native thread ID may have been reused.
    }
    if(thread_placements.size()>=64)std::erase_if(thread_placements,[](const auto& entry){
        return WaitForSingleObject(entry.second.lifetime.Get(),0)==WAIT_OBJECT_0;
    });
    PlacementThreadHandle lifetime(OpenThread(SYNCHRONIZE,FALSE,id));
    if(!lifetime.IsValid())return nullptr;
    return &thread_placements.emplace(id,ThreadPlacement{std::move(lifetime),process_placement,
        BYTE(std::countr_zero(process_placement))}).first->second;
}
BOOL WINAPI era_GetProcessAffinityMask(HANDLE process,PDWORD_PTR mask,PDWORD_PTR system) {
    const DWORD error=GetLastError();
    if(!own_process(process))return FALSE;
    if(!mask || !system){SetLastError(ERROR_INVALID_PARAMETER);return FALSE;}
    if(!placement_memory(mask,sizeof *mask,true) || !placement_memory(system,sizeof *system,true))return FALSE;
    DWORD_PTR current;{std::lock_guard lock(placement_mutex);current=process_placement;}
    SIZE_T written=0;
    if(!WriteProcessMemory(GetCurrentProcess(),mask,&current,sizeof current,&written) || written!=sizeof current ||
        !WriteProcessMemory(GetCurrentProcess(),system,&title_processor_mask,sizeof title_processor_mask,&written) || written!=sizeof title_processor_mask)return FALSE;
    SetLastError(error);return TRUE;
}
BOOL WINAPI era_SetProcessAffinityMask(HANDLE process,DWORD_PTR mask) {
    const DWORD error=GetLastError();
    if(!own_process(process))return FALSE;
    if(!mask || (mask&~title_processor_mask)){SetLastError(ERROR_INVALID_PARAMETER);return FALSE;}
    std::lock_guard lock(placement_mutex);process_placement=mask;
    for(auto& [id,placement]:thread_placements) {
        placement.mask=mask;
        if(!(mask&(DWORD_PTR{1}<<placement.ideal)))placement.ideal=BYTE(std::countr_zero(mask));
    }
    SetLastError(error);return TRUE;
}
DWORD_PTR WINAPI era_SetThreadAffinityMask(HANDLE thread,DWORD_PTR mask) try {
    const DWORD error=GetLastError();const auto id=own_thread(thread);if(!id)return 0;
    std::lock_guard lock(placement_mutex);
    if(!mask || (mask&~process_placement)){SetLastError(ERROR_INVALID_PARAMETER);return 0;}
    auto* placement=thread_placement(id);if(!placement)return 0;
    const auto previous=placement->mask;placement->mask=mask;
    if(!(mask&(DWORD_PTR{1}<<placement->ideal)))placement->ideal=BYTE(std::countr_zero(mask));
    SetLastError(error);return previous;
} catch(const std::bad_alloc&) {SetLastError(ERROR_NOT_ENOUGH_MEMORY);return 0;}
BOOL WINAPI era_SetThreadIdealProcessorEx(HANDLE thread,PPROCESSOR_NUMBER requested,PPROCESSOR_NUMBER previous) try {
    const DWORD error=GetLastError();PROCESSOR_NUMBER next{};SIZE_T read=0;
    if(!requested){SetLastError(ERROR_INVALID_PARAMETER);return FALSE;}
    if(!placement_memory(requested,sizeof *requested,false))return FALSE;
    if(!ReadProcessMemory(GetCurrentProcess(),requested,&next,sizeof next,&read) || read!=sizeof next)return FALSE;
    const auto id=own_thread(thread);if(!id)return FALSE;
    if(next.Group || next.Number>=6){SetLastError(ERROR_INVALID_PARAMETER);return FALSE;}
    if(previous && !placement_memory(previous,sizeof *previous,true))return FALSE;
    std::lock_guard lock(placement_mutex);auto* placement=thread_placement(id);if(!placement)return FALSE;
    if(previous) {
        const PROCESSOR_NUMBER old{0,placement->ideal,0};SIZE_T written=0;
        if(!WriteProcessMemory(GetCurrentProcess(),previous,&old,sizeof old,&written) || written!=sizeof old)return FALSE;
    }
    if(placement->mask&(DWORD_PTR{1}<<next.Number))placement->ideal=next.Number;
    SetLastError(error);return TRUE;
} catch(const std::bad_alloc&) {SetLastError(ERROR_NOT_ENOUGH_MEMORY);return FALSE;}
std::mutex storage_mutex;
std::recursive_mutex memory_mutex;
// Window representation -> backing, filled by successful gpu_window searches (memory_mutex). An entry dies
// with its window; removing commits or regions clears the table, since their windows go with them.
std::unordered_map<const void*,struct GpuBacking*> gpu_lookup_cache;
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
    UINT64 guard_writes=UINT64_MAX; // The window guard's generation when these bytes were proved under sealed pages.
    std::list<std::shared_ptr<BufferInputProof>>::iterator lru{}; // Valid while cached.
    bool cached=false;
};
// Reference 1401de050/1401ddea0 stamps CPU-written pages (write watch) so GPU inputs re-upload only
// dirty pages. Graphics memory here is a file mapping without write watch, so armed pages are read-only
// and the first write fault marks the page dirty and restores write access.
struct DirtyPages;
struct DirtyPageVersion { UINT64 value=0;SIZE_T references=0,active=0;std::vector<DirtyPages*> owners; };
struct DirtyPages {
    std::uintptr_t base=0;
    std::vector<DirtyPageVersion*> pages; // Stable nodes in dirty_page_versions, one per 4-KiB page.
    std::vector<UINT64> observed;
    std::atomic<UINT64> fault_seq{0};
    UINT64 clean_seq=0;
    UINT heavy_fault_streak=0;
    bool armed=false;
    bool snapshot_only=false;
    bool published=false; // The native buffer image matches the armed pages outside dirty ones.
};
std::mutex dirty_mutex; // Leaf lock: the fault handler takes only this one.
std::vector<std::shared_ptr<DirtyPages>> dirty_trackers;
std::map<std::uintptr_t,DirtyPageVersion> dirty_page_versions; // dirty_mutex; shared by overlapping inputs.
std::array<std::atomic<UINT64>,8> TMPREQ{};
std::array<std::atomic<UINT64>,61> TMPING{};
inline UINT64 TMPNS();
struct MemoryTiming {
    UINT slot,detail;UINT64 start=0;
    static bool enabled() {
        static const bool result=[] {const DWORD error=GetLastError();wchar_t value[2]{};
            const bool active=GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';SetLastError(error);return active;}();
        return result;
    }
    explicit MemoryTiming(UINT value,UINT secondary=UINT_MAX):slot(value),detail(secondary) {
        if(enabled()){const DWORD error=GetLastError();start=TMPNS();SetLastError(error);}
    }
    ~MemoryTiming(){if(start){const DWORD error=GetLastError();const auto elapsed=TMPNS()-start;
        ++TMPING[slot];TMPING[slot+1]+=elapsed;
        if(detail!=UINT_MAX){++TMPING[detail];TMPING[detail+1]+=elapsed;}SetLastError(error);}}
};
inline UINT64 TMPNS(){return MemoryTiming::enabled() ? UINT64(std::chrono::steady_clock::now().time_since_epoch().count()):0;}
struct GpuWindow {
    GpuWindow()=default;
    GpuWindow(GpuWindow&&)=default;
    GpuWindow& operator=(GpuWindow&&)=default;
    ~GpuWindow();
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_FLAGS native_flags=D3D12_RESOURCE_FLAG_NONE;
    std::shared_ptr<DirtyPages> dirty;
    std::shared_ptr<DirtyPages> snapshot_dirty; // Constant copies never advance the native upload's page proof.
    UINT dirty_backoff=0,dirty_backoff_limit=1;
    unsigned owners = 0;
    TitleGpuResource* active = nullptr;
    std::atomic<bool>* batch_request=nullptr;
    void(*batch_notify)(void*)=nullptr;
    void* batch_notify_context=nullptr;
    void request_batch(UINT TMPWHY=0) const {
        if(batch_request && !batch_request->exchange(true)) {
            if(MemoryTiming::enabled())TMPREQ[TMPWHY].fetch_add(1,std::memory_order_relaxed);
            if(batch_notify)batch_notify(batch_notify_context);
        }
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
    bool queued = false; // Page guard for an operation not yet promoted to an active GPU interval.
    SIZE_T queued_readers=0,queued_writers=0;
    SIZE_T queued_pages=0; // Charged once to the queued page budget while any reservation holds this guard.
    // Counts every event that can change registered pages without a fault: a represented write, a writable
    // protection, a pending alias image or a dropped registration. Unchanged, the pages kept their bytes.
    // Only queued buffer guards need a generation. Tokens retain the counter, never the registration.
    std::shared_ptr<std::atomic<UINT64>> guard_writes;
    void invalidate_guard() {if(guard_writes)guard_writes->fetch_add(1,std::memory_order_release);}
    std::shared_ptr<GpuWindow> queued_guard; // Reuse this representation's physical-page registration.
    void(*queued_notify)(void*)=nullptr;
    void* queued_context=nullptr;
    void request_queued() const {if(queued && queued_notify)queued_notify(queued_context);}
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
    bool staged_buffer = false, gpu_ddr_copy = false, gpu_input_current = false;
    std::unique_ptr<TextureLayoutTransfer> layout_transfer;
    std::unique_ptr<TextureLayoutTransfer> sample_layout_transfer;
    bool gpu_sample_layout_active=false,sample_layout_refused=false;
    bool gpu_layout_active = false, gpu_layout_refused = false;
    std::bitset<512> physical_pages{};
    bool tracked = false, resident = false, pending_cpu = false, reuse = false;
    bool watch_complete = false; // Partial registration failures retain the page-wise recovery path.
    bool sealed = false; // Aggregate invalidated by any watched-page protection change.
    DWORD sealed_access = 0;
    UINT first_mip=0; // Lowest mip covered by the tracked resident image.
    UINT resident_mip=0;
    UINT64 resident_generation=UINT64_MAX;
    // The resident image was written by the GPU; its publication stores expanded HTILE, so
    // decoding it with or without the depth block yields the same image.
    bool htile_neutral = false;
    UINT64 pending_sequence = 0; // Publication order of overlapping pending GPU images.
    UINT64 imported_sequence = 0; // Latest pending writer materialized in this read-only native image.
    std::set<WatchKey> superseded; // Shared ESRAM pages a newer image already published to CPU.
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> ordered_queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> queued_fence;
    UINT64 queued_value=0;
    UINT64 queued_ns=0;
    bool upload_snapshot=false;
    DWORD active_thread = 0;
    TitleGpuResource tracked_resource;
    TitleGpuClearState resident_clear, active_clear;
    std::vector<WatchKey> watch_keys;
    std::vector<WatchedPage*> watch_pages; // Parallel to watch_keys; map nodes are stable while watched.
    std::vector<std::pair<std::uintptr_t,WatchedPage*>> watch_aliases;
    // Only attachment/removal on these physical pages invalidates coherent_aliases().
    std::vector<GpuWindow*> alias_cache,page_alias_cache; bool alias_cache_valid=false;
    // Snapshot uploads still referenced by in-flight submissions, reused once their fence passes.
    using SpareUpload=memory::RetiredBuffer;
    std::vector<SpareUpload> spare_uploads;
    std::vector<TextureBackingSpan> segments;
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
// Only synchronous captures share these device-owned commands. GPU-ordered alias transports keep private queues.
std::map<IUnknown*,std::unique_ptr<CoherenceReadback>> coherence_copy_pool;
struct WatchedPage {
    std::vector<std::uintptr_t> aliases;
    std::vector<GpuWindow*> windows;
    DWORD protection = PAGE_READWRITE;
};
// Regions and their cached guards are destroyed before the watch registry and memory mutex.
std::map<WatchKey,WatchedPage> watched_physical;
std::map<std::uintptr_t,WatchKey> watched_virtual;
struct GpuBacking {
    SIZE_T size;
    UINT64 residency_generation=0; // Commit, decommit or ESRAM remap invalidates the resident-mip cache.
    DWORD guest_protection = 0;
    bool retiring = false;
    UINT esram_page = UINT_MAX;
    unsigned gpu_pins = 0;
    bool watched=false; // Windows notes which pages the processor writes: the original graphics driver's memory only
    bool known=false; // to the renderer
    bool opening=false; // for the GPU, by a thread that let memory_mutex go: it stays until that is done
    bool vacant=false; // the title does not have it now: see keep_spare
    ULONGLONG committed_at=0; // GetTickCount64
    bool transport_only=false; // No guest raw binding has fixed the canonical buffer capabilities yet.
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
    bool large_pages = false; // reserved in 4 MiB pages
    bool spare = false; // given back: see keep_spare
    bool host_shadow = false; // Adapter storage: physical backing is real; console quota is unchanged.
    ULONGLONG attributes = 0;
    std::map<std::uintptr_t, GpuBacking> commits;
    TitleRegion(SIZE_T bytes, bool gpu) : GpuBacking{bytes}, graphics(gpu) {}
};
struct TitleRegions final : std::map<std::uintptr_t,TitleRegion> {
    ~TitleRegions() {
        // Original XG view destructors may free another region through XMemFreeDefault.
        while(!empty()) {auto retired=extract(begin());}
    }
} title_regions;
constexpr SIZE_T esram_page_bytes = 65536, esram_bytes = 32u << 20;
struct PhysicalGate {
    TitleGpuResource* gpu = nullptr; TitleGpuResource* cpu = nullptr; DWORD gpu_thread = 0;
    std::vector<TitleGpuResource*> readers; // Read-only co-owners in gpu's list; gpu stays set while any remain.
};
struct EsramPool {
    Microsoft::WRL::Wrappers::FileHandle mapping;
    std::array<PhysicalGate, 512> pages{};
    GpuBacking whole{esram_bytes}; // all of it, for the original graphics driver's renderer
    std::uintptr_t place = 0; // where that is mapped
    bool holds(std::uintptr_t at) const { return place && at - place < esram_bytes; }
} esram;
std::atomic<UINT64> esram_shape{1};
HRESULT reset_gpu_tracking(std::uintptr_t start,SIZE_T size,std::vector<GpuWindow*>& aliases);
struct EsramRemapChange { std::uintptr_t address; UINT before, after; bool changed = false; };
HRESULT reset_esram_tracking(std::uintptr_t at,SIZE_T bytes,const std::vector<UINT>& pages,std::vector<GpuWindow*>& aliases);
void reserve_esram_aliases(const std::vector<EsramRemapChange>& changes,const std::vector<GpuWindow*>& aliases);
void update_esram_aliases(const std::vector<EsramRemapChange>& changes,const std::vector<GpuWindow*>& aliases,bool rollback);
// retry=false leaves waits on active windows to a caller that already holds memory_mutex.
HRESULT cpu_memory_access(const void* address,SIZE_T size,bool write,bool wait=true,bool drain_batch=true,bool retry=true);
void release_dirty_pages(std::uintptr_t start,SIZE_T size);
HRESULT suspend_dirty_pages(std::uintptr_t start,SIZE_T size);
void disarm_dirty_pages(GpuWindow& window);
static bool arm_dirty_pages(std::shared_ptr<DirtyPages>& tracker,std::uintptr_t start,SIZE_T size);
void mark_dirty_published(GpuWindow& window);
HRESULT flush_gpu_window(GpuWindow& window,const char* reason="retire");
HRESULT drain_pending_gpu_range(std::uintptr_t start,SIZE_T size);
void detach_gpu_tracking(GpuWindow& window);
HRESULT reset_gpu_windows(const std::vector<GpuWindow*>& affected);
void forget_tracked_addresses(std::uintptr_t start,SIZE_T size);
constexpr UINT64 title_budget = 0x140000000ull;
std::atomic<UINT64> graphics_shape{1}; // grows when graphics memory is committed or goes away
std::mutex graphics_changes_mutex; // apart from memory_mutex, which is held while Windows works
std::array<std::pair<std::uintptr_t,std::uintptr_t>,1024> graphics_changes{}; // the last ranges, by number
void graphics_changed(std::uintptr_t first,SIZE_T bytes) {
    std::lock_guard lock(graphics_changes_mutex);
    graphics_changes[graphics_shape%graphics_changes.size()]={first,first+bytes};++graphics_shape;
}
void (*release_gpu_memory)(std::uintptr_t) = nullptr;
UINT64 title_committed = 0; // Guarded by memory_mutex, including retiring allocations.

bool memory_capacity(UINT64 extra, UINT64* total = nullptr, UINT64* available = nullptr,bool host_shadow=false) {
    MEMORYSTATUSEX host{};
    host.dwLength = sizeof host;
    if (!GlobalMemoryStatusEx(&host)) return false;
    const auto limit = host_shadow ? host.ullTotalPhys:(std::min)(title_budget, host.ullTotalPhys);
    const auto remaining = host_shadow ? limit:title_committed < limit ? limit - title_committed : 0;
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
struct PendingGraphicsFree {XFree callback;void* address;ULONGLONG attributes;};
std::deque<PendingGraphicsFree> pending_graphics_frees;
SIZE_T queued_buffer_accesses=0,active_graphics_frees=0;
struct GraphicsFreeScope {
    ~GraphicsFreeScope(){std::lock_guard lock(memory_mutex);--active_graphics_frees;}
};

void WINAPI era_XMemSetAllocationHooks(XAlloc allocate, XFree release) {
    std::lock_guard lock(allocation_hook_mutex);
    allocation_hook = allocate;
    free_hook = release;
}

void* WINAPI era_XMemAlloc(SIZE_T size, ULONGLONG attributes) {
    XAlloc callback=nullptr;
    {std::lock_guard lock(allocation_hook_mutex);callback=allocation_hook;}
    // A callback can fault on a queued resource while the recorder calls the paired hook.
    // The registry lock protects publication, never execution of title callbacks.
    if (callback) return callback(size, attributes);
    return era_XMemAllocDefault(size, attributes);
}

void WINAPI era_XMemFree(void* address, ULONGLONG attributes) {
    release_title_gpu_allocation(address,attributes,false);
}

LPVOID WINAPI era_VirtualAlloc(LPVOID address, SIZE_T size, DWORD type, DWORD protection);
BOOL WINAPI era_VirtualFree(LPVOID address, SIZE_T size, DWORD type);

// Titles reserve addresses of their own choice, which on the console nothing else takes. Here Windows, the graphics
// driver and this runtime allocate too, so these ranges stay reserved from the start until the title asks for them.
std::map<std::uintptr_t, SIZE_T> kept_addresses; // placeholders
// The part below title_range is given up again when something that needs a 32-bit address finds no other room.
constexpr std::uintptr_t title_range_low = 0x40000000, title_range = 0x100000000, title_range_end = 0x1000000000;
bool take_kept_addresses(std::uintptr_t first, SIZE_T size) {
    const auto start = first & ~std::uintptr_t{65535};
    if (size > UINTPTR_MAX - first - 65535) return false;
    const auto end = (first + size + 65535) & ~std::uintptr_t{65535};
    bool any = false;
    auto piece = kept_addresses.upper_bound(start);
    if (piece != kept_addresses.begin()) --piece;
    while (piece != kept_addresses.end() && piece->first < end) {
        const auto base = piece->first, limit = base + piece->second;
        if (limit <= start) { ++piece; continue; }
        const auto from = (std::max)(base, start), to = (std::min)(limit, end);
        if (from != base) {
            if (!VirtualFree(reinterpret_cast<void*>(base), from - base, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return any;
            piece->second = from - base;
            piece = kept_addresses.emplace(from, limit - from).first;
        }
        if (to != limit) {
            if (!VirtualFree(reinterpret_cast<void*>(from), to - from, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return any;
            piece->second = to - from;
            kept_addresses.emplace(to, limit - to);
        }
        if (!VirtualFree(reinterpret_cast<void*>(from), 0, MEM_RELEASE)) return any;
        piece = kept_addresses.erase(piece);
        any = true;
    }
    return any;
}
bool destroy_region(std::map<std::uintptr_t, TitleRegion>::iterator region) {
    if(region->second.graphics) {
        region->second.xmem=false;
        if(era_VirtualFree(reinterpret_cast<void*>(region->first),0,MEM_RELEASE))return true;
        region->second.xmem=true;return false;
    }
    region->second.buffer.Reset();
    region->second.heap.Reset();
    region->second.device.Reset();
    region->second.commits.clear();gpu_lookup_cache.clear();
    if (!VirtualFree(reinterpret_cast<void*>(region->first), 0, MEM_RELEASE)) return false;
    if(!region->second.host_shadow)title_committed -= region->second.physical_bytes;
    title_regions.erase(region);
    return true;
}

void* allocate_xmem_default(SIZE_T size, ULONGLONG attributes,bool host_shadow) {
    // XALLOC_ATTRIBUTES ABI: object:14, page:2, allocator:8, alignment:5, type:4.
    // kernelx 11295 18000dc7c masks every field; callers leave the upper 31 bits unspecified.
    attributes&=(ULONGLONG{1}<<33)-1;
    const auto page = (attributes >> 14) & 3;
    const auto alignment = (attributes >> 24) & 31;
    const auto type = (attributes >> 29) & 15;
    const bool audio = attributes == 0xec810000ull; // AcpHal 11295 XMem layout.
    if(host_shadow && (!type || audio)){SetLastError(ERROR_INVALID_PARAMETER);return nullptr;}
    if (!size || page > 2 || (page == 2 && !type) || (type > 6 && !audio)) {
        SetLastError(ERROR_NOT_SUPPORTED); return nullptr;
    }
    constexpr SIZE_T granularity = 65536;
    if (size > SIZE_MAX - (granularity - 1)) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    const SIZE_T bytes = (size + granularity - 1) & ~(granularity - 1);
    MEM_ADDRESS_REQUIREMENTS address{};
    address.Alignment = SIZE_T{1} << (page == 2 && alignment < 22 ? 22 : alignment < 16 ? 16 : alignment); // page 2: 4 MiB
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
    if (!memory_capacity(bytes,nullptr,nullptr,host_shadow)) return nullptr;
    // Reference 14009f370 -> 14009e4d0: graphics XMem shares the graphics/coherence registry.
    const bool graphics=type && !audio;
    const auto place=[&] {
        return allocate(GetCurrentProcess(), nullptr, bytes, graphics ? MEM_RESERVE | MEM_RESERVE_PLACEHOLDER : MEM_RESERVE | MEM_COMMIT,
            graphics ? PAGE_NOACCESS : PAGE_READWRITE, &parameter, 1);
    };
    void* result = place();
    if (!result && audio && take_kept_addresses(title_range_low, title_range - title_range_low)) result = place();
    if (!result) return nullptr;
    TitleRegion region{bytes, type != 0 && !audio};
    region.physical_bytes = graphics ? 0 : bytes;
    region.xmem = true;
    region.host_shadow = host_shadow;
    region.attributes = attributes;
    region.large_pages = page == 2;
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
// Under the original graphics driver, graphics memory comes from the title's own kernelx.dll, which shares its 4 MiB
// blocks among small requests; the pages it asks for are this runtime's (title_kernel.cpp).
template<class Function> Function original_xmem(const char* name,ULONGLONG attributes) {
    const auto type=(attributes>>29)&15;
    if(type<1 || type>6 || !graphics::original::enabled() || !uses_title_kernel())return nullptr;
    static std::atomic<Function> known{nullptr}; // one per name: the two functions differ in type; never unloaded
    auto function=known.load(std::memory_order_acquire);
    if(!function){function=reinterpret_cast<Function>(resolve_title_kernel(name));known.store(function,std::memory_order_release);}
    return function;
}
void* WINAPI era_XMemAllocDefault(SIZE_T size,ULONGLONG attributes) {
    if(const auto original=original_xmem<XAlloc>("XMemAllocDefault",attributes))return original(size,attributes);
    return allocate_xmem_default(size,attributes,false);
}

void WINAPI era_XMemFreeDefault(void* address, ULONGLONG attributes) {
    if (!address) return;
    if(const auto original=original_xmem<XFree>("XMemFreeDefault",attributes))return original(address,attributes);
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
// Windows takes long over memory the GPU had. Unless the caller's caller holds the lock too, other threads go on
// meanwhile: GpuRelease marked the piece, so nobody else takes it for one that is there.
bool unmap_graphics_backing(std::uintptr_t address, GpuBacking& backing, std::unique_lock<std::recursive_mutex>* lock = nullptr) {
    MemoryTiming unmap_time(48);
    std::vector<GpuWindow*> aliases;
    const HRESULT synchronized=reset_gpu_tracking(address,backing.size,aliases);
    if(FAILED(synchronized)){SetLastError(ERROR_BUSY);return false;}
    const auto suspended=suspend_dirty_pages(address,backing.size);
    if(FAILED(suspended)){SetLastError(HRESULT_CODE(suspended));return false;}
    backing.buffer.Reset(); backing.heap.Reset(); backing.device.Reset();
    if (backing.watched) {
        // Memory opened for the GPU a moment ago stays, even unused, until the work the GPU had by then is done.
        const SIZE_T bytes = backing.size;
        if (lock) lock->unlock();
        bool gone = false;
        for (const ULONGLONG start = GetTickCount64(); !(gone = VirtualFree(reinterpret_cast<void*>(address), bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)); Sleep(1))
            if (GetLastError() != ERROR_INVALID_PARAMETER || GetTickCount64() - start > 5000) break;
        const DWORD error = GetLastError();
        if (lock) lock->lock();
        if (!gone) { SetLastError(error); return false; }
    } else {
        const auto unmap = host_unmap2();
        if (!unmap) { SetLastError(ERROR_NOT_SUPPORTED); return false; }
        if (!unmap(GetCurrentProcess(), reinterpret_cast<void*>(address), MEM_PRESERVE_PLACEHOLDER)) return false;
    }
    // Only the removed view changes. Other virtual addresses of these physical
    // pages retain their protection, GPU ownership and any unpublished bytes.
    if(!aliases.empty() && MemoryTiming::enabled()) {
        ++TMPING[46];
        for(const auto* window:aliases)if(window->pending_cpu)++TMPING[47];
    }
    for(auto* window:aliases) {
        auto& views=window->watch_aliases;
        const auto first=std::lower_bound(views.begin(),views.end(),address,
            [](const auto& view,std::uintptr_t start){return view.first<start;});
        auto last=first;
        for(;last!=views.end() && last->first-address<backing.size;++last)
            std::erase(last->second->aliases,last->first);
        views.erase(first,last);
    }
    forget_tracked_addresses(address,backing.size);
    backing.mapping.Close();
    backing.mirror.reset();
    return true;
}

// MEM_TITLE selects title ownership; keep the requested address/protection.
// Titles give the same pieces back and ask for them again every frame. On the console that only changes page tables;
// here the GPU's hold on the memory would be undone and made anew. So a whole reservation the GPU has open is set
// aside for the next request of its size, which finds it zeroed like new memory. Guarded by memory_mutex.
constexpr SIZE_T spare_limit = 64u << 20;
std::vector<std::uintptr_t> spare_regions; // oldest first
SIZE_T spare_bytes = 0;
BOOL free_title_memory(LPVOID address, SIZE_T size, DWORD type);
void set_vacant(TitleRegion& region, GpuBacking& memory, bool vacant) { // what is vacant does not count as the title's
    if (memory.vacant == vacant) return;
    memory.vacant = vacant;
    if (vacant) { region.physical_bytes -= memory.size; title_committed -= memory.size; }
    else { region.physical_bytes += memory.size; title_committed += memory.size; }
    ++region.residency_generation;
}
bool keep_spare(std::uintptr_t at) {
    if (!graphics::original::enabled()) return false;
    std::lock_guard lock(memory_mutex);
    const auto found = title_regions.find(at);
    if (found == title_regions.end()) return false;
    auto& region = found->second;
    if (!region.graphics || region.xmem || region.host_shadow || region.spare || region.gpu_pins || region.size > spare_limit || region.commits.size() != 1) return false;
    auto& [base, memory] = *region.commits.begin();
    if (base != at || memory.size != region.size || !memory.watched || !memory.buffer || memory.retiring || memory.gpu_pins) return false;
    set_vacant(region, memory, true);
    region.spare = true;
    spare_regions.push_back(at);
    spare_bytes += region.size;
    return true;
}
void leave_spares(std::vector<std::uintptr_t>::iterator which) {
    auto& region = title_regions.at(*which);
    region.spare = false;
    spare_bytes -= region.size;
    spare_regions.erase(which);
}
void* take_spare(SIZE_T size, bool large_pages) {
    std::lock_guard lock(memory_mutex);
    const auto found = std::ranges::find_if(spare_regions, [&](std::uintptr_t at) { const auto& region = title_regions.at(at); return region.size == size && region.large_pages == large_pages; });
    if (found == spare_regions.end()) return nullptr;
    const auto at = *found;
    leave_spares(found);
    return reinterpret_cast<void*>(at);
}
// Really gives back what is beyond a limit or in the way of a range.
void drop_spares(SIZE_T limit, std::uintptr_t start = 0, SIZE_T bytes = 0) {
    for (;;) {
        std::uintptr_t at = 0;
        {
            std::lock_guard lock(memory_mutex);
            const auto found = spare_bytes > limit ? spare_regions.begin() :
                std::ranges::find_if(spare_regions, [&](std::uintptr_t each) { return each < start + bytes && start < each + title_regions.at(each).size; });
            if (found == spare_regions.end()) return;
            at = *found;
            leave_spares(found);
            auto& region = title_regions.at(at);
            set_vacant(region, region.commits.begin()->second, false);
        }
        if (!free_title_memory(reinterpret_cast<void*>(at), 0, MEM_RELEASE)) memory_error(reinterpret_cast<void*>(at), 0, MEM_RELEASE, 0, GetLastError());
    }
}
// Before a request other than to have all of it again: a vacant piece goes for good, or back to the title that frees it.
bool settle_vacant(std::uintptr_t at, SIZE_T commit) {
    std::uintptr_t base = 0;
    SIZE_T bytes = 0;
    {
        std::lock_guard lock(memory_mutex);
        auto region = title_regions.upper_bound(at);
        if (region == title_regions.begin()) return true;
        --region;
        if (at - region->first >= region->second.size || region->second.commits.empty()) return true;
        auto& [first, memory] = *region->second.commits.begin();
        if (!memory.vacant || (commit && first == at && memory.size == commit)) return true;
        set_vacant(region->second, memory, false);
        base = first; bytes = memory.size;
    }
    return !commit || free_title_memory(reinterpret_cast<void*>(base), bytes, MEM_DECOMMIT);
}
// GPU commitments retain the reservation and bind each committed span to the
// same shared CPU/GPU registry, including mapped ESRAM physical aliases.
LPVOID WINAPI era_VirtualAlloc(LPVOID address, SIZE_T size, DWORD type, DWORD protection) {
    constexpr DWORD mem_title = 0x40000000;
    constexpr DWORD mem_graphics = 0x10000000;
    constexpr DWORD supported = MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN | MEM_RESET | MEM_RESET_UNDO | MEM_WRITE_WATCH;
    constexpr DWORD mem_4mb_pages = 0x80000000;
    const bool graphics = (type & mem_graphics) != 0;
    const bool huge = graphics && (type & mem_4mb_pages);
    if (graphics) type = (type & ~(mem_title | mem_4mb_pages)) | (huge ? MEM_LARGE_PAGES : 0);
    const SIZE_T graphics_page = huge ? SIZE_T{4} << 20 : 65536;
    if (graphics && size > SIZE_MAX - (graphics_page - 1)) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr; }
    if (huge) size = (size + graphics_page - 1) & ~(graphics_page - 1);
    // Xbox's large graphics pages are 64 KiB; reservations round to that size.
    // Null addresses select a free address in the same 40-bit graphics window.
    // Protection bits 0x10000, 0x20000 and 0x40000 are the console GPU's access policy; Direct3D 12 has no counterpart
    // to enforce. PAGE_WRITECOMBINE is only about speed.
    constexpr DWORD gpu_policy = 0x70000 | PAGE_WRITECOMBINE;
    const bool graphics_reserve = graphics && (type & MEM_LARGE_PAGES) &&
        (type & ~(mem_graphics | MEM_LARGE_PAGES)) == MEM_RESERVE &&
        !(reinterpret_cast<std::uintptr_t>(address) & 65535) &&
        (protection & ~gpu_policy) == PAGE_READWRITE;
    const bool graphics_commit = address && type == (mem_graphics | MEM_LARGE_PAGES | MEM_COMMIT) &&
        !(reinterpret_cast<std::uintptr_t>(address) & 65535) &&
        (protection & ~gpu_policy) == PAGE_READWRITE;
    // Combined graphics reserve+commit is the Win32 two-step on one 64 KiB-aligned reservation.
    if (graphics && size && (type & ~(mem_graphics | MEM_LARGE_PAGES)) == (MEM_RESERVE | MEM_COMMIT) && (type & MEM_LARGE_PAGES)) {
        void* reserved = era_VirtualAlloc(address, size, (type & ~MEM_COMMIT) | (huge ? mem_4mb_pages : 0), protection);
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
        if (!settle_vacant(reinterpret_cast<std::uintptr_t>(address), size)) return nullptr;
    }
    if (graphics_reserve && address) drop_spares(spare_limit, reinterpret_cast<std::uintptr_t>(address), size);
    else if (graphics_reserve) if (void* const spare = take_spare((size + 65535) & ~SIZE_T{65535}, huge)) return spare;
    std::unique_lock lock(memory_mutex);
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
                if (next->second.vacant) {
                    if (!memory_capacity(size)) return nullptr;
                    set_vacant(region->second, next->second, false);
                    next->second.guest_protection = protection;
                    lock.unlock();
                    std::memset(address, 0, size);
                    return address;
                }
                if (next->second.guest_protection != protection) { SetLastError(ERROR_NOT_SUPPORTED); return nullptr; }
                return address; // The same span is already committed; preserve its bytes.
            }
            if ((next != commits.end() && size > next->first - at) ||
                (next != commits.begin() && std::prev(next)->second.size > at - std::prev(next)->first)) {
                SetLastError(ERROR_INVALID_ADDRESS); return nullptr;
            }
            if (!memory_capacity(size,nullptr,nullptr,region->second.host_shadow)) return nullptr;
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
                void* result = nullptr;
                if (graphics::original::enabled()) { // shared with nothing but the GPU, so Windows can note the writes
                    result = host_allocate2()(GetCurrentProcess(), address, size, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER | MEM_WRITE_WATCH,
                                              PAGE_READWRITE, nullptr, 0);
                    entry->second.watched = result != nullptr; entry->second.committed_at = GetTickCount64(); graphics_changed(at, size);
                } else {
                    entry->second.mapping.Attach(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                        static_cast<DWORD>(static_cast<UINT64>(size) >> 32), static_cast<DWORD>(size), nullptr));
                    if (!entry->second.mapping.IsValid()) return fail();
                    result = map(entry->second.mapping.Get(), GetCurrentProcess(), address, 0, size,
                                 MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
                }
                if (!result) return fail();
                region->second.physical_bytes += size;
                if(!region->second.host_shadow)title_committed += size;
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
        requirements.Alignment = graphics_page;
        requirements.LowestStartingAddress = reinterpret_cast<void*>(0x100000000ull);
        requirements.HighestEndingAddress = reinterpret_cast<void*>(0xffffffffffull);
        if (address) (void)take_kept_addresses(reinterpret_cast<std::uintptr_t>(address), size);
        MEM_EXTENDED_PARAMETER parameter{};
        parameter.Type = MemExtendedParameterAddressRequirements; parameter.Pointer = &requirements;
        result = allocate(GetCurrentProcess(), address, (size + 65535) & ~SIZE_T{65535}, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                          PAGE_NOACCESS, address ? nullptr : &parameter, address ? 0 : 1);
    } else {
        if (address && (type & MEM_RESERVE)) (void)take_kept_addresses(reinterpret_cast<std::uintptr_t>(address), size);
        result = VirtualAlloc(address, size, type & ~mem_title, protection);
    }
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
            entry->second.large_pages = huge;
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

// Windows keeps private memory in place while the GPU can still reach it, so the renderer lets go of it first. The
// buffers stay away until this ends: with the memory gone, or with the call refused and everything as before.
struct GpuRelease {
    std::vector<std::uintptr_t> commits, known;
    bool taken = false; // another thread is giving it back
    static GpuBacking* find(std::uintptr_t at) {
        auto region = title_regions.upper_bound(at);
        if (region == title_regions.begin()) return nullptr;
        --region;
        const auto commit = region->second.commits.find(at);
        return commit != region->second.commits.end() ? &commit->second : region->first == at ? &region->second : nullptr;
    }
    GpuRelease(std::uintptr_t at, SIZE_T size, DWORD type) {
        if (!graphics::original::enabled() || (type != MEM_DECOMMIT && type != MEM_RELEASE)) return;
        {
            std::unique_lock lock(memory_mutex);
            std::vector<std::pair<std::uintptr_t, GpuBacking*>> pieces;
            for (bool settled = false; !settled;) {
                pieces.clear();
                auto region = title_regions.upper_bound(at);
                if (region == title_regions.begin()) return;
                --region;
                if (type == MEM_RELEASE && region->first == at && region->second.commits.empty()) pieces.emplace_back(at, &region->second);
                for (auto& [base, commit] : region->second.commits) if (type == MEM_RELEASE || (base >= at && base - at < size)) pieces.emplace_back(base, &commit);
                settled = std::ranges::none_of(pieces, [](const auto& piece) { return piece.second->opening; });
                if (!settled) memory_changed.wait(lock);
            }
            if ((taken = std::ranges::any_of(pieces, [](const auto& piece) { return piece.second->retiring; }))) return;
            for (const auto& [base, memory] : pieces) {
                commits.push_back(base);
                if (memory->known) known.push_back(base);
                memory->retiring = true; memory->known = false;
            }
        }
        if (release_gpu_memory) for (const auto base : known) release_gpu_memory(base);
        std::vector<GpuBacking> closed; // the GPU's side goes away outside the lock
        std::lock_guard lock(memory_mutex);
        for (const auto base : commits) if (auto* const memory = find(base); memory && memory->buffer) {
            auto& last = closed.emplace_back(GpuBacking{memory->size});
            last.buffer.Swap(memory->buffer); last.heap.Swap(memory->heap); last.device.Swap(memory->device);
        }
    }
    ~GpuRelease() {
        if (commits.empty()) return;
        const DWORD error = GetLastError();
        { std::lock_guard lock(memory_mutex); for (const auto at : commits) if (auto* const commit = find(at)) commit->retiring = false; }
        SetLastError(error);
    }
};
BOOL WINAPI era_VirtualFree(LPVOID address, SIZE_T size, DWORD type) {
    drain_current_gpu_batch();
    const auto at = reinterpret_cast<std::uintptr_t>(address);
    if (type == MEM_RELEASE && !size && keep_spare(at)) { drop_spares(spare_limit); return TRUE; }
    settle_vacant(at, 0);
    return free_title_memory(address, size, type);
}
BOOL free_title_memory(LPVOID address, SIZE_T size, DWORD type) {
    const GpuRelease released_first(reinterpret_cast<std::uintptr_t>(address), size, type);
    if(type==MEM_DECOMMIT) {
        const auto drained=drain_pending_gpu_range(reinterpret_cast<std::uintptr_t>(address),size);
        if(FAILED(drained)){SetLastError(HRESULT_CODE(drained));return FALSE;}
    }
    if (released_first.taken) { SetLastError(ERROR_INVALID_ADDRESS); return FALSE; }
    std::unique_lock lock(memory_mutex);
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
    auto* const apart = region->second.host_shadow ? nullptr : &lock; // that kind is given back under the lock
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
            if (!unmap_graphics_backing(at, commit->second, apart)) return FALSE;
            ++region->second.residency_generation;
            if (commit->second.esram_page == UINT_MAX) {
                region->second.physical_bytes -= commit->second.size;
                if(!region->second.host_shadow)title_committed -= commit->second.size;
            } else ++esram_shape;
            commits.erase(commit);gpu_lookup_cache.clear();graphics_changed(at,size);
            return TRUE;
        }
        for (const auto& [base, commit] : commits)
            if (commit.gpu_pins) { SetLastError(ERROR_BUSY); return FALSE; }
        while (!commits.empty()) {
            auto commit = commits.begin();
            if (!unmap_graphics_backing(commit->first, commit->second, apart)) return FALSE;
            ++region->second.residency_generation;
            if (commit->second.esram_page == UINT_MAX) {
                region->second.physical_bytes -= commit->second.size;
                if(!region->second.host_shadow)title_committed -= commit->second.size;
            } else ++esram_shape;
            commits.erase(commit);gpu_lookup_cache.clear();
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
        if(!region->second.host_shadow)title_committed -= released;
        region->second.physical_bytes -= released;
        ++region->second.residency_generation;
    }
    if (ok && type == MEM_RELEASE) {forget_tracked_addresses(region->first,region->second.size);if (region->second.graphics) graphics_changed(region->first,region->second.size);title_regions.erase(region);gpu_lookup_cache.clear();}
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
        // Windows searches every folder of the path for this, so ask once where the answer fits.
        std::wstring expanded(extended.size() + MAX_PATH, L'\0');
        DWORD length = GetLongPathNameW(extended.c_str(), expanded.data(), static_cast<DWORD>(expanded.size()));
        if (length >= expanded.size()) {
            expanded.resize(length);
            length = GetLongPathNameW(extended.c_str(), expanded.data(), length);
            if (!length || length >= expanded.size()) return {};
        }
        if (length) {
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
    // Reference 140182590 binds GAME:\ and /Media/... to the package, preserving host UNC paths.
    const bool game_volume=guest.size()>=5 && _wcsnicmp(guest.c_str(),L"GAME:",5)==0;
    if(game_volume || (guest.front()==L'/' && !guest.starts_with(L"//"))) {
        if(game_volume && (guest.size()<6 || (guest[5]!=L'\\' && guest[5]!=L'/'))) {
            SetLastError(ERROR_INVALID_NAME);return {};
        }
        const auto root=title_package_root();
        if(root.empty()){SetLastError(ERROR_ACCESS_DENIED);return {};}
        try {
            auto normalized=guest.substr(game_volume ? 6:1);
            std::replace(normalized.begin(),normalized.end(),L'\\',L'/');
            normalized.erase(std::unique(normalized.begin(),normalized.end(),[](wchar_t a,wchar_t b){return a==L'/' && b==L'/';}),normalized.end());
            const auto name=std::filesystem::path(normalized).generic_u8string();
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
    if (void* const original = title_module_export(module,name)) return reinterpret_cast<FARPROC>(original);
    if (module && module != title_module.load() && title_module_at(module) == module) { SetLastError(ERROR_PROC_NOT_FOUND); return nullptr; }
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

BOOL WINAPI era_RemoveDirectoryW(LPCWSTR path) {
    const auto translated = title_path(path);
    return !translated.empty() && writable_path(translated.c_str()) && RemoveDirectoryW(translated.c_str());
}
BOOL WINAPI era_RemoveDirectoryA(LPCSTR path) {
    const auto wide = wide_path(path);
    return !wide.empty() && era_RemoveDirectoryW(wide.c_str());
}
BOOL WINAPI era_SetFileAttributesW(LPCWSTR path, DWORD attributes) {
    const auto translated = title_path(path);
    return !translated.empty() && writable_path(translated.c_str()) && SetFileAttributesW(translated.c_str(), attributes);
}
BOOL WINAPI era_SetFileTime(HANDLE file, const FILETIME* created, const FILETIME* accessed, const FILETIME* written) {
    return writable_handle(file) && SetFileTime(file, created, accessed, written);
}
BOOL WINAPI era_SetFileInformationByHandle(HANDLE file, FILE_INFO_BY_HANDLE_CLASS kind, LPVOID data, DWORD size) {
    // Renaming could leave the title's storage; no title or runtime has been seen asking for it.
    if (kind == FileRenameInfo || kind == FileRenameInfoEx) { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
    return writable_handle(file) && SetFileInformationByHandle(file, kind, data, size);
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

// kernelx.dll 180003830: only COPY_FILE_FAIL_IF_EXISTS is accepted; the cancel flag and
// progress routine of the extended parameters are never read.
HRESULT WINAPI era_CopyFile2(PCWSTR source, PCWSTR destination, COPYFILE2_EXTENDED_PARAMETERS* parameters) {
    if (parameters && (parameters->dwSize != sizeof *parameters || (parameters->dwCopyFlags & ~DWORD{COPY_FILE_FAIL_IF_EXISTS})))
        return E_INVALIDARG;
    const auto from = title_path(source);
    if (from.empty()) return HRESULT_FROM_WIN32(GetLastError());
    const auto to = title_path(destination);
    if (to.empty() || !writable_path(to.c_str())) return HRESULT_FROM_WIN32(GetLastError());
    COPYFILE2_EXTENDED_PARAMETERS host{sizeof host, parameters ? parameters->dwCopyFlags : 0, nullptr, nullptr, nullptr};
    return CopyFile2(from.c_str(), to.c_str(), &host);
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
DWORD WINAPI era_GetFileAttributesW(LPCWSTR path) {
    const auto translated = title_path(path);
    return translated.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(translated.c_str());
}
DWORD WINAPI era_GetFileAttributesA(LPCSTR path) {
    const auto wide = wide_path(path);
    return wide.empty() ? INVALID_FILE_ATTRIBUTES : era_GetFileAttributesW(wide.c_str());
}
BOOL WINAPI era_SetFileAttributesA(LPCSTR path, DWORD attributes) {
    const auto wide = wide_path(path);
    return !wide.empty() && era_SetFileAttributesW(wide.c_str(), attributes);
}
BOOL WINAPI era_GetDiskFreeSpaceExW(LPCWSTR path, PULARGE_INTEGER available, PULARGE_INTEGER total, PULARGE_INTEGER free) {
    if (!path) return GetDiskFreeSpaceExW(path, available, total, free);
    const auto translated = title_path(path);
    return !translated.empty() && GetDiskFreeSpaceExW(translated.c_str(), available, total, free);
}
HANDLE WINAPI era_FindFirstFileExW(LPCWSTR path, FINDEX_INFO_LEVELS level, LPVOID data,
                                  FINDEX_SEARCH_OPS search, LPVOID filter, DWORD flags) {
    const auto translated = title_path(path);
    return translated.empty() ? INVALID_HANDLE_VALUE : FindFirstFileExW(translated.c_str(), level, data, search, filter, flags);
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

HANDLE WINAPI era_FindFirstFileW(LPCWSTR path, LPWIN32_FIND_DATAW data) {
    return era_FindFirstFileExW(path, FindExInfoStandard, data, FindExSearchNameMatch, nullptr, 0);
}
HANDLE WINAPI era_FindFirstFileA(LPCSTR path, LPWIN32_FIND_DATAA data) {
    return era_FindFirstFileExA(path, FindExInfoStandard, data, FindExSearchNameMatch, nullptr, 0);
}

// kernelx.dll 1800071c4: LoadLibraryExW without a file handle or flags.
HMODULE WINAPI era_LoadLibraryW(LPCWSTR name) {
    const HMODULE original = name ? title_module_named(name) : nullptr;
    const HMODULE module = original ? original : LoadLibraryExW(name, nullptr, 0);
    const DWORD error = GetLastError();
    static std::atomic<unsigned> reported{0};
    if (reported.fetch_add(1) < 16) std::fprintf(stderr, "xone-era: LoadLibraryW %ls -> %s\n", name ? name : L"(null)", module ? "loaded" : "not found");
    SetLastError(error);
    return module;
}

} // namespace
UINT64 tmp_batch_request(UINT i){return i>=8 ? TMPING[i-8].exchange(0):TMPREQ[i].exchange(0);}
void release_title_gpu_allocation(void* address,UINT64 attributes,bool worker) {
    XFree callback=nullptr;
    {std::lock_guard lock(allocation_hook_mutex);callback=free_hook;}
    if(!callback){era_XMemFreeDefault(address,attributes);return;}
    {
        std::lock_guard lock(memory_mutex);
        if(worker && queued_buffer_accesses){pending_graphics_frees.push_back({callback,address,attributes});return;}
        ++active_graphics_frees;
    }
    GraphicsFreeScope active;
    if(worker)drain_current_gpu_batch();
    callback(address,attributes);
}
void drain_title_gpu_allocation_callbacks() {
    for(;;) {
        PendingGraphicsFree pending{};
        {
            std::lock_guard lock(memory_mutex);
            if(queued_buffer_accesses || active_graphics_frees || pending_graphics_frees.empty())return;
            pending=pending_graphics_frees.front();pending_graphics_frees.pop_front();++active_graphics_frees;
        }
        GraphicsFreeScope active;
        drain_current_gpu_batch();pending.callback(pending.address,pending.attributes);
    }
}

HRESULT prepare_title_cpu_access(const void* address,std::size_t bytes,bool write) {
    drain_current_gpu_batch();
    return cpu_memory_access(address,bytes,write);
}
bool title_graphics_cpu_writable(const void* address,std::size_t bytes) {
    const auto start=reinterpret_cast<std::uintptr_t>(address);if(!bytes || bytes>UINTPTR_MAX-start)return false;
    std::lock_guard lock(memory_mutex);auto found=title_regions.upper_bound(start);if(found==title_regions.begin())return false;--found;
    const auto& region=found->second;if(!region.graphics || region.retiring || start-found->first>=region.size || bytes>region.size-(start-found->first))return false;
    for(auto cursor=start;cursor<start+bytes;) {
        auto commit=region.commits.upper_bound(cursor);if(commit==region.commits.begin())return false;--commit;
        const auto& backing=commit->second;
        if(cursor-commit->first>=backing.size || (backing.guest_protection&0xff)!=PAGE_READWRITE)return false;
        cursor+=(std::min)(SIZE_T(start+bytes-cursor),backing.size-SIZE_T(cursor-commit->first));
    }
    return true;
}
static HRESULT import_existing_gpu_buffer(GpuBacking& region,std::uintptr_t base,ID3D12Device* device,
                                          D3D12_RESOURCE_FLAGS flags,bool aligned);
void keep_title_addresses() {
    std::lock_guard lock(memory_mutex);
    const auto allocate = host_allocate2();
    if (!allocate || !kept_addresses.empty()) return;
    MEMORY_BASIC_INFORMATION info{};
    for (auto at = title_range_low; at < title_range_end && VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof info);) {
        const auto end = (std::min)(reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize, title_range_end);
        const auto from = (at + 65535) & ~std::uintptr_t{65535}, to = end & ~std::uintptr_t{65535};
        if (info.State == MEM_FREE && from < to && allocate(GetCurrentProcess(), reinterpret_cast<void*>(from), to - from, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0))
            kept_addresses.emplace(from, to - from);
        at = end;
    }
}
bool title_large_pages(const void* address) {
    const auto at=reinterpret_cast<std::uintptr_t>(address);
    std::lock_guard lock(memory_mutex);auto found=title_regions.upper_bound(at);if(found==title_regions.begin())return false;--found;
    return at-found->first<found->second.size && found->second.large_pages;
}
// Opening memory for the GPU pins all of it, which takes Windows long; the title allocates meanwhile.
static HRESULT open_title_memory(std::unique_lock<std::recursive_mutex>& lock,const TitleRegion& region,GpuBacking& memory,std::uintptr_t base,ID3D12Device* device) {
    if(memory.buffer || !memory.watched || region.xmem || region.host_shadow) // those two are given back under the lock
        return import_existing_gpu_buffer(memory,base,device,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,true);
    GpuBacking opened{memory.size};opened.watched=true;
    memory.opening=true;lock.unlock();
    const auto hr=import_existing_gpu_buffer(opened,base,device,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,true);
    lock.lock();memory.opening=false;
    if(SUCCEEDED(hr)) {
        memory.heap=std::move(opened.heap);memory.buffer=std::move(opened.buffer);
        memory.device=std::move(opened.device);memory.initial_state=opened.initial_state;
    }
    memory_changed.notify_all();return hr;
}
HRESULT title_memory_buffer(const void* address,ID3D12Device* device,Microsoft::WRL::ComPtr<ID3D12Resource>& buffer,UINT64& offset) {
    const auto at=reinterpret_cast<std::uintptr_t>(address);
    std::unique_lock lock(memory_mutex);
    if(esram.holds(at)) {
        const auto hr=import_existing_gpu_buffer(esram.whole,esram.place,device,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,true);
        if(FAILED(hr))return hr;
        buffer=esram.whole.buffer;offset=at-esram.place;return S_OK;
    }
    std::uintptr_t base=0;GpuBacking* backing=nullptr;const TitleRegion* region=nullptr;
    for(;;) {
        auto found=title_regions.upper_bound(at);if(found==title_regions.begin())return E_INVALIDARG;--found;
        if(at-found->first>=found->second.size)return E_INVALIDARG;
        base=found->first;backing=&found->second;region=&found->second;
        if(found->second.graphics) {
            auto commit=found->second.commits.upper_bound(at);if(commit==found->second.commits.begin())return E_INVALIDARG;--commit;
            if(at-commit->first>=commit->second.size)return E_INVALIDARG;
            base=commit->first;backing=&commit->second;
        }
        if(backing->retiring)return E_INVALIDARG; // on its way out
        if(backing->esram_page!=UINT_MAX)return DXGI_ERROR_UNSUPPORTED;
        if(!backing->opening)break;
        memory_changed.wait(lock); // another thread opens it; look again, it may be gone
    }
    const auto hr=open_title_memory(lock,*region,*backing,base,device);
    if(FAILED(hr))return hr;
    backing->known=true;buffer=backing->buffer;offset=at-base;return S_OK;
}
void set_title_memory_release(void(*release)(std::uintptr_t)) { std::lock_guard lock(memory_mutex); release_gpu_memory = release; }
UINT64 title_memory_shape() { return graphics_shape; }
UINT64 title_memory_changes(UINT64 since,std::vector<std::pair<std::uintptr_t,std::uintptr_t>>& ranges) {
    std::lock_guard lock(graphics_changes_mutex);
    const UINT64 now=graphics_shape;
    if(now-since>graphics_changes.size())ranges.emplace_back(0,UINTPTR_MAX);
    else for(;since!=now;++since)ranges.push_back(graphics_changes[since%graphics_changes.size()]);
    return now;
}
UINT64 title_esram_shape() { return esram_shape; }
std::vector<TitleEsramWindow> title_esram_windows() {
    std::lock_guard lock(memory_mutex);
    std::vector<TitleEsramWindow> windows;
    if (!esram.mapping.IsValid()) return windows;
    if (!esram.place) {
        HANDLE section = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), esram.mapping.Get(), GetCurrentProcess(), &section, 0, FALSE, DUPLICATE_SAME_ACCESS)) return windows;
        esram.whole.mapping.Attach(section);
        esram.whole.watched = true; // what its buffer is for; Windows does not note writes to shared memory
        esram.place = reinterpret_cast<std::uintptr_t>(MapViewOfFile(esram.mapping.Get(), FILE_MAP_ALL_ACCESS, 0, 0, esram_bytes));
        if (!esram.place) return windows;
    }
    for (const auto& [base, region] : title_regions) for (const auto& [at, commit] : region.commits) {
        if (commit.esram_page == UINT_MAX) continue;
        const auto place = esram.place + SIZE_T{commit.esram_page} * esram_page_bytes;
        if (!windows.empty() && windows.back().first + windows.back().bytes == at && windows.back().place + windows.back().bytes == place) windows.back().bytes += commit.size;
        else windows.push_back({at, commit.size, place});
    }
    return windows;
}
bool title_memory_block(std::uintptr_t first, std::uintptr_t end, TitleMemoryBlock& block) {
    std::lock_guard lock(memory_mutex);
    if (esram.holds(first)) { block = {esram.place, esram_bytes, false}; return true; }
    auto region = title_regions.upper_bound(first);
    if (region != title_regions.begin() && first - std::prev(region)->first < std::prev(region)->second.size) --region;
    for (; region != title_regions.end() && region->first < end; ++region) {
        auto& commits = region->second.commits;
        auto commit = commits.upper_bound(first);
        if (commit != commits.begin() && std::prev(commit)->first + std::prev(commit)->second.size > first) --commit;
        for (; commit != commits.end() && commit->first < end; ++commit) if (!commit->second.retiring) {
            block = {commit->first, commit->second.size, commit->second.watched};
            commit->second.known = true;
            return true;
        }
    }
    return false;
}
bool prepare_title_memory_buffer(std::uintptr_t& from, ID3D12Device* device, ULONGLONG age) {
    std::unique_lock lock(memory_mutex);
    auto region = title_regions.upper_bound(from);
    if (region != title_regions.begin()) --region;
    for (; region != title_regions.end(); ++region)
        for (auto commit = region->second.commits.lower_bound(from); commit != region->second.commits.end(); ++commit) {
            auto& memory = commit->second;
            if (!memory.watched || memory.buffer || memory.opening || memory.retiring || GetTickCount64() - memory.committed_at < age) continue;
            from = commit->first + memory.size;
            (void)open_title_memory(lock, region->second, memory, commit->first, device); // a failure shows when it is used
            return true;
        }
    return false;
}
// Keep the faulting instruction in its own frame. clang-cl can inline memmove
// under /EHsc, bypassing the caller's SEH filter. /EHa on this whole unit
// would also let unrelated C++ catch-all handlers consume hardware faults.
__declspec(noinline) static void move_title_bytes(void* destination,const void* source,std::size_t bytes) {
    std::memmove(destination,source,bytes);
}
HRESULT copy_title_cpu_memory(void* destination,const void* source,std::size_t bytes) {
    if(!bytes)return S_OK;
    if(!destination || !source || bytes>UINTPTR_MAX-reinterpret_cast<std::uintptr_t>(destination) ||
        bytes>UINTPTR_MAX-reinterpret_cast<std::uintptr_t>(source))return E_INVALIDARG;
    const auto error=GetLastError();HRESULT hr=S_OK;
    __try {
        // User-mode faults enter the existing GPU/page-watch ownership handlers even if a recorder rearmed the page.
        move_title_bytes(destination,source,bytes);
    } __except(GetExceptionCode()==EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER:EXCEPTION_CONTINUE_SEARCH) {
        hr=E_INVALIDARG;
    }
    SetLastError(error);return hr;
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
        std::vector<EsramRemapChange> changes;
        std::vector<GpuWindow*> aliases;
        std::map<std::uintptr_t, GpuBacking> staged;
        decltype(title_regions)::iterator region;
        // A GPU interval of another thread is transient; console creation does not fail for it.
        bool waitable = false;
        const auto validate = [&]() -> HRESULT {
            changes.clear(); aliases.clear(); staged.clear(); waitable = false;
            region = title_regions.upper_bound(at);
            if (region == title_regions.begin()) return HRESULT_FROM_WIN32(ERROR_INVALID_ADDRESS);
            --region;
            if (!region->second.graphics || region->second.xmem || at - region->first >= region->second.size ||
                bytes > region->second.size - (at - region->first)) return HRESULT_FROM_WIN32(ERROR_INVALID_ADDRESS);
            for (const auto& [range, window] : region->second.windows)
                if ((window.active || window.cpu) && at - region->first < range.first + range.second &&
                    range.first < at - region->first + bytes) {
                    window.request_batch(1);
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
                        if(owner)owner->request_batch(2);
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
            const auto reset = reset_esram_tracking(at,bytes,remapped,aliases);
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
        reserve_esram_aliases(changes,aliases); // Allocate before changing any host mappings.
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
                // VirtualQuery describes the suffix starting at the requested page.
                // Split the prefix at the actual start of this placeholder.
                const auto start = reinterpret_cast<std::uintptr_t>(info.AllocationBase);
                if(start<region->first || start>change.address){failure=ERROR_INVALID_ADDRESS;break;}
                if (change.address > start && !VirtualFree(info.AllocationBase, change.address - start, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                    failure = GetLastError(); break;
                }
                if (reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize - change.address > esram_page_bytes &&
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
            update_esram_aliases(changes,aliases,true);
            return HRESULT_FROM_WIN32(failure);
        }
        gpu_lookup_cache.clear(); // Commits below are replaced; cached backing pointers may dangle.
        for (const auto& change : changes) {
            if (change.after == UINT_MAX) region->second.commits.erase(change.address);
            else {
                if (change.before == UINT_MAX) region->second.commits.insert(staged.extract(change.address));
                if(change.before!=change.after) region->second.commits.at(change.address).mirror.reset();
                auto& commit = region->second.commits.at(change.address);
                commit.esram_page = change.after; commit.guest_protection = PAGE_READWRITE;
            }
        }
        update_esram_aliases(changes,aliases,false);++esram_shape;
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
std::list<std::shared_ptr<BufferInputProof>> input_proofs;SIZE_T input_proof_bytes=0; // Front is least recent.
void touch_input_proof(const std::shared_ptr<BufferInputProof>& proof) {
    if(proof->cached){input_proofs.splice(input_proofs.end(),input_proofs,proof->lru);return;}
    input_proof_bytes+=proof->bytes.size();
    proof->lru=input_proofs.insert(input_proofs.end(),proof);proof->cached=true;
}
std::shared_ptr<BufferInputProof> capture_input_proof(ID3D12Device* device,const void* source,SIZE_T bytes) {
    if(bytes>(64u<<20))return {}; // Large raw SRVs still share the existing 256-MiB global proof budget.
    if(MemoryTiming::enabled())++TMPING[6];
    // Bounded across every buffer/device; expired weak proofs simply upload again.
    while(!input_proofs.empty() && (input_proofs.size()>=8192 || input_proof_bytes+bytes>(256u<<20))) {
        input_proof_bytes-=input_proofs.front()->bytes.size();input_proofs.front()->cached=false;input_proofs.pop_front();
    }
    auto proof=std::make_shared<BufferInputProof>();proof->device=device;
    proof->bytes.assign(static_cast<const BYTE*>(source),static_cast<const BYTE*>(source)+bytes);
    touch_input_proof(proof);return proof;
}
memory::BufferPool<UINT64> upload_pool;
memory::BufferPool<std::pair<UINT64,UINT>> buffer_pool;
void recycle_buffer_uploads(GpuWindow& window) {
    const auto keep=[](GpuWindow::SpareUpload spare) {
        const auto width=spare.resource->GetDesc().Width;upload_pool.keep(width,std::move(spare));
    };
    if(window.upload)keep({std::move(window.upload),window.queued_fence,window.queued_value});
    for(auto& spare:window.spare_uploads)keep(std::move(spare));
    window.spare_uploads.clear();
    if(window.resource && window.resource->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER) {
        const auto desc=window.resource->GetDesc();
        buffer_pool.keep(std::make_pair(desc.Width,UINT(desc.Flags)),
            GpuWindow::SpareUpload{std::move(window.resource),window.queued_fence,window.queued_value});
    }
}
void forget_title_gpu_pools(ID3D12Device* device) {
    std::lock_guard lock(memory_mutex);
    Microsoft::WRL::ComPtr<IUnknown> identity;
    if(device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&identity)))) {
        const auto found=coherence_copy_pool.find(identity.Get());
        if(found!=coherence_copy_pool.end()) {
            const auto done=found->second->fence->GetCompletedValue();
            // A failed capture may still own live commands; retain that bounded entry until its fence retires.
            if(done==UINT64_MAX || done>=found->second->value)coherence_copy_pool.erase(found);
        }
    }
    upload_pool.forget(device);
    buffer_pool.forget(device);
    for(auto at=input_proofs.begin();at!=input_proofs.end();) {
        if((*at)->device!=device){++at;continue;}
        input_proof_bytes-=(*at)->bytes.size();(*at)->cached=false;at=input_proofs.erase(at);
    }
}
static HRESULT ensure_native_buffer(GpuWindow& window,ID3D12Device* device,SIZE_T size) {
    if(window.resource)return S_OK;
    if(!size || size>UINT64_MAX-0xffff)return E_INVALIDARG;
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
    // Committed buffers occupy 64 KiB anyway; views, IA and copies use the logical size, so one pool class per 64 KiB.
    desc.Width=(size+0xffff)&~UINT64(0xffff);desc.Height=1;desc.DepthOrArraySize=desc.MipLevels=1;
    desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;desc.Flags=window.native_flags;
    const auto key=std::make_pair(desc.Width,UINT(desc.Flags));
    bool busy=false;
    window.resource=buffer_pool.take(key,device,&busy);
    // XONE_ERA_TIMING pool outcome: reused, only in-flight entries of this width remain, or none.
    if(MemoryTiming::enabled())++TMPING[window.resource ? 43:busy ? 44:45];
    if(window.resource)return S_OK;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    return device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&window.resource));
}
static HRESULT import_existing_gpu_buffer(GpuBacking& region,std::uintptr_t base,ID3D12Device* device,
                                          D3D12_RESOURCE_FLAGS flags,bool aligned) {
    Microsoft::WRL::ComPtr<IUnknown> identity;
    auto hr=device->QueryInterface(IID_PPV_ARGS(&identity));if(FAILED(hr))return hr;
    if(region.device && region.device.Get()!=identity.Get())return DXGI_ERROR_INVALID_CALL;
    if(region.buffer && (region.buffer->GetDesc().Flags&flags)!=flags) {
        if(!region.transport_only || region.gpu_pins)return DXGI_ERROR_UNSUPPORTED;
        // Transport copies retire synchronously; no guest resource observes this internal capability upgrade.
        region.buffer.Reset();region.heap.Reset();region.transport_only=false;
    }
    if(region.buffer)return S_OK;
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
    desc.Flags = flags;
    if (heap_desc.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    if (region.watched) { // the original driver's renderer orders its use with barriers for all memory, not by state
        Microsoft::WRL::ComPtr<ID3D12Device10> device10;
        const D3D12_RESOURCE_DESC1 desc1{desc.Dimension, 0, desc.Width, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, desc.Layout, desc.Flags};
        hr = device->QueryInterface(IID_PPV_ARGS(&device10));
        if (SUCCEEDED(hr)) hr = device10->CreatePlacedResource2(heap.Get(), 0, &desc1, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, 0, nullptr, IID_PPV_ARGS(&buffer));
    } else hr = device->CreatePlacedResource(heap.Get(), 0, &desc, state, nullptr, IID_PPV_ARGS(&buffer));
    if (FAILED(hr)) return hr;
    region.heap = std::move(heap);
    region.buffer = std::move(buffer);
    region.device = std::move(identity);
    region.initial_state = state;
    return S_OK;
}
static GpuBacking* contiguous_ddr_commit(const TitleGpuResource& buffer,std::uintptr_t& base) {
    if(!buffer.composite || buffer.canonical_offset%4 || buffer.size%4)return nullptr;
    const auto reservation=reinterpret_cast<std::uintptr_t>(buffer.allocation);
    auto parent=title_regions.find(reservation);if(parent==title_regions.end())return nullptr;
    const auto at=reservation+buffer.canonical_offset;
    auto commit=parent->second.commits.upper_bound(at);if(commit==parent->second.commits.begin())return nullptr;--commit;
    base=commit->first;auto& backing=commit->second;const auto inside=at-base;
    if(inside>=backing.size || buffer.size>backing.size-inside || backing.esram_page!=UINT_MAX ||
        backing.retiring || backing.gpu_pins || !backing.mapping.IsValid())return nullptr;
    return &backing;
}
static HRESULT prepare_ddr_buffer_transport(const TitleGpuResource& buffer,GpuWindow& window,ID3D12Device* device) {
    window.gpu_ddr_copy=false;
    std::uintptr_t base=0;auto* commit=contiguous_ddr_commit(buffer,base);if(!commit)return S_FALSE;
    const bool existing=commit->buffer!=nullptr;
    if(!existing) {
        D3D12_FEATURE_DATA_EXISTING_HEAPS support{};
        const auto hr=device->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS,&support,sizeof support);
        if(FAILED(hr) || !support.Supported)return S_FALSE;
    }
    // Reference 14048bcd0 imports title memory; keep this inside the parent registry's interval gates.
    const auto hr=import_existing_gpu_buffer(*commit,base,device,D3D12_RESOURCE_FLAG_NONE,true);
    if(hr==E_NOINTERFACE || hr==DXGI_ERROR_UNSUPPORTED || hr==E_INVALIDARG)return S_FALSE;
    if(FAILED(hr))return hr;
    if(!existing)commit->transport_only=true;
    if(commit->initial_state!=D3D12_RESOURCE_STATE_COMMON)return S_FALSE;
    window.gpu_ddr_copy=true;return S_OK;
}
static HRESULT acquire_gpu_resource(void* address, std::size_t size, ID3D12Device* device, TitleGpuResource& out,
                                    D3D12_RESOURCE_FLAGS flags, bool aligned, const TitleTextureLayout* texture,bool defer_native=false) {
    if (!address || !size || !device || out.resource || out.representation || (defer_native && (!aligned || texture))) return E_INVALIDARG;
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
    if(!composite) {
        hr=import_existing_gpu_buffer(region,base,device,canonical_flags,aligned);
        if(FAILED(hr))return hr;
        region.transport_only=false;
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
                entry.native_flags=flags;
                entry.staged_buffer = composite && !texture;
                if (texture) { entry.texture = *texture; desc = texture->resource_desc; }
                if(!texture && !defer_native)hr=ensure_native_buffer(entry,device,size);
                if(texture) hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                    nullptr, IID_PPV_ARGS(&entry.resource));
                if (FAILED(hr)) return hr;
                window = region.windows.emplace(key, std::move(entry));
            } else if (((texture ? window->second.resource->GetDesc().Flags:window->second.native_flags) & flags) != flags) return DXGI_ERROR_UNSUPPORTED;
            if(!texture && !defer_native){hr=ensure_native_buffer(window->second,device,size);if(FAILED(hr))return hr;}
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
            out.resource = window->second.resource.Get();if(out.resource)out.resource->AddRef();
            out.deferred_native=!out.resource;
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
                                 D3D12_RESOURCE_FLAGS flags, bool aligned,bool defer_native) {
    return acquire_gpu_resource(address, size, device, out, flags, aligned, nullptr,defer_native);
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
    if(buffer.representation)
        if(const auto cached=gpu_lookup_cache.find(buffer.representation);cached!=gpu_lookup_cache.end())return cached->second;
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
    if (!backing || !buffer.representation || (!buffer.resource && !buffer.deferred_native)) return nullptr;
    if(const auto cached=gpu_lookup_cache.find(buffer.representation);cached!=gpu_lookup_cache.end() && cached->second==backing) {
        auto* window=static_cast<GpuWindow*>(buffer.representation);
        if((buffer.deferred_native && !buffer.resource) || window->resource.Get()==buffer.resource)return window;
    }
    const auto range = backing->windows.equal_range({buffer.canonical_offset, buffer.size});
    for (auto found = range.first; found != range.second; ++found)
        if (&found->second == buffer.representation && ((buffer.deferred_native && !buffer.resource) || found->second.resource.Get() == buffer.resource)) {
            try {gpu_lookup_cache[buffer.representation]=backing;} catch(const std::bad_alloc&) {}
            return &found->second;
        }
    return nullptr;
}

HRESULT physical_pages(const TitleGpuResource& buffer, std::bitset<512>& pages, bool reject_duplicates,std::span<const TitleTextureRange> access={},bool diagnose=true) {
    pages.reset();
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
// True when every byte of a composite resource maps ESRAM pages.
bool esram_resident(const TitleGpuResource& buffer) {
    if(!buffer.composite)return false;
    const auto base=reinterpret_cast<std::uintptr_t>(buffer.allocation);
    const auto region=title_regions.find(base);if(region==title_regions.end())return false;
    for(auto cursor=base+buffer.canonical_offset,end=cursor+buffer.size;cursor<end;) {
        auto commit=region->second.commits.upper_bound(cursor);if(commit==region->second.commits.begin())return false;--commit;
        const auto inside=cursor-commit->first;
        if(inside>=commit->second.size || commit->second.esram_page==UINT_MAX)return false;
        cursor+=commit->second.size-inside;
    }
    return true;
}
HRESULT first_resident_mip(const TitleGpuResource& texture,UINT& first_mip) {
    std::lock_guard lock(memory_mutex);
    auto* backing=gpu_backing(texture);auto* window=gpu_window(texture,backing);
    if(!window || !window->texture.context)return E_INVALIDARG;
    if(window->resident_generation==backing->residency_generation) {first_mip=window->resident_mip;return S_OK;}
    const auto remember=[&](HRESULT hr) {
        if(hr==S_OK){window->resident_mip=first_mip;window->resident_generation=backing->residency_generation;}
        return hr;
    };
    const auto& layout=window->texture;const auto& desc=layout.resource_desc;
    first_mip=0;
    std::bitset<512> pages{};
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
    if(window.physical_pages.none())return;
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
std::uint64_t watched_protect_calls=0;
HRESULT protect_watched(WatchedPage& page,DWORD protection) {
    if(page.protection==protection)return S_OK;
    for(auto* window:page.windows){window->sealed=false;if(protection!=PAGE_READONLY && protection!=PAGE_NOACCESS)window->invalidate_guard();}
    for(auto address:page.aliases) {
        DWORD before=0;
        ++watched_protect_calls;
        if(!VirtualProtect(reinterpret_cast<void*>(address),4096,protection,&before)) {
            const DWORD error=GetLastError();page.protection=0;
            for(auto* window:page.windows)window->invalidate_guard();
            return HRESULT_FROM_WIN32(error);
        }
    }
    page.protection=protection;
    return S_OK;
}
HRESULT wait_gpu_window(GpuWindow& window,bool wait=true,const char* consumer="resource") {
    if(!window.queued_fence)return S_OK;
    auto completed=window.queued_fence->GetCompletedValue();
    if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
    if(completed<window.queued_value) {
        if(!wait)return E_PENDING;
        MemoryTiming fence_time(50);
        const auto start=window.queued_ns ? dependency_ns():0;
        Microsoft::WRL::Wrappers::Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if(!event.IsValid())return HRESULT_FROM_WIN32(GetLastError());
        const auto hr=window.queued_fence->SetEventOnCompletion(window.queued_value,event.Get());
        if(FAILED(hr))return hr;
        if(WaitForSingleObject(event.Get(),5000)!=WAIT_OBJECT_0){std::fprintf(stderr,"xone-era: TMPWAIT fence size=%zu read_only=%u completed=%llu queued=%llu\n",SIZE_T(window.texture.bytes),UINT(window.read_only),window.queued_fence->GetCompletedValue(),window.queued_value);return HRESULT_FROM_WIN32(ERROR_TIMEOUT);}
        completed=window.queued_fence->GetCompletedValue();
        if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        if(completed<window.queued_value)return E_PENDING;
        if(start) {
            const auto observed=dependency_ns();
            if(observed-start>=1000000) {
                static std::atomic<UINT> reports{};
                const auto& pin=window.tracked_resource;
                if(dependency_report(reports,"wait"))std::fprintf(stderr,
                    "xone-era: dependency wait consumer=%s thread=%lu fence=%p value=%llu resource=%p allocation=%p offset=%zu bytes=%zu sequence=%llu queued_ns=%llu start_ns=%llu observed_ns=%llu\n",
                    consumer,GetCurrentThreadId(),window.queued_fence.Get(),window.queued_value,window.resource.Get(),
                    pin.allocation,SIZE_T(pin.canonical_offset),SIZE_T(pin.size),window.pending_cpu ? window.pending_sequence:0,
                    window.queued_ns,start,observed);
            }
        }
    }
    window.queued_fence.Reset();window.ordered_queue.Reset();window.queued_value=0;
    return S_OK;
}
DWORD tracked_protection(const GpuWindow& window) {
    if(window.queued)return window.read_only ? PAGE_READONLY:PAGE_NOACCESS;
    if(window.pending_cpu || (window.active && !window.read_only))return PAGE_NOACCESS;
    return window.resident || window.active || window.preparing || window.completing ? PAGE_READONLY:PAGE_READWRITE;
}
DWORD sealed_protection(const WatchedPage& page) {
    DWORD protection=PAGE_READWRITE;
    for(auto* window:page.windows) {
        const auto required=tracked_protection(*window);
        if(required==PAGE_NOACCESS)return required;
        if(required==PAGE_READONLY)protection=required;
    }
    return protection;
}
HRESULT seal_watched(WatchedPage& page) {
    return protect_watched(page,sealed_protection(page));
}
HRESULT seal_tracked_window(GpuWindow& window) {
    const auto required=tracked_protection(window);
    if(window.sealed && window.sealed_access==required)return S_OK;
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
        if(page->protection!=protection)for(auto* alias:page->windows) {
            alias->sealed=false;if(protection!=PAGE_READONLY && protection!=PAGE_NOACCESS)alias->invalidate_guard();
        }
        page->protection=protection;
    }
    window.sealed=SUCCEEDED(hr);window.sealed_access=required;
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
        if(window->queued && (write || !window->read_only)) {window->request_queued();return E_PENDING;}
        // Reference 1401ddfa0/1401de320 preserves clean CPU reads; prior GPU writes still need publication.
        if(!write && window->read_only && !window->pending_cpu && !window->completing)continue;
        const auto retired=wait_gpu_window(*window,wait,write ? "cpu-write":"cpu-read");if(FAILED(retired))return retired;
        if(window->active || window->preparing || window->completing) {
            window->request_batch(3);
            return E_PENDING;
        }
        const HRESULT hr=flush_gpu_window(*window,write ? "cpu-write" : "cpu-read");if(FAILED(hr))return hr;
    }
    if(write) {
        // Reference 1401de320 -> 1401de250 unseals the invalidated range, not one faulting page.
        // Keep mapping/alias metadata for reuse, and preserve protection required by other pending images.
        try {
            const auto invalidated=page.windows;
            for(auto* window:invalidated) {
                window->resident=false;window->invalidate_guard();
            }
            for(auto* window:invalidated){const auto hr=seal_tracked_window(*window);if(FAILED(hr))return hr;}
            if(!invalidated.empty())return S_OK;
        } catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
    }
    return protect_watched(page,write ? PAGE_READWRITE : PAGE_READONLY);
}
LONG CALLBACK gpu_memory_fault(EXCEPTION_POINTERS* exception) {
    struct LastError {DWORD value=GetLastError();~LastError(){SetLastError(value);}} last_error;
    static thread_local bool handling=false;
    const auto* record=exception->ExceptionRecord;
    if(record->ExceptionCode!=EXCEPTION_ACCESS_VIOLATION || record->NumberParameters<2 || record->ExceptionInformation[0]>1)
        return EXCEPTION_CONTINUE_SEARCH;
    if(handling) {
        static std::atomic<UINT> reports{0};if(reports.fetch_add(1)<8)
            std::fprintf(stderr,"xone-era: tracked CPU fault blocked reason=reentrant-handler at=%p write=%u thread=%lu\n",
                reinterpret_cast<void*>(record->ExceptionInformation[1]),UINT(record->ExceptionInformation[0]==1),GetCurrentThreadId());
        return EXCEPTION_CONTINUE_SEARCH;
    }
    MemoryTiming timing(16);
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
        if(!entry->second.first) {
            const auto result=retired_fault();
            static std::atomic<UINT> reports{0};if(result==EXCEPTION_CONTINUE_SEARCH && reports.fetch_add(1)<8) {
                std::fprintf(stderr,"xone-era: tracked CPU fault blocked reason=retired-protection at=%p write=%u thread=%lu\n",
                    reinterpret_cast<void*>(address),UINT(record->ExceptionInformation[0]==1),GetCurrentThreadId());
                const bool writable=title_graphics_cpu_writable(reinterpret_cast<void*>(address),4096);
                std::lock_guard dirty(dirty_mutex);const auto page=dirty_page_versions.find(address);
                std::fprintf(stderr,"xone-era: retired page ownership guest_writable=%u dirty_present=%u active=%zu references=%zu\n",
                    UINT(writable),UINT(page!=dirty_page_versions.end()),page==dirty_page_versions.end() ? 0:page->second.active,
                    page==dirty_page_versions.end() ? 0:page->second.references);
                if(page!=dirty_page_versions.end()) {
                    UINT n=0;for(const auto* owner:page->second.owners) {
                        if(n++==8)break;
                        std::fprintf(stderr,"xone-era: retired page tracker base=%p pages=%zu armed=%u snapshot=%u clean=%llu current=%llu\n",
                            reinterpret_cast<void*>(owner->base),owner->pages.size(),UINT(owner->armed),UINT(owner->snapshot_only),owner->clean_seq,owner->fault_seq.load());
                    }
                }
            }
            return result;
        }
        const auto blocked=[&](const char* reason) {
            static std::atomic<UINT> reports{0};if(reports.fetch_add(1)>=8)return;
            std::fprintf(stderr,"xone-era: tracked CPU fault blocked reason=%s at=%p write=%u thread=%lu\n",reason,
                reinterpret_cast<void*>(address),UINT(record->ExceptionInformation[0]==1),GetCurrentThreadId());
            const auto current=watched_virtual.find(address);if(current==watched_virtual.end() || !current->second.first)return;
            UINT n=0;for(const auto* window:watched_physical.at(current->second).windows) {
                if(n++==16)break;
                const auto* source=window->active ? window->active:window->cpu ? window->cpu:&window->tracked_resource;
                std::fprintf(stderr,"xone-era:   watch queued=%u readers=%zu writers=%zu active=%u owner_thread=%lu cpu=%u texture=%u resident=%u pending_cpu=%u preparing=%u completing=%u batch=%u at=%p bytes=%zu\n",
                    UINT(window->queued),window->queued_readers,window->queued_writers,UINT(window->active!=nullptr),window->active_thread,
                    UINT(window->cpu!=nullptr),UINT(window->texture.context!=nullptr),UINT(window->resident),UINT(window->pending_cpu),
                    UINT(window->preparing),UINT(window->completing),UINT(window->batch_request!=nullptr),
                    reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(source->allocation)+source->canonical_offset),source->size);
            }
        };
        const auto ready=[&] {
            const auto current=watched_virtual.find(address);if(current==watched_virtual.end() || !current->second.first)return true;
            for(auto* window:watched_physical.at(current->second).windows)
                if((window->queued && (record->ExceptionInformation[0]==1 || !window->read_only)) || window->active || window->preparing || window->completing) {
                    window->request_queued();
                    window->request_batch(4);
                    return false;
                }
            return true;
        };
        if(!ready()) {
            for(auto* window:watched_physical.at(entry->second).windows)
                if(window->active_thread==GetCurrentThreadId()) {blocked("same-thread-owner");return EXCEPTION_CONTINUE_SEARCH;}
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
            static const bool diagnose=GetEnvironmentVariableW(L"XONE_ERA_DIAG_GPU_WAIT",nullptr,0)!=0;
            if(diagnose && !memory_changed.wait_for(lock,std::chrono::seconds(1),ready)) {
                static std::atomic<UINT> reports{0};if(reports.fetch_add(1)<3)
                    std::fprintf(stderr,"xone-era: tracked CPU fault waiting at=%p write=%u thread=%lu\n",
                        reinterpret_cast<void*>(address),UINT(record->ExceptionInformation[0]==1),GetCurrentThreadId());
            }
            if(!memory_changed.wait_until(lock,deadline,ready)) {blocked("wait-timeout");return EXCEPTION_CONTINUE_SEARCH;}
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
HRESULT texture_mip_ranges(const TitleTextureLayout& layout,SIZE_T bytes,UINT first,std::vector<TitleTextureRange>& access) try {
    const auto& desc=layout.resource_desc;
    if(!first)return S_OK;
    if(first>=desc.MipLevels)return E_INVALIDARG;
    if(!layout.subresource_range || desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count!=1)return DXGI_ERROR_UNSUPPORTED;
    for(UINT slice=0;slice<desc.DepthOrArraySize;++slice)for(UINT mip=first;mip<desc.MipLevels;++mip) {
        TitleTextureRange range;const auto hr=layout.subresource_range(layout.context.get(),slice*desc.MipLevels+mip,&range);
        if(FAILED(hr))return hr;
        if(!range.size || range.offset>bytes || range.size>bytes-range.offset)return E_INVALIDARG;
        access.push_back(range);
    }
    std::sort(access.begin(),access.end(),[](const auto& a,const auto& b){return a.offset<b.offset;});
    for(SIZE_T i=1;i<access.size();) {
        auto& previous=access[i-1];const auto& next=access[i];
        if(next.offset<=previous.offset+previous.size){previous.size=(std::max)(previous.offset+previous.size,next.offset+next.size)-previous.offset;access.erase(access.begin()+i);}
        else ++i;
    }
    return S_OK;
} catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
HRESULT initialize_gpu_tracking(TitleGpuResource& resource,GpuWindow& window,std::span<const TitleTextureRange> access,bool queued=false) try {
    if(window.tracked)return S_OK;
    if(!queued && (!window.texture.context || !window.texture.demand_coherence))return S_FALSE;
    const auto base=reinterpret_cast<std::uintptr_t>(resource.allocation);
    const auto suspended=suspend_dirty_pages(base+resource.canonical_offset,resource.size);if(FAILED(suspended))return suspended;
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
    std::array<std::vector<std::uintptr_t>,512> esram_commits;
    bool esram_commits_ready=false;
    window.tracked_resource=resource;
    window.tracked=true;
    if(queued)window.physical_pages.reset();
    for(const auto& requested:access) {
    const auto end=start+requested.offset+requested.size;
    for(auto cursor=start+requested.offset;cursor<end;) {
        auto commit=region->second.commits.upper_bound(cursor);if(commit==region->second.commits.begin()){detach_gpu_tracking(window);return E_INVALIDARG;}--commit;
        auto& backing=commit->second;
        const SIZE_T inside=cursor-commit->first;
        if(inside>=backing.size){detach_gpu_tracking(window);return E_INVALIDARG;}
        const bool esram_backing=backing.esram_page!=UINT_MAX;
        if(queued && esram_backing)window.physical_pages[backing.esram_page]=true;
        if(!backing.mirror) {
            const UINT64 offset=esram_backing ? UINT64(backing.esram_page)*esram_page_bytes : 0;
            HANDLE mapping=esram_backing ? esram.mapping.Get() : backing.mapping.Get();
            void* view=MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,DWORD(offset>>32),DWORD(offset),backing.size);
            if(!view){const DWORD error=GetLastError();detach_gpu_tracking(window);return HRESULT_FROM_WIN32(error);}
            backing.mirror=std::shared_ptr<void>(view,[](void* p){UnmapViewOfFile(p);});
        }
        const SIZE_T length=(std::min)(SIZE_T(end-cursor),backing.size-inside);
        // Mappings cannot change under memory_mutex. Scan once for the whole registration,
        // rather than once per 64-KiB commit of a large texture.
        if(esram_backing && !esram_commits_ready) {
            for(auto& [reservation,parent]:title_regions)for(auto& [alias,span]:parent.commits)
                if(span.esram_page!=UINT_MAX)esram_commits[span.esram_page].push_back(alias);
            esram_commits_ready=true;
        }
        window.segments.push_back({backing.mirror,inside,length,SIZE_T(cursor-start)});
        for(auto page=cursor&~std::uintptr_t(4095);page<cursor+length;page+=4096) {
            const SIZE_T physical=esram_backing ? SIZE_T(backing.esram_page)*esram_page_bytes+page-commit->first : page-commit->first;
            const WatchKey key{reinterpret_cast<std::uintptr_t>(esram_backing ? static_cast<void*>(&esram) : static_cast<void*>(&backing)),physical};
            window.watch_keys.push_back(key);
            auto& watch=watched_physical[key];
            // Registration holds memory_mutex throughout. Mip ranges and repeated
            // ESRAM mappings can revisit this page, but the guard only owns it once.
            if(!watch.windows.empty() && watch.windows.back()==&window) {
                window.watch_keys.pop_back();
                continue;
            }
            if(watch.aliases.empty()) {
                if(esram_backing) {
                    for(const auto alias:esram_commits[backing.esram_page])watch.aliases.push_back(alias+(page-commit->first));
                } else watch.aliases.push_back(page);
                for(auto alias:watch.aliases)watched_virtual.insert_or_assign(alias,key);
            }
            watch.windows.push_back(&window);
            for(auto* alias:watch.windows)alias->alias_cache_valid=false;
        }
        cursor+=length;
    }
    }
    for(const auto& key:window.watch_keys) {
        auto& page=watched_physical.at(key);window.watch_pages.push_back(&page);
        for(auto address:page.aliases)window.watch_aliases.emplace_back(address,&page);
    }
    std::sort(window.watch_aliases.begin(),window.watch_aliases.end(),[](const auto& a,const auto& b){return a.first<b.first;});
    window.watch_complete=true;
    // Reference 1401ddfa0 groups protections at registration too, before any GPU work can begin.
    const auto sealed=seal_tracked_window(window);if(FAILED(sealed)){detach_gpu_tracking(window);return sealed;}
    return S_OK;
} catch(const std::bad_alloc&) {detach_gpu_tracking(window);return E_OUTOFMEMORY;}
void detach_gpu_tracking(GpuWindow& window) {
    window.invalidate_guard();
    for(const auto& key:window.watch_keys) {
        auto found=watched_physical.find(key);if(found==watched_physical.end())continue;
        auto& page=found->second;std::erase(page.windows,&window);
        for(auto* alias:page.windows)alias->alias_cache_valid=false;
    }
    // Keep the page nodes alive until every contiguous virtual alias has its final protection.
    if(window.watch_complete) {
        window.sealed=false;
        if(FAILED(seal_tracked_window(window)))__fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    for(const auto& key:window.watch_keys) {
        auto found=watched_physical.find(key);if(found==watched_physical.end())continue;
        auto& page=found->second;
        if(page.windows.empty()) {
            if(!window.watch_complete && FAILED(protect_watched(page,PAGE_READWRITE)))__fastfail(FAST_FAIL_FATAL_APP_EXIT);
            for(auto alias:page.aliases)watched_virtual.at(alias)={};
            watched_physical.erase(found);
        } else if(!window.watch_complete && FAILED(seal_watched(page)))__fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    window.watch_pages.clear();window.alias_cache.clear();window.page_alias_cache.clear();window.alias_cache_valid=false;
    window.watch_aliases.clear();window.watch_keys.clear();window.segments.clear();window.tracked=false;window.watch_complete=false;window.resident=false;window.pending_cpu=false;window.sealed=false;window.superseded.clear();
}
GpuWindow::~GpuWindow() {
    std::lock_guard lock(memory_mutex);
    queued_guard.reset(); // Retire cached watches before an original allocation callback can run.
    if(tracked)detach_gpu_tracking(*this);
}
const std::vector<GpuWindow*>& coherent_aliases(GpuWindow& window);
bool resource_ddr_locked(const TitleGpuResource& resource) {
    const auto start=reinterpret_cast<std::uintptr_t>(resource.allocation)+resource.canonical_offset,end=start+resource.size;
    auto region=title_regions.upper_bound(start);if(region==title_regions.begin() || !resource.size)return false;--region;
    if(start-region->first>=region->second.size || resource.size>region->second.size-(start-region->first))return false;
    if(region->second.commits.empty())return !region->second.graphics && region->second.esram_page==UINT_MAX; // Reserved-only graphics spans have no storage.
    // Every byte must sit in a committed DDR span; gaps and ESRAM pages keep the private snapshot.
    for(auto cursor=start;cursor<end;) {
        auto commit=region->second.commits.upper_bound(cursor);if(commit==region->second.commits.begin())return false;--commit;
        if(cursor-commit->first>=commit->second.size || commit->second.esram_page!=UINT_MAX)return false;
        cursor=commit->first+commit->second.size;
    }
    return true;
}
HRESULT reserve_title_gpu_access_impl(std::span<const TitleGpuQueuedAccess> access,std::shared_ptr<void> owner,
                                void(*notify)(void*),void* context,std::shared_ptr<void>& lease,TitleGpuQueuedFallback* fallback) {
    lease.reset();
    if(fallback)*fallback=TitleGpuQueuedFallback::none;
    const auto decline=[&](TitleGpuQueuedFallback reason){if(fallback)*fallback=reason;return S_FALSE;};
    if(!owner || !notify)return E_INVALIDARG;
    static SIZE_T pending_pages=0; // Distinct guarded pages, bounded independently of the command count.
    struct Reservation {
        std::shared_ptr<void> owner;
        struct Entry {std::shared_ptr<GpuWindow> window;bool write=false,active=false,buffer_access=false;};
        std::vector<Entry> guards;
        ~Reservation() {
            std::lock_guard lock(memory_mutex);
            for(auto& entry:guards) {
                auto& guard=*entry.window;
                if(entry.active) {
                    if(entry.write)--guard.queued_writers;else --guard.queued_readers;
                    if(entry.buffer_access)--queued_buffer_accesses;
                    guard.queued=guard.queued_readers || guard.queued_writers;guard.read_only=!guard.queued_writers;
                    // Weaken guards lazily through the existing CPU fault/map path; repeated GPU
                    // reservations can retain their verified protection without rescanning every page.
                }
                // The last holder (or an abandoned first reservation) returns the guard's pages.
                if(!guard.queued_readers && !guard.queued_writers){pending_pages-=guard.queued_pages;guard.queued_pages=0;}
            }
            memory_changed.notify_all();
        }
    };
    try {
        auto reservation=std::make_shared<Reservation>();reservation->owner=std::move(owner);
        std::lock_guard lock(memory_mutex);
        for(const auto& entry:access) {
            if(!entry.resource)return E_INVALIDARG;
            auto* backing=gpu_backing(*entry.resource);
            auto* source=gpu_window(*entry.resource,backing);
            if(!source)return decline(TitleGpuQueuedFallback::source_unavailable);
            if(source->cpu)return decline(TitleGpuQueuedFallback::cpu_owner);
            // The producer's DDR proof may be stale; under this lock a later remap or decommit waits for the lease.
            if(entry.ddr && !resource_ddr_locked(*entry.resource))return decline(TitleGpuQueuedFallback::placement_remapped);
            for(const auto& [range,alias]:backing->engaged_windows())if(alias->cpu) {
                const auto first=entry.resource->canonical_offset,last=first+entry.resource->size;
                const bool overlap=source->texture.context ? first/4096<=(range.first+range.second-1)/4096 && range.first/4096<=(last-1)/4096 :
                    first<range.first+range.second && range.first<last;
                if(overlap)return decline(TitleGpuQueuedFallback::cpu_owner);
            }
            if(source->texture.context && !source->texture.demand_coherence)return decline(TitleGpuQueuedFallback::texture_coherence);
            if(!source->texture.context && (active_graphics_frees || !pending_graphics_frees.empty()))
                return decline(TitleGpuQueuedFallback::allocator_callback);
            if(!source->texture.context && entry.write && !source->tracked) {
                if(source->active || source->queued_fence)return decline(TitleGpuQueuedFallback::active_buffer);
                const auto tracked=initialize_gpu_tracking(*entry.resource,*source,{},true);
                if(tracked!=S_OK)return tracked==S_FALSE || tracked==E_PENDING ? decline(TitleGpuQueuedFallback::tracking_busy):tracked;
                source->staged_buffer=true;
            }
            UINT first=entry.first_mip;
            if(source->texture.streaming && entry.write)return decline(TitleGpuQueuedFallback::streaming);
            if(first && (!source->texture.context || entry.write))return decline(TitleGpuQueuedFallback::streaming);
            // Native ingress can retain an earlier, wider tracked image.
            if(source->texture.context && source->tracked)first=(std::min)(first,source->first_mip);
            if(const auto& guard=source->queued_guard;guard && guard->tracked && guard->queued) {
                if(first<guard->first_mip)return decline(TitleGpuQueuedFallback::streaming);
                first=guard->first_mip;
            }
            std::vector<TitleTextureRange> ranges;
            const auto ranged=texture_mip_ranges(source->texture,entry.resource->size,first,ranges);
            if(ranged==E_INVALIDARG || ranged==DXGI_ERROR_UNSUPPORTED)return decline(TitleGpuQueuedFallback::streaming);
            if(FAILED(ranged))return ranged;
            SIZE_T pages=ranges.empty() ? (entry.resource->size+8190)/4096:0;
            for(const auto& range:ranges)pages+=(range.size+8190)/4096;
            if(source->queued_guard && source->queued_guard->queued &&
                (source->queued_guard->queued_notify!=notify || source->queued_guard->queued_context!=context))return decline(TitleGpuQueuedFallback::worker_mismatch);
            if(!source->queued_guard) {
                auto created=std::make_shared<GpuWindow>();
                if(!source->texture.context)created->guard_writes=std::make_shared<std::atomic<UINT64>>(0);
                source->queued_guard=std::move(created);
            }
            auto guard=source->queued_guard;auto* window=guard.get();
            if(window->tracked && first!=window->first_mip) {
                if(window->queued) {
                    if(first<window->first_mip)return decline(TitleGpuQueuedFallback::streaming);
                } else detach_gpu_tracking(*window);
            }
            if(!window->tracked)window->first_mip=first;
            guard->texture=source->texture;guard->queued_notify=notify;guard->queued_context=context;
            reservation->guards.push_back({std::move(guard),entry.write,false,!source->texture.context});
            // Packets sharing a live guard share its pages; only a new or wider guard consumes budget.
            const SIZE_T extra=pages>window->queued_pages ? pages-window->queued_pages:0;
            if(pages>65536 || pending_pages>65536-extra)return decline(TitleGpuQueuedFallback::page_budget);
            pending_pages+=extra;window->queued_pages+=extra;
            const auto hr=initialize_gpu_tracking(*entry.resource,*window,ranges,true);
            // The opaque reservation owner retains the actual handles. An idle cached registration
            // must not prolong an allocation callback after those handles have been released.
            window->tracked_resource.allocation_owner.reset();
            if(hr==E_INVALIDARG || hr==E_PENDING || hr==HRESULT_FROM_WIN32(ERROR_BUSY))return decline(TitleGpuQueuedFallback::tracking_busy);
            if(hr!=S_OK)return hr;
            if(window->physical_pages.any())for(UINT page=0;page<window->physical_pages.size();++page)if(window->physical_pages[page] && esram.pages[page].cpu)return decline(TitleGpuQueuedFallback::cpu_owner);
            // A buffer recorder reads canonical input directly. Do not enqueue it behind guards
            // for a texture sharing its physical page, whose ingestion uses a private mirror.
            coherent_aliases(*window);
            // Queued guards are page-wide, including disjoint DDR bytes and independent ESRAM images.
            for(auto* alias:window->page_alias_cache) {
                if(alias->cpu)return decline(TitleGpuQueuedFallback::cpu_owner);
                const bool same_call=std::any_of(reservation->guards.begin(),reservation->guards.end(),
                    [alias](const auto& held){return held.window.get()==alias;});
                if(bool(alias->texture.context)!=bool(window->texture.context) &&
                    (same_call || alias->queued || alias->resident || alias->active || alias->pending_cpu))return decline(TitleGpuQueuedFallback::mixed_alias);
                if(alias->queued && (alias->queued_notify!=notify || alias->queued_context!=context))return decline(TitleGpuQueuedFallback::worker_mismatch);
            }
        }
        for(auto& entry:reservation->guards) {
            auto& guard=*entry.window;entry.active=true;
            if(entry.write)++guard.queued_writers;else ++guard.queued_readers;
            if(entry.buffer_access)++queued_buffer_accesses;
            guard.queued=true;guard.read_only=!guard.queued_writers;
            const auto hr=seal_tracked_window(guard);if(FAILED(hr))return hr;
        }
        lease=std::move(reservation);return S_OK;
    } catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
}
HRESULT reset_gpu_windows(const std::vector<GpuWindow*>& affected) {
    for(auto* window:affected)if(window->queued || window->active || window->preparing || window->completing) {window->request_queued();return E_PENDING;}
    for(auto* window:affected){const auto hr=flush_gpu_window(*window);if(FAILED(hr))return hr;}
    for(auto* window:affected)detach_gpu_tracking(*window);
    memory_changed.notify_all();return S_OK;
}
HRESULT reset_gpu_tracking(std::uintptr_t start,SIZE_T size,std::vector<GpuWindow*>& aliases) try {
    // Reference 1401de820/1401deed0: invalidate only representations touching the changed range.
    std::vector<GpuWindow*> affected;
    for(auto entry=watched_virtual.lower_bound(start);entry!=watched_virtual.end() && entry->first-start<size;++entry) {
        if(!entry->second.first)continue;
        for(auto* window:watched_physical.at(entry->second).windows) {
            const auto& resource=window->tracked_resource;
            const auto base=reinterpret_cast<std::uintptr_t>(resource.allocation)+resource.canonical_offset;
            const bool external=entry->second.first==reinterpret_cast<std::uintptr_t>(&esram) &&
                (start+size<=base || base+resource.size<=start);
            auto& group=external ? aliases:affected;
            if(std::find(group.begin(),group.end(),window)==group.end())group.push_back(window);
        }
    }
    return reset_gpu_windows(affected);
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
// Reference 1401deed0/1401dd580 invalidates the remapped virtual range, not every physical alias.
HRESULT reset_esram_tracking(std::uintptr_t at,SIZE_T bytes,const std::vector<UINT>& pages,std::vector<GpuWindow*>& aliases) try {
    std::vector<GpuWindow*> affected;
    const auto pool=reinterpret_cast<std::uintptr_t>(&esram);
    for(const auto page:pages) {
        const SIZE_T first=SIZE_T(page)*esram_page_bytes;
        for(auto entry=watched_physical.lower_bound({pool,first});entry!=watched_physical.end() &&
            entry->first.first==pool && entry->first.second<first+esram_page_bytes;++entry)
            for(auto* window:entry->second.windows) {
                const auto start=reinterpret_cast<std::uintptr_t>(window->tracked_resource.allocation)+window->tracked_resource.canonical_offset;
                auto& group=start<at+bytes && at<start+window->tracked_resource.size ? affected:aliases;
                if(std::find(group.begin(),group.end(),window)==group.end())group.push_back(window);
            }
    }
    // Native images in an unchanged range remain resident; their virtual watch aliases change below.
    for(const auto& group:{std::cref(affected),std::cref(aliases)}) for(auto* window:group.get()) {
        if(window->active && window->active_thread==GetCurrentThreadId())return HRESULT_FROM_WIN32(ERROR_BUSY);
        if(window->queued || window->active || window->preparing || window->completing) {
            window->request_queued();
            if(window->active)window->request_batch(2);
            return E_PENDING;
        }
    }
    return reset_gpu_windows(affected);
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
void discard_unused_esram_aliases(const std::vector<EsramRemapChange>& changes) {
    for(const auto& change:changes)if(change.before!=change.after)
        for(SIZE_T sub=0;sub<esram_page_bytes;sub+=4096) {
            const auto entry=watched_virtual.find(change.address+sub);
            if(entry!=watched_virtual.end() && !entry->second.first)watched_virtual.erase(entry);
        }
}
void reserve_esram_aliases(const std::vector<EsramRemapChange>& changes,const std::vector<GpuWindow*>& aliases) try {
    if(aliases.empty())return;
    const auto pool=reinterpret_cast<std::uintptr_t>(&esram);
    std::array<UINT,esram_bytes/esram_page_bytes> added{};
    for(const auto& change:changes)if(change.before!=change.after && change.after!=UINT_MAX)++added[change.after];
    for(auto* window:aliases)window->watch_aliases.reserve(window->watch_aliases.size()+changes.size()*(esram_page_bytes/4096));
    // Reserve map nodes too; empty entries claim no fault while the mapping transaction runs.
    for(const auto& change:changes)if(change.before!=change.after && change.after!=UINT_MAX)
        for(SIZE_T sub=0;sub<esram_page_bytes;sub+=4096)
            if(auto page=watched_physical.find({pool,SIZE_T(change.after)*esram_page_bytes+sub});page!=watched_physical.end()) {
                auto& views=page->second.aliases;
                views.reserve(views.size()+added[change.after]);
                watched_virtual.try_emplace(change.address+sub,WatchKey{});
            }
} catch(const std::bad_alloc&) {discard_unused_esram_aliases(changes);throw;}
void update_esram_aliases(const std::vector<EsramRemapChange>& changes,const std::vector<GpuWindow*>& aliases,bool rollback) {
    if(aliases.empty())return;
    const auto pool=reinterpret_cast<std::uintptr_t>(&esram);
    // Filling a contiguous hole adds sorted aliases and changes no physical
    // ownership. Replacements and rollback still rebuild the affected watches.
    const bool extending=!rollback && !changes.empty() && std::all_of(changes.begin(),changes.end(),
        [](const auto& change){return change.before==UINT_MAX && change.after!=UINT_MAX;});
    if(!rollback)for(const auto& change:changes) {
        if(change.before==change.after)continue;
        for(SIZE_T sub=0;sub<esram_page_bytes;sub+=4096) {
            const auto address=change.address+sub;
            if(change.before!=UINT_MAX) {
                const auto old=watched_physical.find({pool,SIZE_T(change.before)*esram_page_bytes+sub});
                if(old!=watched_physical.end())std::erase(old->second.aliases,address);
            }
            const WatchKey key{pool,SIZE_T(change.after)*esram_page_bytes+sub};
            const auto next=change.after!=UINT_MAX ? watched_physical.find(key):watched_physical.end();
            if(next==watched_physical.end())watched_virtual.erase(address);
            else {
                auto& page=next->second;
                if(std::find(page.aliases.begin(),page.aliases.end(),address)==page.aliases.end())page.aliases.push_back(address);
                watched_virtual.at(address)=key;
                if(extending)for(auto* window:page.windows) {
                    auto& views=window->watch_aliases;
                    if(views.empty() || views.back().first!=address)views.emplace_back(address,&page);
                }
                page.protection=0; // The replacement host view starts writable and must be sealed.
            }
        }
    }
    for(auto* window:aliases) {
        window->sealed=false;
        if(!extending)window->alias_cache_valid=false;
        if(rollback)for(auto* page:window->watch_pages)page->protection=0;
        else if(extending) {
            // No old entry lies inside this range. Insert the appended run
            // without allocating after the host has committed the new views.
            auto& views=window->watch_aliases;
            const auto start=changes.front().address;
            auto added=views.end();
            while(added!=views.begin() && (added-1)->first-start<changes.size()*esram_page_bytes)--added;
            auto first=std::lower_bound(views.begin(),added,start,
                [](const auto& view,std::uintptr_t address){return view.first<address;});
            std::rotate(first,added,views.end());
        } else {
            window->watch_aliases.clear();
            for(auto* page:window->watch_pages)for(auto address:page->aliases)window->watch_aliases.emplace_back(address,page);
            std::sort(window->watch_aliases.begin(),window->watch_aliases.end(),[](const auto& a,const auto& b){return a.first<b.first;});
        }
        // Capacity and map nodes were reserved before remapping; failure to seal cannot expose stale bytes.
        if(FAILED(seal_tracked_window(*window)))__fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    discard_unused_esram_aliases(changes);
}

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
            if(window.queued) {window.request_queued();pending=true;return;}
            if(!window.active || !window.batch_request)return;
            window.request_batch(5);pending=true;own|=window.active_thread==GetCurrentThreadId();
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
        if(memory_changed.wait_until(lock,deadline)==std::cv_status::timeout){std::fprintf(stderr,"xone-era: TMPWAIT batch own=%u\n",UINT(own));return HRESULT_FROM_WIN32(ERROR_TIMEOUT);}
    }
}
HRESULT cpu_memory_access(const void* address,SIZE_T size,bool write,bool wait,bool drain_batch,bool retry_active) {
    if(!size)return S_OK;
    MemoryTiming timing(20);
    const auto start=reinterpret_cast<std::uintptr_t>(address);if(size>UINTPTR_MAX-start)return E_INVALIDARG;
    if(drain_batch)drain_current_gpu_batch();
    if(write)release_dirty_pages(start,size); // Kernel-mode writes (ReadFile) cannot take the write fault.
    std::unique_lock lock(memory_mutex);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    for(;;) {
    bool retry=false;
    auto current=watched_virtual.lower_bound(start&~std::uintptr_t(4095));
    for(;current!=watched_virtual.end() && current->first<start+size;++current) {
        if(!current->second.first)continue;
        auto& page=watched_physical.at(current->second);
        // Explicit CPU preparation already released dirty-page protections above. Fault recovery
        // still goes through access_watched, even if cached protection metadata is writable.
        if(write && page.protection==PAGE_READWRITE && std::all_of(page.windows.begin(),page.windows.end(),[](const auto* window) {
            return !window->resident && !window->pending_cpu && !window->queued_fence && !window->active &&
                !window->preparing && !window->completing && window->sealed && window->sealed_access==PAGE_READWRITE;
        }))continue;
        const auto hr=access_watched(page,write,wait);
        if(hr==E_PENDING && wait && retry_active && std::any_of(page.windows.begin(),page.windows.end(),[](const auto* w){return w->queued || (w->batch_request && w->active_thread!=GetCurrentThreadId());})) {
            retry=true;break;
        }
        if(FAILED(hr))return hr;
    }
    if(!retry)return S_OK;
    if(memory_changed.wait_until(lock,deadline)==std::cv_status::timeout){std::fprintf(stderr,"xone-era: TMPWAIT cpu_access size=%zu write=%u\n",size,UINT(write));return HRESULT_FROM_WIN32(ERROR_TIMEOUT);}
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
    if(window.alias_cache_valid)return window.alias_cache;
    std::vector<GpuWindow*> aliases,esram_aliases,page_aliases;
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
        for(auto* alias:window.watch_pages[i]->windows) {
            if(alias!=&window && std::find(page_aliases.begin(),page_aliases.end(),alias)==page_aliases.end())page_aliases.push_back(alias);
            if(alias!=&window && (esram_page || overlaps(*alias)) && std::find(found.begin(),found.end(),alias)==found.end())found.push_back(alias);
        }
    }
    for(auto* alias:esram_aliases)
        if(!independent_esram_alias(window,*alias) && std::find(aliases.begin(),aliases.end(),alias)==aliases.end())aliases.push_back(alias);
    window.alias_cache=std::move(aliases);window.page_alias_cache=std::move(page_aliases);window.alias_cache_valid=true;
    return window.alias_cache;
}
void publish_pending_gpu_window(GpuWindow& window) {
    static UINT64 sequence=0;
    window.pending_cpu=true;window.pending_sequence=++sequence;window.imported_sequence=0;window.superseded.clear();window.htile_neutral=true;
    for(auto* alias:coherent_aliases(window)){alias->resident=false;alias->invalidate_guard();} // Bytes change before CPU publication.
}
HRESULT import_gpu_alias(GpuWindow& window,ID3D12CommandQueue* queue);
HRESULT prepare_gpu_tracking(TitleGpuResource& resource,GpuWindow& window,const TitleGpuClearState& clear,bool discard,std::span<const TitleTextureRange> access,ID3D12CommandQueue* queue,bool read_only) {
    const bool measure=MemoryTiming::enabled();
    const auto TMP0=measure ? std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};const bool TMPWAS=window.tracked;
    const auto hr=initialize_gpu_tracking(resource,window,access);if(hr!=S_OK)return hr;
    if(read_only && !discard && !window.first_mip) {
        const auto imported=import_gpu_alias(window,queue);
        if(FAILED(imported))return imported;
        if(imported==S_OK) {
            const auto sealed=seal_tracked_window(window);if(FAILED(sealed))return sealed;
            window.active_clear=clear;window.reuse=true;return S_OK;
        }
    }
    const auto TMP1=measure ? std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    const auto& TMPA=coherent_aliases(window);
    const auto TMP2=measure ? std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    double TMPF=0;UINT TMPN=0,TMPP=0;
    struct TMPG{const std::chrono::steady_clock::time_point& a;const std::chrono::steady_clock::time_point& b;const std::chrono::steady_clock::time_point& c;double& f;UINT& n;UINT& p;bool was;SIZE_T size;~TMPG(){
        if(a==std::chrono::steady_clock::time_point{})return;
        const auto end=std::chrono::steady_clock::now();const auto ms=[&](auto x,auto y){return std::chrono::duration<double,std::milli>(y-x).count();};
        static std::atomic<UINT> count{0};
        if(ms(a,end)>=50 && count.fetch_add(1)<40)std::fprintf(stderr,"xone-era: TMPTRACK was=%u init=%.1f aliases=%.1f n=%u pending=%u flush=%.1f total=%.1f size=%zu\n",UINT(was),ms(a,b),ms(b,c),n,p,f,ms(a,end),size);}}
        TMPGUARD{TMP0,TMP1,TMP2,TMPF,TMPN,TMPP,TMPWAS,resource.size};
    for(auto* alias:TMPA) {
        ++TMPN;TMPP+=alias->pending_cpu;const auto TMPF0=measure ? std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
        struct TMPAdd{double& f;std::chrono::steady_clock::time_point s;~TMPAdd(){if(s!=std::chrono::steady_clock::time_point{})f+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-s).count();}} TMPADD{TMPF,TMPF0};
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

HRESULT try_fill_title_gpu_texture(const TitleDmaFill& first,const TitleDmaFill& next,UINT& consumed) {
    consumed=0;
    // Only adjacent fills in the same ordered DMA submission can prove a full overwrite.
    const auto valid=[](const TitleDmaFill& op) {
        const auto base=reinterpret_cast<UINT_PTR>(op.destination);
        constexpr UINT64 limit=UINT64{1}<<40;
        return base && !(base&3) && base<limit && op.dwords && op.dwords<=(limit-base)/sizeof(UINT);
    };
    if(!valid(first) || (next.destination && !valid(next)))return S_FALSE;
    const auto base=reinterpret_cast<UINT_PTR>(first.destination);
    const auto b=reinterpret_cast<UINT_PTR>(next.destination);
    if(b && base+first.dwords*sizeof(UINT)!=b)return S_FALSE;
    const auto bytes=(first.dwords+(b ? next.dwords:0))*sizeof(UINT);
    drain_current_gpu_batch();
    std::lock_guard lock(memory_mutex);
    auto entry=watched_virtual.find(base&~UINT_PTR(4095));
    if(entry==watched_virtual.end() || !entry->second.first)return S_FALSE;
    const auto& windows=watched_physical.at(entry->second).windows;
    const auto found=std::find_if(windows.begin(),windows.end(),[](const auto* w){return w->pending_cpu && w->texture.context;});
    if(found==windows.end())return S_FALSE;
    auto& window=**found;
    const auto& resource=window.tracked_resource;
    if(!window.tracked || !window.watch_complete || window.first_mip || window.texture.streaming ||
       base!=reinterpret_cast<UINT_PTR>(resource.allocation)+resource.canonical_offset || bytes!=resource.size ||
       !resource_ddr_locked(resource) || !title_graphics_cpu_writable(first.destination,bytes))return S_FALSE;

    // Every guest page must remain inaccessible until both fills have reached the shared backing.
    // Even a disjoint neighbour on the same page takes the normal publication path.
    const auto idle=[](const GpuWindow& w) {
        return !w.active && !w.queued && !w.cpu && !w.preparing && !w.completing;
    };
    if(!idle(window) || window.watch_pages.empty())return S_FALSE;
    const auto* guard=window.queued_guard.get();
    if(guard && (!idle(*guard) || guard->resident || guard->pending_cpu || guard->queued_fence))return S_FALSE;
    for(const auto* page:window.watch_pages) {
        if(page->protection!=PAGE_NOACCESS)return S_FALSE;
        for(const auto* owner:page->windows)if(owner!=&window && owner!=guard)return S_FALSE;
    }
    if(window.segments.size()!=1)return S_FALSE;
    const auto& span=window.segments.front();
    if(!span.view || span.logical || (span.offset&3) || span.length!=bytes)return S_FALSE;
    const auto waited=wait_gpu_window(window,true,"clear");
    if(FAILED(waited))return waited;
    auto* out=reinterpret_cast<UINT*>(static_cast<BYTE*>(span.view.get())+span.offset);
    std::fill_n(out,first.dwords,first.pattern);
    if(b)std::fill_n(out+first.dwords,next.dwords,next.pattern);
    consumed=b ? 2:1;
    window.pending_cpu=false;window.resident=false;window.htile_neutral=false;window.invalidate_guard();
    return seal_tracked_window(window);
}

void* WINAPI allocate_title_gpu_input_storage(std::size_t bytes,UINT64 attributes) {
    return allocate_xmem_default(bytes,attributes,true);
}
HRESULT reserve_title_gpu_access(std::span<const TitleGpuQueuedAccess> access,std::shared_ptr<void> owner,
                                void(*notify)(void*),void* context,std::shared_ptr<void>& lease,TitleGpuQueuedFallback* fallback) {
    return reserve_title_gpu_access_impl(access,std::move(owner),notify,context,lease,fallback);
}
bool title_gpu_resource_ddr(const TitleGpuResource& resource) {std::lock_guard lock(memory_mutex);return resource_ddr_locked(resource);}
HRESULT realize_title_gpu_buffer(TitleGpuResource& buffer) {
    std::lock_guard lock(memory_mutex);auto* backing=gpu_backing(buffer);auto* window=gpu_window(buffer,backing);
    if(!window || window->texture.context)return E_INVALIDARG;
    if(buffer.resource)return S_OK;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    auto hr=backing->device.As(&device);if(FAILED(hr))return hr;
    hr=ensure_native_buffer(*window,device.Get(),buffer.size);if(FAILED(hr))return hr;
    buffer.resource=window->resource.Get();buffer.resource->AddRef();buffer.deferred_native=false;return S_OK;
}

static bool gpu_read_only(D3D12_RESOURCE_STATES state);
static HRESULT claim_gpu_window(TitleGpuResource& buffer, ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state,
                                bool texture, GpuBacking*& backing, GpuWindow*& window,ID3D12CommandQueue* ordered_queue=nullptr,std::span<const TitleTextureRange> access={},bool validate_only=false) {
    if (!list || list->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE) return E_INVALIDARG;
    if(buffer.deferred_native) {const auto hr=realize_title_gpu_buffer(buffer);if(FAILED(hr))return hr;}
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
    const auto TMPC0=MemoryTiming::enabled() ? std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    struct TMPClaim{std::chrono::steady_clock::time_point t0;std::array<double,5> d{};UINT at=0;std::chrono::steady_clock::time_point last;bool texture;SIZE_T size;
        void mark(UINT i){if(t0==std::chrono::steady_clock::time_point{})return;const auto now=std::chrono::steady_clock::now();d[at]+=std::chrono::duration<double,std::milli>(now-last).count();last=now;at=i;}
        ~TMPClaim(){mark(at);double total=0;for(auto v:d)total+=v;
        static std::atomic<UINT> n{0};if(texture && total>=5 && n.fetch_add(1)<40)std::fprintf(stderr,"xone-era: TMPCLAIM start=%.1f wait=%.1f engaged=%.1f physical=%.1f tail=%.1f size=%zu\n",d[0],d[1],d[2],d[3],d[4],size);}} TMPCL{TMPC0,{},0,TMPC0,texture,buffer.size};
    if(window->queued_fence && (!ordered_queue || window->ordered_queue.Get()!=ordered_queue || (texture && !window->tracked))) {
        TMPCL.mark(1);
        const auto retired=wait_gpu_window(*window,true,texture ? "texture-ingress":"buffer-ingress");if(FAILED(retired))return retired;
    }
    TMPCL.mark(2);
    // XMemFree rejects new bindings; an already pinned resource retains ownership until its release.
    HRESULT hr=S_OK;
    if(window->list.Get()!=list) {
        Microsoft::WRL::ComPtr<IUnknown> device;
        hr=list->GetDevice(IID_PPV_ARGS(&device));
        if(FAILED(hr))return hr;
        if(device.Get()!=backing->device.Get())return DXGI_ERROR_INVALID_CALL;
    } // A retained list was validated on claim; its owning device cannot change on Reset.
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
    TMPCL.mark(2);
    if(resume) {
        if(validate_only)return S_OK;
        window->state=state;window->copied_back=false;window->subresource_states.clear();
        return S_FALSE;
    }
    TMPCL.mark(3);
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
    if(window->physical_pages.any())for (UINT page = 0; page < window->physical_pages.size(); ++page)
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
    TMPCL.mark(4);
    if(window->physical_pages.any())for (UINT page = 0; page < window->physical_pages.size(); ++page)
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

void drain_title_gpu_batch() {drain_current_gpu_batch();drain_title_gpu_allocation_callbacks();}
HRESULT set_title_gpu_batch_request(TitleGpuResource& resource,std::atomic<bool>* request,void(*notify)(void*),void* context) {
    if(!request)return E_POINTER;
    std::lock_guard lock(memory_mutex);auto* window=gpu_window(resource,gpu_backing(resource));
    if(!window || window->active!=&resource)return E_INVALIDARG;
    if(window->texture.context ? (!window->tracked && !window->read_only) : (!window->tracked && (!window->read_only || !window->upload_snapshot)))return DXGI_ERROR_UNSUPPORTED;
    window->batch_request=request;window->batch_notify=notify;window->batch_notify_context=context;return S_OK;
}
static HRESULT map_title_gpu_resource_impl(TitleGpuResource& buffer,void** address,bool wait,bool write,bool drain_batch);
HRESULT copy_title_gpu_batch_input(TitleGpuResource& resource,std::size_t offset,std::size_t bytes,void* destination,TitleGpuBufferToken* snapshot) {
    if(snapshot)*snapshot={};
    if(!destination)return E_POINTER;
    if(offset>resource.size || bytes>resource.size-offset)return E_INVALIDARG;
    {
        std::lock_guard lock(memory_mutex);auto* backing=gpu_backing(resource);auto* window=gpu_window(resource,backing);
        if(!window)return E_INVALIDARG;
        if(window->texture.context || window->cpu)return S_FALSE;
        const bool physical_alias=resource.composite && !resource_ddr_locked(resource);
        if(physical_alias) {
            std::bitset<512> pages;
            const auto located=physical_pages(resource,pages,false);if(FAILED(located))return located;
        }
        const auto copy=[&] {
            // A separate tracker preserves any dirty native-upload pages while rearming the snapshot.
            if(snapshot && !physical_alias && resource.composite) {
                auto& tracker=window->snapshot_dirty;
                const bool clean=tracker && tracker->armed && tracker->fault_seq.load(std::memory_order_acquire)==tracker->clean_seq;
                if(clean || arm_dirty_pages(tracker,reinterpret_cast<std::uintptr_t>(resource.allocation)+resource.canonical_offset,resource.size)) {
                    // A fault after protection was armed must invalidate this copy, even if it raced token creation.
                    tracker->snapshot_only=true;
                    snapshot->owner=tracker;snapshot->fault_seq=&tracker->fault_seq;
                    snapshot->clean_seq=tracker->clean_seq;snapshot->can_stay_open=true;
                }
            }
            std::memcpy(destination,static_cast<const BYTE*>(resource.allocation)+resource.canonical_offset+offset,bytes);
            return S_OK;
        };
        if(window->active) {
            if(window->active!=&resource || window->active_thread!=GetCurrentThreadId() ||
                !window->batch_request || !window->read_only || !window->upload_snapshot)return S_FALSE;
            // An immutable upload cannot author canonical bytes; a window copies current input.
            return copy();
        }
        // Constant windows are small slices of large ring buffers: synchronize only the copied range
        // (the map path below covers the whole buffer). ESRAM aliases keep the full ownership path.
        // A composite parent has the DDR sentinel even when some commitments alias ESRAM.
        if(!physical_alias) {
            if(!window->read_only || !window->upload_snapshot) {
                const auto retired=wait_gpu_window(*window,false);
                if(retired==E_PENDING)return S_FALSE;
                if(FAILED(retired))return retired;
            }
            // Only an overlapping CPU owner or GPU writer can change the copied bytes; GPU readers cannot.
            for(const auto& [range,alias]:backing->engaged_windows()) {
                if(resource.canonical_offset+offset>=range.first+range.second || range.first>=resource.canonical_offset+offset+bytes)continue;
                if(alias->active && !alias->read_only) {alias->request_batch(6);return S_FALSE;}
                if(alias->cpu)return S_FALSE;
            }
            auto* source=static_cast<const BYTE*>(resource.allocation)+resource.canonical_offset+offset;
            if(!watched_virtual.empty()) {
                const auto start=reinterpret_cast<std::uintptr_t>(source);
                if(bytes>UINTPTR_MAX-start)return E_INVALIDARG;
                bool overlaps_watch=false;
                for(auto current=watched_virtual.lower_bound(start&~std::uintptr_t(4095));current!=watched_virtual.end() && current->first<start+bytes;++current)
                    if(current->second.first){overlaps_watch=true;break;}
                if(overlaps_watch) {
                    const auto synchronized=cpu_memory_access(source,bytes,false,false,false,false);
                    if(synchronized==E_PENDING)return S_FALSE;
                    if(FAILED(synchronized))return synchronized;
                }
            }
            return copy();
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
    const auto ranged=texture_mip_ranges(window->texture,resource.size,first_mip,access);if(FAILED(ranged))return ranged;
    GpuBacking* backing=nullptr;
    return claim_gpu_window(resource,list,state,window->texture.context!=nullptr,backing,window,queue,access,true);
}
static bool can_keep_spare_upload(const GpuWindow& window,UINT64 bytes) {
    if(window.spare_uploads.size()>=64 || bytes>(8u<<20))return false;
    for(const auto& spare:window.spare_uploads) {
        const auto retained=spare.resource->GetDesc().Width;
        if(retained>(8u<<20)-bytes)return false;
        bytes+=retained;
    }
    return true;
}
static HRESULT take_spare_upload(GpuWindow& window,ID3D12Device* device,UINT64 bytes,Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
    for(auto spare=window.spare_uploads.begin();spare!=window.spare_uploads.end();++spare) {
        if(spare->resource->GetDesc().Width!=bytes)continue;
        const auto done=spare->fence->GetCompletedValue();
        if(done==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        if(done>=spare->value){out=std::move(spare->resource);window.spare_uploads.erase(spare);return S_OK;}
    }
    out=upload_pool.take(bytes,device);return S_OK;
}
static HRESULT prepare_staged_buffer(GpuWindow& window,const void* canonical,SIZE_T bytes,bool snapshot=false,bool cache_input=true) {
    if(!bytes || bytes>(1ull<<30))return DXGI_ERROR_UNSUPPORTED;
    if(!canonical && (!window.tracked || window.segments.empty() || bytes!=window.tracked_resource.size))return E_INVALIDARG;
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
        hr=take_spare_upload(window,device.Get(),desc.Width,upload);if(FAILED(hr))return hr;
        if(!upload) {
            hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&upload));
            if(FAILED(hr))return hr;
        }
        // shortcut: spares are capped at 64 per buffer and 8 MiB in total; deeper queues allocate.
        if(window.upload && in_flight && can_keep_spare_upload(window,window.upload->GetDesc().Width))
            window.spare_uploads.push_back({std::move(window.upload),window.queued_fence,window.queued_value});
        window.upload=std::move(upload);
    }
    if(!snapshot && !window.gpu_ddr_copy && !window.readback) {
        heap.Type=D3D12_HEAP_TYPE_READBACK;
        hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&window.readback));
        if(FAILED(hr))return hr;
    }
    window.staging_bytes=bytes;
    window.input_proof.reset();
    const auto proof=canonical && cache_input && snapshot ? capture_input_proof(device.Get(),canonical,bytes):nullptr;
    if(proof) {window.input_proof=proof;canonical=proof->bytes.data();}
    void* mapped=nullptr;const D3D12_RANGE no_read{0,0};
    hr=window.upload->Map(0,&no_read,&mapped);if(FAILED(hr))return hr;
    if(canonical)std::memcpy(mapped,canonical,bytes);
    else mirror_copy(window,mapped,false);
    const D3D12_RANGE written{0,bytes};window.upload->Unmap(0,&written);
    window.upload_snapshot=snapshot;
    return S_OK;
}

static bool gpu_read_only(D3D12_RESOURCE_STATES state);
namespace {
// Protects whole pages of [start,start+size) region by region; Windows refuses one call across views.
static bool protect_pages(std::uintptr_t start,SIZE_T size,DWORD protection) {
    for(auto cursor=start;cursor<start+size;) {
        MEMORY_BASIC_INFORMATION region{};
        if(!VirtualQuery(reinterpret_cast<void*>(cursor),&region,sizeof region) || region.State!=MEM_COMMIT)return false;
        const auto limit=(std::min)(start+size,reinterpret_cast<std::uintptr_t>(region.BaseAddress)+region.RegionSize);
        DWORD previous=0;
        if(!VirtualProtect(reinterpret_cast<void*>(cursor),limit-cursor,protection,&previous))return false;
        cursor=limit;
    }
    return true;
}
static void bump_dirty_page(DirtyPageVersion& page) {
    ++page.value;
    for(auto* tracker:page.owners)tracker->fault_seq.fetch_add(1,std::memory_order_release);
}
LONG CALLBACK dirty_page_fault(EXCEPTION_POINTERS* exception) {
    const auto* record=exception->ExceptionRecord;
    if(record->ExceptionCode!=EXCEPTION_ACCESS_VIOLATION || record->NumberParameters<2 || record->ExceptionInformation[0]!=1)
        return EXCEPTION_CONTINUE_SEARCH;
    const DWORD last_error=GetLastError();
    MemoryTiming timing(14);
    const auto page=std::uintptr_t(record->ExceptionInformation[1])&~std::uintptr_t(4095);
    std::lock_guard lock(dirty_mutex);
    const auto found=dirty_page_versions.find(page);
    const bool tracked=found!=dirty_page_versions.end() && found->second.active;
    if(tracked)bump_dirty_page(found->second);
    DWORD previous=0;
    const bool writable=tracked && VirtualProtect(reinterpret_cast<void*>(page),4096,PAGE_READWRITE,&previous);
    SetLastError(last_error);
    return writable ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
void release_dirty_pages(std::uintptr_t start,SIZE_T size) {
    if(!size)return;
    std::lock_guard lock(dirty_mutex);
    for(auto at=dirty_page_versions.lower_bound(start&~std::uintptr_t(4095));at!=dirty_page_versions.end() && at->first<start+size;) {
        if(!at->second.active){++at;continue;}
        const auto first=at->first;auto end=first;
        do {bump_dirty_page(at->second);end+=4096;++at;}
        while(at!=dirty_page_versions.end() && at->first==end && end<start+size && at->second.active);
        if(!protect_pages(first,end-first,PAGE_READWRITE)) {
            std::fputs("xone-era: buffer page watch could not restore CPU write access\n",stderr);
            RaiseFailFastException(nullptr,nullptr,0);std::abort();
        }
    }
}
void disarm_dirty_pages(GpuWindow& window) {
    const auto disarm=[&](std::shared_ptr<DirtyPages>& tracker) {
        if(!tracker)return;
        // Restoring write access affects every buffer sharing the page, not just this owner.
        if(tracker->armed)release_dirty_pages(tracker->base,tracker->pages.size()*4096);
        std::lock_guard lock(dirty_mutex);
        for(SIZE_T i=0;i<tracker->pages.size();++i) {
            auto* page=tracker->pages[i];
            if(tracker->armed)--page->active;
            std::erase(page->owners,tracker.get());
            if(!--page->references)dirty_page_versions.erase(tracker->base+i*4096);
        }
        std::erase(dirty_trackers,tracker);tracker.reset();
    };
    disarm(window.snapshot_dirty);disarm(window.dirty);
}
HRESULT suspend_dirty_pages(std::uintptr_t start,SIZE_T size) {
    // Texture coherence must own these faults; an armed buffer cannot rely on seeing them too.
    for(;;) {
        std::shared_ptr<DirtyPages> pages;
        {
            std::lock_guard lock(dirty_mutex);
            const auto found=std::find_if(dirty_trackers.begin(),dirty_trackers.end(),[&](const auto& candidate) {
                return candidate->armed && candidate->base<start+size && start<candidate->base+candidate->pages.size()*4096;
            });
            if(found==dirty_trackers.end())return S_OK;
            pages=*found;
        }
        // Unprotecting the entire tracker also invalidates buffers sharing its other pages.
        release_dirty_pages(pages->base,pages->pages.size()*4096);
        std::lock_guard lock(dirty_mutex);
        if(!pages->armed)return E_FAIL;
        for(auto* page:pages->pages)--page->active;
        pages->armed=false;
    }
}
void mark_dirty_published(GpuWindow& window) {
    if(window.dirty)window.dirty->published=(window.read_only && window.upload_snapshot) || window.gpu_input_current;
}
// Arms page tracking before the snapshot copy, so a write racing the copy is uploaded next time.
static bool arm_dirty_pages(std::shared_ptr<DirtyPages>& tracker,std::uintptr_t start,SIZE_T size) try {
    static const PVOID handler=AddVectoredExceptionHandler(1,dirty_page_fault);
    if(!handler)return false;
    const auto base=start&~std::uintptr_t(4095),end=(start+size+4095)&~std::uintptr_t(4095);
    // Only invalidated idle textures may yield their guards to buffer tracking.
    for(auto watched=watched_virtual.lower_bound(base);watched!=watched_virtual.end() && watched->first<end;++watched) {
        if(!watched->second.first)continue;
        const auto owners=watched_physical.at(watched->second).windows;
        if(std::any_of(owners.begin(),owners.end(),[](const auto* image){return image->queued || image->resident || image->pending_cpu ||
            image->active || image->cpu || image->preparing || image->completing;}))return false;
        if(FAILED(reset_gpu_windows(owners)))return false;
    }
    std::lock_guard lock(dirty_mutex);
    // Do not replace guest/host guards or readonly permissions; readonly pages need an existing watch owner.
    for(auto cursor=base;cursor<end;) {
        MEMORY_BASIC_INFORMATION region{};
        if(!VirtualQuery(reinterpret_cast<void*>(cursor),&region,sizeof region) || region.State!=MEM_COMMIT ||
            (region.Protect!=PAGE_READWRITE && region.Protect!=PAGE_READONLY))return false;
        const auto limit=(std::min)(end,reinterpret_cast<std::uintptr_t>(region.BaseAddress)+region.RegionSize);
        if(limit<=cursor)return false;
        if(region.Protect==PAGE_READONLY)for(auto page=cursor;page<limit;page+=4096) {
            const auto owner=dirty_page_versions.find(page);
            if(owner==dirty_page_versions.end() || !owner->second.active)return false;
        }
        cursor=limit;
    }
    if(!tracker) {
        auto pages=std::make_shared<DirtyPages>();pages->base=base;
        pages->pages.reserve((end-base)/4096);pages->observed.resize((end-base)/4096);
        try {
            for(auto page=base;page<end;page+=4096) {
                auto& version=dirty_page_versions[page];++version.references;
                version.owners.push_back(pages.get());
                pages->pages.push_back(&version);
            }
            dirty_trackers.push_back(pages);
        } catch(const std::bad_alloc&) {
            for(SIZE_T i=0;i<pages->pages.size();++i) {
                std::erase(pages->pages[i]->owners,pages.get());
                if(!--pages->pages[i]->references)dirty_page_versions.erase(base+i*4096);
            }
            throw;
        }
        tracker=std::move(pages);
    }
    auto& pages=*tracker;
    pages.published=false;
    for(SIZE_T i=0;i<pages.pages.size();++i)pages.observed[i]=pages.pages[i]->value;
    if(protect_pages(base,end-base,PAGE_READONLY)) {
        if(!pages.armed)for(auto* page:pages.pages)++page->active;
        pages.clean_seq=pages.fault_seq.load(std::memory_order_relaxed);
        pages.armed=true;return true;
    }
    for(auto* page:pages.pages)bump_dirty_page(*page);
    if(!protect_pages(base,end-base,PAGE_READWRITE)) {
        std::fputs("xone-era: buffer page watch protection recovery failed\n",stderr);
        RaiseFailFastException(nullptr,nullptr,0);std::abort();
    }
    if(pages.armed)for(auto* page:pages.pages)--page->active;
    pages.armed=false;return false;
} catch(const std::bad_alloc&) {return false;}
static void invalidate_constant_snapshots(const TitleGpuResource& resource) {
    const auto start=reinterpret_cast<std::uintptr_t>(resource.allocation)+resource.canonical_offset;
    std::lock_guard lock(dirty_mutex);
    // GPU aliases change the bytes without a CPU write fault on the snapshot's pages.
    for(auto at=dirty_page_versions.lower_bound(start&~std::uintptr_t(4095));at!=dirty_page_versions.end() && at->first<start+resource.size;++at)
        for(auto* owner:at->second.owners)if(owner->snapshot_only)owner->fault_seq.fetch_add(1,std::memory_order_release);
}
// Uploads only the dirty pages of an armed buffer whose native image is otherwise current.
// Returns S_FALSE if a thrashing dynamic buffer disarmed to back off from repeated write faults.
static HRESULT upload_dirty_pages(GpuWindow& window,TitleGpuResource& buffer,ID3D12GraphicsCommandList* list,D3D12_RESOURCE_STATES state,UINT64* uploaded_bytes) try {
    const UINT64 current_seq=window.dirty->fault_seq.load(std::memory_order_acquire);
    if(current_seq==window.dirty->clean_seq) {
        window.dirty->heavy_fault_streak=0;
        window.dirty_backoff_limit=1;
        gpu_transition(list,buffer.resource,D3D12_RESOURCE_STATE_COMMON,state);
        return S_OK;
    }
    const auto start=reinterpret_cast<std::uintptr_t>(buffer.allocation)+buffer.canonical_offset;
    std::vector<std::pair<SIZE_T,SIZE_T>> runs; // Buffer byte offset, length.
    std::vector<std::pair<SIZE_T,UINT64>> observed;
    SIZE_T total=0,dirty_page_count=0;
    UINT64 observed_seq=current_seq;
    bool thrashing=false;
    {
        std::lock_guard lock(dirty_mutex);
        auto& pages=*window.dirty;
        for(SIZE_T i=0;i<pages.pages.size();++i)
            if(pages.observed[i]!=pages.pages[i]->value)++dirty_page_count;
        if(dirty_page_count>=16 && dirty_page_count*2>=pages.pages.size() && buffer.size<=(8u<<20)) {
            if(++pages.heavy_fault_streak>=8)thrashing=true;
        } else if(!dirty_page_count) {
            pages.heavy_fault_streak=0;window.dirty_backoff_limit=1;
        } else pages.heavy_fault_streak=0;
        if(!thrashing) {
            for(SIZE_T i=0;i<pages.pages.size();) {
                if(pages.observed[i]==pages.pages[i]->value){++i;continue;}
                SIZE_T j=i;while(j<pages.pages.size() && pages.observed[j]!=pages.pages[j]->value)++j;
                const auto first=(std::max)(pages.base+i*4096,start),last=(std::min)(pages.base+j*4096,start+buffer.size);
                // Re-arm before copying: a racing write faults again and stays dirty.
                if(!protect_pages(pages.base+i*4096,(j-i)*4096,PAGE_READONLY)){
                    {const DWORD TMPERR=GetLastError();MEMORY_BASIC_INFORMATION TMPI{};VirtualQuery(reinterpret_cast<void*>(pages.base+i*4096),&TMPI,sizeof TMPI);
                    std::fprintf(stderr,"xone-era: TMPDIRTY protect failed err=%lu at=%p size=%zu state=0x%lX protect=0x%lX region=%p+%zu buffer=%p+%zu\n",TMPERR,reinterpret_cast<void*>(pages.base+i*4096),SIZE_T((j-i)*4096),TMPI.State,TMPI.Protect,TMPI.BaseAddress,TMPI.RegionSize,reinterpret_cast<void*>(start),buffer.size);}
                    for(auto* page:pages.pages)--page->active;pages.armed=false;
                    for(auto* page:pages.pages)bump_dirty_page(*page);
                    if(!protect_pages(pages.base,pages.pages.size()*4096,PAGE_READWRITE)) {
                        std::fputs("xone-era: dirty upload protection recovery failed\n",stderr);
                        RaiseFailFastException(nullptr,nullptr,0);std::abort();
                    }
                    return E_FAIL;}
                for(SIZE_T page=i;page<j;++page)observed.emplace_back(page,pages.pages[page]->value);
                if(first<last){runs.emplace_back(first-start,last-first);total+=last-first;}
                i=j;
            }
            observed_seq=pages.fault_seq.load(std::memory_order_relaxed);
            if(runs.empty())pages.clean_seq=observed_seq;
        }
    }
    if(thrashing) {
        disarm_dirty_pages(window);
        window.dirty_backoff=window.dirty_backoff_limit;
        window.dirty_backoff_limit=(std::min)(window.dirty_backoff_limit*2,256u);
        return S_FALSE;
    }
    gpu_transition(list,buffer.resource,D3D12_RESOURCE_STATE_COMMON,runs.empty() ? state : D3D12_RESOURCE_STATE_COPY_DEST);
    if(runs.empty())return S_OK;
    Microsoft::WRL::ComPtr<ID3D12Device> device;auto hr=buffer.resource->GetDevice(IID_PPV_ARGS(&device));if(FAILED(hr))return hr;
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_UPLOAD;
    auto desc=buffer.resource->GetDesc();desc.Flags=D3D12_RESOURCE_FLAG_NONE;desc.Width=(total+0xffff)&~UINT64(0xffff);
    Microsoft::WRL::ComPtr<ID3D12Resource> upload;
    hr=take_spare_upload(window,device.Get(),desc.Width,upload);if(FAILED(hr))return hr;
    if(!upload)hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&upload));
    if(FAILED(hr))return hr;
    void* mapped=nullptr;const D3D12_RANGE no_read{0,0};hr=upload->Map(0,&no_read,&mapped);if(FAILED(hr))return hr;
    SIZE_T at=0;
    for(const auto& [offset,length]:runs) {
        std::memcpy(static_cast<BYTE*>(mapped)+at,reinterpret_cast<const BYTE*>(start)+offset,length);
        list->CopyBufferRegion(buffer.resource,offset,upload.Get(),at,length);at+=length;
    }
    const D3D12_RANGE written{0,total};upload->Unmap(0,&written);
    gpu_transition(list,buffer.resource,D3D12_RESOURCE_STATE_COPY_DEST,state);
    window.recording_uploads.push_back(std::move(upload));
    {
        std::lock_guard lock(dirty_mutex);
        for(const auto& [page,version]:observed)window.dirty->observed[page]=version;
        window.dirty->clean_seq=observed_seq;
    }
    if(uploaded_bytes)*uploaded_bytes=total;
    return S_OK;
} catch(const std::bad_alloc&) {return E_OUTOFMEMORY;}
// Since the proof, the queued guard kept every page non-writable: user writes fault, host writes,
// publications, pending alias images and lost registrations bump guard_writes.
bool guarded_input_current(const GpuWindow& window,const BufferInputProof& proof) {
    const auto* guard=window.queued_guard.get();
    return guard && guard->tracked && guard->guard_writes && proof.guard_writes==guard->guard_writes->load(std::memory_order_relaxed);
}
// Called after the bytes were read: records the generation only while the guard's pages are sealed.
void prove_guarded_input(const GpuWindow& window,BufferInputProof& proof) {
    const auto* guard=window.queued_guard.get();
    proof.guard_writes=guard && guard->tracked && guard->watch_complete && guard->sealed && guard->guard_writes &&
        guard->sealed_access!=PAGE_READWRITE ? guard->guard_writes->load(std::memory_order_relaxed):UINT64_MAX;
}
} // namespace
// claim_gpu_window already rejected overlapping bytes and other lists. Only
// a partial first or last DDR page can be shared with a disjoint active range.
static bool shares_recording_page(const TitleGpuResource& buffer,ID3D12GraphicsCommandList* list) {
    constexpr std::uintptr_t mask=4095;
    const auto start=reinterpret_cast<std::uintptr_t>(buffer.allocation)+buffer.canonical_offset;
    const auto end=start+buffer.size;
    const auto blocked=[&](std::uintptr_t address) {
        const auto found=watched_virtual.find(address&~mask);
        if(found==watched_virtual.end() || !found->second.first)return false;
        const auto& page=watched_physical.at(found->second);
        return page.protection==PAGE_NOACCESS && std::any_of(page.windows.begin(),page.windows.end(),[&](const GpuWindow* owner) {
            return owner->active && owner->active_thread==GetCurrentThreadId() && owner->list.Get()==list;
        });
    };
    return ((start&mask) && blocked(start)) || ((end&mask) && blocked(end-1));
}
HRESULT begin_title_gpu_buffer(TitleGpuResource& buffer, ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state,bool read_only,ID3D12CommandQueue* ordered_queue,bool cache_input,UINT64* uploaded_bytes,TitleGpuBufferToken* open_token) {
    if(uploaded_bytes)*uploaded_bytes=0;
    if(open_token)*open_token={};
    if(read_only && !gpu_read_only(state))return E_INVALIDARG;
    const auto TMP0=TMPNS();
    std::lock_guard lock(memory_mutex);
    const auto TMP1=TMPNS();if(TMP1)TMPING[9]+=TMP1-TMP0;
    struct TMPEnd{UINT64 t;~TMPEnd(){if(t)TMPING[13]+=TMPNS()-t;}} TMPE{TMP1};
    GpuBacking* backing = nullptr; GpuWindow* window = nullptr;
    if(auto* pending=gpu_window(buffer,gpu_backing(buffer));pending && pending->active && pending->batch_request && (!read_only || !pending->read_only))return E_PENDING;
    if(ordered_queue && !read_only) {
        if(auto* previous=gpu_window(buffer,gpu_backing(buffer))) {const auto retired=wait_gpu_window(*previous);if(FAILED(retired))return retired;}
    }
    const HRESULT hr = claim_gpu_window(buffer, list, state, false, backing, window,ordered_queue);
    if(TMP1)TMPING[10]+=TMPNS()-TMP1;
    if (FAILED(hr)) return hr;
    const auto* guard=window->queued_guard.get();
    const bool registered=guard && guard->tracked && guard->watch_complete;
    const bool leased=registered && guard->queued;
    const auto sealed=[&] {return registered && guard->sealed && guard->sealed_access!=PAGE_READWRITE && guard->guard_writes;};
    // The claim fixes the physical page set until this window is released.
    const bool ddr_read=read_only && ordered_queue && (cache_input || open_token) &&
        window->physical_pages.none();
    const auto guarded_token=[&] {
        // The next draw may keep the native state only while the same protected DDR bytes are current.
        if(!open_token || !ddr_read || !leased || !sealed())return;
        open_token->owner=guard->guard_writes;
        open_token->fault_seq=guard->guard_writes.get();
        open_token->clean_seq=open_token->fault_seq->load(std::memory_order_relaxed);
        open_token->can_stay_open=true;
    };
    // A packed argument can fault on its own recorder when the neighboring
    // writer has sealed the whole page. Use the registry's canonical mirror
    // and byte-range alias rules without relaxing the guest page protection.
    if(!window->tracked && buffer.composite && window->physical_pages.none() && shares_recording_page(buffer,list)) {
        const auto tracked=initialize_gpu_tracking(buffer,*window,{},true);
        if(tracked!=S_OK) {
            release_physical(*window,&buffer,false);window->active=nullptr;window->list.Reset();
            return FAILED(tracked) ? tracked:E_PENDING;
        }
        window->staged_buffer=true;
    }
    if(window->tracked) {
        auto prepared=prepare_gpu_tracking(buffer,*window,{},false,{},ordered_queue,read_only);
        if(prepared==S_OK && !window->reuse) {
            try {
                window->gpu_ddr_copy=false;
                prepared=prepare_staged_buffer(*window,nullptr,buffer.size,read_only,false);
            } catch(const std::bad_alloc&) {prepared=E_OUTOFMEMORY;}
            if(SUCCEEDED(prepared)) {
                gpu_transition(list,buffer.resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyBufferRegion(buffer.resource,0,window->upload.Get(),0,buffer.size);
                gpu_transition(list,buffer.resource,D3D12_RESOURCE_STATE_COPY_DEST,state);
                if(uploaded_bytes)*uploaded_bytes=buffer.size;
            }
        } else if(prepared==S_OK)gpu_transition(list,buffer.resource,D3D12_RESOURCE_STATE_COMMON,state);
        if(prepared!=S_OK){release_physical(*window,&buffer,false);window->active=nullptr;window->list.Reset();return prepared;}
        window->read_only=read_only;guarded_token();return S_OK;
    }
    const auto fill_token=[&] {
        if(!open_token || !read_only || !ordered_queue)return;
        if(window->dirty && window->dirty->armed) {
            open_token->owner=window->dirty;
            open_token->fault_seq=&window->dirty->fault_seq;
            open_token->clean_seq=window->dirty->clean_seq;
            open_token->can_stay_open=true;
        } else if(!ddr_read && esram_resident(buffer)) {
            open_token->can_stay_open=true;
        } else guarded_token();
    };
    // DDR has one guest virtual address; physical ESRAM aliases retain the existing transport.
    const bool tracked_input=cache_input && buffer.composite && ddr_read;
    if(!read_only){invalidate_constant_snapshots(buffer);window->gpu_input_current=false;disarm_dirty_pages(*window);} // A GPU writer replaces the tracked image.
    if(tracked_input && window->dirty && window->dirty->armed &&
        ((window->read_only && window->upload_snapshot) || window->gpu_input_current) &&
        (window->dirty->published || hr==S_FALSE)) {
        const auto updated=upload_dirty_pages(*window,buffer,list,state,uploaded_bytes);
        if(updated==S_OK) {
            window->read_only=true;window->upload_snapshot=true;window->gpu_input_current=false;
            if(TMP1){++TMPING[7];TMPING[8]+=uploaded_bytes ? *uploaded_bytes:0;}
            if(uploaded_bytes && *uploaded_bytes)window->dirty->published=false;
            fill_token();
            return S_OK;
        }
        if(updated==E_OUTOFMEMORY){release_physical(*window,&buffer,false);window->active=nullptr;window->list.Reset();return updated;}
    }
    // A synchronous read between packets can still use the sealed generation. Arming
    // a second tracker here would detach that guard and lose the proof twice.
    bool try_arm=tracked_input && !leased && !sealed();
    if(try_arm && window->dirty_backoff) {
        if(hr!=S_FALSE)--window->dirty_backoff;
        try_arm=false;
    }
    const bool armed=try_arm && arm_dirty_pages(window->dirty,reinterpret_cast<std::uintptr_t>(buffer.allocation)+buffer.canonical_offset,buffer.size);
    if(armed)cache_input=false; // Pages replace the byte proof.
    const auto TMP2=TMPNS();
    const auto proof=window->input_proof.lock();
    struct TMPCmp{UINT64 t;~TMPCmp(){if(t)TMPING[11]+=TMPNS()-t;}};
    if(TMP2 && cache_input && ordered_queue && read_only)++TMPING[proof ? 0:1];
    if(cache_input && ordered_queue && read_only && window->read_only && window->upload_snapshot && proof &&
        (proof->published || hr==S_FALSE) && proof->bytes.size()==buffer.size &&
        // Reference 140570490: an ESRAM-resident buffer does not get CPU writes, so its published image stays current.
        (guarded_input_current(*window,*proof) || (!ddr_read && esram_resident(buffer)) || [&] {
            TMPCmp c{TMP2};if(TMP2)TMPING[2]+=buffer.size;
            const bool same=!std::memcmp(proof->bytes.data(),static_cast<BYTE*>(buffer.allocation)+buffer.canonical_offset,buffer.size);
            if(same)prove_guarded_input(*window,*proof);
            return same;
        }())) {
        if(TMP2)++TMPING[3];touch_input_proof(proof);gpu_transition(list,buffer.resource,D3D12_RESOURCE_STATE_COMMON,state);
        fill_token();
        return S_OK;
    }
    window->gpu_ddr_copy=false;window->gpu_input_current=false;
    if(window->staged_buffer && !read_only) {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        auto prepared=buffer.resource->GetDevice(IID_PPV_ARGS(&device));
        if(SUCCEEDED(prepared))prepared=prepare_ddr_buffer_transport(buffer,*window,device.Get());
        if(FAILED(prepared)){release_physical(*window,&buffer,false);window->active=nullptr;window->list.Reset();return prepared;}
    }
    window->input_proof.reset(); // Writers and abandoned recordings cannot validate an older native image.
    if(hr==S_FALSE && window->upload)window->recording_uploads.push_back(std::move(window->upload));
    window->read_only=read_only;
    const bool snapshot=ordered_queue && read_only;
    window->upload_snapshot=false;
    if (window->staged_buffer || snapshot) {
        const auto* canonical = static_cast<unsigned char*>(buffer.allocation) + buffer.canonical_offset;
        const auto TMP3=TMPNS();
        const HRESULT prepared = prepare_staged_buffer(*window, canonical, buffer.size,snapshot,cache_input);
        if(TMP3)TMPING[12]+=TMPNS()-TMP3;
        if (FAILED(prepared)) {
            release_physical(*window, &buffer, false); window->active = nullptr; window->list.Reset();
            return prepared;
        }
        if(const auto fresh=window->input_proof.lock())prove_guarded_input(*window,*fresh);
        gpu_transition(list, buffer.resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffer.resource, 0, window->upload.Get(), 0, buffer.size);
        if(TMP3){++TMPING[4];TMPING[5]+=buffer.size;}
        if(uploaded_bytes)*uploaded_bytes=buffer.size;
        gpu_transition(list, buffer.resource, D3D12_RESOURCE_STATE_COPY_DEST, state);
        fill_token();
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
    if (window->read_only || window->gpu_ddr_copy) {
        gpu_transition(list,buffer.resource,window->state,D3D12_RESOURCE_STATE_COMMON);
        window->copied_back=true;return S_OK;
    }
    if(MemoryTiming::enabled()) {
        // Keep the historical total. Only staged targets use a READBACK heap here.
        ++TMPING[32];TMPING[33]+=buffer.size;
        if(window->staged_buffer) {
            ++TMPING[56];TMPING[57]+=buffer.size;
            if(window->state&D3D12_RESOURCE_STATE_UNORDERED_ACCESS)TMPING[58]+=buffer.size;
            else if(window->state&D3D12_RESOURCE_STATE_COPY_DEST)TMPING[59]+=buffer.size;
            else TMPING[60]+=buffer.size;
        }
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
HRESULT record_texture_readback(GpuWindow* window,ID3D12GraphicsCommandList* list,D3D12_RESOURCE_STATES before,ID3D12QueryHeap* timestamps=nullptr,bool cpu_readback=true) {
    if(window->gpu_layout_active) {
        if(timestamps)list->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,1);
        gpu_transition(list,window->resource.Get(),before,D3D12_RESOURCE_STATE_COPY_SOURCE);
        window->layout_transfer->retile(list,window->resource.Get(),cpu_readback);
        gpu_transition(list,window->resource.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        if(timestamps)list->EndQuery(timestamps,D3D12_QUERY_TYPE_TIMESTAMP,2);
        return S_OK;
    }
    // Read-only images and GPU layout transfers do not need a second CPU staging allocation.
    if((!window->gpu_sample_layout_active) && !window->readback) {
        if(!cpu_readback || !window->staging_bytes)return E_UNEXPECTED;
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        auto hr=window->resource->GetDevice(IID_PPV_ARGS(&device));if(FAILED(hr))return hr;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=window->staging_bytes;
        desc.Height=1;desc.DepthOrArraySize=1;desc.MipLevels=1;
        desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
        hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,IID_PPV_ARGS(&window->readback));
        if(FAILED(hr))return hr;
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
    if(window->gpu_sample_layout_active)window->sample_layout_transfer->retile_samples(list,copy_source,cpu_readback);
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
    if(WaitForSingleObject(copy.completed.Get(),5000)!=WAIT_OBJECT_0){std::fprintf(stderr,"xone-era: TMPWAIT coherence completed=%llu value=%llu\n",copy.fence->GetCompletedValue(),copy.value);return HRESULT_FROM_WIN32(ERROR_TIMEOUT);}
    completed=copy.fence->GetCompletedValue();
    return completed==UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : completed>=copy.value ? S_OK : E_PENDING;
}
HRESULT create_coherence_copy(ID3D12Resource* resource,std::unique_ptr<CoherenceReadback>& output) {
    if(!resource)return E_INVALIDARG;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    auto hr=resource->GetDevice(IID_PPV_ARGS(&device));if(FAILED(hr))return hr;
    auto copy=std::make_unique<CoherenceReadback>();
    if(!copy->completed.IsValid())return HRESULT_FROM_WIN32(GetLastError());
    const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT,0,D3D12_COMMAND_QUEUE_FLAG_NONE,0};
    hr=device->CreateCommandQueue(&desc,IID_PPV_ARGS(&copy->queue));
    if(SUCCEEDED(hr))hr=device->CreateCommandAllocator(desc.Type,IID_PPV_ARGS(&copy->allocator));
    if(SUCCEEDED(hr))hr=device->CreateCommandList(0,desc.Type,copy->allocator.Get(),nullptr,IID_PPV_ARGS(&copy->list));
    if(SUCCEEDED(hr))hr=copy->list->Close();
    if(SUCCEEDED(hr))hr=device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&copy->fence));
    if(FAILED(hr))return hr;
    output=std::move(copy);
    return S_OK;
}
HRESULT ensure_coherence_copy(GpuBacking* backing,ID3D12Resource* resource) {
    if(!backing || !resource)return E_INVALIDARG;
    return backing->coherence ? S_OK:create_coherence_copy(resource,backing->coherence);
}
HRESULT ensure_coherence_copy(GpuWindow& window) {
    return ensure_coherence_copy(gpu_backing(window.tracked_resource),window.resource.Get());
}
HRESULT publish_ddr_buffer(TitleGpuResource& buffer,GpuWindow& window,GpuBacking* parent) {
    std::uintptr_t base=0;auto* commit=contiguous_ddr_commit(buffer,base);
    if(!commit || !commit->buffer || commit->initial_state!=D3D12_RESOURCE_STATE_COMMON)return E_INVALIDARG;
    auto* canonical=static_cast<BYTE*>(buffer.allocation)+buffer.canonical_offset;
    auto hr=cpu_memory_access(canonical,buffer.size,true,true,false,false);if(FAILED(hr))return hr;
    // Arm before the GPU publication: a racing CPU edit must invalidate the current native image.
    const bool tracked=arm_dirty_pages(window.dirty,reinterpret_cast<std::uintptr_t>(canonical),buffer.size);
    hr=ensure_coherence_copy(parent,buffer.resource);if(FAILED(hr))return hr;
    auto& copy=*parent->coherence;hr=wait_coherence_copy(copy);if(FAILED(hr))return hr;
    hr=copy.allocator->Reset();if(SUCCEEDED(hr))hr=copy.list->Reset(copy.allocator.Get(),nullptr);
    if(FAILED(hr))return hr;
    gpu_transition(copy.list.Get(),buffer.resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu_transition(copy.list.Get(),commit->buffer.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
    copy.list->CopyBufferRegion(commit->buffer.Get(),reinterpret_cast<std::uintptr_t>(canonical)-base,buffer.resource,0,buffer.size);
    gpu_transition(copy.list.Get(),buffer.resource,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
    gpu_transition(copy.list.Get(),commit->buffer.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
    hr=copy.list->Close();if(FAILED(hr))return hr;
    ID3D12CommandList* lists[]{copy.list.Get()};copy.queue->ExecuteCommandLists(1,lists);
    hr=copy.queue->Signal(copy.fence.Get(),++copy.value);if(FAILED(hr))return hr;
    hr=wait_coherence_copy(copy);
    if(SUCCEEDED(hr))window.gpu_input_current=tracked;
    if(SUCCEEDED(hr) && MemoryTiming::enabled()) {
        ++TMPING[41];TMPING[42]+=buffer.size;
        static std::atomic<UINT> observations{0};
        if(observations.fetch_add(1)<4)std::fprintf(stderr,"xone-era: timing gpu-buffer-publication bytes=%zu commit_bytes=%zu\n",buffer.size,commit->size);
    }
    return hr;
}
HRESULT import_gpu_alias(GpuWindow& window,ID3D12CommandQueue* queue) {
    // shortcut: exact physical windows and initialized readers; extend after measuring partial/first-use aliases.
    if(!queue || window.pending_cpu || !window.gpu_layout_active || !window.layout_transfer || window.segments.empty())return S_FALSE;
    GpuWindow* source=nullptr;
    for(auto* alias:coherent_aliases(window))if(alias->pending_cpu) {
        if(alias->active || alias->cpu || alias->preparing || alias->completing || alias->first_mip || !alias->superseded.empty() ||
            alias->tracked_resource.size!=window.tracked_resource.size || alias->watch_keys!=window.watch_keys || alias->segments.empty() ||
            alias->segments.front().offset%4096!=window.segments.front().offset%4096)return S_FALSE;
        if(!source || alias->pending_sequence>source->pending_sequence)source=alias;
    }
    if(!source)return S_FALSE;
    if(gpu_backing(source->tracked_resource)->device.Get()!=gpu_backing(window.tracked_resource)->device.Get())return S_FALSE;
    const auto* transport=source->gpu_layout_active ? source->layout_transfer.get() :
        source->gpu_sample_layout_active ? source->sample_layout_transfer.get() : nullptr;
    if(!transport || !window.layout_transfer->can_import_tiled(*transport))return S_FALSE;
    if(window.resident && window.imported_sequence==source->pending_sequence)return S_OK;
    auto hr=ensure_coherence_copy(window);if(FAILED(hr))return hr;
    auto& copy=*gpu_backing(window.tracked_resource)->coherence;
    hr=wait_coherence_copy(copy);if(FAILED(hr))return hr;
    for(auto* image:{source,&window})if(image->queued_fence) {
        hr=copy.queue->Wait(image->queued_fence.Get(),image->queued_value);if(FAILED(hr))return hr;
    }
    hr=copy.allocator->Reset();if(SUCCEEDED(hr))hr=copy.list->Reset(copy.allocator.Get(),nullptr);
    if(SUCCEEDED(hr))hr=record_texture_readback(source,copy.list.Get(),D3D12_RESOURCE_STATE_COMMON,nullptr,false);
    if(FAILED(hr))return hr;
    gpu_transition(copy.list.Get(),window.resource.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
    window.layout_transfer->import_tiled(copy.list.Get(),*transport,window.resource.Get());
    gpu_transition(copy.list.Get(),window.resource.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
    hr=copy.list->Close();if(FAILED(hr))return hr;
    ID3D12CommandList* lists[]{copy.list.Get()};copy.queue->ExecuteCommandLists(1,lists);
    hr=copy.queue->Signal(copy.fence.Get(),++copy.value);if(FAILED(hr))return hr;
    // Both images retain the transport fence, including when their last logical owner is released.
    for(auto* image:{source,&window}) {
        image->queued_fence=copy.fence;image->queued_value=copy.value;image->ordered_queue=copy.queue;
        image->queued_ns=trace_gpu_dependencies() ? dependency_ns():0;
    }
    hr=queue->Wait(copy.fence.Get(),copy.value);if(FAILED(hr))return hr;
    window.imported_sequence=source->pending_sequence;
    static const bool timing=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}();
    static std::atomic<UINT> observations{0};
    if(timing && observations.fetch_add(1)<24)std::fprintf(stderr,"xone-era: timing gpu-alias bytes=%zu from_format=%u samples=%u to_format=%u\n",
        window.tracked_resource.size,source->texture.resource_desc.Format,source->texture.resource_desc.SampleDesc.Count,window.texture.resource_desc.Format);
    return S_OK;
}
HRESULT capture_gpu_image(GpuWindow& window) {
    auto* backing=gpu_backing(window.tracked_resource);if(!backing)return E_INVALIDARG;
    auto found=coherence_copy_pool.find(backing->device.Get());
    if(found==coherence_copy_pool.end() && coherence_copy_pool.size()<8) {
        std::unique_ptr<CoherenceReadback> created;
        const auto hr=create_coherence_copy(window.resource.Get(),created);if(FAILED(hr))return hr;
        found=coherence_copy_pool.emplace(backing->device.Get(),std::move(created)).first;
    }
    CoherenceReadback* commands=nullptr;
    if(found!=coherence_copy_pool.end()) {
        const auto done=found->second->fence->GetCompletedValue();
        if(done==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        if(done>=found->second->value)commands=found->second.get();
    }
    // A timed-out capture or a full cache keeps the existing private path, without queuing behind unrelated work.
    if(!commands) {const auto hr=ensure_coherence_copy(window);if(FAILED(hr))return hr;commands=backing->coherence.get();}
    auto& copy=*commands;
    HRESULT hr=S_OK;
    hr=wait_coherence_copy(copy);if(FAILED(hr))return hr;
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
    if(SUCCEEDED(hr))hr=record_texture_readback(&window,copy.list.Get(),D3D12_RESOURCE_STATE_COMMON,timestamps,true);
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
    UINT detail=UINT_MAX;
    if(MemoryTiming::enabled())detail=!std::strcmp(reason,"cpu-read") ? 24:!std::strcmp(reason,"cpu-write") ? 26:
        !std::strcmp(reason,"alias") ? 28:!std::strcmp(reason,"clear-state") ? 30:22;
    MemoryTiming operation_timing(18,detail);
    const auto retired=wait_gpu_window(window,true,reason);if(FAILED(retired))return retired;
    if(!window.pending_cpu)return S_OK;
    MemoryTiming publication_time(window.texture.context ? 52:54);
    if(window.completing)return E_PENDING;
    if(!window.texture.context) {
        if(!window.readback)return E_UNEXPECTED;
        window.completing=true;
        void* mapped=nullptr;const D3D12_RANGE read{0,window.tracked_resource.size};
        auto hr=window.readback->Map(0,&read,&mapped);
        if(SUCCEEDED(hr)) {
            publish_mirror(window,mapped);
            const D3D12_RANGE no_write{0,0};window.readback->Unmap(0,&no_write);
            if(trace_gpu_dependencies()) {
                static std::atomic<UINT> reports{};
                if(dependency_report(reports,"mirror"))std::fprintf(stderr,
                    "xone-era: dependency mirror reason=%s sequence=%llu resource=%p allocation=%p offset=%zu bytes=%zu published_ns=%llu\n",
                    reason,window.pending_sequence,window.resource.Get(),window.tracked_resource.allocation,
                    SIZE_T(window.tracked_resource.canonical_offset),SIZE_T(window.tracked_resource.size),dependency_ns());
            }
            supersede_older_esram_images(window);window.pending_cpu=false;
            hr=seal_tracked_window(window);
        }
        window.completing=false;memory_changed.notify_all();return hr;
    }
    static const bool timing=[] {wchar_t value[2]{};return GetEnvironmentVariableW(L"XONE_ERA_TIMING",value,2)==1 && value[0]==L'1';}();
    static std::atomic<UINT> observations{0};
    const auto& observed=window.texture.resource_desc;
    const bool measure=timing;
    const auto started=measure ? std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
    auto captured=started,mirrored=started;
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
        if(ms(finished-started)>=50 && observations.fetch_add(1)<64)
            std::fprintf(stderr,"xone-era: timing coherence-copy reason=%s width=%llu height=%u samples=%u format=%u capture=%.3f mirror=%.3f publish=%.3f total=%.3f ms gpu=%u hr=0x%08lX\n",
                reason,observed.Width,observed.Height,observed.SampleDesc.Count,observed.Format,
                ms(captured-started),ms(mirrored-captured),ms(finished-mirrored),ms(finished-started),UINT(gpu_layout),hr);
    }
    window.completing=false;memory_changed.notify_all();return hr;
}
}
static HRESULT prepare_texture_upload(GpuWindow& window, void* canonical,const TitleGpuClearState& clear,bool discard_contents,
                                     const D3D12_SUBRESOURCE_DATA* input,bool gpu_allowed,UINT first_mip) {
    try {
        if (!window.staging_bytes) {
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
            UINT64 staging_bytes=0;
            device->GetCopyableFootprints(&desc, 0, count, 0, window.footprints.data(), window.rows.data(), nullptr, &staging_bytes);
            for (UINT i = 0; i < count; ++i)
                staging_bytes = (std::max)(staging_bytes,
                    window.footprints[i].Offset + UINT64(window.footprints[i].Footprint.RowPitch) * window.rows[i] * window.footprints[i].Footprint.Depth);
            if (!staging_bytes || staging_bytes > (1ull << 30)) return DXGI_ERROR_UNSUPPORTED;
            window.staging_bytes=staging_bytes;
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
        auto prepare_layout=[&](TextureLayoutTransfer& transfer) {
            if(canonical)return transfer.prepare(canonical,discard_contents);
            // An independent image sharing ESRAM can publish from a fault on
            // its DDR tail. Serialize mirror reads with that publication.
            std::lock_guard guard(memory_mutex);
            return transfer.prepare(nullptr,discard_contents,window.segments);
        };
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
                const auto result=prepare_layout(*window.sample_layout_transfer);if(FAILED(result))return result;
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
                const HRESULT hr=prepare_layout(*window.layout_transfer);if(FAILED(hr))return hr;
                window.gpu_layout_active=true;return S_OK;
            }
        }
        if(discard_contents) return S_OK; // Readback/sample staging is still required after a full clear.
        // Native residency needs no permanent upload copy; allocate staging only for a CPU transfer.
        if(!window.upload) {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            auto hr=window.resource->GetDevice(IID_PPV_ARGS(&device));if(FAILED(hr))return hr;
            {
                std::lock_guard lock(memory_mutex);
                hr=take_spare_upload(window,device.Get(),window.staging_bytes,window.upload);
            }
            if(FAILED(hr))return hr;
            if(!window.upload) {
                D3D12_RESOURCE_DESC staging{};
                staging.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;staging.Width=window.staging_bytes;
                staging.Height=1;staging.DepthOrArraySize=1;staging.MipLevels=1;
                staging.SampleDesc.Count=1;staging.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_UPLOAD;
                hr=device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&staging,
                    D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&window.upload));
                if(FAILED(hr))return hr;
            }
        }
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
    const auto TMPT=[]{return std::chrono::steady_clock::now();};
    std::array<std::chrono::steady_clock::time_point,8> TMPS{};TMPS.fill(TMPT());
    UINT TMPFLAGS=0;
    struct TMPLog {std::array<std::chrono::steady_clock::time_point,8>& s;bool discard;const TitleGpuResource& t;UINT& flags;~TMPLog(){
        const auto end=std::chrono::steady_clock::now();const auto ms=[&](auto a,auto b){return std::chrono::duration<double,std::milli>(b-a).count();};
        if(MemoryTiming::enabled()) {
            ++TMPING[40];
            for(UINT i=0;i<6;++i)if(s[i+1]>=s[i])TMPING[34+i]+=UINT64((s[i+1]-s[i]).count());
        }
        static std::atomic<UINT> count{0};
        if(ms(s[0],end)>=8 && count.fetch_add(1)<80)std::fprintf(stderr,"xone-era: TMPTEX discard=%u flags=0x%X lock=%.1f claim=%.1f track=%.1f wait=%.1f mirror=%.1f upload=%.1f tail=%.1f size=%zu\n",
            UINT(discard),flags,ms(s[0],s[1]),ms(s[1],s[2]),ms(s[2],s[3]),ms(s[3],s[4]),ms(s[4],s[5]),ms(s[5],s[6]),ms(s[6],end),SIZE_T(t.size));}} TMPLOG{TMPS,discard_contents,texture,TMPFLAGS};
    std::unique_lock lock(memory_mutex);
    TMPS[1]=TMPT();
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
    const auto ranged=texture_mip_ranges(existing->texture,texture.size,first_mip,access);if(FAILED(ranged))return ranged;
    GpuBacking* backing = nullptr; GpuWindow* window = nullptr;
    HRESULT hr = claim_gpu_window(texture, list, state, true, backing, window,ordered_queue,access);
    TMPS[2]=TMPT();
    if (FAILED(hr)) {std::fprintf(stderr,"xone-era: texture ingress claim failed 0x%08lX\n",hr);return hr;}
    if(!read_only)invalidate_constant_snapshots(texture);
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
    TMPFLAGS|=(window->tracked?1u:0u)|(window->resident?2u:0u)|(window->upload?4u:0u)|(read_only?8u:0u);
    window->preparing = true;
    auto* canonical = static_cast<unsigned char*>(texture.allocation) + texture.canonical_offset;
    auto clear=texture.clear;
    clear.bypass_htile=(window->texture.resource_desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
        read_only && !(state&D3D12_RESOURCE_STATE_DEPTH_READ);
    hr=prepare_gpu_tracking(texture,*window,clear,discard_contents && !input,access,ordered_queue,read_only);
    TMPS[3]=TMPT();
    if(FAILED(hr)){release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();window->preparing=false;memory_changed.notify_all();return hr;}
    if(window->tracked && input) {
        hr=flush_gpu_window(*window);
        if(FAILED(hr)){release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();window->preparing=false;memory_changed.notify_all();return hr;}
    }
    // Reference 14055c940/1401bdea0: a full native clear does not re-upload an unchanged resident image.
    if(window->tracked && !input && (discard_contents ? window->resident && window->staging_bytes : window->reuse)) {
        window->preparing=false;
        gpu_transition(list,texture.resource,D3D12_RESOURCE_STATE_COMMON,state);
        return S_OK;
    }
    TMPFLAGS|=(window->tracked?0x10u:0u)|(window->resident?0x20u:0u)|(window->reuse?0x40u:0u)|(window->pending_cpu?0x80u:0u);
    window->htile_neutral=false; // The upload below decodes canonical bytes with this interval's HTILE mode.
    if(discard_contents) {
        // Only the staging refresh below must wait before overwriting an earlier submission's upload.
        hr=wait_gpu_window(*window);
        if(FAILED(hr)){release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();window->preparing=false;memory_changed.notify_all();return hr;}
    }
    TMPS[4]=TMPT();
    std::vector<unsigned char> incoming;
    if(window->tracked && discard_contents && !input) {
        // A full write only needs layout padding. The preparation gate keeps
        // the physical mirrors pinned until the transfer has read those gaps.
        canonical=nullptr;
    } else if(window->tracked) try {
        incoming.resize(texture.size);mirror_copy(*window,incoming.data(),false);canonical=incoming.data();
    } catch(const std::bad_alloc&) {
        release_physical(*window,&texture,false);window->active=nullptr;window->list.Reset();window->preparing=false;memory_changed.notify_all();return E_OUTOFMEMORY;
    }
    // The ownership gate keeps this range alive and exclusive while CPU layout
    // conversion runs; original helpers may call allocation hooks themselves.
    TMPS[5]=TMPT();
    lock.unlock();
    hr = prepare_texture_upload(*window, canonical,clear,discard_contents,input,list->GetType()==D3D12_COMMAND_LIST_TYPE_DIRECT,first_mip);
    lock.lock();
    TMPS[6]=TMPT();
    window->preparing = false;
    if (FAILED(hr)) { std::fprintf(stderr,"xone-era: texture ingress layout failed 0x%08lX format=%u %llux%u samples=%u discard=%u input=%u\n",hr,UINT(window->texture.resource_desc.Format),UINT64(window->texture.resource_desc.Width),window->texture.resource_desc.Height,window->texture.resource_desc.SampleDesc.Count,UINT(discard_contents),UINT(input!=nullptr));release_physical(*window, &texture, false); window->active = nullptr; window->list.Reset(); return hr; }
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
        if(window->texture.context ? (!window->tracked && !window->read_only) : (!window->tracked && (!window->read_only || !window->upload_snapshot)))return S_FALSE;
    }
    auto retained=std::make_shared<QueuedGpuResources>();
    retained->pins.reserve(resources.size());retained->uploads.reserve(resources.size());
    for(auto* resource:resources) {
        auto* backing=gpu_backing(*resource);auto* window=gpu_window(*resource,backing);
        retained->pins.push_back(*resource);++window->owners;++backing->gpu_pins;resource->resource->AddRef();
        if(window->upload)retained->uploads.push_back(window->upload);
        if(!window->texture.context) {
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
    const auto queued_ns=trace_gpu_dependencies() ? dependency_ns():0;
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
        window->queued_ns=queued_ns;
        if(window->texture.context || (window->read_only && window->upload_snapshot)) {
            // The submission lease owns transfer copies until completion; idle residency owns only the native image.
            const auto recycle=[&](Microsoft::WRL::ComPtr<ID3D12Resource>& upload) {
                if(!upload)return;
                const auto bytes=upload->GetDesc().Width;
                upload_pool.keep(bytes,GpuWindow::SpareUpload{std::move(upload),fence,value});
            };
            recycle(window->upload);
            for(auto& upload:window->recording_uploads)recycle(upload);
        } else for(auto& upload:window->recording_uploads)if(can_keep_spare_upload(*window,upload->GetDesc().Width))
            window->spare_uploads.push_back({std::move(upload),fence,value});
        window->recording_uploads.clear();window->batch_request=nullptr;
        if(auto proof=window->input_proof.lock())proof->published=window->read_only && window->upload_snapshot;
        mark_dirty_published(*window);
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
        mark_dirty_published(*window);
        release_physical(*window,&buffer,false);window->active=nullptr;window->list.Reset();window->copied_back=false;window->active_thread=0;
        const auto sealed=seal_tracked_window(*window);if(FAILED(sealed))return sealed;
        memory_changed.notify_all();return S_OK;
    }
    if(window->gpu_ddr_copy && !window->read_only) {
        window->completing=true;
        const auto published=publish_ddr_buffer(buffer,*window,backing);
        window->completing=false;
        if(FAILED(published))return published;
    } else if((window->gpu_layout_active || window->gpu_sample_layout_active || window->staged_buffer) && !window->read_only) {
        // The GPU snapshot covers the full canonical range, including padding.
        // Map may fail before publication; no fallible conversion follows it.
        window->completing=true;auto* readback=window->gpu_layout_active ? window->layout_transfer->readback() :
            window->gpu_sample_layout_active ? window->sample_layout_transfer->readback() : window->readback.Get();
        const D3D12_RANGE read{0,buffer.size};void* mapped=nullptr;
        lock.unlock();const HRESULT mapped_result=readback->Map(0,&read,&mapped);lock.lock();
        if(FAILED(mapped_result)){window->completing=false;return mapped_result;}
        std::memcpy(static_cast<unsigned char*>(buffer.allocation)+buffer.canonical_offset,mapped,buffer.size);
        const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);window->completing=false;
    // Read-only use retains ownership/fence retirement without redundant writeback.
    } else if (window->texture.context && !window->read_only) {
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
                if (window->sample_array) {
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
        mark_dirty_published(*window);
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
    int TMPR=0;std::uintptr_t TMPPAGE=0;
    for(;;) {
        const auto attempt=[&]() -> HRESULT {
            auto* backing = gpu_backing(buffer);
            auto* window = gpu_window(buffer, backing);
            if (!window) return E_INVALIDARG;
            const bool current_texture_read=!write && window->tracked && window->read_only && !window->pending_cpu && !window->completing;
            if(!current_texture_read && (window->texture.context || !window->read_only || !window->upload_snapshot)) {
                const auto retired=wait_gpu_window(*window,wait,write ? "map-write":"map-read");if(FAILED(retired))return retired;
            }
            const auto synchronized=cpu_memory_access(static_cast<unsigned char*>(buffer.allocation)+buffer.canonical_offset,buffer.size,write,wait,drain_batch,false);
            TMPR=1;if(FAILED(synchronized))return synchronized;
            for (const auto& [range, engaged_alias] : backing->engaged_windows()) {
                const auto& alias=*engaged_alias;
                // A window copies back only its own range, so disjoint GPU intervals do not gate this mapping.
                const bool overlap=buffer.canonical_offset < range.first + range.second && range.first < buffer.canonical_offset + buffer.size;
                if (alias.active && overlap) {TMPR=2;alias.request_batch(7);return E_PENDING;}
                if (alias.cpu && overlap) return HRESULT_FROM_WIN32(ERROR_BUSY);
            }
            HRESULT hr = physical_pages(buffer, window->physical_pages, false);
            if (FAILED(hr)) return hr;
            for (UINT page = 0; page < window->physical_pages.size(); ++page) if (window->physical_pages[page]) {
                if (esram.pages[page].gpu) {TMPR=3;TMPPAGE=page;return E_PENDING;}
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
        if(memory_changed.wait_until(lock,deadline)==std::cv_status::timeout) {
            std::fprintf(stderr,"xone-era: TMPMAP reason=%d page=%zu size=%zu esram=%u\n",TMPR,SIZE_T(TMPPAGE),SIZE_T(buffer.size),UINT(backing->esram_page));
            {const auto start=reinterpret_cast<std::uintptr_t>(buffer.allocation)+buffer.canonical_offset;
            for(auto page=watched_virtual.lower_bound(start&~std::uintptr_t(4095));page!=watched_virtual.end() && page->first<start+buffer.size;++page)
                if(page->second.first)for(auto* w:watched_physical.at(page->second).windows)
                    std::fprintf(stderr,"xone-era: TMPMAP page window active=%u read_only=%u preparing=%u completing=%u thread=%lu self=%lu texture=%u bytes=%zu tracked=%u batch=%u\n",
                        UINT(w->active!=nullptr),UINT(w->read_only),UINT(w->preparing),UINT(w->completing),w->active_thread,GetCurrentThreadId(),UINT(w->texture.context!=nullptr),SIZE_T(w->texture.bytes),UINT(w->tracked),UINT(w->batch_request!=nullptr));}
            for(const auto& [range,alias]:backing->engaged_windows())std::fprintf(stderr,"xone-era: TMPMAP timeout size=%zu at=%zu+%zu active=%u thread=%lu self=%lu batch=%u cpu=%u read_only=%u tracked=%u fence=%llu/%llu\n",
                SIZE_T(buffer.size),SIZE_T(range.first),SIZE_T(range.second),UINT(alias->active!=nullptr),alias->active_thread,GetCurrentThreadId(),UINT(alias->batch_request!=nullptr),UINT(alias->cpu!=nullptr),UINT(alias->read_only),UINT(alias->tracked),
                alias->queued_fence?alias->queued_fence->GetCompletedValue():0ull,alias->queued_value);
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
    }
}

HRESULT map_title_gpu_resource(TitleGpuResource& buffer,void** address,bool wait,bool write) {
    return map_title_gpu_resource_impl(buffer,address,wait,write,true);
}

HRESULT title_gpu_resources_overlap(const TitleGpuResource& first,const TitleGpuResource& second,bool& overlap,bool shared_pages) {
    overlap=false;
    std::lock_guard lock(memory_mutex);
    auto* a=gpu_backing(first);auto* b=gpu_backing(second);
    if(!gpu_window(first,a) || !gpu_window(second,b))return E_INVALIDARG;
    const auto first_start=shared_pages ? first.canonical_offset&~SIZE_T(4095):first.canonical_offset;
    const auto second_start=shared_pages ? second.canonical_offset&~SIZE_T(4095):second.canonical_offset;
    const auto first_end=shared_pages ? (first.canonical_offset+first.size+4095)&~SIZE_T(4095):first.canonical_offset+first.size;
    const auto second_end=shared_pages ? (second.canonical_offset+second.size+4095)&~SIZE_T(4095):second.canonical_offset+second.size;
    if(a==b && first_start<second_end && second_start<first_end) {
        overlap=true;return S_OK;
    }
    std::bitset<512> left{},right{};
    auto hr=physical_pages(first,left,false);if(SUCCEEDED(hr))hr=physical_pages(second,right,false);
    if(FAILED(hr))return hr;
    overlap=(left&right).any();
    return S_OK;
}
HRESULT check_title_gpu_snapshot(const TitleGpuResource& input,std::span<const TitleGpuQueuedAccess> access,bool shared_pages) {
    std::lock_guard lock(memory_mutex);
    if(!gpu_window(input,gpu_backing(input)))return E_INVALIDARG;
    // DDR has a single CPU address. A disjoint snapshot cannot alias an uncommitted top mip.
    // The subsequent reservation still proves the actual mip ranges and protects them from remaps.
    const bool ddr=!input.composite || resource_ddr_locked(input);
    const auto mask=shared_pages ? ~std::uintptr_t(4095):~std::uintptr_t(0);
    const auto start=reinterpret_cast<std::uintptr_t>(input.allocation)+input.canonical_offset;
    for(const auto& entry:access) {
        if(!shared_pages && !entry.write)continue;
        if(!entry.resource)return E_INVALIDARG;
        const auto& other=*entry.resource;
        if(!ddr) {
            // ESRAM and mixed buffers may alias across unrelated virtual addresses.
            bool overlap=false;
            const auto hr=title_gpu_resources_overlap(input,other,overlap,shared_pages);
            if(FAILED(hr))return hr;
            if(overlap)return S_FALSE;
            continue;
        }
        if(!gpu_window(other,gpu_backing(other)))return E_INVALIDARG;
        const auto at=reinterpret_cast<std::uintptr_t>(other.allocation)+other.canonical_offset;
        if((start&mask)<at+other.size && (at&mask)<start+input.size)return S_FALSE;
    }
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
    if(!window || !window->texture.context ||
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
    if ((!buffer.resource && !buffer.deferred_native) || !fence) return E_INVALIDARG;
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
            detach_gpu_tracking(*window);disarm_dirty_pages(*window);
            const auto range = backing->windows.equal_range({buffer.canonical_offset, buffer.size});
            for (auto at = range.first; at != range.second; ++at)
                if (&at->second == window) { std::erase_if(backing->engaged,[window](const auto& entry){return entry.second==window;});
                    if(!window->texture.context)recycle_buffer_uploads(*window);
                    gpu_lookup_cache.erase(window);retired_window = backing->windows.extract(at); break; }
        }
    }
    if(buffer.resource)buffer.resource->Release();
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

void* mapped_title_module() { return title_module.load(); }
void set_title_module(void* base) {
    if(title_module.exchange(static_cast<HMODULE>(base))!=base) {
        std::lock_guard lock(placement_mutex);thread_placements.clear();process_placement=title_processor_mask;
    }
}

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
bool title_writable_handle(HANDLE file) { return writable_handle(file); }
std::wstring title_host_path(LPCWSTR path) { return title_path(path); }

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
    if(request.name=="GetProcessAffinityMask")return reinterpret_cast<void*>(&era_GetProcessAffinityMask);
    if(request.name=="SetProcessAffinityMask")return reinterpret_cast<void*>(&era_SetProcessAffinityMask);
    if(request.name=="SetThreadAffinityMask")return reinterpret_cast<void*>(&era_SetThreadAffinityMask);
    if(request.name=="SetThreadIdealProcessorEx")return reinterpret_cast<void*>(&era_SetThreadIdealProcessorEx);
    if (title_kernel_file_function(request.name) && uses_title_kernel()) return resolve_title_kernel(request.name);
    if(request.name=="ExitProcess")return reinterpret_cast<void*>(&era_ExitProcess);
    if (request.name == "GetFileAttributesExA") return reinterpret_cast<void*>(&era_GetFileAttributesExA);
    if (request.name == "GetFileAttributesExW") return reinterpret_cast<void*>(&era_GetFileAttributesExW);
    if (request.name == "GetDiskFreeSpaceExW") return reinterpret_cast<void*>(&era_GetDiskFreeSpaceExW);
    if (request.name == "FindFirstFileExA") return reinterpret_cast<void*>(&era_FindFirstFileExA);
    if (void* const call = resolve_module_call(request.name)) return call;
    if (request.name == "FindFirstFileExW") return reinterpret_cast<void*>(&era_FindFirstFileExW);
    if (request.name == "FindFirstFileW") return reinterpret_cast<void*>(&era_FindFirstFileW);
    if (request.name == "FindFirstFileA") return reinterpret_cast<void*>(&era_FindFirstFileA);
    if (request.name == "GetFileAttributesW") return reinterpret_cast<void*>(&era_GetFileAttributesW);
    if (request.name == "GetFileAttributesA") return reinterpret_cast<void*>(&era_GetFileAttributesA);
    if (request.name == "SetFileAttributesA") return reinterpret_cast<void*>(&era_SetFileAttributesA);
    if (request.name == "RemoveDirectoryW") return reinterpret_cast<void*>(&era_RemoveDirectoryW);
    if (request.name == "SetFileAttributesW") return reinterpret_cast<void*>(&era_SetFileAttributesW);
    if (request.name == "SetFileTime") return reinterpret_cast<void*>(&era_SetFileTime);
    if (request.name == "SetFileInformationByHandle") return reinterpret_cast<void*>(&era_SetFileInformationByHandle);
    if (request.name == "LoadLibraryW") return reinterpret_cast<void*>(&era_LoadLibraryW);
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
    if (request.name == "CopyFile2") return reinterpret_cast<void*>(&era_CopyFile2);
    if (request.name == "MoveFileExW") return reinterpret_cast<void*>(&era_MoveFileExW);
    if (std::find(std::begin(forwarded), std::end(forwarded), request.name) == std::end(forwarded)) return nullptr;
    if (uses_title_kernel() && title_kernel_answers(request.name)) return resolve_title_kernel(request.name);
    // ETW provider APIs live in advapi32; everything else in kernel32.
    for (const wchar_t* host : {L"kernel32.dll", L"advapi32.dll"}) {
        const HMODULE module = LoadLibraryExW(host, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (auto* address = module ? reinterpret_cast<void*>(GetProcAddress(module, request.name.c_str())) : nullptr)
            return address;
    }
    return nullptr;
}

} // namespace xboxone::era
