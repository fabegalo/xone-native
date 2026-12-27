// SPDX-License-Identifier: BSD-3-Clause
#include "renderer.h"

#include "command_stream.h"
#include "formats.h"
#include "write_watch.h"
#include "../../era/kernel/era_lz.h"
#include "../../era/memory/era_memory.h"
#include "../xg/layout.h"
#include "../../era/services/era_winrt_classes.h"
#include "../device/native_device.h"
#include "../pipeline/compiler.h"
#include "../presentation/era_display.h"
#include "../presentation/present_clock.h"
#include "../shaders/era_shader_translation.h"

#include <d3d11.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <span>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <wrl/implements.h>

#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <intrin.h>

namespace xboxone::era::graphics::original {
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT64 page_bytes = 4u << 20;
constexpr UINT view_count = 500000, sampler_count = 2048, kept_view_count = 65536;
constexpr UINT64 scratch_bytes = 16u << 20;
float number(Word value) { float out; std::memcpy(&out, &value, 4); return out; }
UINT64 mix(UINT64 hash, UINT64 value) { hash = (hash * 0xFF51AFD7ED558CCDull ^ value) * 0x9E3779B97F4A7C15ull; return hash ^ (hash >> 32); } // the order counts
UINT64 hash_memory(const void* data, SIZE_T bytes) {
    UINT64 lanes[4]{1, 2, 3, 4};
    const auto* at = static_cast<const std::uint8_t*>(data);
    SIZE_T i = 0;
    for (; i + 32 <= bytes; i += 32) for (int k = 0; k < 4; ++k) { UINT64 v; std::memcpy(&v, at + i + k * 8, 8); lanes[k] = (_rotl64(lanes[k], 29) ^ v) * 0x9E3779B97F4A7C15ull; }
    UINT64 out = bytes;
    for (; i < bytes; ++i) out = mix(out, at[i]);
    for (const UINT64 lane : lanes) out = mix(out, lane);
    return out;
}

// Tables may still name memory the title has given back; its GPU would only fail on a texel really read there.
template <class Read> bool still_there(const Read& read) {
    __try { read(); return true; } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return false; }
}
// The same over whatever part of the range is there: a title may give memory only to the levels it has loaded.
bool hash_present(const std::uint8_t* data, SIZE_T bytes, UINT64& hash) {
    constexpr SIZE_T page = 65536;
    bool any = false;
    hash = bytes;
    for (SIZE_T at = 0; at < bytes;) {
        const SIZE_T step = (std::min)(bytes - at, page - reinterpret_cast<UINT64>(data + at) % page);
        UINT64 part = 0;
        if (still_there([&] { part = hash_memory(data + at, step); })) { hash = mix(hash, part); any = true; at += step; continue; }
        MEMORY_BASIC_INFORMATION gap{};
        VirtualQuery(data + at, &gap, sizeof gap);
        const auto end = reinterpret_cast<const std::uint8_t*>(gap.BaseAddress) + gap.RegionSize;
        hash = mix(hash, at);
        at = gap.State != MEM_COMMIT && end > data + at + step ? SIZE_T(end - data) : at + step;
    }
    return any;
}
// Windows takes about half a millisecond to give a texture memory of its own, and titles bring dozens in one frame.
// Small ones share larger pieces; a texture gives its place back when Direct3D 12 lets go of it.
class TextureRoom : public std::enable_shared_from_this<TextureRoom> {
    static constexpr UINT64 piece_bytes = 64u << 20, unit = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    static constexpr GUID place_id{0x5d0b6f0e, 0x3c55, 0x4a0b, {0x9a, 0x41, 0x7e, 0x0c, 0x52, 0x66, 0x1d, 0x93}};
    struct Piece {
        ComPtr<ID3D12Heap> heap;
        std::map<UINT64, UINT64> free{{0, piece_bytes}}; // start and end
        bool take(UINT64 bytes, UINT64& at) {
            const auto fits = std::ranges::find_if(free, [&](const auto& gap) { return gap.second - gap.first >= bytes; });
            if (fits == free.end()) return false;
            const UINT64 end = fits->second;
            at = fits->first;
            free.erase(fits);
            if (at + bytes < end) free.emplace(at + bytes, end);
            return true;
        }
        bool empty() const { return free.size() == 1 && free.begin()->second - free.begin()->first == piece_bytes; }
        void give(UINT64 at, UINT64 end) {
            auto next = free.upper_bound(at);
            if (next != free.end() && next->first == end) { end = next->second; next = free.erase(next); }
            if (next != free.begin() && std::prev(next)->second == at) std::prev(next)->second = end; else free.emplace(at, end);
        }
    };
    struct Place final : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
        std::shared_ptr<TextureRoom> room; std::shared_ptr<Piece> piece; UINT64 at = 0, end = 0;
        ~Place() override {
            if (!piece) return;
            const std::lock_guard lock(room->guard);
            piece->give(at, end);
            if (piece->empty() && std::ranges::count_if(room->pieces, [](const auto& p) { return p->empty(); }) > 1) std::erase(room->pieces, piece);
        }
    };
    const D3D12_HEAP_FLAGS kind;
    const std::function<void(std::function<void()>)> later; // for the piece after this one
    std::mutex guard;
    std::vector<std::shared_ptr<Piece>> pieces;
    bool more = false; // on its way
    std::shared_ptr<Piece> open(ID3D12Device* device) const {
        const auto piece = std::make_shared<Piece>();
        D3D12_HEAP_DESC heap{piece_bytes};
        heap.Properties.Type = D3D12_HEAP_TYPE_DEFAULT; heap.Flags = kind | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED; // what uses it fills all of it first
        return SUCCEEDED(device->CreateHeap(&heap, IID_PPV_ARGS(&piece->heap))) ? piece : nullptr;
    }
public:
    TextureRoom(D3D12_HEAP_FLAGS flags, std::function<void(std::function<void()>)> post) : kind(flags), later(std::move(post)) {}
    ComPtr<ID3D12Resource> texture(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc) { // empty: it needs memory of its own
        const auto size = device->GetResourceAllocationInfo(0, 1, &desc);
        if (size.SizeInBytes > piece_bytes / 4 || size.Alignment > unit) return {};
        const UINT64 bytes = (size.SizeInBytes + unit - 1) / unit * unit;
        const auto place = Microsoft::WRL::Make<Place>();
        if (!place) return {};
        {
            const std::lock_guard lock(guard);
            for (const auto& known : pieces) if (known->take(bytes, place->at)) { place->piece = known; break; }
            if (!place->piece) {
                const auto piece = open(device);
                if (!piece) return {};
                piece->take(bytes, place->at);
                pieces.push_back(place->piece = piece);
            }
            UINT64 left = 0;
            for (const auto& known : pieces) for (const auto& [from, to] : known->free) left += to - from;
            if (left < piece_bytes / 2 && !std::exchange(more, true)) later([self = shared_from_this(), device = ComPtr<ID3D12Device>(device)] {
                auto piece = self->open(device.Get());
                const std::lock_guard lock(self->guard);
                if (piece) self->pieces.push_back(std::move(piece));
                self->more = false;
            });
            place->end = place->at + bytes;
            place->room = shared_from_this();
        }
        ComPtr<ID3D12Resource> out;
        if (FAILED(device->CreatePlacedResource(place->piece->heap.Get(), place->at, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out))) ||
            FAILED(out->SetPrivateDataInterface(place_id, place.Get()))) return {};
        return out;
    }
};
struct TitleBlock;
struct Shape { // of a texture, as commands name it
    UINT64 address = 0;
    Word width = 0, height = 0, depth = 1, layers = 1, levels = 1, samples = 1, tile_mode = 0;
    Format format;
    bool volume = false, line = false, depth_target = false, swapped = false; // line: one-dimensional; swapped: blue is stored first
};
struct Surface : Shape { // one texture of the title, wherever commands name it
    Surface() = default;
    explicit Surface(const Shape& shape) : Shape(shape) {}
    ComPtr<ID3D12Resource> image;
    std::vector<D3D12_RESOURCE_STATES> states;
    TitleTextureLayout layout;
    bool in_memory = false;  // layout is usable
    bool gpu_owned = false; // the GPU wrote it: title memory no longer holds the contents
    UINT64 seen = 0, memory_shape = 0; // when the memory was last looked at for writes of the title
    std::vector<std::pair<TitleBlock*, UINT64>> memory; // the pieces it lies in, with their serial numbers
    std::vector<UINT64> level_places; // where the levels below the first are, when others may name them
    UINT64 checked = 0, contents = 0, fingerprint = 0, owned = 0; // fingerprint: of the memory below when the GPU last wrote
    UINT64 used = 0; // the last frame that named it
    UINT64 drawn = 0; // orders what the GPU wrote
    bool newest = false; // of the textures at its address, the one the GPU wrote last
    bool owed = false; // the GPU wrote it in this batch, and the title's memory gets that too
    std::shared_ptr<std::atomic<UINT64>> arrived; // the fingerprint of the memory when it did, 0 until then
    bool linear() const { return tile_mode == 8 || tile_mode == 31; }
    bool released = false; // the title gave its memory back
    std::map<UINT64, D3D12_CPU_DESCRIPTOR_HANDLE> targets;
    struct Twin { Word width = 0, height = 0; ComPtr<ID3D12Resource> image; std::vector<D3D12_RESOURCE_STATES> states; Format format; std::map<UINT64, D3D12_CPU_DESCRIPTOR_HANDLE> targets; } twin; // the same texels as another format: titles go back and forth
    UINT subresource(UINT level, UINT layer) const { return level + layer * levels; }
};
struct Binding { D3D_SHADER_INPUT_TYPE type; UINT slot, stride; D3D_SRV_DIMENSION dimension; bool compare; D3D_RESOURCE_RETURN_TYPE returns; };
// Made by whichever thread is free; who needs it waits, or makes it itself when nobody began.
class Once {
public:
    template <class Make> void make(const Make& how) {
        int before = waiting;
        if (!state.compare_exchange_strong(before, making)) return;
        how();
        state.store(done, std::memory_order_release);
        state.notify_all();
    }
    void wait() const { if (state.load(std::memory_order_acquire) != done) state.wait(making, std::memory_order_acquire); }
private:
    enum { waiting, making, done };
    std::atomic<int> state{waiting};
};
struct Shader {
    UINT64 id = 0; // 0: Direct3D 12 cannot have it
    std::shared_ptr<const ShaderSource> source;
    Once ready;
    std::vector<std::uint8_t> code;
    std::vector<Binding> constants, inputs, outputs, samplers; // b, t, u, s
    std::deque<std::string> names;
    std::vector<D3D11_SIGNATURE_PARAMETER_DESC> takes, gives; // from the stage before, to the next
    std::vector<D3D12_INPUT_ELEMENT_DESC> attributes; // what a vertex program reads, as if nothing were bound
    std::vector<UINT> attribute_registers;
};
struct Layout { // root signature of the shaders of a draw
    ComPtr<ID3D12RootSignature> root;
    PerStage<int> constants{}, inputs{}, outputs{}, samplers{}; // first parameter by shader; a compute program has the first place
    bool constants_in_tables = false; // more of them than the signature has room for
};
struct Access { UINT64 read = 0, written = 0; }; // counted by the moments of a list
struct Block { // memory
    D3D12_GPU_VIRTUAL_ADDRESS place = 0; // of the buffer, once it was asked for
    UINT64 size = 0;
    ComPtr<ID3D12Resource> buffer;
    UINT64 bytes = 0, list = 0; // list: the last one that used it
    Access access;
};
constexpr UINT64 part_bytes = WriteWatch::part_bytes;
struct TitleBlock : Block { // a piece of the title's memory, and what the graphics card holds of it
    struct Part {
        UINT64 looked = 0, written = 0, copied = 0; // when; looked: only where Windows notes nothing; copied: 0 while the card has no copy that holds
        UINT64 tried = 0, next_try = 0; // the frame in which it may be found worth copying
        Word patience = 1; // frames until then; longer for what the title keeps writing
        bool gpu = false; // the GPU writes here
    };
    UINT64 address = 0, serial = 0;
    bool watched = false; // Windows notes the title's writes
    std::vector<Part> parts;
    std::unique_ptr<WriteWatch::Cluster[]> clusters; // of parts, while watched
    std::unique_ptr<Block> copy;
    struct Room { std::atomic<bool> made{false}; ComPtr<ID3D12Resource> buffer; };
    std::shared_ptr<Room> room; // for the copy, while another thread makes it
    std::size_t cluster_count() const { return clusters ? std::size_t((bytes + WriteWatch::cluster_bytes - 1) / WriteWatch::cluster_bytes) : 0; }
};
struct Pipeline {
    std::function<void(ComPtr<ID3D12PipelineState>&)> build;
    ID3D12PipelineState* get() { make(); ready.wait(); return made.Get(); }
    void make() { ready.make([this] { std::exchange(build, nullptr)(made); }); }
private:
    Once ready;
    ComPtr<ID3D12PipelineState> made;
};
struct Work { // of other threads, that a batch waits for before it goes to the GPU
    std::atomic<UINT> left{0};
    void begin() { left.fetch_add(1, std::memory_order_relaxed); }
    void end() { if (left.fetch_sub(1, std::memory_order_acq_rel) == 1) left.notify_all(); }
    bool finished() const { return !left.load(std::memory_order_acquire); }
    void wait() const { for (UINT now; (now = left.load(std::memory_order_acquire)) != 0;) left.wait(now, std::memory_order_acquire); }
};
struct Returning { // to the title's memory
    TitleTextureLayout layout;
    UINT64 address = 0;
    ComPtr<ID3D12Resource> room;
    struct Part { UINT64 offset; UINT subresource, row_pitch, slice_pitch; };
    std::vector<Part> parts;
    std::shared_ptr<std::atomic<UINT64>> arrived;
};
struct Batch {
    ComPtr<ID3D12CommandAllocator> allocator;
    std::shared_ptr<Work> work; // none so far when empty
    std::vector<ComPtr<ID3D12Resource>> pages;
    std::vector<ComPtr<IUnknown>> kept;
    std::vector<std::unique_ptr<Block>> scratch;
    std::vector<MemoryWrite> writes;
    std::vector<Returning> returning;
    std::vector<ComPtr<ID3D12Resource>> uploads; // larger than a page
    UINT views = 0;
    UINT64 value = 0, serial = 0;
};
constexpr bool read_only(D3D12_RESOURCE_STATES state) {
    return !(state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST));
}
} // namespace

struct Renderer::Device {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12DescriptorHeap> views, samplers, targets, depths;
    UINT view_step = 0, sampler_step = 0, target_step = 0, depth_step = 0;
    UINT next_view = 0, next_sampler = 0, next_target = 0, next_depth = 0;
    UINT64 submitted = 0, frame = 1;
    std::unique_ptr<Batch> batch;
    bool recording = false;
    std::atomic<bool> broken{false};
    ComPtr<ID3D12Resource> counters; // the memory all shaders share
    D3D12_RESOURCE_STATES counters_state = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12Resource> zero; // read where the title bound nothing

    ComPtr<ID3D12Resource> page; std::uint8_t* page_data = nullptr; UINT64 page_used = page_bytes;

    // Finished batches: a thread of its own tells the title what the GPU has done.
    std::mutex guard;
    std::condition_variable wake;
    std::deque<std::unique_ptr<Batch>> waiting;
    std::vector<std::unique_ptr<Batch>> free_batches;
    std::vector<ComPtr<ID3D12Resource>> free_pages;
    std::atomic<ULONGLONG> page_taken{0}; // when, in milliseconds
    std::atomic<UINT> live_views{0};
    bool stopping = false, retiring_batch = false; // a finished batch still holds what it used
    std::thread finisher, opener;

    struct Place : std::vector<std::unique_ptr<Surface>> { UINT64 shape = 0; }; // shape: grows when one of them is made or made anew
    std::map<UINT64, Place> surfaces; // by address
    struct Level { Surface* surface; UINT level; };
    std::unordered_map<UINT64, std::vector<Level>> levels; // by the address of a level below the first, which commands may name by itself
    // Views of what programs read, ready to be copied to the heap programs see.
    struct ViewKey {
        std::array<Word, 8> words{};
        UINT64 kind = 0;
        bool operator==(const ViewKey&) const = default;
    };
    struct ViewHash { std::size_t operator()(const ViewKey& key) const { UINT64 h = key.kind; for (unsigned i = 0; i < 8; i += 2) h = mix(h, key.words[i] | UINT64{key.words[i + 1]} << 32); return h; } };
    struct KnownView { UINT slot = 0; UINT64 shape = 0; const Place* place = nullptr; Surface* surface = nullptr; }; // place: none for buffers
    std::unordered_map<ViewKey, KnownView, ViewHash> known_views;
    ComPtr<ID3D12DescriptorHeap> kept_views;
    // Tables of such views programs already saw, usable again while the views are still in the heap.
    struct KnownTable {
        UINT64 at = 0, changes = 0, blocks_shape = 0; // at: on the clock of views_taken
        UINT count = 0;
        std::vector<std::pair<KnownView, bool>> textures; // and whether the title may write them
        struct Use { UINT64 address, bytes; TitleBlock* block; bool copied; };
        std::vector<Use> memory;
        UINT64 looked = 0, copies_shape = 0;
    };
    std::unordered_map<UINT64, KnownTable> known_tables, older_tables;
    KnownTable* known_table(UINT64 key) {
        if (const auto known = known_tables.find(key); known != known_tables.end()) return &known->second;
        auto older = older_tables.extract(key);
        return older ? &known_tables.insert(std::move(older)).position->second : nullptr;
    }
    void remember(UINT64 key, KnownTable table) { // thousands of them end at once, which another thread can do
        if (known_tables.size() > view_count / 16) pool.post([old = std::make_shared<std::unordered_map<UINT64, KnownTable>>(std::exchange(older_tables, std::exchange(known_tables, {})))] {});
        known_tables.insert_or_assign(key, std::move(table));
    }
    KnownTable* making = nullptr; // the table being made; none once it holds something that does not last
    UINT64 changes = 1, views_taken = 0; // changes: grows with every state, content or shape of a texture
    // How the current list uses title memory. One buffer is a whole block of it, shared by unrelated things that a draw
    // may read and write together, so there are no states here: one barrier covers all memory when an access needs it.
    ComPtr<IDXGIAdapter3> adapter;
    bool copies = false; // of title memory in the card's own
    std::array<TitleBlock*, 1024> block_places{}; // where some addresses were found in:
    std::map<UINT64, TitleBlock> blocks; // of title memory, by address, until the title gives them back
    struct Pending { UINT64 first, end, serial; };
    std::vector<Pending> pending; // of those, what batches on their way still write
    UINT64 batches = 0;
    std::atomic<UINT64> retired = 0; // the last batch the GPU finished and whose values are written
    std::map<UINT64, UINT64> gpu_written; // ranges shaders and copies wrote, by start
    std::vector<Access*> bound_to_read, bound_to_write; // by the draw being prepared
    UINT64 moment = 0, last_barrier = 0, lists = 0, blocks_shape = 0; // blocks_shape: grows when a block goes away
    UINT64 looks = 1, moves = 0, noted = 0, copies_shape = 0, block_serial = 0; // noted: orders what was found written; moves: grows when the copy engines wrote; looks: grows when the title may have written; copies_shape: when a copy stops holding
    std::vector<Surface*> owed;
    UINT64 drawings = 0;
    // Memory both processors see takes the driver milliseconds to make, so what batches are done with is used again.
    using Rooms = std::deque<ComPtr<ID3D12Resource>>;
    Rooms free_rooms, free_uploads; // to the processor, to the GPU
    static void keep_room(Rooms& rooms, ComPtr<ID3D12Resource> room) {
        constexpr UINT64 most = 256u << 20;
        rooms.push_back(std::move(room));
        for (UINT64 all = std::accumulate(rooms.begin(), rooms.end(), UINT64{0}, [](UINT64 sum, const auto& r) { return sum + r->GetDesc().Width; }); all > most && !rooms.empty(); rooms.pop_front()) all -= rooms.front()->GetDesc().Width;
    }
    ComPtr<ID3D12Resource> take_room(Rooms& rooms, UINT64 bytes) { // none when no old one fits
        const std::lock_guard lock(guard);
        const auto fits = std::ranges::find_if(rooms, [&](const auto& room) { const UINT64 has = room->GetDesc().Width; return has >= bytes && has <= (std::max)(bytes * 2, bytes + page_bytes); });
        if (fits == rooms.end()) return {};
        auto out = std::move(*fits);
        rooms.erase(fits);
        return out;
    }
    std::vector<std::unique_ptr<Block>> free_scratch; // memory for copies that live as long as a list
    UINT64 scratch_used = 0;
    struct Scratch { Block* block = nullptr; UINT64 offset = 0; };
    struct WholeCopy { Scratch from; UINT64 address, bytes; };
    std::vector<WholeCopy> returned; // written by the draw being prepared, to go back to title memory after it
    std::set<UINT64> cleared; // compression metadata that still says "cleared"
    std::unordered_map<UINT64, std::unique_ptr<Shader>> shaders;
    std::unordered_map<UINT64, std::unique_ptr<Layout>> layouts;
    std::unordered_map<UINT64, std::unique_ptr<Pipeline>> pipelines;
    std::unordered_map<UINT64, D3D12_GPU_DESCRIPTOR_HANDLE> sampler_tables;
    std::mutex report_guard;
    std::map<std::pair<std::string, UINT64>, UINT> reports;

