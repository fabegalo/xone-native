// SPDX-License-Identifier: BSD-3-Clause
#include "../src/era/audio/era_audio.h"
#include "../src/era/audio/era_xma.h"
#include "xboxone_native/era_loader.h"
#include <audioclient.h>
#include <xaudio2.h>
#include <array>
#include <cstring>
#include <wrl/client.h>
#include <atomic>
#include <iostream>
#include <memory>
#include <mutex>
#include <filesystem>
#include <thread>
#include <cmath>
using Microsoft::WRL::ComPtr;
using namespace xboxone::era;
namespace {
int failures = 0;
void check(bool ok, const char* text) { if (!ok) { ++failures; std::cerr << "FAIL: " << text << '\n'; } }
using AllocateMemory = void* (WINAPI*)(SIZE_T, ULONGLONG);
using FreeMemory = void (WINAPI*)(void*, ULONGLONG);
AllocateMemory default_allocate;
FreeMemory default_free;
unsigned allocation_calls = 0, free_calls = 0, fail_allocation = 0;
bool foreign_audio_backing = false;
void* WINAPI audio_allocate(SIZE_T bytes, ULONGLONG attributes) {
    if (++allocation_calls == fail_allocation) return nullptr;
    return default_allocate(bytes, foreign_audio_backing ? 6ull << 29 : attributes);
}
void WINAPI audio_free(void* address, ULONGLONG attributes) { ++free_calls; default_free(address, foreign_audio_backing ? 6ull << 29 : attributes); }
int test_acp(const std::wstring& original) {
    using Create = HRESULT(WINAPI*)(UINT, UINT);
    using Allocate = HRESULT(WINAPI*)(void**, UINT*, UINT, UINT, UINT);
    using Free = void(WINAPI*)(void*);
    using Map = UINT(WINAPI*)(const void*);
    using Reverse = void*(WINAPI*)(UINT);
    using Valid = bool(WINAPI*)(const void*, UINT);
    using State = HRESULT(WINAPI*)(std::array<UINT, 5>*, UINT);
    using Hooks = void(WINAPI*)(AllocateMemory, FreeMemory);
    struct MemoryStatus { DWORD length = 64, reserved = 0; UINT64 total, available, legacy[3], used, title_available; };
    static_assert(sizeof(MemoryStatus) == 64);
    const auto memory_status = reinterpret_cast<BOOL(WINAPI*)(MemoryStatus*)>(resolve_kernelx({"kernelx.dll", "TitleMemoryStatus"}));
    const auto used = [&] { MemoryStatus status{}; check(memory_status(&status), "real title memory status"); return status.used; };
    check(!resolve_title_import({"AcpHal.dll", "ApuCreateHeap"}), "ACP ABI is not exposed before identity binding");
    check(FAILED(bind_acp_module(L"C:\\Windows\\System32\\kernel32.dll")) && !resolve_acp({"AcpHal.dll", "ApuAlloc"}),
          "foreign ACP identity remains unbound");
    check(bind_acp_module(original) == S_OK, "original ACP identity binds without executing the DLL");
    const auto create = reinterpret_cast<Create>(resolve_title_import({"ACPHAL.DLL", "ApuCreateHeap"}));
    const auto allocate = reinterpret_cast<Allocate>(resolve_acp({"AcpHal.dll", "ApuAlloc"}));
    const auto release = reinterpret_cast<Free>(resolve_acp({"AcpHal.dll", "ApuFree"}));
    const auto map = reinterpret_cast<Map>(resolve_acp({"AcpHal.dll", "ApuMapVirtualAddress"}));
    const auto reverse = reinterpret_cast<Reverse>(resolve_acp({"AcpHal.dll", "ApuMapApuAddress"}));
    const auto valid = reinterpret_cast<Valid>(resolve_acp({"AcpHal.dll", "ApuIsVirtualAddressValid"}));
    const auto state = reinterpret_cast<State>(resolve_acp({"AcpHal.dll", "ApuHeapGetState"}));
    check(create && allocate && release && map && reverse && valid && state, "audited ACP memory exports resolve");
    if (!create || !allocate || !release || !map || !reverse || !valid || !state) return 1;
    check(!resolve_acp({"AcpHal.dll", "", 5}) && !resolve_acp({"AcpHal.dll", "UnknownExport"}) &&
          !resolve_acp({"other.dll", "ApuAlloc"}), "ordinals, foreign modules and unknown exports remain explicit");
    std::array<UINT, 5> snapshot{};
    check(state(&snapshot, 1) == HRESULT(0x8aca0002u), "heap query before creation reports no real heap");
    check(create(0, 1) == E_INVALIDARG && create(UINT_MAX, 1) == E_INVALIDARG, "invalid heap requests fail");
    const auto initial = used();
    default_allocate = reinterpret_cast<AllocateMemory>(resolve_kernelx({"kernelx.dll", "XMemAllocDefault"}));
    default_free = reinterpret_cast<FreeMemory>(resolve_kernelx({"kernelx.dll", "XMemFreeDefault"}));
    const auto hooks = reinterpret_cast<Hooks>(resolve_kernelx({"kernelx.dll", "XMemSetAllocationHooks"}));
    foreign_audio_backing = true; hooks(audio_allocate, audio_free);
    check(create(65536, 4096) == E_INVALIDARG && allocation_calls == 1 && free_calls == 1 && used() == initial,
          "incompatible hook backing is rejected and freed through its owner without replacement");
    foreign_audio_backing = false; allocation_calls = free_calls = 0; fail_allocation = 2;
    check(create(65536, 4096) == E_OUTOFMEMORY && allocation_calls == 2 && free_calls == 1 && used() == initial,
          "second backing allocation failure rolls back the first through the real hooks");
    check(state(&snapshot, 1) == HRESULT(0x8aca0002u), "failed creation publishes no partial heap");
    fail_allocation = 0; allocation_calls = free_calls = 0;
    check(create(65536, 4096) == S_OK && used() == initial + 131072 && allocation_calls == 2,
          "two ACP heaps use registered XMem backing charged once at 64-KiB granularity");
    check(create(65536, 4096) == HRESULT(0x8aca0001u) && used() == initial + 131072,
          "duplicate creation preserves the original heaps");
    check(bind_acp_module(original) == HRESULT_FROM_WIN32(ERROR_BUSY), "live ACP backing prevents ABI rebinding");
    check(state(&snapshot, 1) == S_OK && snapshot == std::array<UINT, 5>{65536, 0, 0, 65536, 0}, "data heap statistics derive from its blocks");
    check(state(&snapshot, 2) == S_OK && snapshot[0] == 12288, "control heap includes the original 8-KiB extension");
    void* a = nullptr; UINT apu = 0;
    check(allocate(&a, &apu, 1, 4, 1) == S_OK && a && ULONG_PTR(a) == apu && !(apu & 255),
          "small allocations round to 256 bytes in a real 32-bit address space");
    if (a) {
        std::memset(a, 0x4d, 256);
        check(reverse(apu + 255) == static_cast<char*>(a) + 255 && map(static_cast<char*>(a) + 255) == apu + 255 &&
              *static_cast<unsigned char*>(reverse(apu + 17)) == 0x4d, "interior CPU/APU maps address the same real bytes");
        check(!map(static_cast<char*>(a) + 256) && !reverse(apu + 256) && valid(a, 256) &&
              !valid(static_cast<char*>(a) + 1, 256) && valid(a, 0), "maps enforce live allocation extents and alignment");
    }
    void* b = nullptr; UINT b_apu = 0;
    check(allocate(&b, &b_apu, 1024, 4096, 1) == S_OK && b && !(b_apu & 4095), "aligned best-fit allocation retains padding");
    check(state(&snapshot, 1) == S_OK && snapshot[1] == 4352 && snapshot[2] == 3840 && snapshot[4] == 2,
          "statistics account for actual rounded payloads and alignment waste");
    release(a); release(a); release(b);
    check(!map(a) && !reverse(apu) && state(&snapshot, 1) == S_OK &&
          snapshot == std::array<UINT, 5>{65536, 0, 0, 65536, 0}, "free coalesces neighbours and invalidates mappings; duplicate free is inert");
    for (auto parameters : {std::array<UINT, 3>{1, 0, 1}, {1, 6, 1}, {1, 256, 3}, {0, 256, 1}}) {
        a = reinterpret_cast<void*>(1); apu = 1;
        check(allocate(&a, &apu, parameters[0], parameters[1], parameters[2]) == E_INVALIDARG && !a && !apu,
              "invalid allocation clears outputs without consuming memory");
    }
    check(allocate(&a, &apu, UINT_MAX, 256, 1) == E_OUTOFMEMORY && !a && !apu,
          "allocation rounding overflow fails transactionally");
    check(allocate(&a, &apu, 65537, 256, 1) == E_OUTOFMEMORY && used() == initial + 131072,
          "heap exhaustion does not grow a second memory pool");
    check(allocate(&a, reinterpret_cast<UINT*>(1), 1, 256, 1) == E_INVALIDARG && !a &&
          state(&snapshot, 1) == S_OK && snapshot[4] == 0, "unwritable output cannot publish an allocation");
    check(allocate(&a, &apu, 64, 2048, 2) == S_OK && a && !(apu & 2047), "control heap uses the same allocator and address registry");
    if (a) std::memset(a, 0xb7, 2048);
    check(state(&snapshot, 2) == S_OK && snapshot[1] == 2048 && snapshot[4] == 1, "control heap tracks its own live payload");
    check(state(nullptr, 1) == E_INVALIDARG && state(&snapshot, 3) == E_INVALIDARG &&
          !map(reinterpret_cast<void*>(1)) && !reverse(UINT_MAX), "foreign pointers and invalid queries fail");
    reset_acp_heaps();
    check(free_calls == 2 && used() == initial && !map(a) && !reverse(apu), "session teardown releases both backings through the hooks and invalidates maps");
    hooks(nullptr, nullptr);
    check(bind_acp_module(original) == S_OK, "a new session rebinds the verified ACP identity");
    check(create(65536, 4096) == S_OK && allocate(&a, &apu, 256, 256, 1) == S_OK, "heap state can be recreated after session teardown");
    if (a) {
        default_free(a, 0xec810000ull);
        check(used() == initial + 131072 && map(a) == apu, "an external free keeps pinned ACP backing alive and charged");
    }
    reset_acp_heaps();
    check(used() == initial, "last audio pin retires a pending backing exactly once");
    check(bind_acp_module(original) == S_OK && create(65536, 0) == S_OK &&
          state(&snapshot, 2) == S_OK && snapshot[0] == 0x116000 && used() == initial + 0x130000,
          "zero control size retains the original singleton default plus its 8-KiB extension");
    reset_acp_heaps();
    check(bind_acp_module(original) == S_OK && allocate(&a, &apu, 256, 256, 1) == S_OK &&
          state(&snapshot, 1) == S_OK && snapshot[0] + snapshot[1] == 0x4000000 && used() == initial + 0x4120000,
          "allocation before explicit creation uses the audited default sizes and real title budget");
    reset_acp_heaps();
    check(used() == initial && !resolve_acp({"AcpHal.dll", "ApuAlloc"}), "session teardown clears backing, configuration and ABI binding");
    struct Contexts { std::array<UINT, 6> counts{}; std::array<void*, 6> cpu{}; std::array<UINT, 6> apu{}; };
    static_assert(sizeof(Contexts) == 96 && offsetof(Contexts, cpu) == 24 && offsetof(Contexts, apu) == 72);
    check(bind_acp_module(original) == S_OK, "SHAPE uses the same verified session");
    const auto shape = reinterpret_cast<HRESULT(WINAPI*)(Contexts*)>(resolve_acp({"AcpHal.dll", "AcpHalAllocateShapeContexts"}));
    const auto shape_release = reinterpret_cast<HRESULT(WINAPI*)()>(resolve_acp({"AcpHal.dll", "AcpHalReleaseShapeContexts"}));
    check(shape && shape_release, "audited SHAPE allocation and release exports resolve");
    if (!shape || !shape_release) return 1;
    check(create(65536, 4096) == S_OK && shape_release() == HRESULT(0x8ac80002u), "release before allocation reports missing contexts");
    check(shape(nullptr) == E_INVALIDARG && shape(reinterpret_cast<Contexts*>(1)) == E_INVALIDARG, "invalid SHAPE structure pointers fail");
    for (unsigned index = 0; index < 6; ++index) {
        Contexts bad{}; bad.counts[index] = index == 4 ? 513 : index == 5 ? 3585 : 4097;
        check(shape(&bad) == E_INVALIDARG, "each SHAPE count has its original upper bound");
    }
    Contexts mismatch{}; mismatch.counts = {2, 0, 0, 0, 0, 1};
    check(shape(&mismatch) == E_INVALIDARG, "SRC count must match XMA plus PCM");
    Contexts exhausted{}; exhausted.counts = {1, 100, 0, 0, 0, 1};
    check(shape(&exhausted) == E_OUTOFMEMORY && state(&snapshot, 2) == S_OK && snapshot[4] == 0 && !exhausted.cpu[0],
          "partial SHAPE allocation rolls back the control heap without publishing outputs");
    reset_acp_heaps();
    check(bind_acp_module(original) == S_OK && create(65536, 65536) == S_OK, "SHAPE session can be recreated");
    Contexts contexts{}; contexts.counts = {3, 2, 4, 5, 1, 2};
    struct Guarded { UINT64 before = 0x12345678; Contexts value; UINT64 after = 0xabcdef; } guarded{0x12345678, contexts, 0xabcdef};
    check(shape(&guarded.value) == S_OK && guarded.before == 0x12345678 && guarded.after == 0xabcdef && guarded.value.counts == contexts.counts,
          "96-byte SHAPE ABI preserves counts and adjacent guards");
    contexts = guarded.value;
    for (unsigned i = 0; i < 5; ++i) {
        check(contexts.cpu[i] && map(contexts.cpu[i]) == contexts.apu[i] && !(contexts.apu[i] & 255), "context arrays use live aligned CPU/APU control allocations");
        if (contexts.cpu[i]) std::memset(contexts.cpu[i], 0x31 + i, 32);
    }
    check(contexts.cpu[5] == static_cast<char*>(contexts.cpu[4]) + 64 && contexts.apu[5] == contexts.apu[4] + 1 &&
          *static_cast<unsigned char*>(reverse(contexts.apu[4])) == 0x35, "shared XMA/PCM CPU layout and original encoded APU field are preserved");
    check(state(&snapshot, 2) == S_OK && snapshot[4] == 5 && snapshot[1] == 1536 && state(&snapshot, 1) == S_OK && snapshot[4] == 0,
          "five actual context allocations charge only the existing control heap");
    check(shape(&guarded.value) == HRESULT(0x8ac80001u) && !map(contexts.cpu[0]) && shape_release() == HRESULT(0x8ac80002u),
          "duplicate allocation follows original error cleanup and invalidates old maps");
    Contexts empty{};
    check(shape(&empty) == S_OK && shape_release() == S_OK, "empty context set registers and releases without allocations");
    Contexts pcm{}; pcm.counts = {1, 0, 0, 0, 0, 1};
    check(shape(&pcm) == S_OK && !pcm.cpu[4] && pcm.cpu[5] && map(pcm.cpu[5]) == pcm.apu[5], "PCM-only contexts own their shared backing");
    std::atomic<unsigned> released{0}, missing{0};
    std::array<std::thread, 4> workers;
    for (auto& worker : workers) worker = std::thread([&] {
        const auto hr = shape_release();
        if (hr == S_OK) ++released; else if (hr == HRESULT(0x8ac80002u)) ++missing;
    });
    for (auto& worker : workers) worker.join();
    check(released == 1 && missing == 3 && !map(pcm.cpu[5]) && state(&snapshot, 2) == S_OK && snapshot[4] == 0,
          "concurrent release retires each allocation exactly once");
    auto* readonly = static_cast<Contexts*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (readonly) {
        *readonly = pcm; DWORD protection = 0;
        check(VirtualProtect(readonly, 4096, PAGE_READONLY, &protection) && shape(readonly) == E_INVALIDARG &&
              state(&snapshot, 2) == S_OK && snapshot[4] == 0, "read-only output rolls back all allocations");
        VirtualFree(readonly, 0, MEM_RELEASE);
    } else check(false, "read-only ABI fixture allocation");
    check(shape(&pcm) == S_OK, "contexts can be reallocated after output failure");
    reset_acp_heaps();
    check(used() == initial && !map(pcm.cpu[5]) && !resolve_acp({"AcpHal.dll", "AcpHalAllocateShapeContexts"}),
          "session teardown releases live contexts before backings and clears binding");
    check(bind_acp_module(original) == S_OK && create(65536, 0) == S_OK, "SHAPE maximum-count fixture uses original control default");
    Contexts maximum{}; maximum.counts = {4096, 4096, 4096, 4096, 512, 3584};
    check(shape(&maximum) == S_OK && state(&snapshot, 2) == S_OK && snapshot[4] == 5 && snapshot[1] == 1130496,
          "all inclusive original count limits fit the real default control heap");
    check(shape_release() == S_OK && state(&snapshot, 2) == S_OK && snapshot[4] == 0 && snapshot[0] == 0x116000,
          "maximum context release coalesces the shared allocation and all four arrays");
    reset_acp_heaps();
    check(used() == initial, "maximum context fixture retains no title memory");
    check(bind_acp_module(original) == S_OK && create(65536, 65536) == S_OK, "ACP client fixture uses existing heaps");
    const auto client_create = reinterpret_cast<HRESULT(WINAPI*)(void**)>(resolve_acp({"AcpHal.dll", "AcpHalCreate"}));
    const auto affinity = reinterpret_cast<DWORD_PTR(WINAPI*)(DWORD_PTR)>(resolve_title_import({"MMDevAPI.dll", "SetWasapiThreadAffinityMask"}));
    if (affinity) {
        check(affinity(0x20) == 0x3f && affinity(0x30) == 0x20, "WASAPI worker affinity records title-core masks and returns the previous one");
        check(affinity(0x40) == 0 && GetLastError() == ERROR_INVALID_PARAMETER && affinity(0x3f) == 0x30,
              "a mask outside the six title cores keeps the parameter error and the recorded mask");
    } else check(false, "WASAPI affinity ABI resolves");
    {
        const auto startup = reinterpret_cast<HRESULT(WINAPI*)(ULONG, DWORD)>(resolve_title_import({"MFPlat.DLL", "MFStartup"}));
        const auto shutdown = reinterpret_cast<HRESULT(WINAPI*)()>(resolve_title_import({"MFPlat.DLL", "MFShutdown"}));
        const auto media_type = reinterpret_cast<HRESULT(WINAPI*)(IUnknown**)>(resolve_title_import({"MFPlat.DLL", "MFCreateMediaType"}));
        IUnknown* type = nullptr;
        check(startup && shutdown && media_type && resolve_title_import({"MFPlat.DLL", "MFInitMediaTypeFromWaveFormatEx"}) &&
              !resolve_title_import({"MFPlat.DLL", "MFCreateSourceResolver"}), "only the four audited MFPlat exports reach the host");
        check(startup && startup(0x20070, 0) == S_OK && media_type(&type) == S_OK && type, "host Media Foundation starts with the title MF_VERSION");
        if (type) type->Release();
        if (startup) check(shutdown() == S_OK, "host Media Foundation shuts down");
        const auto reader = reinterpret_cast<HRESULT(WINAPI*)(LPCWSTR, IUnknown*, void**)>(resolve_title_import({"MFReadWrite.dll", "MFCreateSourceReaderFromURL"}));
        void* out = reinterpret_cast<void*>(1);
        check(reader && reader(L"", nullptr, &out) == E_INVALIDARG && !out && reader(L"x", nullptr, nullptr) == E_POINTER,
              "source reader validates arguments before title path translation");
        check(!resolve_title_import({"MFReadWrite.dll", "MFCreateSinkWriterFromURL"}), "unobserved MFReadWrite export not invented");
    }
    {
        using Activate = HRESULT(WINAPI*)(LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*, IActivateAudioInterfaceAsyncOperation**);
        const auto activate = reinterpret_cast<Activate>(resolve_title_import({"MMDevAPI.dll", "ActivateAudioInterfaceAsync"}));
        struct Completion final : IActivateAudioInterfaceCompletionHandler, IAgileObject {
            HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            ~Completion() { CloseHandle(done); }
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
                if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler)) *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
                else if (iid == __uuidof(IAgileObject)) *out = static_cast<IAgileObject*>(this);
                else { *out = nullptr; return E_NOINTERFACE; }
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
            ULONG STDMETHODCALLTYPE Release() override { return 1; }
            HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override { SetEvent(done); return S_OK; }
        } completion;
        IActivateAudioInterfaceAsyncOperation* operation = reinterpret_cast<IActivateAudioInterfaceAsyncOperation*>(1);
        check(activate && activate(L"", __uuidof(IAudioClient2), nullptr, &completion, &operation) == E_INVALIDARG && !operation &&
              activate(L"x", __uuidof(IAudioClient2), nullptr, &completion, nullptr) == E_POINTER, "audio activation validates arguments");
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
        ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> endpoint; LPWSTR id = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator))) &&
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &endpoint)) && SUCCEEDED(endpoint->GetId(&id)) && activate) {
            // FMOD's console contract: 48 kHz mix, 256-frame period, a latency-sized ring and oversized writes accepted.
            ComPtr<IActivateAudioInterfaceAsyncOperation> pending;
            HRESULT activated = E_FAIL; ComPtr<IUnknown> result; ComPtr<IAudioClient2> client;
            const std::wstring path = L"\\\\?\\SWD#MMDEVAPI#" + std::wstring(id) + L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";
            check(activate(path.c_str(), __uuidof(IAudioClient2), nullptr, &completion, pending.GetAddressOf()) == S_OK &&
                  WaitForSingleObject(completion.done, 5000) == WAIT_OBJECT_0 && pending->GetActivateResult(&activated, &result) == S_OK &&
                  activated == S_OK && result && SUCCEEDED(result.As(&client)), "audio activation completes with a client");
            WAVEFORMATEX* mix = nullptr; REFERENCE_TIME period = 0, minimum = 0; UINT32 frames = 0, padding = 0; BYTE* data = nullptr;
            ComPtr<IAudioRenderClient> render;
            if (client && SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
                check(mix->nSamplesPerSec == 48000 && (mix->nChannels == 2 || mix->nChannels == 6 || mix->nChannels == 8), "client reports the console mix format");
                check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 400000, 0, mix, nullptr) == S_OK, "console mix format initializes on the host endpoint");
                check(client->GetDevicePeriod(&period, &minimum) == S_OK && period == 53333 && minimum == period, "device period is 256 frames");
                check(client->GetBufferSize(&frames) == S_OK && frames == 2048, "buffer size follows the requested 40 ms latency in 256-frame units");
                check(client->GetService(IID_PPV_ARGS(&render)) == S_OK && client->GetCurrentPadding(&padding) == S_OK && padding <= frames,
                      "render client and padding view are available");
                check(render && render->GetBuffer(frames, &data) == S_OK && data && render->ReleaseBuffer(frames, 0) == S_OK,
                      "a full virtual buffer write is accepted and trimmed to the host space");
                CoTaskMemFree(mix);
            }
        }
        CoTaskMemFree(id);
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }
    if (!client_create) { check(false, "ACP client ABI resolves"); return 1; }
    void* client = nullptr;
    check(client_create && client_create(nullptr) == E_INVALIDARG && client_create(reinterpret_cast<void**>(1)) == E_INVALIDARG &&
          client_create(&client) == S_OK && client, "ACP client creation validates outputs and returns a real owned instance");
    if (client) {
        auto** table = *static_cast<void***>(client);
        const auto connect = reinterpret_cast<HRESULT(WINAPI*)(void*, UINT, UINT)>(table[0]);
        const auto disconnect = reinterpret_cast<HRESULT(WINAPI*)(void*)>(table[1]);
        const auto submit = reinterpret_cast<HRESULT(WINAPI*)(void*, UINT, UINT64, UINT, const void*, UINT)>(table[2]);
        const auto message = reinterpret_cast<bool(WINAPI*)(void*, void*)>(table[3]);
        const auto messages = reinterpret_cast<UINT(WINAPI*)(void*)>(table[4]);
        UINT mask = 0xfe;
        check(submit(client, 2, 0, UINT_MAX, &mask, 0) == HRESULT(0x8000000eu) && disconnect(client) == HRESULT(0x8ac8000au),
              "disconnected client preserves original command and disconnect errors");
        check(connect(client, 0, 1) == E_INVALIDARG && connect(client, UINT_MAX, 1) == E_INVALIDARG &&
              connect(client, 1, UINT_MAX) == E_INVALIDARG, "queue counts validate zero and byte-size overflow");
        check(connect(client, 1024, 1024) == E_OUTOFMEMORY && state(&snapshot, 1) == S_OK && snapshot[4] == 0,
              "queue exhaustion publishes no partial connection or allocation");
        Contexts xma{}; xma.counts = {2, 0, 0, 0, 2, 0};
        check(shape(&xma) == S_OK && connect(client, 4, 4) == S_OK && connect(client, 4, 4) == HRESULT(0x8ac80009u) &&
              shape_release() == HRESULT(0x8ac80010u), "connected client owns its queues and prevents live context release");
        check(state(&snapshot, 1) == S_OK && snapshot[4] == 3 && snapshot[1] == 2304, "client queues reuse the charged data heap");
        check(submit(client, 2, 0, UINT_MAX, &mask, 0) == S_OK && submit(client, 3, 0, UINT_MAX, &mask, 0) == S_OK,
              "register and unregister execute the client subscription changes");
        std::array<UINT, 6> received{}; received.fill(0x12345678);
        check(!message(client, &received) && received[0] == 0x12345678 && messages(client) == 0,
              "subscriptions do not fabricate audio frames, completed commands or overwrite an empty read");
        const std::array<UINT,4> persistent_graph{1,0,1,0};
        check(submit(client, 1, 0, UINT_MAX, persistent_graph.data(), 0) == E_NOTIMPL && submit(client, 4, 0, UINT_MAX, nullptr, 0) == E_NOTIMPL &&
              submit(client, 2, 0, 123, &mask, 0) == E_NOTIMPL && submit(client, 2, 0, UINT_MAX, &mask, 1) == E_NOTIMPL,
              "untranslated DSP, future-frame work and notifications cannot complete successfully");
        check(submit(client, 2, 0, UINT_MAX, reinterpret_cast<void*>(1), 0) == E_INVALIDARG &&
              submit(client, 2, 0, UINT_MAX, nullptr, 0) == E_INVALIDARG && submit(client, 28, 0, UINT_MAX, &mask, 0) == E_INVALIDARG,
              "command bounds and parameter pointers preserve errors");
        {
            // DISABLE_XMA_CONTEXT(S): indices validated against the registered XMA array, completion reported.
            UINT index = 1, outside = 2; std::array<UINT, 16> selection{}; selection[0] = 3;
            void* word = nullptr; UINT word_apu = 0;
            check(allocate(&word, &word_apu, 4, 4, 1) == S_OK && word, "notification word fixture");
            check(submit(client, 7, 9, UINT_MAX, &outside, 0) == E_INVALIDARG && messages(client) == 0,
                  "disable refuses a context outside the XMA array without completing");
            check(submit(client, 7, 9, UINT_MAX, &index, 0) == S_OK && messages(client) == 0,
                  "unsubscribed completion is not queued");
            check(submit(client, 2, 0, UINT_MAX, &mask, 0) == S_OK, "subscribe to command completion");
            if (word) *static_cast<UINT*>(word) = 0;
            check(submit(client, 7, 0x100000001ull, UINT_MAX, &index, word_apu) == S_OK && word && *static_cast<UINT*>(word) == 1 &&
                  messages(client) == 1, "disable sets its notification word and queues one completion");
            received.fill(0);
            check(message(client, &received) && received == std::array<UINT, 6>{0x10, 0, 7, 1, 1, 0} && messages(client) == 0,
                  "completion message carries type 0x10, command and 64-bit id");
            check(submit(client, 7, 2, UINT_MAX, &index, word_apu + 2) == E_INVALIDARG && messages(client) == 0,
                  "unaligned notification words are refused before completion");
            check(submit(client, 8, 3, UINT_MAX, selection.data(), 0) == S_OK && messages(client) == 1, "mask disable completes");
            selection[0] = 4;
            check(submit(client, 8, 4, UINT_MAX, selection.data(), 0) == E_INVALIDARG && messages(client) == 1,
                  "mask disable refuses bits outside the XMA array");
            for (UINT64 next = 5; next < 8; ++next) (void)submit(client, 7, next, UINT_MAX, &index, 0);
            check(messages(client) == 4 && submit(client, 7, 8, UINT_MAX, &index, 0) == HRESULT(0x8ac80003u),
                  "a full message queue refuses further completions");
            while (message(client, &received)) {}
            check(submit(client, 3, 0, UINT_MAX, &mask, 0) == S_OK, "unsubscribe command completion");
            if (word) release(word);
        }
        check(disconnect(client) == S_OK && connect(client, 4, 4) == S_OK && state(&snapshot, 1) == S_OK && snapshot[4] == 3 &&
              disconnect(client) == S_OK && shape_release() == S_OK, "reconnect reuses the same queues and disconnect relinquishes context ownership");
        reinterpret_cast<void(WINAPI*)(void*)>(table[5])(client);
        check(state(&snapshot, 1) == S_OK && snapshot[4] == 0, "client release retires all three queues");
    }
    // Shared SHAPE contracts, with known stereo PCM already decoded into the XMA output ring.
    // This verifies DSP/DMA publication independently of the optional external XMA2 decoder.
    Contexts graph_contexts{}; graph_contexts.counts={1,0,0,2,1,0};
    check(shape(&graph_contexts)==S_OK && client_create(&client)==S_OK, "graph fixture shares registered contexts and client");
    if(client) {
        auto** table=*static_cast<void***>(client);
        const auto connect=reinterpret_cast<HRESULT(WINAPI*)(void*,UINT,UINT)>(table[0]);
        const auto disconnect=reinterpret_cast<HRESULT(WINAPI*)(void*)>(table[1]);
        const auto submit=reinterpret_cast<HRESULT(WINAPI*)(void*,UINT,UINT64,UINT,const void*,UINT)>(table[2]);
        const auto message=reinterpret_cast<bool(WINAPI*)(void*,void*)>(table[3]);
        const auto messages=reinterpret_cast<UINT(WINAPI*)(void*)>(table[4]);
        check(connect(client,4,4)==S_OK, "graph fixture connects");
        void* backing=nullptr;UINT address=0;
        check(allocate(&backing,&address,4096,256,1)==S_OK, "graph fixture owns bounded APU memory");
        if(backing && graph_contexts.cpu[0] && graph_contexts.cpu[3] && graph_contexts.cpu[4]) {
            std::memset(backing,0,4096);
            auto* entries=static_cast<UINT64*>(backing);
            const std::array<UINT64,5> graph{0x200802001ull,0x400802001ull,0x8002000002ull,0x4010ull,0x8008010ull};
            std::memcpy(entries,graph.data(),sizeof graph);
            auto* src=static_cast<UINT*>(graph_contexts.cpu[0]);std::memset(src,0,32);src[1]=0x440000;src[4]=0x40000;
            auto* xma=static_cast<UINT*>(graph_contexts.cpu[4]);std::memset(xma,0,64);
            xma[0]=(4u<<22)|(2u<<27);xma[1]=0x38000000;xma[7]=address+256;
            auto* pcm=reinterpret_cast<std::int16_t*>(static_cast<BYTE*>(backing)+256);
            for(UINT i=0;i<128;++i){pcm[i*2]=std::int16_t(int(i)*257-16000);pcm[i*2+1]=std::int16_t(16000-int(i)*193);}
            auto* dma=static_cast<UINT*>(graph_contexts.cpu[3]);std::memset(dma,0,32);
            dma[1]=0x10000;dma[2]=address+1536;dma[3]=0x100; // Initially full: no graph side effects allowed.
            dma[6]=address+2048;dma[7]=0x100;
            auto* word=reinterpret_cast<volatile LONG*>(static_cast<BYTE*>(backing)+3072);
            UINT mask=2;std::array<UINT,4> load{5,address,0,0};std::array<UINT,6> result{};
            check(submit(client,2,0,UINT_MAX,&mask,0)==S_OK && submit(client,1,0,UINT_MAX,load.data(),address+3072)==S_OK,
                  "valid graph accepted into the bounded pending queue");
            entries[0]=0; // Submission must have copied entries rather than keeping a guest pointer.
            Sleep(10);
            check(InterlockedCompareExchange(word,0,0)==0 && src[2]==0 && messages(client)==0,
                  "full DMA ring blocks publication and source consumption");
            std::array<UINT,2> consume{0,2};
            check(submit(client,16,0,UINT_MAX,consume.data(),0)==E_INVALIDARG && dma[1]==0x10000,
                  "DMA over-consumption preserves cursors");
            consume[1]=1;
            check(submit(client,16,0,UINT_MAX,consume.data(),0)==S_OK, "real DMA consumption wakes the pending graph");
            for(unsigned wait=0;wait<2000 && !messages(client);++wait)Sleep(1);
            check(message(client,&result) && result==std::array<UINT,6>{2,0,address,0,0,0} &&
                  InterlockedCompareExchange(word,0,0)==1, "graph completion publishes after real DSP output");
            const auto* left=reinterpret_cast<const float*>(static_cast<BYTE*>(backing)+1536);
            const auto* right=reinterpret_cast<const float*>(static_cast<BYTE*>(backing)+2048);
            bool exact=true;for(UINT i=0;i<128;++i)exact=exact && left[i]==pcm[i*2]*(1.f/32768.f) && right[i]==pcm[i*2+1]*(1.f/32768.f);
            check(exact && src[2]==128 && (xma[9]&31)==2 && (xma[1]&0x80000000u) &&
                  dma[1]==0x10000 && dma[5]==0x10000, "stereo PCM, SRC progress and both DMA cursors match exact samples");
            consume={1,1};check(submit(client,16,0,UINT_MAX,consume.data(),0)==S_OK && dma[5]==0 &&
                  submit(client,16,0,UINT_MAX,consume.data(),0)==E_INVALIDARG, "DMA wrap clears full and refuses empty consumption");
            consume={0,1};check(submit(client,16,0,UINT_MAX,consume.data(),0)==S_OK, "left DMA is consumed");
            std::array<UINT,6> publish{0,1,1,1,1,address+4095};
            check(submit(client,19,0,UINT_MAX,publish.data(),0)==E_INVALIDARG && !(xma[0]&(1u<<21)) && !xma[6],
                  "XMA publication validates the entire packet span before changing context");
            publish[5]=address;mask=0x10;
            check(submit(client,2,0,UINT_MAX,&mask,0)==S_OK && submit(client,19,0x200000003ull,UINT_MAX,publish.data(),0)==S_OK &&
                  (xma[0]&(1u<<21)) && (xma[1]&4095)==1 && xma[6]==address,
                  "XMA publication updates packet count and address while preserving format fields");
            result.fill(0);
            check(message(client,&result) && result==std::array<UINT,6>{0x10,0,19,3,2,1} &&
                  submit(client,19,0,UINT_MAX,publish.data(),0)==E_INVALIDARG,
                  "publication completion carries the actual frame counter and refuses replacing live input");
            check(submit(client,3,0,UINT_MAX,&mask,0)==S_OK, "publication completion unsubscribes");
            mask=2;
            // A predecoded constant signal tests the actual SRC path, history and fractional carry.
            std::memcpy(entries,graph.data(),sizeof graph);
            for(UINT i=0;i<256;++i){pcm[i*2]=8192;pcm[i*2+1]=-16384;}
            xma[0]=(xma[0]&0x7ffffffu)|(2u<<27);xma[1]&=0x7fffffffu; // Four full blocks, starting at read=2.
            src[1]=0x420000;src[4]=0x20000;
            for(UINT pass=0;pass<6;++pass) {
                if(pass==2){src[1]=0x41184e;src[4]=0x1184e;}
                if(pass>=4){src[1]=0x44480e;src[4]=0x4480e;xma[0]=(xma[0]&0x7ffffffu)|((xma[9]&31)<<27);xma[1]&=0x7fffffffu;}
                const UINT rate=src[4],previous=src[2],fraction=src[3]&0x3ffff;
                *word=0;
                check(submit(client,1,0,UINT_MAX,load.data(),address+3072)==S_OK, "constant-rate SRC graph accepted");
                for(unsigned wait=0;wait<2000 && !messages(client);++wait)Sleep(1);
                result.fill(0);
                check(message(client,&result) && result[0]==2 && InterlockedCompareExchange(word,0,0)==1,
                      "SRC graph produces a real completion");
                bool constant=true;
                for(UINT i=pass ? 0:20;i<128;++i)constant=constant && std::abs(left[i]-.25f)<1e-6f && std::abs(right[i]+.5f)<1e-6f;
                check(constant && src[2]==previous+((fraction+rate*128)>>18) && (src[3]&0x3ffff)==((fraction+rate*128)&0x3ffff),
                      "Kaiser SRC preserves DC, stereo history, consumed frames and fractional phase across graphs");
                consume={0,1};check(submit(client,16,0,UINT_MAX,consume.data(),0)==S_OK, "consume resampled left output");
                consume={1,1};check(submit(client,16,0,UINT_MAX,consume.data(),0)==S_OK, "consume resampled right output");
            }
            const UINT before_unsupported=src[2];
            src[1]=0x5fffff;src[4]=0x1fffff;*word=0;
            std::memcpy(entries,graph.data(),sizeof graph);
            check(submit(client,1,0,UINT_MAX,load.data(),address+3072)==S_OK, "unsupported pitch accepted for explicit worker validation");
            HRESULT failure=S_OK;
            for(unsigned wait=0;wait<2000 && failure==S_OK;++wait){Sleep(1);failure=submit(client,2,0,UINT_MAX,&mask,0);}
            check(failure==E_NOTIMPL && !messages(client) && InterlockedCompareExchange(word,0,0)==0 && src[2]==before_unsupported && !dma[1] && !dma[5],
                  "unsupported SRC reports failure without output or fabricated completion");
            check(disconnect(client)==S_OK && connect(client,4,4)==S_OK, "new connection retires the failed graph and its SRC history");
            std::memset(src,0,32);src[1]=0x420000;src[4]=0x20000;
            std::memset(pcm,0,1024);pcm[40]=16384;pcm[41]=-16384;
            xma[0]=4u<<22;xma[1]=0x38000000;xma[9]=0;
            dma[1]=dma[5]=0;*word=0;mask=2;
            check(submit(client,2,0,UINT_MAX,&mask,0)==S_OK && submit(client,1,0,UINT_MAX,load.data(),address+3072)==S_OK,
                  "stereo impulse enters the same SRC graph path");
            for(unsigned wait=0;wait<2000 && !messages(client);++wait)Sleep(1);
            check(message(client,&result), "impulse graph completes");
            float energy=0;bool opposite=true;
            for(UINT i=0;i<128;++i){energy+=left[i];opposite=opposite && right[i]==-left[i];}
            check(left[40]>.4245f && left[40]<.4255f && std::abs(energy-1.f)<.003f && opposite && src[2]==64,
                  "half-rate impulse retains Kaiser cutoff, area, stereo polarity and source timing");
            check(disconnect(client)==S_OK && connect(client,4,4)==S_OK, "aliased stereo graph starts with fresh voice state");
            src[2]=src[3]=0;xma[0]=4u<<22;xma[1]=0x38000000;xma[9]=0;dma[1]=dma[5]=0;
            entries[2]=(UINT64{1}<<38)|(UINT64{1}<<25)|2; // Both channels publish to mix 1.
            entries[4]=(UINT64{1}<<27)|(UINT64{1}<<14)|16; // Both DMA outputs read that shared mix.
            check(submit(client,2,0,UINT_MAX,&mask,0)==S_OK && submit(client,1,0,UINT_MAX,load.data(),0)==S_OK,
                  "stereo destination alias remains a valid graph");
            for(unsigned wait=0;wait<2000 && !messages(client);++wait)Sleep(1);
            check(message(client,&result), "aliased stereo graph completes");
            bool aliased=true;for(UINT i=0;i<128;++i)aliased=aliased && left[i]==right[i];
            check(aliased && left[40]<-.4245f && left[40]>-.4255f,
                  "planar publication preserves the reference's last-channel result for aliased mixes");
        }
        check(disconnect(client)==S_OK, "graph worker relinquishes client state on disconnect");
        reinterpret_cast<void(WINAPI*)(void*)>(table[5])(client);
        if(backing)release(backing);
    }
    check(shape_release()==S_OK, "graph context arrays release after worker disconnect");
    std::array<void*, 5> clients{};
    for (auto& item : clients) check(client_create(&item) == S_OK && item, "independent ACP client instance");
    for (unsigned i = 0; i < clients.size(); ++i) if (clients[i]) {
        const auto connect = reinterpret_cast<HRESULT(WINAPI*)(void*, UINT, UINT)>((*static_cast<void***>(clients[i]))[0]);
        check(connect(clients[i], 1, 0) == (i < 4 ? S_OK : HRESULT(0x8000ffffu)), "four connected ACP slots enforce the original bound");
    }
    reset_acp_heaps();
    check(used() == initial, "session teardown retires live clients and their queues before freeing heaps");
    std::cout << "ACP memory ABI: " << (failures ? "failed" : "passed") << '\n';
    return failures ? 1 : 0;
}
template<class Interface> class FakeCom : public Interface {
    std::atomic<ULONG> refs{1};
public:
    virtual ~FakeCom() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER; *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(Interface)) return E_NOINTERFACE;
        *out = static_cast<Interface*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { auto n = --refs; if (!n) delete this; return n; }
};
class Client : public FakeCom<IAudioClient> {
    std::shared_ptr<std::atomic<UINT32>> channels;
public:
    explicit Client(std::shared_ptr<std::atomic<UINT32>> c) : channels(std::move(c)) {}
    HRESULT STDMETHODCALLTYPE GetMixFormat(WAVEFORMATEX** out) override {
        if (!out) return E_POINTER;
        *out = static_cast<WAVEFORMATEX*>(CoTaskMemAlloc(sizeof(WAVEFORMATEX)));
        if (!*out) return E_OUTOFMEMORY;
        **out = {}; (*out)->wFormatTag = WAVE_FORMAT_PCM; (*out)->nChannels = static_cast<WORD>(channels->load());
        (*out)->nSamplesPerSec = 48000; (*out)->wBitsPerSample = 16;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Initialize(AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX*, LPCGUID) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBufferSize(UINT32*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetStreamLatency(REFERENCE_TIME*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCurrentPadding(UINT32*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE IsFormatSupported(AUDCLNT_SHAREMODE, const WAVEFORMATEX*, WAVEFORMATEX**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevicePeriod(REFERENCE_TIME*, REFERENCE_TIME*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Start() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stop() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Reset() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetService(REFIID, void**) override { return E_NOTIMPL; }
};
class Device : public FakeCom<IMMDevice> {
    std::shared_ptr<std::atomic<UINT32>> channels;
public:
    explicit Device(std::shared_ptr<std::atomic<UINT32>> c) : channels(std::move(c)) {}
    HRESULT STDMETHODCALLTYPE Activate(REFIID iid, DWORD, PROPVARIANT*, void** out) override {
        if (!out) return E_POINTER; *out = nullptr;
        if (iid != __uuidof(IAudioClient)) return E_NOINTERFACE;
        *out = static_cast<IAudioClient*>(new Client(channels)); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD, IPropertyStore**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetId(LPWSTR*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetState(DWORD*) override { return E_NOTIMPL; }
};
class Backend : public FakeCom<IMMDeviceEnumerator> {
    std::mutex mutex;
    ComPtr<IMMNotificationClient> notification;
public:
    std::shared_ptr<std::atomic<UINT32>> channels = std::make_shared<std::atomic<UINT32>>(2);
    HRESULT failure = S_OK, registration_failure = S_OK, unregistration_failure = S_OK;
    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow, DWORD, IMMDeviceCollection**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role, IMMDevice** out) override {
        if (!out) return E_POINTER; *out = nullptr;
        if (FAILED(failure)) return failure;
        if (flow != eRender || role != eConsole) return E_INVALIDARG;
        *out = new Device(channels); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR, IMMDevice**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient* callback) override {
        if (FAILED(registration_failure)) return registration_failure;
        std::lock_guard lock(mutex); notification = callback; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient* callback) override {
        if (FAILED(unregistration_failure)) return unregistration_failure;
        std::lock_guard lock(mutex);
        if (notification.Get() != callback) return E_INVALIDARG;
        notification.Reset(); return S_OK;
    }
    void change(UINT32 count) {
        *channels = count;
        ComPtr<IMMNotificationClient> callback;
        { std::lock_guard lock(mutex); callback = notification; }
        if (callback) callback->OnDefaultDeviceChanged(eRender, eConsole, L"owned-fixture");
    }
};
class Handler : public ChannelCountNotification {
    std::atomic<ULONG> refs{1};
public:
    std::atomic<UINT32> first{0}, second{0};
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~Handler() { CloseHandle(event); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER; *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { auto n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE OnChannelCountChanged(UINT32 a, UINT32 b) override {
        first = a; second = b; SetEvent(event); return S_OK;
    }
};
}
int main(int argc,char** argv) {
    {
        std::array<BYTE,2048> packet{};packet[0]=3<<2;
        const auto length=[&](UINT position,UINT value) {
            for(UINT i=0;i<15;++i)packet[(position+i)/8]|=BYTE(((value>>(14-i))&1)<<(7-((position+i)&7)));
        };
        length(32,200);length(232,300);length(532,400);
        UINT frames=99;
        check(xma_seek_frames(packet,32,frames)==S_OK && frames==0 && xma_seek_frames(packet,532,frames)==S_OK && frames==2,
              "XMA initial seek counts complete MSB-first frames");
        frames=99;
        check(xma_seek_frames(packet,533,frames)==E_INVALIDARG && frames==99 &&
              xma_seek_frames(packet,31,frames)==E_INVALIDARG && xma_seek_frames(std::span(packet).first(2047),32,frames)==E_INVALIDARG,
              "partial frames, header offsets and truncated packets preserve seek output on failure");
        packet.fill(0);packet[0]=1<<2;packet[2]=64; // First complete frame starts eight bits after the header.
        check(xma_seek_frames(packet,40,frames)==S_OK && frames==0 && xma_seek_frames(packet,32,frames)==E_INVALIDARG,
              "seek honors the packet continuation offset");
        packet.fill(0);packet[0]=1<<2;length(32,16383);
        check(xma_seek_frames(packet,200,frames)==E_INVALIDARG, "frame length cannot cross the packet boundary");
    }
    if (argc == 3 && std::strcmp(argv[1], "--acp") == 0) return test_acp(std::filesystem::path(argv[2]).wstring());
    if (argc==2 && std::strcmp(argv[1],"--xaudio")==0) {
        CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        const HMODULE module=LoadLibraryExW(L"xaudio2_9.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        using Create=HRESULT(WINAPI*)(IXAudio2**,UINT32,UINT32,void*);
        const auto create=reinterpret_cast<Create>(resolve_xaudio2_export(module,"CreateXAudio2Object"));
        check(create && !resolve_xaudio2_export(GetModuleHandleW(L"kernel32.dll"),"CreateXAudio2Object") &&
            !resolve_xaudio2_export(module,MAKEINTRESOURCEA(1)),"audio factory binding rejects a foreign module and ordinal");
        ComPtr<IXAudio2> engine;
        if (!create || FAILED(create(&engine,0,0x10,nullptr))) return 1;
        IXAudio2* rejected=engine.Get();
        check(create(&rejected,0x80000000,0x10,nullptr)==E_NOTIMPL && !rejected,"unknown Xbox audio flags fail without an engine");
        for(UINT32 processor : {0x10u,0xffffffffu}) {
            ComPtr<IXAudio2> software;
            check(create(&software,0x400,processor,nullptr)==S_OK && software,
                  "Xbox software audio flag accepts explicit and ANY logical processor with a real host engine");
        }
        check(create(&rejected,0x400,0,nullptr)==E_NOTIMPL && !rejected &&
              create(&rejected,0x400,0x10,reinterpret_cast<void*>(1))==E_NOTIMPL && !rejected,
              "software audio still rejects an empty processor mask and unimplemented device parameters");
        IXAudio2MasteringVoice* master=nullptr;
        HRESULT hr=engine->CreateMasteringVoice(&master,0,0,0,nullptr,nullptr,AudioCategory_GameEffects);
        check(SUCCEEDED(hr) && master,"real host endpoint accepts the Xbox mastering mix");
        if (!master) return 1;
        XAUDIO2_VOICE_DETAILS details{};
        master->GetVoiceDetails(&details);
        check(details.InputChannels==8 && details.InputSampleRate==48000,"Xbox default mix keeps eight channels at 48 kHz");
        struct Callback final : IXAudio2VoiceCallback {
            HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            std::atomic<void*> context{nullptr};
            std::atomic<HRESULT> error{S_OK};
            ~Callback(){if(done) CloseHandle(done);}
            void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
            void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
            void STDMETHODCALLTYPE OnStreamEnd() override {}
            void STDMETHODCALLTYPE OnBufferStart(void*) override {}
            void STDMETHODCALLTYPE OnBufferEnd(void* value) override {context=value;SetEvent(done);}
            void STDMETHODCALLTYPE OnLoopEnd(void*) override {}
            void STDMETHODCALLTYPE OnVoiceError(void*,HRESULT value) override {error=value;SetEvent(done);}
        } callback;
        WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT,8,44100,44100*32,32,32,0};
        IXAudio2SourceVoice* source=nullptr;
        hr=engine->CreateSourceVoice(&source,&format,0,2,&callback,nullptr,nullptr);
        check(SUCCEEDED(hr) && source,"Sonic eight-channel float source uses the real host mixer");
        if (source) {
            std::array<float,128*8> silence{};
            XAUDIO2_BUFFER buffer{};
            buffer.AudioBytes=sizeof silence; buffer.pAudioData=reinterpret_cast<const BYTE*>(silence.data()); buffer.pContext=&buffer;
            hr=source->SubmitSourceBuffer(&buffer,nullptr);
            if (SUCCEEDED(hr)) hr=source->Start(0,0);
            check(SUCCEEDED(hr) && WaitForSingleObject(callback.done,2000)==WAIT_OBJECT_0 &&
                callback.error==S_OK && callback.context==&buffer,"native processing completes with the original callback context");
            XAUDIO2_VOICE_STATE state{};
            source->GetState(&state,0);
            check(!state.BuffersQueued && state.SamplesPlayed==128,"real source sample clock consumes every queued frame");
            source->Stop(0,0); source->DestroyVoice();
        }
        master->DestroyVoice(); engine.Reset();
        if(module) FreeLibrary(module);
        CoUninitialize();
        return failures ? 1 : 0;
    }
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(initialized)) return 1;
    ComPtr<Backend> host; host.Attach(new Backend);
    ComPtr<TitleAudioEnumerator> title;
    check(wrap_audio_enumerator(host.Get(), __uuidof(TitleAudioEnumerator), reinterpret_cast<void**>(title.GetAddressOf())) == S_OK,
          "Xbox IID is supported by the host adapter");
    if (!title) return 1;
    UINT32 a = 0, b = 0;
    check(title->GetChannelCounts(&a, &b) == S_OK && a == 2 && b == 2, "channel counts come from the backend format");
    check(title->GetChannelCounts(nullptr, &b) == E_POINTER, "channel outputs validated");
    host->failure = E_ACCESSDENIED;
    check(title->GetChannelCounts(&a, &b) == E_ACCESSDENIED && !a && !b, "host errors preserved without fabricated channels");
    host->failure = S_OK;
    ComPtr<Handler> handler; handler.Attach(new Handler);
    if (!handler->event) return 1;
    host->registration_failure = E_ACCESSDENIED;
    check(title->RegisterChannelCallback(handler.Get()) == E_ACCESSDENIED, "native registration failure propagates");
    host->registration_failure = S_OK;
    check(title->RegisterChannelCallback(nullptr) == E_POINTER, "null channel handler rejected");
    check(title->RegisterChannelCallback(handler.Get()) == S_OK, "handler retained and notifications subscribed");
    check(title->RegisterChannelCallback(handler.Get()) == S_FALSE, "duplicate registration does not duplicate events");
    host->change(6);
    check(WaitForSingleObject(handler->event, 2000) == WAIT_OBJECT_0 && handler->first == 6 && handler->second == 6,
          "native topology change dispatches actual channel counts asynchronously");
    check(title->GetChannelCounts(&a, &b) == S_OK && a == 6 && b == 6, "query observes the changed device format");
    host->unregistration_failure = E_ACCESSDENIED;
    check(title->UnregisterChannelCallback(handler.Get()) == E_ACCESSDENIED, "native unregister failure propagates");
    host->change(8);
    check(WaitForSingleObject(handler->event, 2000) == WAIT_OBJECT_0 && handler->first == 8,
          "failed removal preserves the active handler for retry");
    host->unregistration_failure = S_OK;
    check(title->UnregisterChannelCallback(handler.Get()) == S_OK, "channel handler removed");
    check(title->UnregisterChannelCallback(handler.Get()) == S_FALSE, "unknown handler removal reports absence");
    host->change(2);
    check(WaitForSingleObject(handler->event, 100) == WAIT_TIMEOUT, "removed handler receives no later topology event");
    title.Reset(); handler.Reset(); host.Reset();
    CoUninitialize();
    return failures ? 1 : 0;
}