    struct {
        Pipeline* pipeline = nullptr;
        ID3D12RootSignature* root = nullptr;
        UINT64 targets = 0;
        PerStage<UINT64> samplers{};
        D3D_PRIMITIVE_TOPOLOGY topology{};
        D3D12_VIEWPORT viewport{};
        D3D12_RECT area{};
        std::array<float, 4> factor{};
        bool placed = false, mixed = false; // the viewport and its area, the factor
    } now; // on the list

    ComPtr<IDXGISwapChain3> chain;
    UINT chain_width = 0, chain_height = 0;
    DisplayTransfer display;
    PresentClock clock;
    std::map<DXGI_FORMAT, MipmapTransfer> mipmaps; // by the target's format

    // Last, so that they end first: the threads that play the list and that prepare what it uses.
    WriteWatch watch;
    PipelineCompiler compiler, pool, translator{2}; // apart: a pipeline can take the driver half a second, and textures cannot wait for that; thousands of shaders come at once
    CommandStream list;

    void report(const char* what, UINT64 detail) {
        broken = true;
        const std::lock_guard lock(report_guard);
        if (reports[{what, detail}]++ == 0) std::fprintf(stderr, "xone-era: original driver: unsupported %s 0x%llX\n", what, detail);
    }
    bool check(HRESULT hr, const char* what) {
        if (FAILED(hr)) { report(what, static_cast<UINT>(hr)); if (device) describe_lost_device(device.Get()); }
        return SUCCEEDED(hr);
    }

    Device() {
        if (!check(create_native_device(&device), "graphics device")) return;
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof options)) || !options.EnhancedBarriersSupported) { check(DXGI_ERROR_UNSUPPORTED, "graphics card without enhanced barriers"); return; }
        ComPtr<IDXGIFactory4> factory;
        D3D12_FEATURE_DATA_ARCHITECTURE kind{};
        copies = SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &kind, sizeof kind)) && !kind.UMA;
        const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
        check(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)), "command queue");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        const auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool visible, ComPtr<ID3D12DescriptorHeap>& out, UINT& step) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
            check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&out)), "descriptor heap");
            step = device->GetDescriptorHandleIncrementSize(type);
        };
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, view_count, true, views, view_step);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kept_view_count, false, kept_views, view_step);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, sampler_count, true, samplers, sampler_step);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16384, false, targets, target_step);
        heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4096, false, depths, depth_step);
        ComPtr<ID3D12Device4> newer;
        ComPtr<ID3D12GraphicsCommandList7> made;
        if (!check(device.As(&newer), "command list") || !check(newer->CreateCommandList1(0, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_FLAG_NONE, IID_PPV_ARGS(&made)), "command list")) return;
        list.start(std::move(made));
        finisher = std::thread([this] { finish(); });
        opener = std::thread([this] { open_memory(); });
        if (!broken) zero = buffer(65536, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    }
    ~Device() {
        if (!finisher.joinable()) return;
        list.stop();
        compiler.stop();
        pool.stop();
        translator.stop();
        { const std::lock_guard lock(guard); stopping = true; }
        wake.notify_all();
        finisher.join();
        opener.join();
    }
    // New title memory is opened while the title still fills it, not when the first draw needs it. A new scene also
    // fills tens of pages within one frame, and each takes the driver milliseconds to make. They are made in quiet
    // moments: made while others are needed, they only hold up what else the driver makes for the scene.
    void open_memory() {
        constexpr SIZE_T spare_pages = 48;
        constexpr ULONGLONG age = 500, pause = 50; // milliseconds
        UINT64 seen = 0;
        ULONGLONG until = 0;
        for (std::unique_lock lock(guard); !wake.wait_for(lock, std::chrono::milliseconds(pause), [&] { return stopping; });) {
            const ULONGLONG time = GetTickCount64();
            if (const UINT64 shape = title_memory_shape(); shape != seen) { seen = shape; until = time + age + 2 * pause; }
            if (time > until && free_pages.size() < spare_pages && time - page_taken.load(std::memory_order_relaxed) > age) {
                lock.unlock();
                auto made = buffer(page_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                lock.lock();
                if (made) free_pages.push_back(std::move(made));
            }
            if (time > until) continue;
            lock.unlock();
            for (std::uintptr_t from = 0; prepare_title_memory_buffer(from, device.Get(), age);) std::this_thread::yield();
            lock.lock();
        }
    }
    void finish() {
        std::unique_lock lock(guard);
        for (;;) {
            wake.wait(lock, [&] { return stopping || !waiting.empty(); });
            if (waiting.empty()) return;
            auto done = std::move(waiting.front());
            waiting.pop_front();
            retiring_batch = true;
            lock.unlock();
            if (fence->GetCompletedValue() < done->value) (void)fence->SetEventOnCompletion(done->value, nullptr); // waits
            _mm_sfence();
            for (const auto& back : done->returning) put_back(back);
            for (const auto& write : done->writes) {
                if (write.wide) *reinterpret_cast<volatile UINT64*>(write.address) = write.clock ? __rdtsc() : write.value;
                else *reinterpret_cast<volatile UINT32*>(write.address) = static_cast<UINT32>(write.value);
            }
            values_written.fetch_add(done->writes.size(), std::memory_order_release);
            done->writes.clear(); done->kept.clear();
            live_views -= done->views; done->views = 0;
            lock.lock();
            for (auto& used : done->pages) free_pages.push_back(std::move(used));
            done->pages.clear();
            for (auto& used : done->scratch) free_scratch.push_back(std::move(used));
            if (free_scratch.size() > 32) free_scratch.erase(free_scratch.begin(), free_scratch.end() - 32);
            done->scratch.clear();
            for (auto& back : done->returning) keep_room(free_rooms, std::move(back.room));
            for (auto& used : done->uploads) keep_room(free_uploads, std::move(used));
            done->returning.clear(); done->uploads.clear();
            retiring_batch = false;
            retired = done->serial;
            free_batches.push_back(std::move(done));
            wake.notify_all();
        }
    }

    ComPtr<ID3D12Resource> buffer(UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, bool writable = false, bool states = false) { // states: its owner keeps them; else see order()
        const D3D12_HEAP_PROPERTIES heap{type};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = bytes; desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (writable) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> out;
        if (type != D3D12_HEAP_TYPE_DEFAULT || states) check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)), "buffer");
        else if (ComPtr<ID3D12Device10> newer; check(device.As(&newer), "buffer")) {
            const D3D12_RESOURCE_DESC1 newer_desc{desc.Dimension, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, desc.Layout, desc.Flags};
            check(newer->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &newer_desc, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&out)), "buffer");
        }
        return out;
    }

    CommandStream* record() {
        if (recording) return &list;
        if (!batch) take_batch();
        list.add([this, allocator = batch->allocator.Get()](CommandStream::Player& player) { check(player.list->Reset(allocator, nullptr), "command list"); player.begin(); });
        recording = true;
        now = {};
        ++lists; forget_bound(); moment = last_barrier = 0; scratch_used = scratch_bytes;
        ID3D12DescriptorHeap* heaps[]{views.Get(), samplers.Get()};
        list.SetDescriptorHeaps(2, heaps);
        return &list;
    }
    void take_batch() {
        const std::lock_guard lock(guard);
        if (free_batches.empty()) {
            batch = std::make_unique<Batch>();
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&batch->allocator)), "command allocator");
        } else { batch = std::move(free_batches.back()); free_batches.pop_back(); batch->allocator->Reset(); }
        batch->serial = ++batches;
    }
    void flush() {
        for (Surface* const s : std::exchange(owed, {})) { s->owed = false; if (s->gpu_owned && s->in_memory) bring_back(*s); }
        if (!batch || (!recording && batch->writes.empty())) return;
        if (recording) {
            list.add([this, value = ++submitted, work = std::move(batch->work)](CommandStream::Player& player) {
                if (work) work->wait(); // what it copies from is being filled
                check(player.list->Close(), "command list");
                ID3D12CommandList* closed[]{player.list};
                queue->ExecuteCommandLists(1, closed);
                check(queue->Signal(fence.Get(), value), "queue signal");
                if (const HRESULT lost = device->GetDeviceRemovedReason(); FAILED(lost)) check(lost, "device removal");
            });
            recording = false;
        }
        batch->value = submitted;
        { const std::lock_guard lock(guard); waiting.push_back(std::move(batch)); }
        wake.notify_all();
        list.publish();
    }
    void wait() {
        flush();
        std::unique_lock lock(guard);
        wake.wait(lock, [&] { return waiting.empty() && !retiring_batch; });
    }

    struct Upload { ID3D12Resource* resource; UINT64 offset; std::uint8_t* data; D3D12_GPU_VIRTUAL_ADDRESS address() const { return resource->GetGPUVirtualAddress() + offset; } };
    Upload upload(UINT64 bytes, UINT64 alignment) {
        record();
        if (bytes > page_bytes) {
            auto own = take_room(free_uploads, bytes);
            if (!own) own = buffer((bytes + page_bytes - 1) / page_bytes * page_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* data = nullptr;
            own->Map(0, nullptr, &data);
            batch->uploads.push_back(own);
            return {own.Get(), 0, static_cast<std::uint8_t*>(data)};
        }
        page_used = (page_used + alignment - 1) / alignment * alignment;
        if (page_used + bytes > page_bytes || !page || batch->pages.empty() || batch->pages.back() != page) {
            { const std::lock_guard lock(guard); page = nullptr; if (!free_pages.empty()) { page = std::move(free_pages.back()); free_pages.pop_back(); } }
            if (!page) page = buffer(page_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* data = nullptr;
            page->Map(0, nullptr, &data);
            page_data = static_cast<std::uint8_t*>(data);
            batch->pages.push_back(page);
            page_used = 0;
            page_taken.store(GetTickCount64(), std::memory_order_relaxed);
        }
        const Upload out{page.Get(), page_used, page_data + page_used};
        page_used += bytes;
        return out;
    }
    UINT take_views(UINT count) {
        record();
        while (live_views + count > view_count / 2) { wait(); record(); }
        if (next_view + count > view_count) { views_taken += view_count - next_view; next_view = 0; } // half the heap is never in use, so the start is free
        const UINT at = next_view;
        next_view += count; views_taken += count; live_views += count; batch->views += count;
        return at;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE view_cpu(UINT at) { auto h = views->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T{at} * view_step; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE view_gpu(UINT at) { auto h = views->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64{at} * view_step; return h; }

    // ---- title memory
    struct Memory { ID3D12Resource* resource = nullptr; UINT64 offset = 0, size = 0; D3D12_GPU_VIRTUAL_ADDRESS place = 0; D3D12_GPU_VIRTUAL_ADDRESS address() const { return place + offset; } }; // the batch keeps the buffer
    TitleBlock* block_at(UINT64 address) {
        auto& place = block_places[(address >> 16) % block_places.size()];
        if (place && address - place->address < place->bytes) return place;
        const auto block = blocks.upper_bound(address);
        if (block == blocks.begin() || address - std::prev(block)->first >= std::prev(block)->second.bytes) return nullptr;
        return place = &std::prev(block)->second;
    }
    TitleBlock& add_block(UINT64 address, UINT64 bytes, bool watched) {
        if (const auto old = blocks.find(address); old != blocks.end()) { watch.forget(old->second.clusters.get(), old->second.cluster_count()); move_blocks(address, old->second.bytes); blocks.erase(old); ++blocks_shape; block_places = {}; }
        TitleBlock& block = blocks[address];
        block.address = address; block.bytes = bytes; block.watched = watched; block.serial = ++block_serial;
        block.parts.resize((bytes + part_bytes - 1) / part_bytes);
        if (watched) {
            block.clusters = std::make_unique<WriteWatch::Cluster[]>((bytes + WriteWatch::cluster_bytes - 1) / WriteWatch::cluster_bytes);
            for (std::size_t i = 0; i < block.cluster_count(); ++i) { auto& c = block.clusters[i]; c.address = address + i * WriteWatch::cluster_bytes; c.bytes = (std::min)(WriteWatch::cluster_bytes, address + bytes - c.address); }
        }
        for (const auto& [first, end] : gpu_written) if (first < address + bytes && end > address) mark_gpu(first, end);
        return block;
    }
    bool import(TitleBlock*& block, UINT64 address) {
        if (block && block->buffer) return true;
        ComPtr<ID3D12Resource> buffer;
        UINT64 offset = 0;
        const HRESULT hr = title_memory_buffer(reinterpret_cast<const void*>(address), device.Get(), buffer, offset);
        if (FAILED(hr)) { report("GPU use of unknown memory", address); return false; }
        if (!block) {
            TitleMemoryBlock known;
            const bool watched = title_memory_block(address, address + 1, known) && known.address == address - offset && known.watched;
            block = &add_block(address - offset, buffer->GetDesc().Width, watched);
        }
        block->buffer = std::move(buffer);
        return true;
    }
    // Notes what the title wrote to some parts since the last time.
    void look(TitleBlock& block, std::size_t first, std::size_t end) {
        const auto wrote = [&](TitleBlock::Part& part) { part.written = noted; drop_copy(part); };
        if (!block.clusters) {
            ++noted;
            for (auto i = first; i < end; ++i) if (auto& part = block.parts[i]; part.looked != looks) { part.looked = looks; wrote(part); }
            return;
        }
        for (std::size_t i = first / WriteWatch::parts; i * WriteWatch::parts < end; ++i) if (auto written = watch.take(block.clusters[i], looks)) {
            ++noted;
            for (; written; written &= written - 1) if (const auto at = i * WriteWatch::parts + std::countr_zero(written); at < block.parts.size()) wrote(block.parts[at]);
        }
    }
    // The console's GPU reads its memory as fast as any; a graphics card reads the computer's much slower than its own.
    // So it gets copies of what the title leaves alone. Whether the copies of a range hold now, made if they are due.
    bool copied(TitleBlock& block, UINT64 offset, UINT64 bytes) {
        if (!copies || !block.watched || !bytes || offset + bytes > block.bytes) return false;
        const std::size_t first = offset / part_bytes, end = (offset + bytes - 1) / part_bytes + 1;
        bool all = true, due = true;
        for (auto i = first; i < end; ++i) {
            const auto& part = block.parts[i];
            all = all && part.copied; due = due && !part.gpu && (part.copied || part.next_try <= frame);
        }
        if (!all && !due) return false;
        look(block, first, end);
        all = due = true;
        for (auto i = first; i < end; ++i) {
            auto& part = block.parts[i];
            if (part.copied) continue;
            all = false;
            if (part.next_try > frame) { due = false; continue; }
            // Unwritten since the last try: worth it.
            if (part.next_try && part.written <= part.tried) continue;
            if (part.next_try) part.patience = (std::min)(part.patience * 2, Word{64});
            part.tried = noted; part.next_try = frame + part.patience;
            due = false;
        }
        if (all || !due) return all;
        if (!block.copy) {
            if (!block.room) { // nothing waits for it: the title's own memory serves until then
                if (!room_for(block.bytes)) return false;
                block.room = std::make_shared<TitleBlock::Room>();
                pool.post([this, room = block.room, bytes = block.bytes] { room->buffer = buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON); room->made.store(true, std::memory_order_release); });
            }
            if (!block.room->made.load(std::memory_order_acquire)) return false;
            auto copy = std::make_unique<Block>();
            copy->bytes = block.bytes;
            copy->buffer = std::exchange(block.room, nullptr)->buffer;
            if (!copy->buffer) { copies = false; return false; }
            block.copy = std::move(copy);
        }
        TitleBlock* source = &block;
        if (!import(source, block.address)) return false;
        access(block, D3D12_RESOURCE_STATE_COPY_SOURCE);
        access(*block.copy, D3D12_RESOURCE_STATE_COPY_DEST);
        for (auto i = first; i < end;) {
            if (block.parts[i].copied) { ++i; continue; }
            auto last = i;
            for (; last < end && !block.parts[last].copied; ++last) { block.parts[last].copied = looks; block.parts[last].patience = 1; }
            list.CopyBufferRegion(block.copy->buffer.Get(), i * part_bytes, block.buffer.Get(), i * part_bytes, (std::min)(last * part_bytes, block.bytes) - i * part_bytes);
            i = last;
        }
        return true;
    }
    // Copies stay well within what Windows grants this program of the card's memory.
    bool room_for(UINT64 bytes) {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        return adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) && info.CurrentUsage + bytes < info.Budget / 8 * 7;
    }
    // bytes: how much of it is read, when that is known; only then a copy may stand in.
    bool memory(UINT64 address, D3D12_RESOURCE_STATES use, Memory& out, UINT64 bytes = 0) {
        address = place_of(address);
        TitleBlock* block = block_at(address);
        if (!import(block, address)) return false;
        out.offset = address - block->address;
        record();
        const bool stands_in = bytes && copied(*block, out.offset, bytes = (std::min)(bytes, block->bytes - out.offset));
        Block& from = stands_in ? *block->copy : *block;
        if (!from.place) { from.place = from.buffer->GetGPUVirtualAddress(); from.size = from.buffer->GetDesc().Width; }
        out.resource = from.buffer.Get(); out.place = from.place; out.size = from.size;
        if (making) making->memory.push_back({address, bytes, block, stands_in});
        access(from, use);
        return true;
    }
    void access(Block& block, D3D12_RESOURCE_STATES use) {
        record();
        if (block.list != lists) { block.list = lists; block.access = {}; batch->kept.push_back(block.buffer); }
        const bool writes = !read_only(use);
        if (block.access.written > last_barrier || (writes && block.access.read > last_barrier)) order();
        if (use == D3D12_RESOURCE_STATE_COPY_SOURCE || use == D3D12_RESOURCE_STATE_COPY_DEST) (writes ? block.access.written : block.access.read) = ++moment; // the copy follows at once
        else (writes ? bound_to_write : bound_to_read).push_back(&block.access);
    }
    void forget_bound() { bound_to_read.clear(); bound_to_write.clear(); }
    // Memory of the graphics card for the commands of this list alone.
    Scratch scratch(UINT64 bytes, UINT64 alignment) {
        record();
        if (bytes <= scratch_bytes) scratch_used = (scratch_used + alignment - 1) / alignment * alignment;
        if (bytes > scratch_bytes || scratch_used + bytes > scratch_bytes) {
            auto block = std::make_unique<Block>();
            const std::unique_lock lock(guard);
            const auto fits = std::ranges::find_if(free_scratch, [&](const auto& b) { return b->bytes >= bytes && b->bytes <= (std::max)(bytes * 2, scratch_bytes); });
            if (fits != free_scratch.end()) { block = std::move(*fits); free_scratch.erase(fits); block->list = 0; }
            else { block->bytes = (std::max)(bytes, scratch_bytes); block->buffer = buffer(block->bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true); }
            if (!block->buffer) return {};
            scratch_used = 0;
            batch->scratch.push_back(std::move(block));
        }
        const Scratch out{batch->scratch.back().get(), scratch_used};
        scratch_used += bytes;
        return out;
    }
    // The title gives a block of its memory back: nothing may hold on to it when this returns.
    void release(UINT64 address) {
        const auto block = blocks.find(address);
        if (block == blocks.end()) return;
        before_write(address, block->second.bytes);
        const auto buffer = std::move(block->second.buffer);
        const UINT64 limit = address + block->second.bytes;
        for (auto at = gpu_written.begin(); at != gpu_written.end() && at->first < limit;) { // new memory starts afresh
            const auto [first, end] = *at;
            if (end <= address) { ++at; continue; }
            at = gpu_written.erase(at);
            if (first < address) gpu_written.emplace(first, address);
            if (end > limit) gpu_written.emplace(limit, end);
        }
        laid_over(address, limit);
        watch.forget(block->second.clusters.get(), block->second.cluster_count());
        blocks.erase(block);
        for (auto at = surfaces.lower_bound(address); at != surfaces.end() && at->first < limit; ++at) for (auto& s : at->second) s->released = true;
        move_blocks(address, limit - address);
        ++blocks_shape; block_places = {};
        const auto uses = [&](const std::unique_ptr<Batch>& b) { return b && std::ranges::any_of(b->kept, [&](const auto& kept) { return kept.Get() == buffer.Get(); }); };
        if (!buffer) return;
        if (uses(batch)) flush();
        std::unique_lock lock(guard);
        if (std::ranges::any_of(waiting, uses) || retiring_batch) wake.wait(lock, [&] { return waiting.empty() && !retiring_batch; });
    }
    // Memory shaders and copies wrote: the title's own writes are not all that can change a texture there.
    void written_by_gpu(UINT64 first, UINT64 bytes) {
        UINT64 end = first + bytes;
        laid_over(first, end);
        const UINT64 serial = batch ? batch->serial : batches + 1;
        std::erase_if(pending, [&](const Pending& p) { return p.serial <= retired || (p.first == first && p.end == end); });
        pending.push_back({first, end, serial});
        auto at = gpu_written.upper_bound(first);
        if (at != gpu_written.begin() && std::prev(at)->second >= first) { --at; if (at->second >= end) return; first = at->first; }
        while (at != gpu_written.end() && at->first <= end) { end = (std::max)(end, at->second); at = gpu_written.erase(at); }
        gpu_written.emplace(first, end);
        mark_gpu(first, end);
    }
    void mark_gpu(UINT64 first, UINT64 end) { each_part(first, end, [&](TitleBlock::Part& part) { part.gpu = true; drop_copy(part); }); }
    void drop_copy(TitleBlock::Part& part) { if (part.copied) { part.copied = 0; ++copies_shape; } }
    template <class Change> void each_part(UINT64 first, UINT64 end, const Change& change) {
        auto block = blocks.upper_bound(first);
        if (block != blocks.begin()) --block;
        for (; block != blocks.end() && block->first < end; ++block)
            for (UINT64 at = (std::max)(first, block->first); at < end && at - block->first < block->second.bytes; at = at / part_bytes * part_bytes + part_bytes)
                change(block->second.parts[(at - block->first) / part_bytes]);
    }
    // The processor is about to read this memory: what the GPU still writes there has to arrive first.
    void settle(UINT64 first, UINT64 bytes) {
        if (std::ranges::any_of(pending, [&](const Pending& p) { return p.serial > retired && p.first < first + bytes && p.end > first; })) wait();
    }
    void order() {
        if (!recording) return; // lists wait for each other
        list.Barrier({D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COMMON});
        last_barrier = ++moment;
    }
    // The title may have written since the commands before.
    void look_again() {
        watch.begin(++looks);
        if (const UINT64 shape = title_esram_shape(); shape != esram_seen) {
            esram_seen = shape;
            esram_windows.clear();
            for (const auto& window : title_esram_windows()) esram_windows.push_back({window.first, window.bytes, window.place});
        }
    }
    UINT64 esram_seen = 0;
    std::atomic<UINT64> values_written{0}; // how many of the values the commands write are in memory
    // Pieces of the title's memory come and go while it plays; only what lies there has to find its piece again.
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> remaps; // the last ranges, remaps_before earlier ones are forgotten
    UINT64 remaps_before = 1, title_shape = 0;
    void move_blocks(UINT64 first, UINT64 bytes) { remaps.emplace_back(first, first + bytes); }
    // Whether that happened in a range since it was last asked about.
    bool moved(UINT64& seen, UINT64 first, UINT64 end) {
        if (title_memory_shape() != title_shape) title_shape = title_memory_changes(title_shape, remaps);
        if (remaps.size() > 2048) { remaps_before += remaps.size() - 1024; remaps.erase(remaps.begin(), remaps.end() - 1024); }
        const UINT64 before = std::exchange(seen, remaps_before + remaps.size());
        return before < remaps_before || std::any_of(remaps.begin() + std::ptrdiff_t(before - remaps_before), remaps.end(), [&](const auto& m) { return m.first < end && m.second > first; });
    }
    bool may_have_changed(Surface& s) {
        const UINT64 end = s.address + s.layout.bytes;
        bool changed = false;
        if (moved(s.memory_shape, s.address, end)) {
            std::vector<std::pair<TitleBlock*, UINT64>> now_in;
            TitleMemoryBlock found;
            for (UINT64 at = s.address; at < end && title_memory_block(at, end, found); at = found.address + found.bytes) {
                TitleBlock* block = block_at((std::max)(at, UINT64{found.address}));
                if (!block) block = &add_block(found.address, found.bytes, found.watched);
                now_in.emplace_back(block, block->serial);
            }
            changed = now_in != s.memory || now_in.empty();
            s.memory = std::move(now_in);
        }
        for (const auto& [block, serial] : s.memory) {
            const std::size_t first = (std::max)(s.address, block->address) / part_bytes - block->address / part_bytes, last = ((std::min)(end, block->address + block->bytes) - 1 - block->address) / part_bytes + 1;
            look(*block, first, last);
            for (auto i = first; i < last && !changed; ++i) changed = block->parts[i].written > s.seen;
        }
        s.seen = noted;
        const auto after = gpu_written.lower_bound(end);
        return changed || (after != gpu_written.begin() && std::prev(after)->second > s.address);
    }
    struct Moment { UINT64 noted = 0, serial = 0; }; // when some memory was last known, and which piece of the title's it was
    // Whether a range is as it was then. Afterwards the moment is now.
    bool untouched(UINT64 address, UINT64 bytes, Moment& since) {
        TitleBlock* block = block_at(address);
        if (TitleMemoryBlock found; !block && title_memory_block(address, address + 1, found)) block = &add_block(found.address, found.bytes, found.watched);
        if (!block || !block->clusters || !bytes || address + bytes > block->address + block->bytes) { since = {}; return false; }
        const std::size_t first = (address - block->address) / part_bytes, end = (address + bytes - 1 - block->address) / part_bytes + 1;
        look(*block, first, end);
        bool same = since.serial == block->serial;
        for (auto i = first; i < end; ++i) same = same && !block->parts[i].gpu && block->parts[i].written <= since.noted;
        since = {noted, block->serial};
        return same;
    }
    // Elements that start where Direct3D 12 cannot put a view are used from a copy.
    Scratch whole_elements(UINT64 address, UINT64 bytes, UINT step, bool writable) {
        Memory from;
        const Scratch copy = scratch(bytes, step % 16 ? UINT64{step} * 16 : step);
        if (!copy.block || !memory(address, D3D12_RESOURCE_STATE_COPY_SOURCE, from)) return {};
        access(*copy.block, D3D12_RESOURCE_STATE_COPY_DEST);
        list.CopyBufferRegion(copy.block->buffer.Get(), copy.offset, from.resource, from.offset, bytes);
        access(*copy.block, writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (writable) returned.push_back({copy, address, bytes});
        return copy;
    }
    void drawn() { // or dispatched
        ++moment;
        for (Access* const access : bound_to_read) access->read = moment;
        for (Access* const access : bound_to_write) access->written = moment;
        forget_bound();
        for (const WholeCopy& copy : std::exchange(returned, {})) {
            written_by_gpu(copy.address, copy.bytes);
            access(*copy.from.block, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Memory to;
            if (memory(copy.address, D3D12_RESOURCE_STATE_COPY_DEST, to)) list.CopyBufferRegion(to.resource, to.offset, copy.from.block->buffer.Get(), copy.from.offset, copy.bytes);
        }
    }

    // ---- surfaces
    void transition(Surface& surface, D3D12_RESOURCE_STATES to, UINT first = 0, UINT count = ~0u) {
        surface.used = frame;
        std::vector<D3D12_RESOURCE_BARRIER> changed;
        if (first >= surface.states.size()) { report("part of a texture", surface.address); return; }
        count = (std::min)(count, UINT(surface.states.size()) - first);
        for (UINT i = first; i < first + count; ++i) if (surface.states[i] != to) {
            auto& barrier = changed.emplace_back();
            barrier.Transition = {surface.image.Get(), i, surface.states[i], to};
            surface.states[i] = to;
        } else if (to == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && i == first) {
            auto& barrier = changed.emplace_back();
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; barrier.UAV.pResource = surface.image.Get();
        }
        if (!changed.empty()) ++changes, record()->ResourceBarrier(UINT(changed.size()), changed.data());
    }
    std::shared_ptr<TextureRoom> room = make_room(D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES), drawn_room = make_room(D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES);
    std::shared_ptr<TextureRoom> make_room(D3D12_HEAP_FLAGS kind) { return std::make_shared<TextureRoom>(kind, [this](std::function<void()> job) { pool.post(std::move(job)); }); }
    bool create(Surface& s) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = s.volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : s.line ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = s.width; desc.Height = s.height; desc.DepthOrArraySize = UINT16(s.volume ? s.depth : s.layers); desc.MipLevels = UINT16(s.levels);
        desc.Format = s.format.typeless; desc.SampleDesc.Count = s.samples;
        if (s.depth_target) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        else if (s.format.block == 1) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{s.format.view ? s.format.view : s.format.typeless};
            device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support);
            if (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (s.samples == 1 && support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        // Those the GPU may draw to are read from title memory first, or copied; a depth target may be neither.
        s.image = s.depth_target ? nullptr : (desc.Flags ? drawn_room : room)->texture(device.Get(), desc);
        const bool unset = s.image && desc.Flags;
        if (!s.image && !check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s.image)), "texture")) return false;
        const UINT planes = s.format.typeless == DXGI_FORMAT_R32G8X24_TYPELESS || s.format.typeless == DXGI_FORMAT_R24G8_TYPELESS ? 2 : 1;
        s.states.assign(SIZE_T{s.levels} * (s.volume ? 1 : s.layers) * planes, D3D12_RESOURCE_STATE_COMMON);
        if (unset) {
            const bool draws = desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            transition(s, draws ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            record()->DiscardResource(s.image.Get()); // Direct3D 12 wants to be told that nothing there counts
        }
        return true;
    }
    // Where each texel lies in title memory depends on the size of a texel, not on what it means.
    static DXGI_FORMAT stored(Word bytes) {
        return bytes == 1 ? DXGI_FORMAT_R8_UNORM : bytes == 2 ? DXGI_FORMAT_R16_UNORM : bytes == 4 ? DXGI_FORMAT_R8G8B8A8_UNORM : bytes == 8 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT;
    }
    // Textures of one shape share what is known about where their texels are. Width, height, depth or 0, levels, layers, format, tile mode.
    std::map<std::array<Word, 7>, std::optional<TitleTextureLayout>> places_of_texels;
    const TitleTextureLayout* place_of_texels(const std::array<Word, 7>& shape) { // nullptr: not one the title's own library knows
        const auto [known, first_use] = places_of_texels.try_emplace(shape);
        if (first_use) {
            TitleTextureLayout made;
            const auto [width, height, depth, mips, layers, format, tile_mode] = shape;
            if (SUCCEEDED(depth ? create_xg_texture3d_layout(width, height, depth, mips, DXGI_FORMAT(format), D3D11_BIND_SHADER_RESOURCE, made, tile_mode) :
                    create_xg_texture_layout(width, height, mips, layers, DXGI_FORMAT(format), tile_mode, made, D3D11_BIND_SHADER_RESOURCE, 1))) known->second = std::move(made);
        }
        return known->second ? &*known->second : nullptr;
    }
    void describe(Surface& s) {
        for (const UINT64 at : s.level_places) std::erase_if(levels[at], [&](const Level& known) { return known.surface == &s; });
        s.level_places.clear();
        s.in_memory = false;
        if (s.samples != 1 || s.depth_target) return;
        const DXGI_FORMAT kept = s.format.block != 1 ? s.format.typeless : stored(s.format.bytes);
        const TitleTextureLayout* const layout = place_of_texels({s.width, s.height, s.volume ? s.depth : 0, s.levels, s.layers, Word(kept), s.tile_mode});
        s.in_memory = layout != nullptr;
        if (layout) s.layout = *layout;
        if (!s.in_memory || s.levels < 2 || s.format.block != 1) return;
        for (UINT level = 1; level < s.levels; ++level) if (UINT64 offset; SUCCEEDED(texture_level_offset(s.layout, level, offset)))
            levels[s.level_places.emplace_back(s.address + offset)].push_back({&s, level});
    }
    // What nothing named for long goes away: textures the title still has in its memory, all it gave back, and what the
    // GPU drew where it has drawn another one since.
    static constexpr UINT64 patience = 300; // frames
    UINT64 tidied = 0;
    void tidy() {
        auto here = surfaces.upper_bound(tidied);
        for (int some = 0; some < 128; ++some, ++here) { // a few in each frame
            if (here == surfaces.end()) { tidied = 0; return; }
            tidied = here->first;
            for (auto& s : here->second) {
                if (frame - s->used < patience) continue;
                if (s->gpu_owned && !s->released && s->fingerprint && may_have_changed(*s) && fingerprint(*s) != s->fingerprint) disown(*s);
                const bool drawn_over = std::ranges::any_of(here->second, [&](const auto& other) { return other && other != s && other->gpu_owned && other->owned > s->owned; });
                if (s->gpu_owned && !s->released && !drawn_over) continue; // only here
                for (const UINT64 at : s->level_places) if (const auto known = levels.find(at); known != levels.end()) { std::erase_if(known->second, [&](const Level& l) { return l.surface == s.get(); }); if (known->second.empty()) levels.erase(known); }
                std::erase_if(stencils, [&](const auto& known) { return known.second == s.get(); });
                leave(s->targets, s->depth_target); leave(s->twin.targets, s->depth_target);
                pool.post([image = std::move(s->image), twin = std::move(s->twin.image)] {});
                s = nullptr;
            }
            if (std::erase(here->second, nullptr)) { ++here->second.shape; ++changes; }
        }
    }
    // Places of views that lists on their way may still name; new ones go there when those are done.
    struct Left { UINT64 serial; D3D12_CPU_DESCRIPTOR_HANDLE at; };
    std::deque<Left> left_targets, left_depths;
    void leave(std::map<UINT64, D3D12_CPU_DESCRIPTOR_HANDLE>& views_of, bool depth) { for (const auto& [key, at] : std::exchange(views_of, {})) (depth ? left_depths : left_targets).push_back({batch ? batch->serial : batches, at}); }
    bool place_again(std::deque<Left>& left, D3D12_CPU_DESCRIPTOR_HANDLE& at) {
        if (left.empty() || left.front().serial > retired) return false;
        at = left.front().at; left.pop_front();
        return true;
    }
    // The bits of one part of a texture, also between formats Direct3D 12 does not copy directly.
    void copy_part(ID3D12Resource* into, UINT to, ID3D12Resource* source, UINT from, UINT x = 0, UINT y = 0, const D3D12_BOX* box = nullptr) {
        D3D12_TEXTURE_COPY_LOCATION target_part{into, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, part{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        target_part.SubresourceIndex = to; part.SubresourceIndex = from;
        const auto desc = source->GetDesc(), wanted = into->GetDesc();
        if (desc.Format == wanted.Format) { list.CopyTextureRegion(&target_part, x, y, 0, &part, box); return; }
        D3D12_RESOURCE_DESC piece = desc;
        piece.MipLevels = 1; piece.Alignment = 0;
        if (box) { piece.Width = box->right - box->left; piece.Height = box->bottom - box->top; }
        else { const UINT level = from % desc.MipLevels; piece.Width = (std::max)(UINT64{1}, desc.Width >> level); piece.Height = (std::max)(1u, desc.Height >> level); if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) piece.DepthOrArraySize = (std::max)(UINT16{1}, UINT16(desc.DepthOrArraySize >> level)); }
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) piece.DepthOrArraySize = 1;
        D3D12_TEXTURE_COPY_LOCATION between{nullptr, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        UINT64 total = 0;
        device->GetCopyableFootprints(&piece, 0, 1, 0, &between.PlacedFootprint, nullptr, nullptr, &total);
        const Scratch memory = scratch(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (!memory.block) return;
        between.pResource = memory.block->buffer.Get(); between.PlacedFootprint.Offset = memory.offset;
        access(*memory.block, D3D12_RESOURCE_STATE_COPY_DEST);
        list.CopyTextureRegion(&between, 0, 0, 0, &part, box);
        access(*memory.block, D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto& laid = between.PlacedFootprint.Footprint; // the same elements, which may stand for blocks of texels on one side
        const auto block = [](DXGI_FORMAT format) { return (format >= DXGI_FORMAT_BC1_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) || (format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB) ? 4u : 1u; };
        laid.Width = laid.Width / block(desc.Format) * block(wanted.Format); laid.Height = laid.Height / block(desc.Format) * block(wanted.Format);
        laid.Format = wanted.Format;
        list.CopyTextureRegion(&target_part, x, y, 0, &between, nullptr);
    }
    static Word elements(Word texels, const Format& format) { return (texels + format.block - 1) / format.block; }
    // Commands show a texture a piece at a time: a target names only the layer it draws to, a copy only the size of
    // its texels. The surface takes the larger or newer description and keeps what the GPU wrote.
    bool remake(Surface& s, const Shape& like) { // like: the size, format and use wanted, no fewer layers and levels than now
        if (s.gpu_owned) transition(s, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const auto old = s.image;
        const auto states = s.states;
        record();
        batch->kept.push_back(old); // commands on their way may still name it
        if (s.twin.image) batch->kept.push_back(s.twin.image);
        const UINT old_layers = s.layers, old_levels = s.levels;
        // Compressed blocks may also be written as single texels of their size.
        const bool only_format = elements(s.width, s.format) == elements(like.width, like.format) && elements(s.height, s.format) == elements(like.height, like.format) && s.layers == like.layers && s.levels == like.levels && s.depth_target == like.depth_target;
        const bool before_depth = s.depth_target;
        Surface::Twin before{s.width, s.height, s.image, s.states, s.format, std::move(s.targets)};
        if (only_format && s.twin.image && s.twin.format.typeless == like.format.typeless && s.twin.width == like.width && s.twin.height == like.height) {
            s.image = s.twin.image; s.states = s.twin.states; s.targets = std::move(s.twin.targets); s.width = like.width; s.height = like.height;
        } else {
            Surface next;
            next.width = like.width; next.height = like.height; next.depth = s.depth; next.volume = s.volume; next.line = s.line; next.samples = s.samples;
            next.layers = like.layers; next.levels = like.levels; next.format = like.format; next.depth_target = like.depth_target;
            if (!create(next)) { s.targets = std::move(before.targets); return false; }
            s.image = next.image; s.states = next.states; s.width = next.width; s.height = next.height;
            s.layers = next.layers; s.levels = next.levels; s.depth_target = next.depth_target;
            if (!only_format) leave(before.targets, before_depth);
        }
        ++surfaces[s.address].shape; ++changes;
        const bool same_places = only_format && s.format.bytes == like.format.bytes && s.format.block == 1 && like.format.block == 1;
        s.format = like.format;
        leave(s.twin.targets, s.depth_target);
        s.twin = only_format ? std::move(before) : Surface::Twin{};
        if (!same_places) describe(s);
        s.checked = s.contents = 0;
        if (!s.gpu_owned) { if (s.depth_target) start(s); return true; }
        if (s.in_memory && (s.layers != old_layers || s.levels != old_levels)) refresh(s); // the parts the GPU has not written
        transition(s, D3D12_RESOURCE_STATE_COPY_DEST);
        record();
        const UINT parts = s.volume ? 1 : old_layers, planes = UINT(states.size()) / (parts * old_levels);
        for (UINT plane = 0; plane < planes; ++plane) for (UINT layer = 0; layer < parts; ++layer) for (UINT level = 0; level < old_levels; ++level)
            copy_part(s.image.Get(), s.subresource(level, layer) + plane * s.layers * s.levels, old.Get(), level + layer * old_levels + plane * old_layers * old_levels);
        return true;
    }
    bool deepen(Surface& s, UINT layers) { Shape like; like.width = s.width; like.height = s.height; like.layers = layers; like.levels = s.levels; like.format = s.format; like.depth_target = s.depth_target; return remake(s, like); }
    // Finds the surface commands mean, or makes it. The same memory seen with another shape is another surface; when
    // the GPU wrote the first one, its pixels would have to be carried over, which is reported instead of guessed.
    // A title may put a new texture where the GPU drew an old one. A few of its words tell.
    UINT64 fingerprint(const Surface& s) {
        if (!s.in_memory) return 0;
        settle(s.address, s.layout.bytes);
        return fingerprint(s.address, s.layout.bytes);
    }
    static UINT64 fingerprint(UINT64 address, UINT64 bytes) { // on any thread
        UINT64 hash = 1;
        const SIZE_T words = bytes / 8, step = (std::max)(SIZE_T{1}, words / 256);
        const auto* const at = reinterpret_cast<const UINT64*>(address);
        return still_there([&] { for (SIZE_T i = 0; i < words; i += step) hash = mix(hash, at[i]); }) ? hash : 0;
    }
    void own(Surface& s) {
        if (s.linear() && s.in_memory) { // titles have those for the processor to read
            s.fingerprint = 0; s.owned = frame;
            if (!s.owed) { s.owed = true; owed.push_back(&s); }
        } else if (!s.gpu_owned || s.owned != frame) { s.fingerprint = fingerprint(s); s.owned = frame; }
        s.gpu_owned = true; s.drawn = ++drawings;
        if (s.newest) return;
        auto& here = surfaces[s.address];
        if (here.size() > 1) { for (auto& other : here) other->newest = false; ++here.shape; ++changes; } // who looks at another one has to look again
        s.newest = true;
    }
    // What the GPU drew goes to the title's memory when the batch is done, ahead of the values that tell the title so.
    void bring_back(Surface& s) {
        const auto desc = s.image->GetDesc();
        Returning back{s.layout, s.address, nullptr, {}, std::make_shared<std::atomic<UINT64>>(0)};
        const UINT count = UINT(s.states.size());
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> places(count);
        UINT64 bytes = 0;
        for (UINT i = 0; i < count; ++i) {
            UINT rows = 0; UINT64 row = 0, total = 0;
            device->GetCopyableFootprints(&desc, i, 1, 0, &places[i], &rows, &row, &total);
            bytes = (bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~UINT64{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1};
            places[i].Offset = bytes; bytes += total;
            back.parts.push_back({places[i].Offset, i, places[i].Footprint.RowPitch, places[i].Footprint.RowPitch * rows});
        }
        back.room = take_room(free_rooms, bytes);
        if (!back.room) back.room = buffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!back.room) return;
        transition(s, D3D12_RESOURCE_STATE_COPY_SOURCE);
        record();
        for (UINT i = 0; i < count; ++i) {
            D3D12_TEXTURE_COPY_LOCATION to{back.room.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{s.image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            to.PlacedFootprint = places[i]; from.SubresourceIndex = i;
            list.CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        s.arrived = back.arrived;
        pending.push_back({s.address, s.address + s.layout.bytes, batch->serial});
        before_write(s.address, s.layout.bytes);
        batch->returning.push_back(std::move(back));
    }
    void put_back(const Returning& back) { // the thread that sees batches end
        void* data = nullptr;
        if (!check(back.room->Map(0, nullptr, &data), "pixels for the title")) return;
        HRESULT copied = S_OK;
        const bool there = still_there([&] { for (const auto& part : back.parts) if (SUCCEEDED(copied)) copied = back.layout.copy(back.layout.context.get(), true, static_cast<std::uint8_t*>(data) + part.offset, reinterpret_cast<void*>(back.address), part.subresource, part.row_pitch, part.slice_pitch, nullptr); });
        const D3D12_RANGE nothing{};
        back.room->Unmap(0, &nothing);
        if (there) check(copied, "pixels for the title"); // else the title gave the memory back
        back.arrived->store(fingerprint(back.address, back.layout.bytes));
    }
    // Memory is about to be read as something else than the texture the GPU drew there last.
    void give_back(UINT64 first, UINT64 end) {
        for (auto at = surfaces.lower_bound(first); at != surfaces.end() && at->first < end; ++at) {
            Surface* last = nullptr;
            for (auto& s : at->second) if (s->gpu_owned && !s->released && (!last || s->drawn > last->drawn)) last = s.get();
            if (last) current(*last); // the title may have written since
            if (!last || !last->gpu_owned) continue;
            if (!last->in_memory) { report("drawn texture read as something else", at->first); continue; }
            if (!last->linear()) bring_back(*last);
            wait();
            for (auto& s : at->second) if (s->in_memory) disown(*s);
        }
    }
    void disown(Surface& s) { ++changes; s.gpu_owned = s.newest = false; s.checked = s.contents = 0; }
    // Memory the copy engine wrote: textures there are read again, and those Direct3D 12 keeps apart start as it left them.
    void renewed(UINT64 first, UINT64 end, bool changed = true) { // changed: or it held the same before
        laid_over(first, end);
        if (changed) { ++noted; ++moves; each_part(first, end, [&](TitleBlock::Part& part) { part.written = noted; drop_copy(part); }); }
        for (auto at = surfaces.lower_bound(first); at != surfaces.end() && at->first < end; ++at) for (auto& s : at->second)
            if (s->in_memory) disown(*s); else if (s->address + plain_bytes(*s) <= end) start(*s);
    }
    static UINT64 plain_bytes(const Surface& s) { return UINT64{s.width} * s.height * s.format.bytes * s.samples * s.layers / (s.format.block * s.format.block); }
    // Targets whose memory cannot be read back one by one still take over a single value repeated all through it.
    void start(Surface& s) {
        const auto* const words = reinterpret_cast<const Word*>(s.address);
        const SIZE_T count = SIZE_T(plain_bytes(s) / 4);
        Word value = 0;
        bool even = count != 0;
        if (!still_there([&] { value = words[0]; for (SIZE_T i = 0; i < count && even; i += 64) even = words[i] == value; }) || !even) return;
        if (!s.depth_target) { if (value) report("filled target", s.address); return; }
        const float depth = s.format.typeless == DXGI_FORMAT_R16_TYPELESS ? float(value & 0xFFFF) / 65535 : s.format.typeless == DXGI_FORMAT_R24G8_TYPELESS ? float(value & 0xFFFFFF) / 16777215 : number(value);
        if (!(depth >= 0 && depth <= 1)) return;
        transition(s, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        for (UINT layer = 0; layer < s.layers; ++layer) record()->ClearDepthStencilView(target(s, s.format.view, 0, layer), D3D12_CLEAR_FLAG_DEPTH, depth, 0);
        own(s);
    }
    void current(Surface& s) { // the title may have written the memory since the last frame
        s.used = frame; s.released = false;
        if (s.checked == frame) return;
        if (s.gpu_owned && s.fingerprint && s.owned != frame) {
            s.checked = frame;
            if (may_have_changed(s) && fingerprint(s) != s.fingerprint) disown(s);
        } else if (s.gpu_owned && !s.owed && s.arrived && s.arrived->load()) {
            s.checked = frame;
            if (may_have_changed(s) && fingerprint(s) != s.arrived->load()) disown(s);
        }
        if (!s.gpu_owned && s.checked != frame) refresh(s);
    }
    static bool level_like(const Level& at, Word width, Word height) { return (std::max)(1u, at.surface->width >> at.level) == width && (std::max)(1u, at.surface->height >> at.level) == height; }
    static bool level_like(const Level& at, const Shape& wanted) {
        const Surface& s = *at.surface;
        return level_like(at, wanted.width, wanted.height) && wanted.samples == 1 && !wanted.depth_target && s.volume == wanted.volume && s.line == wanted.line && s.format.typeless == wanted.format.typeless &&
            s.levels >= at.level + wanted.levels && (s.volume ? (std::max)(1u, s.depth >> at.level) == wanted.depth : s.layers >= wanted.layers);
    }
    // The GPU may have written levels as textures of their own before anything named the texture they belong to.
    void gather(Surface& s) {
        for (UINT i = 0; i < s.level_places.size(); ++i) {
            const auto here = surfaces.find(s.level_places[i]);
            if (here == surfaces.end()) continue;
            ++here->second.shape; ++changes; // views of them give way to views of this one
            for (auto& part : here->second) {
                if (!part->gpu_owned || !level_like({&s, i + 1}, *part)) continue;
                current(*part);
                if (!part->gpu_owned) continue; // the title wrote it since
                if (!s.gpu_owned && s.checked != frame) refresh(s);
                transition(*part, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(s, D3D12_RESOURCE_STATE_COPY_DEST);
                record();
                batch->kept.push_back(part->image);
                for (UINT layer = 0; layer < (s.volume ? 1 : part->layers); ++layer) for (UINT level = 0; level < part->levels; ++level)
                    copy_part(s.image.Get(), s.subresource(i + 1 + level, layer), part->image.Get(), part->subresource(level, layer));
                own(s);
                disown(*part);
            }
        }
    }
    Surface* find(const Shape& wanted, bool load, UINT* level = nullptr, bool read = false) { // level: what the address names may be one of a larger texture; read: a program looks at what is there
        if (level) {
            *level = 0;
            if (const auto known = levels.find(wanted.address); known != levels.end()) for (const Level& at : known->second) if (level_like(at, wanted)) {
                *level = at.level; at.surface->used = frame;
                if (load) current(*at.surface);
                return at.surface;
            }
        }
        auto& here = surfaces[wanted.address];
        Surface* found = nullptr;
        for (auto& s : here) if (s->width == wanted.width && s->height == wanted.height && s->samples == wanted.samples && s->volume == wanted.volume && s->line == wanted.line && s->format.bytes == wanted.format.bytes &&
            (s->format.typeless == wanted.format.typeless || s->depth_target) && (s->depth_target || !wanted.depth_target) && s->levels >= wanted.levels && (s->volume ? s->depth == wanted.depth : s->layers >= wanted.layers)) { found = s.get(); break; }
        if (!found && wanted.samples == 1) for (auto& s : here)
            if (elements(s->width, s->format) == elements(wanted.width, wanted.format) && elements(s->height, s->format) == elements(wanted.height, wanted.format) && s->samples == 1 && s->volume == wanted.volume && s->line == wanted.line && s->depth == wanted.depth &&
                s->format.bytes == wanted.format.bytes && (s->format.block == wanted.format.block || s->format.block == 1) && (s->format.typeless == wanted.format.typeless || !wanted.depth_target)) {
                Shape like = wanted;
                like.layers = (std::max)(s->layers, wanted.layers); like.levels = (std::max)(s->levels, wanted.levels);
                if (s->depth_target) { like.format = s->format; like.depth_target = true; }
                if (remake(*s, like)) { found = s.get(); gather(*s); break; }
            }
        if (!found) {
            auto made = std::make_unique<Surface>(wanted);
            if (!create(*made)) return nullptr;
            describe(*made);
            found = here.emplace_back(std::move(made)).get();
            ++here.shape; ++changes;
            if (found->depth_target) start(*found);
            gather(*found);
        }
        found->used = frame; found->released = false;
        // The same memory may have been drawn to as a texture of another shape since. A target starts anew there; a program sees those bits.
        if (read && here.size() > 1 && std::ranges::any_of(here, [&](const auto& s) { return s->gpu_owned && !s->released && s->in_memory && s.get() != found && (!found->gpu_owned || s->drawn > found->drawn); }))
            give_back(wanted.address, wanted.address + 1);
        if (load) current(*found);
        return found;
    }
    void refresh(Surface& s) {
        s.checked = frame;
        if (!s.in_memory) { report("texture layout", s.address); return; }
        if (!may_have_changed(s) && s.contents) return;
        settle(s.address, s.layout.bytes);
        auto* const tiled = reinterpret_cast<std::uint8_t*>(s.address);
        UINT64 contents = 0; // what is read for the first time is only looked at when it seems to change: thousands of textures come at once
        if (s.contents && !hash_together(tiled, s.layout.bytes, contents)) { report("texture in released memory", s.address); return; }
        contents |= 1;
        if (s.contents && contents == s.contents) return;
        s.contents = contents;
        transition(s, D3D12_RESOURCE_STATE_COPY_DEST);
        const auto desc = s.image->GetDesc();
        const UINT count = UINT(s.states.size());
        // The list copies from room that other threads fill; the GPU gets it when they are done. The console's GPU reads
        // the memory no earlier either, so the title leaves it alone until then.
        std::vector<Untiled> some;
        SIZE_T bytes = 0;
        const auto hand_over = [&] {
            if (!some.empty()) prepare(s.layout, s.address, std::exchange(some, {}));
            bytes = 0;
        };
        for (UINT i = 0; i < count; ++i) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            UINT rows = 0; UINT64 row = 0, total = 0;
            device->GetCopyableFootprints(&desc, i, 1, 0, &footprint, &rows, &row, &total);
            const auto at = upload(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            some.push_back({at.data, i, footprint.Footprint.RowPitch, footprint.Footprint.RowPitch * rows, SIZE_T(total)});
            footprint.Offset = at.offset;
            D3D12_TEXTURE_COPY_LOCATION to{s.image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{at.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.SubresourceIndex = i; from.PlacedFootprint = footprint;
            list.CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            if ((bytes += SIZE_T(total)) >= 256u << 10) hand_over();
        }
        hand_over();
        reading(s.address, s.layout.bytes);
    }
    struct Untiled { std::uint8_t* to; UINT subresource, row_pitch, slice_pitch; SIZE_T bytes; };
    void prepare(const TitleTextureLayout& layout, UINT64 address, std::vector<Untiled> parts) { // room the batch copies from
        if (!batch->work) batch->work = std::make_shared<Work>();
        batch->work->begin();
        pool.post([this, work = batch->work, layout, address, parts = std::move(parts)] { untile(layout, reinterpret_cast<std::uint8_t*>(address), address, parts); work->end(); });
    }
    void untile(const TitleTextureLayout& layout, std::uint8_t* tiled, UINT64 address, const std::vector<Untiled>& parts) { // on any thread
        for (const Untiled& part : parts) {
            HRESULT copied = E_FAIL;
            const bool there = still_there([&] { copied = layout.copy(layout.context.get(), false, part.to, tiled, part.subresource, part.row_pitch, part.slice_pitch, nullptr); });
            if (there && SUCCEEDED(copied)) continue;
            std::memset(part.to, 0, part.bytes);
            if (there) report("texture contents", address); // else a level not loaded yet
        }
    }
    // Memory other threads still read for textures; before it changes or goes they have to be done.
    struct Reading { UINT64 first, end; std::shared_ptr<Work> work; };
    std::vector<Reading> readings;
    void reading(UINT64 address, UINT64 bytes) {
        std::erase_if(readings, [](const Reading& r) { return r.work->finished(); });
        readings.push_back({address, address + bytes, batch->work});
    }
    void before_write(UINT64 first, UINT64 bytes) {
        for (const Reading& r : readings) if (r.first < first + bytes && r.end > first) r.work->wait();
        std::erase_if(readings, [](const Reading& r) { return r.work->finished(); });
    }
    // The same number whoever takes which piece.
    bool hash_together(const std::uint8_t* data, SIZE_T bytes, UINT64& hash) {
        constexpr SIZE_T piece = 1u << 20;
        const SIZE_T count = (bytes + piece - 1) / piece;
        if (count < 2) return hash_present(data, bytes, hash);
        struct Pieces { std::atomic<SIZE_T> next{0}; std::vector<std::pair<UINT64, bool>> found; Work work; };
        const auto pieces = std::make_shared<Pieces>();
        pieces->found.resize(count); pieces->work.left = UINT(count);
        const auto take = [=, all = pieces.get()] {
            for (SIZE_T i; (i = all->next.fetch_add(1)) < count; all->work.end()) { auto& [value, any] = all->found[i]; any = hash_present(data + i * piece, (std::min)(piece, bytes - i * piece), value); }
        };
        for (SIZE_T i = 1; i < (std::min)(count, SIZE_T{6}); ++i) pool.post([pieces, take] { take(); });
        take();
        pieces->work.wait();
        bool any = false;
        hash = bytes;
        for (const auto& [value, there] : pieces->found) { hash = mix(hash, value); any = any || there; }
        return any;
    }
    // Levels and layers have addresses of their own in clears, copies and level generation. The title puts new textures
    // where old ones were, so the address alone does not tell: size and texels have to fit, and the last one used counts.
    bool locate(const TextureDescriptor& t, Word bytes, Surface*& surface, UINT& subresource) {
        const auto fits = [&](const Surface& s, UINT level) {
            const Word width = (std::max)(1u, s.width >> level), height = (std::max)(1u, s.height >> level);
            return (s.depth_target || s.format.bytes == bytes) && ((width == t.width() && height == t.height()) || (elements(width, s.format) == t.width() && elements(height, s.format) == t.height()));
        };
        surface = nullptr;
        const auto take = [&](Surface& s, UINT part) { if (!surface || s.used > surface->used || (s.used == surface->used && s.gpu_owned && !surface->gpu_owned)) { surface = &s; subresource = part; } };
        if (const auto here = surfaces.find(t.address()); here != surfaces.end()) for (auto& s : here->second) if (fits(*s, 0)) take(*s, 0);
        if (surface) {
            Surface& s = *surface;
            if (s.volume ? t.first_slice() != 0 : t.first_slice() >= s.layers && (s.samples > 1 || !deepen(s, t.first_slice() + 1))) { report("layer of a texture", t.address()); surface = nullptr; return false; }
            subresource = s.subresource(0, t.first_slice());
            if (s.gpu_owned) return true;
        }
        if (const auto known = levels.find(t.address()); known != levels.end()) for (const Level& at : known->second)
            if (fits(*at.surface, at.level) && t.first_slice() < (at.surface->volume ? 1 : at.surface->layers)) take(*at.surface, at.surface->subresource(at.level, t.first_slice()));
        if (surface) return true;
        for (auto at = surfaces.lower_bound(t.address()); at != surfaces.begin();) { // layers have places inside of what begins before
            --at;
            if (t.address() - at->first > (256ull << 20)) break;
            for (auto& s : at->second) {
                if (!s->in_memory || !s->layout.subresource_range || t.address() - s->address >= s->layout.bytes) continue;
                for (UINT i = 0; i < s->states.size(); ++i) {
                    TitleTextureRange range;
                    if (fits(*s, i % s->levels) && SUCCEEDED(s->layout.subresource_range(s->layout.context.get(), i, &range)) && s->address + range.offset == t.address()) { take(*s, i); break; }
                }
            }
        }
        return surface != nullptr;
    }
    // The driver limits drawing to the bound targets, in one of two places.
    static std::pair<Word, Word> target_size(const State& state) {
        const Word a = state.context[reg::target_scissor + 1], b = state.context[reg::screen_scissor];
        return {b ? (std::min)(bits(a, 0, 15), bits(b, 0, 16)) : bits(a, 0, 15), b ? (std::min)(bits(a, 16, 15), bits(b, 16, 16)) : bits(a, 16, 15)};
    }
    struct Part { UINT level = 0, layer = 0; };
    Surface* color(const State& state, UINT index, Part& part, DXGI_FORMAT& view) { // the same texels can be targets of several formats
        const Word* const c = &state.context[reg::color_base + index * reg::color_stride];
        const Word info = c[reg::color_info];
        Shape want;
        want.address = place_of(std::uint64_t{c[0]} << 8);
        want.format = format_of(bits(info, 2, 5), color_number(bits(info, 8, 3)));
        want.swapped = bits(info, 11, 2) == 1 && bits(info, 2, 5) == 10;
        if (want.swapped) want.format = swapped(want.format);
        const auto [target_width, target_height] = target_size(state);
        want.width = (std::min)(target_width, (bits(c[reg::color_pitch], 0, 11) + 1) * 8); want.height = target_height;
        want.samples = 1u << bits(c[reg::color_attributes], 12, 3);
        want.tile_mode = bits(c[reg::color_attributes], 0, 5);
        part.layer = bits(c[reg::color_view], 0, 11);
        view = want.format.view;
        want.layers = part.layer + 1;
        if (!want.format.view || !want.width || !want.height) { report("color target", info); return nullptr; }
        Surface* const s = find(want, want.samples == 1, &part.level);
        if (s && want.samples > 1 && bits(info, 14, 1)) { // which fragment each sample shows: its own
            const unsigned each = want.samples == 8 ? 4 : want.samples == 4 ? 2 : 1, texel = want.samples == 8 ? 32 : 8;
            Word value = 0;
            for (Word i = 0; i < want.samples; ++i) value |= i << i * each;
            if (texel == 8) value *= 0x01010101;
            lay_plain(place_of(std::uint64_t{c[reg::color_fragments]} << 8), UINT64{bits(c[reg::color_fragments_size], 0, 22) + 1} * 64 * texel / 8, value);
        }
        return s;
    }
    // The console keeps what it draws compressed and its programs read how: from tiles of depth, and from masks of what
    // the samples of a pixel share. Direct3D 12 textures hold every texel and sample, so that is what those say here.
    // The title clears both with commands of the GPU, so it is the GPU that writes this, in the order of the commands.
    struct Laid { UINT64 bytes = 0, looked = 0; Word value = 0; };
    std::map<UINT64, Laid> plain; // where that was the last write, by address
    void lay_plain(UINT64 address, UINT64 bytes, Word value) {
        if (!address || !bytes || bytes > 0x3FFFFFFF) return;
        if (const auto known = plain.find(address); known != plain.end() && known->second.bytes == bytes && known->second.value == value) {
            if (known->second.looked == looks) return;
            known->second.looked = looks;
            const bool on_its_way = std::ranges::any_of(pending, [&](const Pending& p) { return p.serial > retired && p.first < address + bytes && p.end > address; });
            const auto* const words = reinterpret_cast<const Word*>(address);
            const SIZE_T count = SIZE_T(bytes / 4), step = (std::max)(SIZE_T{1}, count / 64);
            bool same = true; // or the title's processor wrote there since
            if (on_its_way || (still_there([&] { same = words[count - 1] == value; for (SIZE_T i = 0; i < count && same; i += step) same = words[i] == value; }) && same)) return;
        }
        fill_memory(address, value, Word(bytes));
        plain[address] = {bytes, looks, value};
    }
    void laid_over(UINT64 first, UINT64 end) {
        std::erase_if(plain, [&](const auto& known) { return known.first < end && known.first + known.second.bytes > first; });
    }
    std::unordered_map<UINT64, Surface*> stencils; // depth targets by the address of their stencil, which programs read as a texture of its own
    Surface* stencil_of(const TextureDescriptor& t) {
        const auto known = t.data_format() == 1 && t.type() >= 9 ? stencils.find(t.address()) : stencils.end();
        if (known == stencils.end()) return nullptr;
        Surface* const s = known->second;
        const Word samples = t.type() >= 14 ? 1u << t.last_level() : 1;
        return s->gpu_owned && s->depth_target && s->width == t.width() && s->height == t.height() && s->samples == samples ? s : nullptr;
    }
    static Format swapped(Format format) {
        format.typeless = DXGI_FORMAT_B8G8R8A8_TYPELESS;
        format.view = format.view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
        return format;
    }
    Surface* depth(const State& state) {
        const Word z = state.context[reg::db_z_info], stencil = state.context[reg::db_stencil_info];
        Shape want;
        want.address = place_of(std::uint64_t{state.context[reg::db_z_base]} << 8);
        want.depth_target = true;
        const bool planes = bits(stencil, 0, 1) != 0;
        switch (bits(z, 0, 2)) {
        case 1: want.format = {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, 2}; break;
        case 2: want.format = {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, 4}; break;
        case 3: want.format = planes ? Format{DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 4} : Format{DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, 4}; break;
        default: return nullptr;
        }
        std::tie(want.width, want.height) = target_size(state);
        want.samples = 1u << bits(z, 2, 2);
        want.tile_mode = bits(z, 20, 3);
        want.layers = bits(state.context[reg::db_depth_view], 0, 11) + 1;
        if (!want.width || !want.height) { report("depth target", z); return nullptr; }
        Surface* const s = find(want, false);
        if (!s) return nullptr;
        if (planes) stencils[place_of(std::uint64_t{state.context[reg::db_stencil_base]} << 8)] = s;
        if (bits(z, 29, 1)) { // tiles of 8x8 pixels, rounded to what four memory channels take turns with
            const Word size = state.context[reg::db_depth_size];
            const bool stencil_tiles = planes && !bits(stencil, 29, 1);
            lay_plain(place_of(std::uint64_t{state.context[reg::db_tiles_base]} << 8), (UINT64{bits(size, 0, 11) + 1} * (bits(size, 11, 11) + 1) * 4 + 1023) & ~1023ull, stencil_tiles ? 0xFFFFF30F : 0xFFFC000F);
        }
        return s;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE target(Surface& s, DXGI_FORMAT format, UINT level, UINT layer, bool read_only_depth = false) {
        const UINT64 key = UINT64(format) | (UINT64{level} << 16) | (UINT64{layer} << 32) | (UINT64{read_only_depth} << 24);
        if (const auto known = s.targets.find(key); known != s.targets.end()) return known->second;
        D3D12_CPU_DESCRIPTOR_HANDLE at{};
        if (s.depth_target) {
            if (!place_again(left_depths, at)) {
                if (next_depth >= 4096) { report("number of depth targets", next_depth); return at; }
                at = depths->GetCPUDescriptorHandleForHeapStart(); at.ptr += SIZE_T{next_depth++} * depth_step;
            }
            D3D12_DEPTH_STENCIL_VIEW_DESC desc{format};
            if (s.samples > 1) desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            else { desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY; desc.Texture2DArray = {level, layer, 1}; }
            device->CreateDepthStencilView(s.image.Get(), &desc, at);
        } else {
            if (!place_again(left_targets, at)) {
                if (next_target >= 16383) { report("number of color targets", next_target); return at; } // the last one is the screen's
                at = targets->GetCPUDescriptorHandleForHeapStart(); at.ptr += SIZE_T{next_target++} * target_step;
            }
            D3D12_RENDER_TARGET_VIEW_DESC desc{format};
            if (s.volume) { desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D; desc.Texture3D = {level, layer, 1}; }
            else if (s.samples > 1) desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
            else { desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY; desc.Texture2DArray = {level, layer, 1, 0}; }
            device->CreateRenderTargetView(s.image.Get(), &desc, at);
        }
        return s.targets.emplace(key, at).first->second;
    }
    void clear(Surface& s, Part part, DXGI_FORMAT view, const std::array<float, 4>& color) {
        transition(s, D3D12_RESOURCE_STATE_RENDER_TARGET, s.subresource(part.level, part.layer), 1);
        record()->ClearRenderTargetView(target(s, view, part.level, part.layer), color.data());
        own(s);
    }
    // A compressed clear only marks the target's metadata; the color arrives with the next use of the target.
    void settle(const State& state, UINT index, Surface& s, Part part, DXGI_FORMAT view) {
        const Word* const c = &state.context[reg::color_base + index * reg::color_stride];
        const UINT64 metadata = place_of(std::uint64_t{c[reg::color_cmask]} << 8);
        if (!bits(c[reg::color_info], 13, 1) || !cleared.erase(metadata)) return;
        std::array<float, 4> value{};
        if (!unpack(c[reg::color_info], &c[reg::color_clear], value)) { report("clear color format", c[reg::color_info]); return; }
        clear(s, part, view, value);
    }
    static bool unpack(Word info, const Word* packed, std::array<float, 4>& out) {
        const Word data = bits(info, 2, 5), kind = bits(info, 8, 3);
        const auto half = [](Word h) { const Word e = bits(h, 10, 5), m = bits(h, 0, 10); const float v = e == 31 ? (m ? NAN : INFINITY) : e ? std::ldexp(float(m | 1024), int(e) - 25) : std::ldexp(float(m), -24); return h & 0x8000 ? -v : v; };
        const auto srgb = [&](float v) { return kind == 6 ? (v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f)) : v; };
        if (kind == 4) { // integer targets take the numbers themselves
            constexpr Word sizes[][4]{{8}, {16}, {8, 8}, {32}, {16, 16}, {}, {}, {}, {10, 10, 10, 2}, {8, 8, 8, 8}, {32, 32}, {16, 16, 16, 16}};
            if (data < 1 || data > std::size(sizes) || !sizes[data - 1][0]) return false;
            const UINT64 all = packed[0] | UINT64{packed[1]} << 32;
            for (int i = 0, at = 0; i < 4 && sizes[data - 1][i]; at += sizes[data - 1][i++]) out[i] = float(all >> at & ((1ull << sizes[data - 1][i]) - 1));
            return true;
        }
        switch (data) {
        case 10: if (kind != 0 && kind != 6) return false; for (int i = 0; i < 4; ++i) out[i] = float(bits(packed[0], i * 8, 8)) / 255; for (int i = 0; i < 3; ++i) out[i] = srgb(out[i]); if (bits(info, 11, 2) == 1) std::swap(out[0], out[2]); return true;
        case 9: if (kind != 0) return false; for (int i = 0; i < 3; ++i) out[i] = float(bits(packed[0], i * 10, 10)) / 1023; out[3] = float(packed[0] >> 30) / 3; return true;
        case 12: if (kind != 7) return false; for (int i = 0; i < 4; ++i) out[i] = half(bits(packed[i / 2], (i & 1) * 16, 16)); return true;
        case 5: if (kind != 7) return false; for (int i = 0; i < 2; ++i) out[i] = half(bits(packed[0], i * 16, 16)); return true;
        case 4: if (kind != 7) return false; out[0] = number(packed[0]); return true;
        case 11: if (kind != 7) return false; out[0] = number(packed[0]); out[1] = number(packed[1]); return true;
        case 1: if (kind != 0) return false; out[0] = float(packed[0] & 255) / 255; return true;
        case 2: if (kind == 7) out[0] = half(packed[0] & 0xffff); else if (kind == 0) out[0] = float(packed[0] & 0xffff) / 65535; else return false; return true;
        case 6: if (kind != 7) return false; { const auto tiny_float = [](Word v, int mantissa) { const Word e = v >> mantissa, m = v & ((1u << mantissa) - 1); return e ? std::ldexp(float(m | (1u << mantissa)), int(e) - 15 - mantissa) : std::ldexp(float(m), -14 - mantissa); };
            out = {tiny_float(bits(packed[0], 0, 11), 6), tiny_float(bits(packed[0], 11, 11), 6), tiny_float(bits(packed[0], 22, 10), 5), 1}; } return true;
        default: return false;
        }
    }

    // ---- shaders
    Shader& known_shader(const std::shared_ptr<const ShaderSource>& source) {
        auto& known = shaders[source->id];
        if (!known) { known = std::make_unique<Shader>(); known->source = source; }
        return *known;
    }
    Shader* shader(const std::shared_ptr<const ShaderSource>& source) {
        Shader& known = known_shader(source);
        known.ready.make([&] { translate(known); });
        known.ready.wait();
        return known.id ? &known : nullptr;
    }
    // Titles create their shaders long before they draw with them.
    void prepare_shaders() {
        for (const auto& source : new_shaders())
            translator.post([this, known = &known_shader(source)] { known->ready.make([&] { translate(*known); }); });
    }
    void translate(Shader& shader) { // on any thread
        Shader* const known = &shader;
        const auto source = std::exchange(shader.source, nullptr);
        known->code = source->code;
        ComPtr<ID3D11ShaderReflection> reflection;
        D3D11_SHADER_DESC desc{};
        static const HMODULE library = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        static const auto reflect = reinterpret_cast<decltype(&D3DReflect)>(library ? GetProcAddress(library, "D3DReflect") : nullptr);
        if (!reflect) { report("shader reflection", 0); return; }
        if (!check(reflect(known->code.data(), known->code.size(), IID_PPV_ARGS(&reflection)), "shader") || !check(reflection->GetDesc(&desc), "shader")) return;
        std::vector<D3D11_SHADER_INPUT_BIND_DESC> found(desc.BoundResources);
        for (UINT i = 0; i < desc.BoundResources; ++i) reflection->GetResourceBindingDesc(i, &found[i]);
        if (!check(translate_reference_shader(known->code, desc.Creator), "shader translation") || !check(add_declared_bindings(known->code, found), "shader bindings")) return;
        if (source->stage == stage_pixel) drop_unread_inputs(known->code);
        for (const auto& b : found) for (UINT i = 0; i < (std::max)(1u, b.BindCount); ++i) {
            const Binding binding{b.Type, b.BindPoint + i, b.NumSamples, b.Dimension, (b.uFlags & D3D_SIF_COMPARISON_SAMPLER) != 0, b.ReturnType};
            switch (b.Type) {
            case D3D_SIT_CBUFFER: known->constants.push_back(binding); break;
            case D3D_SIT_SAMPLER: known->samplers.push_back(binding); break;
            case D3D_SIT_TBUFFER: case D3D_SIT_TEXTURE: case D3D_SIT_STRUCTURED: case D3D_SIT_BYTEADDRESS: known->inputs.push_back(binding); break;
            default: known->outputs.push_back(binding);
            }
        }
        const auto parameter = [&](D3D11_SIGNATURE_PARAMETER_DESC p) { p.SemanticName = known->names.emplace_back(p.SemanticName).c_str(); return p; };
        D3D11_SIGNATURE_PARAMETER_DESC one{};
        for (UINT i = 0; i < desc.InputParameters; ++i) if (check(reflection->GetInputParameterDesc(i, &one), "shader")) known->takes.push_back(parameter(one));
        for (UINT i = 0; i < desc.OutputParameters; ++i) if (check(reflection->GetOutputParameterDesc(i, &one), "shader")) known->gives.push_back(parameter(one));
        if (source->stage == stage_vertex) for (const auto& p : known->takes) {
            if (p.SystemValueType != D3D_NAME_UNDEFINED) continue;
            const DXGI_FORMAT format = p.ComponentType == D3D_REGISTER_COMPONENT_FLOAT32 ? DXGI_FORMAT_R32G32B32A32_FLOAT : p.ComponentType == D3D_REGISTER_COMPONENT_UINT32 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_SINT;
            known->attribute_registers.push_back(p.Register);
            known->attributes.push_back({p.SemanticName, p.SemanticIndex, format, unbound_slot, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
        }
        known->id = source->id;
    }
    // What stands at an address is compared with what the title's compiler made whenever that memory was written.
    struct KnownProgram { Program program; UINT64 seen = 0; Moment found; };
    std::array<std::unordered_map<UINT64, KnownProgram>, stage_count> found_programs;
    const Program& program(Stage stage, UINT64 address) {
        KnownProgram& known = found_programs[stage][address];
        if (const UINT64 now_seen = looks + moves; known.seen != now_seen) { if (!untouched(address, known.program.code_bytes, known.found)) known.program = find_program(stage, address); known.seen = now_seen; }
        return known.program;
    }
    // Of the shaders a program may be, the ones that speak of the same things as those of the stage next to it.
    struct Pair { Shader *before = nullptr, *after = nullptr; std::shared_ptr<const Places> before_places, after_places; UINT64 recorded = 0; };
    std::unordered_map<UINT64, Pair> pairs;
    const Pair& paired(const Program& before, const Program& after) {
        Pair& known = pairs[mix(reinterpret_cast<UINT64>(before.compiled.get()), reinterpret_cast<UINT64>(after.compiled.get()))];
        if (known.recorded == recorded_shaders()) return known;
        std::size_t best = ~std::size_t{0};
        for (const auto& a : shaders_alike(before)) for (const auto& b : shaders_alike(after)) {
            Shader *const first = shader(a.shader), *const second = shader(b.shader);
            if (!first || !second) continue;
            const std::size_t apart = unmatched(*first, *second).size();
            if (apart < best) { best = apart; known.before = first; known.after = second; known.before_places = a.places; known.after_places = b.places; }
        }
        known.recorded = recorded_shaders();
        return known;
    }
    // The same for a stage whose next one is chosen already.
    struct Chosen { Shader* shader = nullptr; std::shared_ptr<const Places> places; UINT64 recorded = 0; };
    std::unordered_map<UINT64, Chosen> chosen;
    const Chosen& ahead_of(const Shader& after, const Program& before) {
        Chosen& known = chosen[mix(reinterpret_cast<UINT64>(before.compiled.get()), after.id)];
        if (known.recorded == recorded_shaders()) return known;
        std::size_t best = ~std::size_t{0};
        for (const auto& a : shaders_alike(before)) if (Shader* const first = shader(a.shader)) {
            const std::size_t apart = unmatched(*first, after).size();
            if (apart < best) { best = apart; known.shader = first; known.places = a.places; }
        }
        known.recorded = recorded_shaders();
        return known;
    }
    static std::vector<D3D11_SIGNATURE_PARAMETER_DESC> unmatched(const Shader& before, const Shader& ps) { // what it reads that nobody writes
        std::vector<D3D11_SIGNATURE_PARAMETER_DESC> out;
        for (const auto& in : ps.takes) if (in.SystemValueType == D3D_NAME_UNDEFINED && in.ReadWriteMask &&
            std::ranges::none_of(before.gives, [&](const auto& other) { return other.SemanticIndex == in.SemanticIndex && !_stricmp(other.SemanticName, in.SemanticName); })) out.push_back(in);
        return out;
    }
    static constexpr UINT unbound_slot = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1;
    Layout* layout(const PerStage<Shader*>& used, bool compute = false) {
        UINT64 key = compute;
        for (const Shader* const s : used) key = mix(key, s ? s->id : 0);
        auto& known = layouts[key];
        if (known) return known->root ? known.get() : nullptr;
        known = std::make_unique<Layout>();
        std::vector<D3D12_ROOT_PARAMETER> parameters;
        std::deque<std::vector<D3D12_DESCRIPTOR_RANGE>> ranges;
        SIZE_T words = 0; // a signature has room for 64
        for (const Shader* const s : used) if (s) words += s->constants.size() * 2 + !s->inputs.empty() + !s->outputs.empty() + !s->samplers.empty();
        known->constants_in_tables = words > 64;
        for (unsigned i = 0; i < used.size(); ++i) if (const Shader* const s = used[i]) {
            constexpr PerStage<D3D12_SHADER_VISIBILITY> seen_by{D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_GEOMETRY, D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN};
            const auto visibility = compute ? D3D12_SHADER_VISIBILITY_ALL : seen_by[i];
            if (!s->constants.empty()) known->constants[i] = int(parameters.size());
            if (!known->constants_in_tables) for (const auto& c : s->constants) { auto& p = parameters.emplace_back(); p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p.Descriptor = {c.slot, 0}; p.ShaderVisibility = visibility; }
            const auto table = [&](const std::vector<Binding>& all, D3D12_DESCRIPTOR_RANGE_TYPE type, int& out) {
                if (all.empty()) return;
                out = int(parameters.size());
                auto& list_of = ranges.emplace_back();
                for (UINT k = 0; k < all.size(); ++k) list_of.push_back({type, 1, all[k].slot, 0, k});
                auto& p = parameters.emplace_back(); p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p.DescriptorTable = {UINT(list_of.size()), list_of.data()}; p.ShaderVisibility = visibility;
            };
            if (known->constants_in_tables) table(s->constants, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, known->constants[i]);
            table(s->inputs, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, known->inputs[i]);
            table(s->outputs, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, known->outputs[i]);
            table(s->samplers, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, known->samplers[i]);
        }
        const D3D12_ROOT_SIGNATURE_DESC desc{UINT(parameters.size()), parameters.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        ComPtr<ID3DBlob> serialized;
        if (!check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr), "root signature") ||
            !check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&known->root)), "root signature")) return nullptr;
        return known.get();
    }

    // ---- bindings
    void show(const KnownView& view, D3D12_CPU_DESCRIPTOR_HANDLE at) {
        auto from = kept_views->GetCPUDescriptorHandleForHeapStart(); from.ptr += SIZE_T{view.slot} * view_step;
        device->CopyDescriptorsSimple(1, at, from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    void keep(const ViewKey& key, KnownView view, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) {
        const auto old = known_views.find(key);
        if (old == known_views.end() && known_views.size() == kept_view_count) known_views.clear(); // starts over
        view.slot = old == known_views.end() ? UINT(known_views.size()) : old->second.slot;
        auto at = kept_views->GetCPUDescriptorHandleForHeapStart(); at.ptr += SIZE_T{view.slot} * view_step;
        device->CreateShaderResourceView(resource, &desc, at);
        known_views.insert_or_assign(key, view);
    }
    void buffer_view(const Binding& b, const BufferDescriptor& v, bool writable, D3D12_CPU_DESCRIPTOR_HANDLE at, Word counter) {
        bool lasting = !writable;
        const Format format = format_of(v.data_format(), v.number_format());
        const bool raw = b.type == D3D_SIT_BYTEADDRESS || b.type == D3D_SIT_UAV_RWBYTEADDRESS;
        const bool typed = b.type == D3D_SIT_TEXTURE || b.type == D3D_SIT_TBUFFER || b.type == D3D_SIT_UAV_RWTYPED;
        const UINT step = raw ? 4 : typed ? format.bytes : (b.stride ? b.stride : v.stride());
        D3D12_SHADER_RESOURCE_VIEW_DESC read{typed ? format.view : raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN, D3D12_SRV_DIMENSION_BUFFER, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        D3D12_UNORDERED_ACCESS_VIEW_DESC write_to{read.Format, D3D12_UAV_DIMENSION_BUFFER};
        read.Buffer.StructureByteStride = write_to.Buffer.StructureByteStride = raw || typed ? 0 : step;
        read.Buffer.Flags = raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
        write_to.Buffer.Flags = raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
        if (typed && !format.view) { if (!v.empty()) report("buffer format", v.w[3]); read.Format = write_to.Format = DXGI_FORMAT_R32_FLOAT; }
        Memory from;
        if (v.empty() || !step || !memory(v.address(), writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, from, writable ? 0 : v.bytes())) {
            if (!read.Buffer.StructureByteStride && read.Format == DXGI_FORMAT_UNKNOWN) read.Format = write_to.Format = DXGI_FORMAT_R32_FLOAT;
            if (writable) device->CreateUnorderedAccessView(nullptr, nullptr, &write_to, at); else device->CreateShaderResourceView(nullptr, &read, at);
            return;
        }
        ViewKey key{{v.w[0], v.w[1], v.w[2], v.w[3], Word(b.type), Word(b.dimension), b.stride}, UINT64{1} << 32};
        if (!writable) {
            key.words[7] = from.resource != block_at(v.address())->buffer.Get();
            if (const auto known = known_views.find(key); known != known_views.end() && known->second.shape == blocks_shape) { show(known->second, at); return; }
        }
        ID3D12Resource* resource = from.resource;
        UINT64 offset = from.offset;
        const UINT64 bytes = (std::min)(v.bytes(), resource->GetDesc().Width - offset);
        if (writable) written_by_gpu(v.address(), bytes);
        if (offset % (raw ? 16 : step)) { // Direct3D 12 views start at whole elements; the console's anywhere
            const Scratch copy = whole_elements(v.address(), bytes, raw ? 16 : step, writable);
            if (!copy.block) return;
            resource = copy.block->buffer.Get(); offset = copy.offset;
            lasting = false;
        }
        read.Buffer.FirstElement = write_to.Buffer.FirstElement = offset / step;
        read.Buffer.NumElements = write_to.Buffer.NumElements = UINT(bytes / step);
        const bool counted = b.type == D3D_SIT_UAV_APPEND_STRUCTURED || b.type == D3D_SIT_UAV_CONSUME_STRUCTURED || b.type == D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER;
        if (counted && shared(D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) write_to.Buffer.CounterOffsetInBytes = UINT64{counter / 4} * D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT;
        if (writable) device->CreateUnorderedAccessView(resource, counted ? counters.Get() : nullptr, &write_to, at);
        else if (lasting) { keep(key, {0, blocks_shape}, resource, read); show(known_views[key], at); }
        else { making = nullptr; device->CreateShaderResourceView(resource, &read, at); }
    }
    Surface* texture(const TextureDescriptor& t, UINT& base) { // base: the level its first one is
        Shape want;
        want.address = t.address();
        want.format = format_of(t.data_format(), t.number_format());
        const bool samples = t.type() >= 14;
        want.volume = t.type() == 10;
        want.line = t.type() == 8 || t.type() == 12;
        want.width = t.width(); want.height = want.line ? 1 : t.height();
        want.depth = want.volume ? t.depth() : 1;
        want.levels = samples ? 1 : t.last_level() + 1; want.samples = samples ? 1u << t.last_level() : 1;
        want.layers = t.type() == 11 ? (std::max)(6u, t.last_slice() + 1) : t.type() >= 11 && t.type() != 14 ? t.last_slice() + 1 : 1;
        want.tile_mode = t.tile_mode();
        if (!want.format.view) { report("texture format", t.data_format() | (t.number_format() << 8)); return nullptr; }
        for (auto& s : surfaces[want.address]) if (s->swapped && t.data_format() == 10) want.format = swapped(want.format);
        return find(want, !samples, &base, true);
    }
    void texture_view(const Binding& b, const TextureDescriptor& t, bool writable, D3D12_CPU_DESCRIPTOR_HANDLE at, D3D12_RESOURCE_STATES state) {
        const ViewKey key{t.w, UINT64(b.dimension)};
        if (!writable) if (const auto known = known_views.find(key); known != known_views.end()) {
            const KnownView view = known->second;
            if (!view.surface) { show(view, at); return; } // reads as zero
            if (view.shape == view.place->shape) {
                if (t.type() < 14) current(*view.surface);
                if (view.shape == view.place->shape) { transition(*view.surface, state); show(view, at); if (making) making->textures.push_back({view, t.type() < 14}); return; }
            }
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC read{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SRV_DIMENSION(b.dimension), D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        D3D12_UNORDERED_ACCESS_VIEW_DESC write_to{DXGI_FORMAT_R32_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
        switch (b.dimension) {
        case D3D_SRV_DIMENSION_TEXTURE1D: write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D; break;
        case D3D_SRV_DIMENSION_TEXTURE1DARRAY: write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY; break;
        case D3D_SRV_DIMENSION_TEXTURE2DARRAY: write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY; break;
        case D3D_SRV_DIMENSION_TEXTURE3D: write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D; break;
        default: break;
        }
        UINT base = 0;
        Surface* s = t.empty() || writable ? nullptr : stencil_of(t);
        const bool stencil = s != nullptr;
        if (!s && !t.empty()) s = texture(t, base);
        // A program may find a texture of a kind it cannot read; Direct3D 12 takes no such view.
        if (s && !(b.dimension == D3D_SRV_DIMENSION_TEXTURE3D ? s->volume : b.dimension == D3D_SRV_DIMENSION_TEXTURE1D || b.dimension == D3D_SRV_DIMENSION_TEXTURE1DARRAY ? s->line :
            b.dimension == D3D_SRV_DIMENSION_TEXTURE2DMS || b.dimension == D3D_SRV_DIMENSION_TEXTURE2DMSARRAY ? s->samples > 1 : !s->volume && !s->line && s->samples == 1 &&
            (b.dimension != D3D_SRV_DIMENSION_TEXTURECUBE && b.dimension != D3D_SRV_DIMENSION_TEXTURECUBEARRAY || s->layers >= t.first_slice() + 6 && s->width == s->height))) { report("texture of another kind than the program reads", t.address()); s = nullptr; }
        if (s && writable && !(s->image->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) { report("program that writes this texture", t.address()); s = nullptr; }
        if (!s) {
            if (writable) device->CreateUnorderedAccessView(nullptr, nullptr, &write_to, at); else device->CreateShaderResourceView(nullptr, &read, at);
            if (!writable && t.empty()) keep(key, {}, nullptr, read); else making = nullptr;
            return;
        }
        DXGI_FORMAT format = format_of(t.data_format(), t.number_format()).view;
        if (s->swapped) format = swapped(format_of(t.data_format(), t.number_format())).view;
        if (s->depth_target) format = s->format.typeless == DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_R16_UNORM : s->format.typeless == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS :
            s->format.typeless == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
        if (stencil) format = s->format.typeless == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        const UINT first = base + (t.type() >= 14 ? 0 : t.first_level()), slice = t.first_slice();
        // The title may leave a description that names parts the texture does not have. Direct3D 12 gives up for good on such a view.
        if ((t.type() < 14 && t.last_level() < t.first_level()) || first >= s->levels || (!s->volume && slice >= s->layers)) {
            report("parts a texture does not have", t.address());
            if (writable) device->CreateUnorderedAccessView(nullptr, nullptr, &write_to, at); else device->CreateShaderResourceView(nullptr, &read, at);
            making = nullptr;
            return;
        }
        const UINT mips = t.type() >= 14 ? 1 : (std::min)(t.last_level() - t.first_level() + 1, s->levels - first);
        const UINT slices = s->volume ? 1 : (std::max)(1u, (std::min)(s->layers, t.last_slice() + 1) - slice);
        if (!writable) transition(*s, state);
        else for (UINT i = 0; i < slices; ++i) transition(*s, state, s->subresource(first, s->volume ? 0 : slice + i), 1); // it may read another level meanwhile
        if (writable) {
            write_to.Format = format;
            switch (write_to.ViewDimension) {
            case D3D12_UAV_DIMENSION_TEXTURE2D: write_to.Texture2D = {first, 0}; if (slice) { write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY; write_to.Texture2DArray = {first, slice, 1, 0}; } break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: write_to.Texture2DArray = {first, slice, slices, 0}; break;
            case D3D12_UAV_DIMENSION_TEXTURE1D: write_to.Texture1D = {first}; if (slice) { write_to.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY; write_to.Texture1DArray = {first, slice, 1}; } break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: write_to.Texture1DArray = {first, slice, slices}; break;
            case D3D12_UAV_DIMENSION_TEXTURE3D: write_to.Texture3D = {first, 0, UINT_MAX}; break;
            default: break;
            }
            own(*s);
            device->CreateUnorderedAccessView(s->image.Get(), nullptr, &write_to, at);
            return;
        }
        UINT mapping[4]{};
        for (unsigned i = 0; i < 4; ++i) {
            const Word from = t.swizzle(i);
            UINT component = from >= 4 ? from - 4 : from == 1 ? 5 : 4;
            if (s->swapped && from >= 4 && component != 3) component = component == 1 ? 1 : 2 - component;
            if (stencil && from >= 4) component = from == 4 ? 1 : 4; // Direct3D 12 shows it as the second one
            mapping[i] = component;
        }
        read.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(mapping[0], mapping[1], mapping[2], mapping[3]);
        read.Format = format;
        const float least = (std::min)(base + t.least_level(), float(first + mips - 1));
        switch (read.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE2D: if (slice) { read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; read.Texture2DArray = {first, mips, slice, 1, UINT(stencil), least}; } else read.Texture2D = {first, mips, UINT(stencil), least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: read.Texture2DArray = {first, mips, slice, slices, UINT(stencil), least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE1D: if (slice) { read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY; read.Texture1DArray = {first, mips, slice, 1, least}; } else read.Texture1D = {first, mips, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: read.Texture1DArray = {first, mips, slice, slices, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE3D: read.Texture3D = {first, mips, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE: read.TextureCube = {first, mips, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: read.TextureCubeArray = {first, mips, slice, slices / 6, least}; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMS: break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: read.Texture2DMSArray = {slice, slices}; break;
        default: break;
        }
        const Place& place = surfaces[s->address];
        const KnownView made{0, place.shape, &place, s};
        keep(key, made, s->image.Get(), read);
        show(known_views[key], at);
        if (making) making->textures.push_back({made, t.type() < 14});
    }
    D3D12_SAMPLER_DESC sampler(const std::array<Word, 4>& w, bool compare) {
        D3D12_SAMPLER_DESC out{};
        const auto address = [&](unsigned at) {
            switch (bits(w[0], at, 3)) {
            case 0: return D3D12_TEXTURE_ADDRESS_MODE_WRAP; case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR; case 2: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            case 3: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE; default: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
            }
        };
        out.AddressU = address(0); out.AddressV = address(3); out.AddressW = address(6);
        const Word mag = bits(w[2], 20, 2), min = bits(w[2], 22, 2), mip = bits(w[2], 26, 2);
        const auto reduction = compare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
        out.MaxAnisotropy = 1u << (std::min)(4u, bits(w[0], 9, 3));
        out.Filter = mag >= 2 || min >= 2 ? D3D12_ENCODE_ANISOTROPIC_FILTER(reduction) :
            D3D12_ENCODE_BASIC_FILTER(min ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, mag ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, mip == 2 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, reduction);
        out.ComparisonFunc = D3D12_COMPARISON_FUNC(bits(w[0], 12, 3) + 1);
        out.MinLOD = float(bits(w[1], 0, 12)) / 256;
        out.MaxLOD = mip ? float(bits(w[1], 12, 12)) / 256 : out.MinLOD;
        out.MipLODBias = float(int(bits(w[2], 0, 14) << 18) >> 18) / 256;
        const Word border = w[3] >> 30;
        for (int i = 0; i < 4; ++i) out.BorderColor[i] = border == 2 || (border == 1 && i == 3) ? 1.0f : 0.0f;
        return out;
    }
    // Whether a table can be shown again as it is; what it names is then ready to be read.
    bool again(KnownTable& table) {
        constexpr auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (views_taken - table.at > view_count / 2 - 4096 || table.blocks_shape != blocks_shape) return false; // the views of lists on their way are never half a heap old
        if (table.changes != changes) {
            for (const auto& [view, titles] : table.textures) if (view.shape != view.place->shape) return false;
            for (const auto& [view, titles] : table.textures) {
                if (titles) current(*view.surface);
                if (view.shape != view.place->shape) return false;
                transition(*view.surface, state);
            }
            table.changes = changes;
        }
        if (table.looked != looks || table.copies_shape != copies_shape) {
            for (const auto& use : table.memory) if (copied(*use.block, use.address - use.block->address, use.bytes) != use.copied) return false;
            table.looked = looks; table.copies_shape = copies_shape;
        }
        for (const auto& use : table.memory) access(use.copied ? *use.block->copy : *use.block, state);
        return true;
    }
    void bind(const Shader& s, const Layout& l, int index, const Table* table, const Places& places, bool compute) {
        static const Table nothing;
        if (!table) table = &nothing;
        const auto fetch = [&](const auto& slots, UINT slot, auto& out) { return slot < slots.size() && slots[slot] != Places::absent && table->read(slots[slot], out); };
        const UINT constant_views = l.constants_in_tables && !s.constants.empty() ? take_views(UINT(s.constants.size())) : 0;
        for (UINT i = 0; i < s.constants.size(); ++i) {
            BufferDescriptor v;
            UINT64 size = 256;
            D3D12_GPU_VIRTUAL_ADDRESS at = zero->GetGPUVirtualAddress();
            if (fetch(places.constants, s.constants[i].slot, v) && !v.empty()) {
                Memory from;
                if (memory(v.address(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, from, (std::min)(UINT64{65536}, v.bytes()))) {
                    at = from.address(); size = ((std::min)(UINT64{65536}, v.bytes()) + 255) & ~255ull;
                    if (at % 256) { const UINT64 bytes = (std::min)(UINT64{65536}, v.bytes()); const auto copy = upload((bytes + 255) & ~255ull, 256); std::memcpy(copy.data, reinterpret_cast<const void*>(v.address()), bytes); at = copy.address(); }
                }
            }
            if (l.constants_in_tables) { const D3D12_CONSTANT_BUFFER_VIEW_DESC desc{at, UINT(size)}; device->CreateConstantBufferView(&desc, view_cpu(constant_views + i)); continue; }
            if (compute) list.SetComputeRootConstantBufferView(l.constants[index] + i, at); else list.SetGraphicsRootConstantBufferView(l.constants[index] + i, at);
        }
        if (l.constants_in_tables && !s.constants.empty()) { if (compute) list.SetComputeRootDescriptorTable(l.constants[index], view_gpu(constant_views)); else list.SetGraphicsRootDescriptorTable(l.constants[index], view_gpu(constant_views)); }
        const auto resources = [&](const std::vector<Binding>& all, int parameter, bool writable) {
            if (all.empty()) return;
            const auto set = [&](UINT at) { if (compute) list.SetComputeRootDescriptorTable(parameter, view_gpu(at)); else list.SetGraphicsRootDescriptorTable(parameter, view_gpu(at)); };
            KnownTable fresh;
            UINT64 key = 0;
            if (!writable) {
                key = reinterpret_cast<UINT64>(&all);
                for (const Binding& b : all) {
                    if (b.slot >= places.textures.size() || places.textures[b.slot] == Places::absent) { key = mix(key, 1); continue; }
                    const bool whole = b.slot < places.whole_textures.size() && places.whole_textures[b.slot];
                    std::array<UINT64, 4> words{};
                    if (whole) (void)table->read(places.textures[b.slot], words); else { std::array<UINT64, 2> half{}; if (table->read(places.textures[b.slot], half)) std::copy(half.begin(), half.end(), words.begin()); }
                    key = mix(key, whole ? 2 : 3);
                    for (const UINT64 w : words) key = mix(key, w);
                }
                record();
                if (KnownTable* const known = known_table(key); known && again(*known)) { set(UINT(known->at % view_count)); return; }
                making = &fresh;
            }
            const UINT first = take_views(UINT(all.size()));
            fresh.at = views_taken - all.size();
            for (UINT i = 0; i < all.size(); ++i) {
                TextureDescriptor t;
                BufferDescriptor v;
                const bool whole = writable ? all[i].slot < places.whole_images.size() && places.whole_images[all[i].slot] : all[i].slot < places.whole_textures.size() && places.whole_textures[all[i].slot];
                const auto read = [&](auto& out) { return writable ? fetch(places.images, all[i].slot, out) : fetch(places.textures, all[i].slot, out); };
                if (!whole) (void)read(v); else if (read(t)) std::copy_n(t.w.begin(), 4, v.w.begin());
                const bool buffer_type = all[i].type != D3D_SIT_TEXTURE && all[i].type != D3D_SIT_UAV_RWTYPED ? true : all[i].dimension == D3D_SRV_DIMENSION_BUFFER || all[i].dimension == D3D_SRV_DIMENSION_BUFFEREX;
                if (buffer_type && v.w[3] >> 31) v = {}; // a texture left bound where the program reads a buffer
                if (buffer_type) buffer_view(all[i], v, writable, view_cpu(first + i), (compute ? 0x100 : 0) + all[i].slot * 4); // the driver's places for the counters
                else texture_view(all[i], whole && t.texture() ? t : TextureDescriptor{}, writable, view_cpu(first + i),
                    writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            set(first);
            if (making) {
                making = nullptr;
                fresh.changes = 0; fresh.blocks_shape = blocks_shape; fresh.count = UINT(all.size());
                fresh.looked = looks; fresh.copies_shape = copies_shape;
                remember(key, std::move(fresh));
            }
        };
        resources(s.inputs, l.inputs[index], false);
        resources(s.outputs, l.outputs[index], true);
        if (!s.samplers.empty()) {
            std::array<std::array<Word, 4>, D3D12_COMMONSHADER_SAMPLER_SLOT_COUNT> all_words{};
            const std::span words(all_words.data(), s.samplers.size());
            UINT64 key = words.size();
            for (UINT i = 0; i < words.size(); ++i) {
                (void)fetch(places.samplers, s.samplers[i].slot, words[i]);
                for (const Word w : words[i]) key = mix(key, w);
                key = mix(key, s.samplers[i].compare);
            }
            auto known = sampler_tables.find(key);
            if (known == sampler_tables.end()) {
                if (next_sampler + words.size() > sampler_count) { report("number of sampler tables", next_sampler); return; }
                auto cpu = samplers->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += SIZE_T{next_sampler} * sampler_step;
                auto gpu = samplers->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += UINT64{next_sampler} * sampler_step;
                for (UINT i = 0; i < words.size(); ++i, cpu.ptr += sampler_step) { const auto desc = sampler(words[i], s.samplers[i].compare); device->CreateSampler(&desc, cpu); }
                next_sampler += UINT(words.size());
                known = sampler_tables.emplace(key, gpu).first;
            }
            if (compute) list.SetComputeRootDescriptorTable(l.samplers[index], known->second);
            else if (now.samplers[index] != known->second.ptr) { list.SetGraphicsRootDescriptorTable(l.samplers[index], known->second); now.samplers[index] = known->second.ptr; }
        }
    }

    // ---- draws
    static D3D12_BLEND blend_factor(Word f) {
        constexpr D3D12_BLEND table[]{D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA,
            D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_DEST_COLOR, D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR,
            D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_INV_SRC1_COLOR, D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_INV_SRC1_ALPHA, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR};
        return f < _countof(table) ? table[f] : D3D12_BLEND_ONE;
    }
    static D3D12_BLEND alpha_factor(D3D12_BLEND f) { // the console also takes the color factors here
        switch (f) {
        case D3D12_BLEND_SRC_COLOR: return D3D12_BLEND_SRC_ALPHA; case D3D12_BLEND_INV_SRC_COLOR: return D3D12_BLEND_INV_SRC_ALPHA;
        case D3D12_BLEND_DEST_COLOR: return D3D12_BLEND_DEST_ALPHA; case D3D12_BLEND_INV_DEST_COLOR: return D3D12_BLEND_INV_DEST_ALPHA;
        case D3D12_BLEND_SRC1_COLOR: return D3D12_BLEND_SRC1_ALPHA; case D3D12_BLEND_INV_SRC1_COLOR: return D3D12_BLEND_INV_SRC1_ALPHA;
        default: return f;
        }
    }
    static D3D12_BLEND_OP blend_op(Word op) {
        constexpr D3D12_BLEND_OP table[]{D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX, D3D12_BLEND_OP_REV_SUBTRACT};
        return op < 5 ? table[op] : D3D12_BLEND_OP_ADD;
    }
    static D3D12_STENCIL_OP stencil_op(Word op) {
        switch (op) {
        case 0: return D3D12_STENCIL_OP_KEEP; case 1: return D3D12_STENCIL_OP_ZERO; case 3: case 4: return D3D12_STENCIL_OP_REPLACE; case 5: return D3D12_STENCIL_OP_INCR_SAT; case 6: return D3D12_STENCIL_OP_DECR_SAT;
        case 7: return D3D12_STENCIL_OP_INVERT; case 8: return D3D12_STENCIL_OP_INCR; case 9: return D3D12_STENCIL_OP_DECR; default: return D3D12_STENCIL_OP_KEEP;
        }
    }

    template <class Build> std::unique_ptr<Pipeline> compiled(Build build) {
        auto out = std::make_unique<Pipeline>();
        out->build = std::move(build);
        compiler.post([pipeline = out.get()] { pipeline->make(); });
        return out;
    }
    void use(Pipeline& pipeline) {
        if (now.pipeline == &pipeline) return;
        now.pipeline = &pipeline;
        list.add([&pipeline](CommandStream::Player& player) {
            ID3D12PipelineState* const made = pipeline.get();
            if ((player.usable = made != nullptr)) player.list->SetPipelineState(made);
        });
    }
    void draw(const State& state, const Draw& call) {
        if (!device || (!call.arguments && (!call.count || !call.instances))) return;
        const auto& c = state.context;
        const Stages stages{c[reg::stages]};
        const bool geometry_stage = stages.geometry(), tessellated = stages.tessellation();
        const auto in_register = [&](Word which) { return std::uint64_t{state.shader[which]} << 8; };
        const UINT64 last_program = geometry_stage ? in_register(shader::export_program) : state.programs[stage_vertex];
        const UINT64 vertex_program = tessellated ? in_register(shader::local_program) : last_program;
        static const Program none;
        const Program& hull = tessellated ? program(stage_hull, in_register(shader::hull_program)) : none;
        const Program& domain = tessellated ? program(stage_domain, last_program) : none;
        if (tessellated && (!hull.shader || !domain.shader)) { report(hull.shader ? "domain program" : "hull program", hull.shader ? last_program : in_register(shader::hull_program)); return; }
        const Program& vertex = program(stage_vertex, vertex_program);
        const Program& geometry = geometry_stage ? program(stage_geometry, state.programs[stage_geometry]) : none;
        if (geometry_stage && !geometry.shader) { report("geometry program", state.programs[stage_geometry]); return; }
        // A depth-only draw leaves the last pixel program in place but asks nothing of it.
        const bool shades = c[reg::pixel_color_format] || c[reg::pixel_depth_format] || c[reg::db_shader_control];
        const Program& pixel = shades && state.programs[stage_pixel] ? program(stage_pixel, state.programs[stage_pixel]) : none;
        if (!vertex.shader) { report("vertex program", vertex_program); return; }
        const Word mask = shades && bits(c[reg::color_control], 4, 3) ? c[reg::cb_target_mask] & c[reg::cb_shader_mask] : 0;
        std::array<Surface*, 8> colors{};
        std::array<Part, 8> parts{};
        std::array<DXGI_FORMAT, 8> formats{};
        UINT color_count = 0;
        Word width = 16384, height = 16384;
        for (UINT i = 0; i < 8; ++i) {
            const Word* const target_words = &c[reg::color_base + i * reg::color_stride];
            if (!bits(mask, i * 4, 4) || !bits(target_words[reg::color_info], 2, 5) || !target_words[0]) continue;
            colors[i] = color(state, i, parts[i], formats[i]);
            if (!colors[i]) return;
            settle(state, i, *colors[i], parts[i], formats[i]);
            color_count = i + 1;
            width = (std::min)(width, (std::max)(1u, colors[i]->width >> parts[i].level)); height = (std::min)(height, (std::max)(1u, colors[i]->height >> parts[i].level));
        }
        const Word depth_control = c[reg::depth_control];
        const bool depth_test = bits(depth_control, 1, 1), depth_write = depth_test && bits(depth_control, 2, 1), stencil_test = bits(depth_control, 0, 1);
        Surface* const z = (depth_test || stencil_test) && bits(c[reg::db_z_info], 0, 2) && c[reg::db_z_base] ? depth(state) : nullptr;
        if (z) { width = (std::min)(width, z->width); height = (std::min)(height, z->height); }

        Shader* vs = shader(vertex.shader);
        Shader* ps = pixel.shader ? shader(pixel.shader) : nullptr;
        PerStage<Shader*> used{vs, ps, geometry.shader ? shader(geometry.shader) : nullptr, hull.shader ? shader(hull.shader) : nullptr, domain.shader ? shader(domain.shader) : nullptr};
        const PerStage<const Program*> programs{&vertex, &pixel, &geometry, &hull, &domain};
        PerStage<const Places*> places{};
        for (unsigned i = 0; i < places.size(); ++i) places[i] = programs[i]->places.get();
        if (geometry_stage || tessellated || ps) { // from the last stage back to the first
            constexpr Stage order[]{stage_pixel, stage_geometry, stage_domain, stage_hull, stage_vertex};
            const Program* after = nullptr;
            Stage next{};
            bool first = true;
            for (const Stage stage : order) {
                if (!programs[stage]->shader) continue;
                if (after && first) {
                    const Pair& pair = paired(*programs[stage], *after);
                    used[stage] = pair.before; used[next] = pair.after; places[stage] = pair.before_places.get(); places[next] = pair.after_places.get();
                    first = false;
                } else if (after && used[next]) { const Chosen& one = ahead_of(*used[next], *programs[stage]); used[stage] = one.shader; places[stage] = one.places.get(); }
                after = programs[stage]; next = stage;
            }
        }
        vs = used[stage_vertex]; ps = used[stage_pixel];
        Shader *const gs = used[stage_geometry], *const hs = used[stage_hull], *const ds = used[stage_domain];
        if (!vs || (pixel.shader && !ps) || (geometry.shader && !gs) || (tessellated && (!hs || !ds))) { report("shader of a draw", vertex.shader->id); return; }
        if (!pixel.shader && color_count) { report("pixel program", state.programs[stage_pixel]); return; }
        if (!color_count && !z && std::ranges::all_of(used, [](const Shader* s) { return !s || s->outputs.empty(); })) return; // leaves nothing behind
        const Layout* const signature = layout(used);
        if (!signature) return;

        // Pipeline: every state that Direct3D 12 fixes at creation.
        const Word primitive = bits(state.primitive, 9, 6), corners = bits(state.primitive, 20, 6); // corners: of a patch
        const D3D_PRIMITIVE_TOPOLOGY topology = primitive == 4 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST : primitive == 6 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : primitive == 1 ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST :
            primitive == 2 ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : primitive == 3 ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP :
            primitive >= 10 && primitive <= 13 ? D3D_PRIMITIVE_TOPOLOGY(D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ + primitive - 10) : primitive == 9 && corners && corners <= 32 ? D3D_PRIMITIVE_TOPOLOGY(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + corners - 1) : D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        if (!topology || (primitive == 9) != tessellated) { report("primitive type", state.primitive); return; }
        const bool restart = primitive == 6 || primitive == 3 || primitive == 11 || primitive == 13 ? call.indexed && bits(c[reg::restart_enable], 0, 1) : false;
        // The alpha of the first target chooses the samples a pixel covers; the program may say otherwise.
        const bool alpha_covers = ps && bits(c[reg::alpha_to_mask], 0, 1) && !bits(c[reg::db_shader_control], 11, 1);
        UINT64 key = mix(mix(vs->id, ps ? ps->id : 0), gs ? gs->id : 0);
        if (tessellated) key = mix(mix(key, hs->id), ds->id);
        for (const UINT64 v : {UINT64{vertex.reads_id}, UINT64{c[reg::step_rates]} | UINT64{c[reg::step_rates + 1]} << 32, UINT64{primitive}, UINT64{mask}, UINT64{depth_control}, UINT64{c[reg::stencil_control]}, UINT64{c[reg::stencil_reference]} >> 8, UINT64{c[reg::raster_control]}, UINT64{c[reg::clip_control]},
            UINT64{c[reg::offset_clamp]}, UINT64{c[reg::offset_front_scale]}, UINT64{c[reg::offset_front]}, UINT64{c[reg::sample_mask]}, UINT64{c[reg::color_control]}, UINT64{alpha_covers}, UINT64{restart} | UINT64{state.index_type & 1} << 1}) key = mix(key, v);
        for (UINT i = 0; i < color_count; ++i) { key = mix(key, formats[i]); key = mix(key, c[reg::blend + i]); key = mix(key, colors[i] ? colors[i]->samples : 0); }
        key = mix(key, z ? UINT64{UINT(z->format.view)} | UINT64{z->samples} << 32 : 0);
        auto& known = pipelines[key];
        if (!known) {
            std::unique_ptr<Pipeline> pipeline;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = signature->root.Get();
            std::vector<std::uint8_t> vertex_code;
            if (const auto missing = ps ? unmatched(*(gs ? gs : ds ? ds : vs), *ps) : std::vector<D3D11_SIGNATURE_PARAMETER_DESC>{}; !missing.empty()) {
                vertex_code = vs->code;
                if (gs || ds || !check(add_zero_outputs(vertex_code, missing), "shader linkage")) report("inputs the stage before leaves out", ps->id);}
            desc.VS = {vs->code.data(), vs->code.size()};
            if (ps) desc.PS = {ps->code.data(), ps->code.size()};
            if (gs) desc.GS = {gs->code.data(), gs->code.size()};
            if (tessellated) { desc.HS = {hs->code.data(), hs->code.size()}; desc.DS = {ds->code.data(), ds->code.size()}; }
            desc.SampleMask = c[reg::sample_mask] & 0xffff ? c[reg::sample_mask] & 0xffff : UINT_MAX;
            desc.SampleDesc.Count = 1;
            desc.BlendState.IndependentBlendEnable = TRUE;
            desc.BlendState.AlphaToCoverageEnable = alpha_covers;
            for (UINT i = 0; i < 8; ++i) {
                auto& to = desc.BlendState.RenderTarget[i];
                const Word b = c[reg::blend + i];
                const Word kind = bits(c[reg::color_base + i * reg::color_stride + reg::color_info], 8, 3);
                to.BlendEnable = colors[i] && bits(b, 30, 1) && kind != 4 && kind != 5; // whole numbers are never blended
                to.SrcBlend = blend_factor(bits(b, 0, 5)); to.DestBlend = blend_factor(bits(b, 8, 5)); to.BlendOp = blend_op(bits(b, 5, 3));
                const bool separate = bits(b, 29, 1);
                to.SrcBlendAlpha = separate ? blend_factor(bits(b, 16, 5)) : alpha_factor(to.SrcBlend); to.DestBlendAlpha = separate ? blend_factor(bits(b, 24, 5)) : alpha_factor(to.DestBlend);
                to.SrcBlendAlpha = alpha_factor(to.SrcBlendAlpha); to.DestBlendAlpha = alpha_factor(to.DestBlendAlpha);
                to.BlendOpAlpha = separate ? blend_op(bits(b, 21, 3)) : to.BlendOp;
                to.LogicOp = D3D12_LOGIC_OP_NOOP;
                to.RenderTargetWriteMask = UINT8(bits(mask, i * 4, 4));
                if (colors[i]) { desc.RTVFormats[i] = formats[i]; desc.SampleDesc.Count = colors[i]->samples; }
            }
            desc.NumRenderTargets = color_count;
            if (bits(c[reg::color_control], 16, 8) != 0xCC) report("logic operation", c[reg::color_control]);
            const Word raster = c[reg::raster_control];
            desc.RasterizerState.FillMode = bits(raster, 3, 2) && bits(raster, 5, 3) == 1 ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
            desc.RasterizerState.CullMode = bits(raster, 0, 1) ? D3D12_CULL_MODE_FRONT : bits(raster, 1, 1) ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
            desc.RasterizerState.FrontCounterClockwise = !bits(raster, 2, 1);
            if (bits(raster, 11, 1)) {
                desc.RasterizerState.DepthBias = INT(number(c[reg::offset_front])); desc.RasterizerState.DepthBiasClamp = number(c[reg::offset_clamp]);
                desc.RasterizerState.SlopeScaledDepthBias = number(c[reg::offset_front_scale]) / 16;
            }
            desc.RasterizerState.DepthClipEnable = !bits(c[reg::clip_control], 26, 1);
            desc.RasterizerState.MultisampleEnable = desc.SampleDesc.Count > 1;
            if (z) {
                desc.DSVFormat = z->format.view; desc.SampleDesc.Count = z->samples;
                auto& d = desc.DepthStencilState;
                d.DepthEnable = depth_test; d.DepthWriteMask = depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO; d.DepthFunc = D3D12_COMPARISON_FUNC(bits(depth_control, 4, 3) + 1);
                d.StencilEnable = stencil_test; d.StencilReadMask = UINT8(bits(c[reg::stencil_reference], 8, 8)); d.StencilWriteMask = UINT8(bits(c[reg::stencil_reference], 16, 8));
                const auto face = [&](unsigned at, unsigned function) { return D3D12_DEPTH_STENCILOP_DESC{stencil_op(bits(c[reg::stencil_control], at, 4)), stencil_op(bits(c[reg::stencil_control], at + 8, 4)), stencil_op(bits(c[reg::stencil_control], at + 4, 4)), D3D12_COMPARISON_FUNC(bits(depth_control, function, 3) + 1)}; };
                d.FrontFace = face(0, 8); d.BackFace = bits(depth_control, 7, 1) ? face(12, 20) : d.FrontFace;
            }
            auto elements = vs->attributes; // the console reads zeroes where the layout has nothing for the program
            for (const VertexRead& read : *vertex.reads) for (UINT i = 0; i < elements.size(); ++i) if (vs->attribute_registers[i] == read.input) {
                auto& e = elements[i];
                e.Format = read.format; e.InputSlot = read.slot; e.AlignedByteOffset = read.offset;
                if (e.InputSlot >= unbound_slot) { report("vertex buffer slot", read.slot); return; }
                if (read.index == VertexRead::by_vertex) continue;
                e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
                e.InstanceDataStepRate = read.index == VertexRead::by_instance ? read.instances : c[reg::step_rates + (read.index == VertexRead::by_second_rate)];
            }
            desc.IBStripCutValue = !restart ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED : state.index_type & 1 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
            desc.PrimitiveTopologyType = tessellated ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH : primitive == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT : primitive <= 3 || primitive == 10 || primitive == 11 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            struct Order { D3D12_GRAPHICS_PIPELINE_STATE_DESC desc; std::vector<std::uint8_t> vertex_code; std::vector<D3D12_INPUT_ELEMENT_DESC> elements; };
            const auto order = std::make_shared<Order>(Order{desc, std::move(vertex_code), std::move(elements)}); // shaders and root signatures stay
            if (!order->vertex_code.empty()) order->desc.VS = {order->vertex_code.data(), order->vertex_code.size()};
            order->desc.InputLayout = {order->elements.data(), UINT(order->elements.size())};
            pipeline = compiled([this, order](auto& made) { check(device->CreateGraphicsPipelineState(&order->desc, IID_PPV_ARGS(&made)), "pipeline"); });
            known = std::move(pipeline);
        }

        for (int tries = 0; tries < 4; ++tries) { // memory the GPU still writes ends the list when the processor has to read it: then all goes to the next one
            record();
            if (now.root != signature->root.Get()) { list.SetGraphicsRootSignature(signature->root.Get()); now.root = signature->root.Get(); now.samplers = {}; }
            forget_bound(); returned.clear(); // of a draw given up on
            for (unsigned i = 0; i < used.size(); ++i) if (used[i]) bind(*used[i], *signature, i, call.tables[i], *places[i], false);
            if (recording && now.root == signature->root.Get()) break;
        }
        // Targets last: a texture of an earlier pass may have become a target now.
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> handles{};
        UINT64 target_key = color_count + 1;
        for (UINT i = 0; i < color_count; ++i) {
            if (!colors[i]) { handles[i] = null_target(); continue; }
            transition(*colors[i], D3D12_RESOURCE_STATE_RENDER_TARGET, colors[i]->subresource(parts[i].level, parts[i].layer), 1);
            handles[i] = target(*colors[i], formats[i], parts[i].level, parts[i].layer);
            own(*colors[i]);
            target_key = mix(target_key, handles[i].ptr);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE depth_handle{};
        if (z) {
            transition(*z, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            depth_handle = target(*z, z->format.view, 0, bits(c[reg::db_depth_view], 0, 11));
            own(*z);
            target_key = mix(target_key, depth_handle.ptr);
        }
        if (now.targets != target_key) { list.OMSetRenderTargets(color_count, handles.data(), z ? &depth_handle : nullptr); now.targets = target_key; }
        use(*known);
        if (now.topology != topology) { list.IASetPrimitiveTopology(topology); now.topology = topology; }

        const float x_scale = number(c[reg::viewport]), x = number(c[reg::viewport + 1]), y_scale = number(c[reg::viewport + 2]), y = number(c[reg::viewport + 3]);
        const float z_scale = number(c[reg::viewport + 4]), z_offset = number(c[reg::viewport + 5]);
        const D3D12_VIEWPORT viewport{x - x_scale, y + y_scale, 2 * x_scale, -2 * y_scale, z_offset, z_offset + z_scale};
        const Word low = c[reg::scissor], high = c[reg::scissor + 1];
        const D3D12_RECT area{LONG(bits(low, 0, 15)), LONG(bits(low, 16, 15)), LONG((std::min)(width, bits(high, 0, 15))), LONG((std::min)(height, bits(high, 16, 15)))};
        if (!now.placed || std::memcmp(&now.viewport, &viewport, sizeof viewport) || std::memcmp(&now.area, &area, sizeof area)) {
            list.RSSetViewports(viewport); list.RSSetScissorRects(area);
            now.viewport = viewport; now.area = area; now.placed = true;
        }
        if (stencil_test) list.OMSetStencilRef(bits(c[reg::stencil_reference], 0, 8));
        const std::array factor{number(c[reg::blend_constant]), number(c[reg::blend_constant + 1]), number(c[reg::blend_constant + 2]), number(c[reg::blend_constant + 3])};
        if (!now.mixed || std::memcmp(&now.factor, &factor, sizeof factor)) { list.OMSetBlendFactor(factor.data()); now.factor = factor; now.mixed = true; }

        const Table* const vertex_table = call.tables[stage_vertex];
        UINT slots = 0;
        std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertices;
        for (const VertexRead& read : *vertex.reads) if (read.slot == slots && slots < vertices.size()) {
            BufferDescriptor v;
            Memory from;
            auto& view = vertices[slots++] = {};
            if (vertex_table && vertex_table->read(read.table, v) && !v.empty() && memory(v.address(), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, from, v.bytes()))
                view = {from.address(), UINT((std::min)(v.bytes(), from.size - from.offset)), v.stride()};
        }
        if (slots) list.IASetVertexBuffers(0, slots, vertices.data());
        if (call.indexed) {
            const bool wide = state.index_type & 1;
            Memory from;
            const UINT64 bytes = call.arguments ? UINT64{0xFFFFFFFF} : UINT64{call.count} * (wide ? 4 : 2), at = state.index_address + UINT64{call.first} * (wide ? 4 : 2);
            if (!memory(at, D3D12_RESOURCE_STATE_INDEX_BUFFER, from, call.arguments ? 0 : bytes)) return;
            const D3D12_INDEX_BUFFER_VIEW view{from.address(), UINT((std::min)(bytes, from.size - from.offset)), wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
            list.IASetIndexBuffer(view);
        }
        if (call.arguments) indirect(call.indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, call.arguments, call.most, call.stride, call.number);
        else if (call.indexed) list.DrawIndexedInstanced(call.count, call.instances, 0, call.base_vertex, call.first_instance);
        else list.DrawInstanced(call.count, call.instances, call.first, call.first_instance);
        drawn();
    }
    // The amounts come from memory the GPU itself may have written; both systems lay them out alike.
    std::map<std::pair<D3D12_INDIRECT_ARGUMENT_TYPE, UINT>, ComPtr<ID3D12CommandSignature>> indirect_kinds;
    void indirect(D3D12_INDIRECT_ARGUMENT_TYPE type, UINT64 arguments, UINT most = 1, UINT stride = 0, UINT64 number = 0) {
        const UINT bytes = type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ? 16 : type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? 20 : 12;
        if (!stride) stride = bytes;
        if (stride < bytes || stride % 4) { report("distance of indirect draws", stride); return; }
        auto& kind = indirect_kinds[{type, stride}];
        if (!kind) {
            D3D12_INDIRECT_ARGUMENT_DESC argument{};
            argument.Type = type;
            const D3D12_COMMAND_SIGNATURE_DESC desc{stride, 1, &argument, 0};
            if (!check(device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&kind)), "indirect draw")) return;
        }
        Memory from, count{};
        if (!memory(arguments, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, from) || (number && !memory(number, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, count))) return;
        const UINT64 fit = from.size - from.offset < bytes ? 0 : (from.size - from.offset - bytes) / stride + 1;
        const UINT draws = UINT((std::min)(fit, UINT64{number ? 0xFFFF : most})); // the console does not limit the number in memory
        if (draws) list.ExecuteIndirect(kind.Get(), draws, from.resource, from.offset, count.resource, count.offset);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE nothing_{};
    D3D12_CPU_DESCRIPTOR_HANDLE null_target() {
        if (!nothing_.ptr) {
            nothing_ = targets->GetCPUDescriptorHandleForHeapStart(); nothing_.ptr += SIZE_T{next_target++} * target_step;
            const D3D12_RENDER_TARGET_VIEW_DESC desc{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
            device->CreateRenderTargetView(nullptr, &desc, nothing_);
        }
        return nothing_;
    }

    void dispatch(const State& state, const Table* table, Word x, Word y, Word z, UINT64 arguments) {
        const Program& found = program(stage_compute, state.programs[stage_compute]);
        if (!found.shader) { report("compute program", state.programs[stage_compute]); return; }
        Shader* const cs = shader(found.shader);
        const Layout* const signature = cs ? layout({cs}, true) : nullptr;
        if (!signature) return;
        auto& pipeline = pipelines[mix(cs->id, 0xC5)];
        if (!pipeline) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = signature->root.Get(); desc.CS = {cs->code.data(), cs->code.size()};
            pipeline = compiled([this, desc](auto& made) { check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&made)), "compute pipeline"); });
        }
        for (int tries = 0; tries < 4; ++tries) { // as for draws
            record();
            const UINT64 in = lists;
            list.SetComputeRootSignature(signature->root.Get());
            use(*pipeline);
            forget_bound(); returned.clear();
            bind(*cs, *signature, 0, table, *found.places, true);
            if (recording && in == lists) break;
        }
        if (arguments) indirect(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, arguments); else list.Dispatch(x, y, z);
        drawn();
    }

    // ---- the driver's own operations
    void clear_color(const State& state, bool compressed) {
        if (compressed) { cleared.insert(place_of(std::uint64_t{state.context[reg::color_base]} << 8)); return; }
        Part part;
        DXGI_FORMAT view{};
        Surface* const s = color(state, 0, part, view);
        if (!s) return;
        std::array<float, 4> value{};
        const Word kind = bits(state.context[reg::color_base + reg::color_info], 8, 3);
        for (int i = 0; i < 4; ++i) {
            const Word given = state.shader[shader::pixel_data + i];
            value[i] = kind == 4 ? float(given) : kind == 5 ? float(static_cast<std::int32_t>(given)) : number(given);
        }
        clear(*s, part, view, value);
    }
    // A writable view is cleared as a target. Buffers come as rows of untiled texels.
    void clear_view(const State& state) {
        const Word* const c = &state.context[reg::color_base];
        if (bits(c[reg::color_attributes], 0, 5) != 31) { clear_color(state, false); return; }
        const auto [width, height] = target_size(state);
        const Format format = format_of(bits(c[reg::color_info], 2, 5), color_number(bits(c[reg::color_info], 8, 3)));
        const Word* const value = &state.shader[shader::pixel_data];
        const bool nothing = !(value[0] | value[1] | value[2] | value[3]);
        if (!format.bytes || height != 1 || (!nothing && bits(c[reg::color_info], 2, 5) != 4)) { report("buffer clear", c[reg::color_info]); return; }
        fill_memory(std::uint64_t{c[0]} << 8, value[0], width * format.bytes);
    }
    void clear_depth(const State& state) {
        Surface* const s = depth(state);
        if (!s) return;
        const Word control = state.context[reg::depth_control], flags = state.context[reg::db_render_control];
        D3D12_CLEAR_FLAGS what{};
        if ((bits(control, 1, 1) && bits(control, 2, 1)) || bits(flags, 0, 1)) what |= D3D12_CLEAR_FLAG_DEPTH;
        const bool stencil = s->format.typeless == DXGI_FORMAT_R32G8X24_TYPELESS || s->format.typeless == DXGI_FORMAT_R24G8_TYPELESS;
        if (stencil && (bits(control, 0, 1) || bits(flags, 1, 1))) what |= D3D12_CLEAR_FLAG_STENCIL;
        if (!what) { report("depth clear", control); return; }
        const UINT layer = bits(state.context[reg::db_depth_view], 0, 11);
        const float value = bits(flags, 0, 1) ? number(state.context[reg::db_depth_clear]) : number(state.shader[shader::vertex_data]);
        const UINT8 mark = UINT8(bits(flags, 1, 1) ? state.context[reg::db_stencil_clear] : bits(state.context[reg::stencil_reference], 0, 8));
        transition(*s, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        record()->ClearDepthStencilView(target(*s, s->format.view, 0, layer), what, value, mark);
        own(*s);
    }
    void finish_fast_clear(const State& state) {
        Part part;
        DXGI_FORMAT view{};
        if (!state.context[reg::color_base + reg::color_info]) return; // of a depth target only: Direct3D 12 expands those by itself
        if (Surface* const s = color(state, 0, part, view)) settle(state, 0, *s, part, view);
    }
    void copy_texture(const TextureDescriptor& from, const TextureDescriptor& to, Word width, Word height, Word depth_) {
        Surface *source = nullptr, *target_surface = nullptr;
        UINT from_index = 0, to_index = 0;
        const bool on_gpu = locate(from, format_of(from.data_format(), from.number_format()).bytes, source, from_index);
        if (!locate(to, format_of(to.data_format(), to.number_format()).bytes, target_surface, to_index)) {
            Shape want; // the copy names texels of a size only: they are what the source holds
            want.format = on_gpu && !source->depth_target ? source->format : format_of(to.data_format(), to.number_format());
            if (!want.format.view) { report("texture format", to.data_format() | (to.number_format() << 8)); return; }
            want.address = to.address(); want.width = to.width() * want.format.block; want.height = to.height() * want.format.block;
            want.volume = to.type() == 10; want.depth = want.volume ? to.depth() : 1; want.levels = to.last_level() + 1; want.layers = want.volume ? 1 : to.last_slice() + 1;
            want.tile_mode = to.tile_mode();
            target_surface = find(want, false);
            if (!target_surface) return;
            to_index = target_surface->subresource(0, want.volume ? 0 : to.first_slice());
        }
        const Word block = target_surface->format.block;
        const D3D12_BOX box{from.w[6] * block, from.w[7] * block, 0, (from.w[6] + width) * block, (from.w[7] + height) * block, depth_};
        if (!target_surface->gpu_owned && target_surface->in_memory) refresh(*target_surface); // what the copy leaves alone stays
        D3D12_TEXTURE_COPY_LOCATION into{target_surface->image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, out{nullptr, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        into.SubresourceIndex = to_index;
        if (on_gpu) {
            if (!source->gpu_owned && source->checked != frame) refresh(*source);
            out.pResource = source->image.Get(); out.SubresourceIndex = from_index;
            transition(*source, D3D12_RESOURCE_STATE_COPY_SOURCE, from_index, 1);
        } else { // pixels the CPU left in memory for this copy
            Shape want;
            want.width = from.width() * block; want.height = from.height() * block; want.format = target_surface->format; want.format.typeless = target_surface->format.typeless;
            const TitleTextureLayout* const layout_of = place_of_texels({from.width(), from.height(), 0, 1, 1, Word(stored(want.format.bytes)), from.tile_mode()});
            if (from.first_slice() || !layout_of) { report("copy source", from.address()); return; }
            const UINT pitch = (from.width() * want.format.bytes + 255) & ~255u;
            give_back(from.address(), from.address() + 1);
            settle(from.address(), layout_of->bytes);
            const auto at = upload(UINT64{pitch} * from.height(), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            prepare(*layout_of, from.address(), {{at.data, 0, pitch, pitch * from.height(), SIZE_T{pitch} * from.height()}});
            reading(from.address(), layout_of->bytes);
            out.pResource = at.resource; out.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            out.PlacedFootprint = {at.offset, {want.format.typeless, want.width, want.height, 1, pitch}};
        }
        transition(*target_surface, D3D12_RESOURCE_STATE_COPY_DEST, to_index, 1);
        record();
        if (on_gpu) copy_part(target_surface->image.Get(), to_index, source->image.Get(), from_index, to.w[6] * block, to.w[7] * block, &box);
        else list.CopyTextureRegion(&into, to.w[6] * block, to.w[7] * block, 0, &out, &box);
        own(*target_surface);
    }
    void resolve(const State& state) {
        TextureDescriptor from;
        std::copy_n(state.shader.begin() + shader::pixel_data, 8, from.w.begin());
        Part part;
        DXGI_FORMAT view{};
        Surface* const to = color(state, 0, part, view);
        Surface* source = nullptr;
        UINT index = 0;
        if (!to || !locate(from, format_of(from.data_format(), from.number_format()).bytes, source, index) || source->samples < 2) { report("resolve source", from.address()); return; }
        transition(*source, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        transition(*to, D3D12_RESOURCE_STATE_RESOLVE_DEST, to->subresource(part.level, part.layer), 1);
        record()->ResolveSubresource(to->image.Get(), to->subresource(part.level, part.layer), source->image.Get(), index, view);
        own(*to);
    }
    void generate_level(const State& state) {
        TextureDescriptor from, into;
        std::copy_n(state.shader.begin() + shader::pixel_data, 8, from.w.begin());
        const Word corner = state.context[reg::target_scissor + 1];
        into.w = {state.context[reg::color_base], 0, 0, 0, 0, 0, 0, 0};
        into.w[2] = (bits(corner, 0, 15) - 1) | ((bits(corner, 16, 15) - 1) << 14);
        into.w[5] = bits(state.context[reg::color_base + reg::color_view], 0, 11);
        Surface *source = nullptr, *to = nullptr;
        UINT from_index = 0, to_index = 0;
        const Word info = state.context[reg::color_base + reg::color_info];
        const Format drawn = format_of(bits(info, 2, 5), color_number(bits(info, 8, 3))), read = format_of(from.data_format(), from.number_format());
        // Views need formats of one family; a texture of another one is made anew with what it holds.
        const auto shows = [](const Surface& s, const Format& format) { return s.format.typeless == (s.swapped ? swapped(format) : format).typeless && !s.volume && !s.line && s.samples == 1; };
        if (!locate(from, read.bytes, source, from_index) || !shows(*source, read)) { UINT base = 0; source = texture(from, base); from_index = source ? source->subresource(base + from.first_level(), from.first_slice()) : 0; }
        if (!locate(into, drawn.bytes, to, to_index) || !shows(*to, drawn)) { Part part; DXGI_FORMAT view{}; to = color(state, 0, part, view); to_index = to ? to->subresource(part.level, part.layer) : 0; }
        if (!source || !to || !read.view || !drawn.view || !shows(*source, read) || !shows(*to, drawn) || from_index >= source->states.size() || to_index >= to->states.size() || (source == to && from_index == to_index)) { report("level generation", from.address()); return; }
        if (!source->gpu_owned && source->checked != frame) refresh(*source);
        if (!to->gpu_owned && to->checked != frame) refresh(*to);
        const DXGI_FORMAT write = to->swapped ? swapped(drawn).view : drawn.view;
        const auto [mipmap, first_use] = mipmaps.try_emplace(write);
        if (first_use && !check(mipmap->second.initialize(device.Get(), write), "level generation")) return;
        const UINT level = to_index % to->levels, layer = to_index / to->levels;
        const UINT view = take_views(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{source->swapped ? swapped(read).view : read.view, D3D12_SRV_DIMENSION_TEXTURE2DARRAY, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        desc.Texture2DArray = {from_index % source->levels, 1, from_index / source->levels, 1, 0, 0};
        device->CreateShaderResourceView(source->image.Get(), &desc, view_cpu(view));
        transition(*source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, from_index, 1);
        transition(*to, D3D12_RESOURCE_STATE_RENDER_TARGET, to_index, 1);
        record()->add([this, transfer = &mipmap->second, from_view = view_gpu(view), to_view = target(*to, write, level, layer), width = (std::max)(1u, to->width >> level), height = (std::max)(1u, to->height >> level)](CommandStream::Player& player) {
            check(transfer->record(player.list, views.Get(), from_view, to_view, width, height), "level generation");
        });
        restore();
        own(*to);
    }
    void restore() { ID3D12DescriptorHeap* heaps[]{views.Get(), samplers.Get()}; list.SetDescriptorHeaps(2, heaps); now = {}; }
    void copy_memory(UINT64 to, UINT64 from, Word bytes) {
        to = place_of(to);
        give_back(place_of(from), place_of(from) + bytes);
        Memory source, target_memory;
        if (!memory(from, D3D12_RESOURCE_STATE_COPY_SOURCE, source)) return;
        const Scratch between = scratch(bytes, 16); // both ends may lie in one buffer
        if (!between.block) return;
        access(*between.block, D3D12_RESOURCE_STATE_COPY_DEST);
        list.CopyBufferRegion(between.block->buffer.Get(), between.offset, source.resource, source.offset, bytes);
        access(*between.block, D3D12_RESOURCE_STATE_COPY_SOURCE);
        written_by_gpu(to, bytes);
        if (memory(to, D3D12_RESOURCE_STATE_COPY_DEST, target_memory)) list.CopyBufferRegion(target_memory.resource, target_memory.offset, between.block->buffer.Get(), between.offset, bytes);
    }
    void fill_range(UINT64 to, Word value, Word bytes) {
        to = place_of(to);
        if (to != filled_end || value != filled_value) { filled_first = to; filled_value = value; filled_anew = false; } // large ranges come in pieces
        filled_end = to + bytes;
        // Titles clear the same memory every frame, and what Direct3D 12 draws stays out of it. Only what differs is written.
        constexpr SIZE_T step = 1024;
        auto* const words = reinterpret_cast<Word*>(to);
        if (fills.size() > 4096) fills.clear();
        Filled& known = fills[to];
        const bool same = untouched(to, bytes, known.when) && known.bytes == bytes && known.value == value;
        known.bytes = bytes; known.value = value;
        if (!same) before_write(to, bytes);
        if (!same && !still_there([&] {
                for (SIZE_T i = 0, count = bytes / 4; i < count; i += step) {
                    const SIZE_T some = (std::min)(step, count - i);
                    if (words[i] == value && !std::memcmp(words + i, words + i + 1, (some - 1) * 4)) continue;
                    std::fill_n(words + i, some, value);
                    filled_anew = true;
                }
            })) { report("fill of released memory", to); return; }
        renewed(filled_first, filled_end, filled_anew);
    }
    struct Filled { Word bytes = 0, value = 0; Moment when; };
    std::unordered_map<UINT64, Filled> fills; // what ranges held last
    UINT64 filled_first = 0, filled_end = 0;
    Word filled_value = 0;
    bool filled_anew = false;
    void move_range(UINT64 to, UINT64 from, Word bytes) {
        to = place_of(to); from = place_of(from);
        give_back(from, from + bytes);
        before_write(to, bytes);
        if (!still_there([&] { std::memmove(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(from), bytes); })) { report("copy of released memory", from); return; }
        renewed(to, to + bytes);
    }
    void unpack(const std::shared_ptr<Unpacking>& job) {
        pool.post([job] {
            std::vector<std::uint8_t> packed(job->bytes);
            job->read = still_there([&] { std::memcpy(packed.data(), reinterpret_cast<const void*>(job->from), job->bytes); });
            if (job->read) job->hr = decode_dma_lz(packed, job->out);
            job->done.store(true, std::memory_order_release);
        });
    }
    void unpacked(const Unpacking& job) {
        if (!job.read) { report("copy of released memory", job.from); return; }
        if (!check(job.hr, "compressed data")) return;
        before_write(job.to, job.out.size());
        if (!still_there([&] { std::memcpy(reinterpret_cast<void*>(job.to), job.out.data(), job.out.size()); })) { report("copy of released memory", job.to); return; }
        renewed(job.to, job.to + job.out.size());
    }
    void move_tiles(TiledPart to, TiledPart from, Word width, Word height, Word depth_) {
        to.address = place_of(to.address); from.address = place_of(from.address);
        Surface* source = nullptr;
        if (const auto here = surfaces.find(from.address); here != surfaces.end())
            for (auto& s : here->second) if (s->gpu_owned && s->format.bytes == from.bytes && s->width <= from.pitch * s->format.block) source = s.get();
        if (!source) { // both lie in memory
            const bool whole = !(from.x | from.y | from.z | to.x | to.y | to.z) && from.layout == to.layout && from.pitch == to.pitch && from.rows == to.rows;
            if (!whole) report("copy of part of a tiled texture", to.address);
            else move_range(to.address, from.address, from.pitch * from.rows * from.bytes * depth_);
            return;
        }
        if (from.z || to.z || depth_ != 1 || source->samples > 1) { report("copy of texture slices", to.address); return; }
        Shape want;
        want.address = to.address; want.width = source->width; want.height = source->height; want.format = source->format; want.tile_mode = source->tile_mode; want.swapped = source->swapped;
        if (source->depth_target) { want.format.typeless = DXGI_FORMAT_R32_TYPELESS; want.format.view = DXGI_FORMAT_R32_FLOAT; if (source->format.typeless != DXGI_FORMAT_R32_TYPELESS) { report("copy of a depth target", to.address); return; } }
        Surface* const target_surface = find(want, false);
        if (!target_surface) return;
        const Word block = source->format.block;
        const D3D12_BOX box{from.x * block, from.y * block, 0, (std::min)(source->width, (from.x + width) * block), (std::min)(source->height, (from.y + height) * block), 1};
        if (!target_surface->gpu_owned && target_surface->in_memory && target_surface->checked != frame) refresh(*target_surface); // what the copy leaves alone stays
        transition(*source, D3D12_RESOURCE_STATE_COPY_SOURCE, 0, 1);
        transition(*target_surface, D3D12_RESOURCE_STATE_COPY_DEST, 0, 1);
        record();
        const bool all = !(from.x | from.y | to.x | to.y) && box.right == source->width && box.bottom == source->height;
        copy_part(target_surface->image.Get(), 0, source->image.Get(), 0, to.x * block, to.y * block, all ? nullptr : &box);
        own(*target_surface);
    }
    // Direct3D 12 wants the counters far apart, so each word of the shared memory has a place of its own.
    static constexpr Word shared_bytes = 1024;
    bool shared(D3D12_RESOURCE_STATES use) {
        record();
        if (!counters) { counters = buffer(UINT64{shared_bytes / 4} * D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true, true); counters_state = D3D12_RESOURCE_STATE_COMMON; }
        if (!counters) return false;
        D3D12_RESOURCE_BARRIER barrier{};
        if (counters_state != use) barrier.Transition = {counters.Get(), 0, counters_state, use};
        else if (use != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return true;
        else { barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; barrier.UAV.pResource = counters.Get(); }
        list.ResourceBarrier(1, &barrier);
        counters_state = use;
        return true;
    }
    static UINT64 shared_place(Word at) { return UINT64{at / 4} * D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT; }
    void fill_shared(Word to, Word value, Word bytes) {
        if ((to | bytes) % 4 || to >= shared_bytes || bytes > shared_bytes - to) { report("shared memory", to); return; }
        if (!shared(D3D12_RESOURCE_STATE_COPY_DEST)) return;
        const auto from = upload(4, 4);
        std::memcpy(from.data, &value, 4);
        for (Word i = 0; i < bytes; i += 4) list.CopyBufferRegion(counters.Get(), shared_place(to + i), from.resource, from.offset, 4);
    }
    void copy_shared(UINT64 address, Word at, Word bytes, bool out) {
        address = place_of(address);
        Memory title;
        if ((at | bytes) % 4 || at >= shared_bytes || bytes > shared_bytes - at) { report("shared memory", at); return; }
        if (!memory(address, out ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE, title) || !shared(out ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST)) return;
        if (out) written_by_gpu(address, bytes);
        for (Word i = 0; i < bytes; i += 4)
            if (out) list.CopyBufferRegion(title.resource, title.offset + i, counters.Get(), shared_place(at + i), 4);
            else list.CopyBufferRegion(counters.Get(), shared_place(at + i), title.resource, title.offset + i, 4);
    }
    void fill_memory(UINT64 to, Word value, Word bytes) {
        to = place_of(to);
        const auto from = upload(bytes, 16);
        std::fill_n(reinterpret_cast<Word*>(from.data), bytes / 4, value);
        Memory target_memory;
        written_by_gpu(to, bytes);
        if (memory(to, D3D12_RESOURCE_STATE_COPY_DEST, target_memory)) list.CopyBufferRegion(target_memory.resource, target_memory.offset, from.resource, from.offset, (std::min)(UINT64{bytes}, target_memory.size - target_memory.offset));
    }

    // ---- the screen
    void present(const Frame& shown) {
        ++frame; ++changes; watch.frame(); prepare_shaders(); tidy();
        Surface* source = nullptr;
        if (const auto here = surfaces.find(place_of(shown.address)); here != surfaces.end())
            for (auto& s : here->second) if (s->gpu_owned && s->width == shown.width && s->height == shown.height) source = s.get();
        if (!source) { report("frame without a drawn target", shown.address); return; }
        if (!chain) {
            const HWND window = title_window();
            if (!window) { report("frame without a window", 0); return; }
            DXGI_SWAP_CHAIN_DESC1 desc{shown.width, shown.height, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, 3, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_UNSPECIFIED};
            ComPtr<IDXGIFactory2> factory;
            ComPtr<IDXGISwapChain1> made;
            if (!check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "display") || !check(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &made), "display") || !check(made.As(&chain), "display") ||
                !check(display.initialize(device.Get(), desc.Format), "display")) return;
            factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
            chain_width = shown.width; chain_height = shown.height;
        }
        const UINT view = take_views(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC read{source->format.view, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        read.Format = source->format.view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM : source->format.view == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : source->format.view;
        read.Texture2D = {0, 1, 0, 0};
        device->CreateShaderResourceView(source->image.Get(), &read, view_cpu(view));
        transition(*source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        record()->add([this, from = view_gpu(view), srgb_to_709 = shown.srgb_to_709](CommandStream::Player& player) {
            ComPtr<ID3D12Resource> back;
            if (!check(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)), "display")) return;
            auto handle = targets->GetCPUDescriptorHandleForHeapStart(); handle.ptr += SIZE_T{16383} * target_step; // kept for the screen
            device->CreateRenderTargetView(back.Get(), nullptr, handle);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {back.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
            player.list->ResourceBarrier(1, &barrier);
            check(display.record(player.list, views.Get(), from, handle, chain_width, chain_height, srgb_to_709), "display");
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            player.list->ResourceBarrier(1, &barrier);
        });
        restore();
        flush();
        list.add([this, interval = shown.interval, value = ++submitted](CommandStream::Player&) { // what the title is told next waits for this
            check(clock.pace(interval), "display");
            check(chain->Present(0, 0), "display");
            check(queue->Signal(fence.Get(), value), "queue signal");
        });
        list.publish();
    }
    bool read_target(UINT64 address, std::vector<std::uint8_t>& pixels, Word& row_bytes) {
        const auto here = surfaces.find(address);
        if (here == surfaces.end()) return false;
        Surface* source = nullptr;
        for (auto& s : here->second) if (s->gpu_owned && s->samples == 1) source = s.get();
        if (!source) return false;
        const auto desc = source->image->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT rows = 0; UINT64 row = 0, total = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row, &total);
        const auto back = buffer(total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!back) return false;
        transition(*source, D3D12_RESOURCE_STATE_COPY_SOURCE, 0, 1);
        D3D12_TEXTURE_COPY_LOCATION to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{source->image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.PlacedFootprint = footprint;
        record()->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        wait();
        void* data = nullptr;
        if (FAILED(back->Map(0, nullptr, &data))) return false;
        row_bytes = Word(row);
        pixels.resize(row * rows);
        for (UINT i = 0; i < rows; ++i) std::memcpy(pixels.data() + i * row, static_cast<std::uint8_t*>(data) + UINT64{i} * footprint.Footprint.RowPitch, row);
        back->Unmap(0, nullptr);
        return true;
    }
};

Renderer::Renderer() : device_(std::make_unique<Device>()) {}
Renderer::~Renderer() = default;
void Renderer::draw(const State& state, const Draw& call) { device_->draw(state, call); }
void Renderer::dispatch(const State& state, const Table* table, Word x, Word y, Word z, std::uint64_t arguments) { device_->dispatch(state, table, x, y, z, arguments); }
void Renderer::clear_color(const State& state, bool compressed) { device_->clear_color(state, compressed); }
void Renderer::clear_view(const State& state) { device_->clear_view(state); }
void Renderer::clear_depth(const State& state) { device_->clear_depth(state); }
void Renderer::finish_fast_clear(const State& state) { device_->finish_fast_clear(state); }
void Renderer::copy_texture(const TextureDescriptor& from, const TextureDescriptor& to, Word w, Word h, Word d) { device_->copy_texture(from, to, w, h, d); }
void Renderer::resolve(const State& state) { device_->resolve(state); }
void Renderer::generate_level(const State& state) { device_->generate_level(state); }
void Renderer::copy_memory(std::uint64_t to, std::uint64_t from, Word bytes) { device_->copy_memory(to, from, bytes); }
void Renderer::fill_shared(Word to, Word value, Word bytes) { device_->fill_shared(to, value, bytes); }
void Renderer::copy_shared(std::uint64_t memory, Word shared, Word bytes, bool out) { device_->copy_shared(memory, shared, bytes, out); }
void Renderer::fill_range(std::uint64_t to, Word value, Word bytes) { device_->fill_range(to, value, bytes); }
void Renderer::move_range(std::uint64_t to, std::uint64_t from, Word bytes) { device_->move_range(to, from, bytes); }
void Renderer::unpack(const std::shared_ptr<Unpacking>& job) { device_->unpack(job); }
void Renderer::unpacked(const Unpacking& job) { device_->unpacked(job); }
void Renderer::move_tiles(const TiledPart& to, const TiledPart& from, Word width, Word height, Word depth) { device_->move_tiles(to, from, width, height, depth); }
void Renderer::fill_memory(std::uint64_t to, Word value, Word bytes) { device_->fill_memory(to, value, bytes); }
void Renderer::write(const MemoryWrite& write) { if (!device_->batch) device_->take_batch(); device_->batch->writes.push_back(write); }
std::uint64_t Renderer::written() const { return device_->values_written.load(std::memory_order_acquire); }
void Renderer::flush() { device_->flush(); }
void Renderer::wait() { device_->wait(); }
void Renderer::release(std::uintptr_t memory) { device_->release(memory); }
void Renderer::order() { device_->order(); }
void Renderer::settle(std::uint64_t address, std::uint64_t bytes) { device_->settle(address, bytes); }
void Renderer::look_again() { device_->look_again(); }
void Renderer::present(const Frame& frame) { device_->present(frame); }
bool Renderer::read_target(std::uint64_t address, std::vector<std::uint8_t>& pixels, Word& row_bytes) { return device_->read_target(address, pixels, row_bytes); }
bool Renderer::failed() const { return device_->broken; }
void Renderer::unsupported(const char* what, std::uint64_t detail) { device_->report(what, detail); }
} // namespace xboxone::era::graphics::original
