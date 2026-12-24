// SPDX-License-Identifier: BSD-3-Clause
#include "shader_programs.h"

#include "../../era/loader/title_modules.h"
#include "formats.h"

#include <d3d11.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>

namespace xboxone::era::graphics::original {
namespace {
struct Input { std::uint8_t reg = 0, vgpr = 0, components = 0; bool operator==(const Input&) const = default; };
struct Compiled {
    std::shared_ptr<const ShaderSource> shader;
    std::vector<Word> code;
    std::vector<Input> inputs; // the registers the program expects its vertex data in
    std::shared_ptr<const Places> places;
};
struct Known { std::shared_ptr<const Compiled> compiled; std::vector<Word> code; Program program; }; // code: all of it, with what the driver put in front
std::mutex guard;
std::unordered_map<std::uint64_t, std::vector<std::shared_ptr<const ShaderSource>>> containers, sources; // by whole content, by instructions
std::vector<std::shared_ptr<const ShaderSource>> fresh;                                                  // nobody asked for them yet
std::unordered_multimap<std::uint64_t, std::shared_ptr<const Compiled>> compiled;                        // by the code after the first instruction
std::array<std::unordered_map<std::uint64_t, Known>, stage_count> programs;                              // by GPU address
std::unordered_map<std::uint64_t, std::uint64_t> read_ids;
std::uint64_t next_id = 1;
std::atomic<std::uint64_t> recorded{0};

std::uint64_t hash_of(const void* data, std::size_t bytes) {
    std::uint64_t h = 14695981039346656037ull;
    const auto* const at = static_cast<const std::uint8_t*>(data);
    std::size_t i = 0;
    for (; i + 8 <= bytes; i += 8) { std::uint64_t v; std::memcpy(&v, at + i, 8); h = std::rotl((h ^ v) * 0x9E3779B97F4A7C15ull, 29); }
    for (; i < bytes; ++i) h = (h ^ at[i]) * 1099511628211ull;
    return h;
}

// ---- what the title asked for: complete containers, and the instructions inside them that the compiler is given
struct Span { const std::uint8_t* data = nullptr; std::size_t bytes = 0; };
Span instructions(const std::uint8_t* container, std::size_t bytes) {
    const auto word = [&](std::size_t at) { Word v = 0; if (at + 4 <= bytes) std::memcpy(&v, container + at, 4); return v; };
    if (word(0) != 0x43425844) return {}; // DXBC
    for (Word i = 0, count = word(28); i < count && i < 64; ++i) {
        const std::size_t at = word(32 + i * 4), size = word(at + 4);
        if ((word(at) == 0x58454853 || word(at) == 0x52444853) && at + 8 + size <= bytes) return {container + at + 8, size}; // SHEX, SHDR
    }
    return {};
}
void record_source(Stage stage, const void* code, std::size_t bytes) {
    const auto* const data = static_cast<const std::uint8_t*>(code);
    const Span body = instructions(data, bytes);
    if (!body.data) { std::fprintf(stderr, "xone-era: original driver: unsupported shader container (%zu bytes)\n", bytes); return; }
    const std::lock_guard lock(guard);
    auto& same = containers[hash_of(data, bytes)];
    for (const auto& known : same) if (known->stage == stage && std::ranges::equal(known->code, std::span(data, bytes))) return;
    auto source = std::make_shared<ShaderSource>();
    source->id = next_id++; source->stage = stage; source->code.assign(data, data + bytes);
    same.push_back(source);
    auto& alike = sources[hash_of(body.data, body.bytes)];
    fresh.push_back(source);
    alike.push_back(std::move(source));
    ++recorded;
}
using CreateShader = HRESULT(*)(void*, const void*, SIZE_T, void*, void**);
std::array<CreateShader, stage_count> create_shader{};
template <Stage stage> HRESULT recorded_shader(void* device, const void* code, SIZE_T bytes, void* linkage, void** out) {
    if (code && bytes) record_source(stage, code, bytes); // the driver may compile before it returns
    return create_shader[stage](device, code, bytes, linkage, out);
}
template <Stage stage> void observe(void** table, unsigned slot) {
    void* const mine = reinterpret_cast<void*>(&recorded_shader<stage>);
    DWORD old = 0;
    if (table[slot] == mine || !VirtualProtect(table + slot, sizeof *table, PAGE_READWRITE, &old)) return;
    create_shader[stage] = reinterpret_cast<CreateShader>(table[slot]);
    table[slot] = mine;
    VirtualProtect(table + slot, sizeof *table, old, &old);
}

// ---- what the compiler made of it
struct Read { Word kind = 0, slot = 0, words = 0; bool in_registers = false; }; // of the driver's table
struct Used { unsigned constants = 0, textures = 0, samplers = 0, images = 0; }; // how many slots a program that chooses while it runs has of each
Word word_at(const std::uint8_t* at) { Word v; std::memcpy(&v, at, sizeof v); return v; }
struct Revision { // where things are in the object it returns
    std::string_view sha256;
    std::size_t part, code, size, inputs;
    bool nested; // the caller gives a list of what it wants, and the result is the first of it
    std::size_t registers, listed, entry; // what it reads by registers and by the table: a count, then where the list is; bytes of an entry
    Read(*read)(const std::uint8_t* entry);
    Input(*input)(Word entry);
    Used(*used)(const std::uint8_t* object);
    bool(*geometry)(const std::uint8_t* object, const Word* options); // comes with the program that copies its output
};
unsigned through_last(const std::uint8_t* slots, unsigned words, unsigned limit) { // one bit for each
    for (unsigned i = words; i-- > 0;) if (const Word used = word_at(slots + i * 4)) return (std::min)(limit, i * 32 + static_cast<unsigned>(std::bit_width(used)));
    return 1u;
}
constexpr Revision revisions[]{
    {"fb27ab343407246b", 0xB30, 0x9F0, 0x9FC, 0xB20, false, 0xA10, 0xA20, 16,
        [](const std::uint8_t* e) { return Read{word_at(e), word_at(e + 4), bits(word_at(e + 12), 0, 24), word_at(e + 8) >> 30 != 0}; },
        [](Word e) { return Input{std::uint8_t(bits(e, 8, 8)), std::uint8_t(bits(e, 16, 8)), std::uint8_t(bits(e, 24, 2) + 1)}; },
        [](const std::uint8_t* o) { return Used{through_last(o + 0x300, 1, 20), through_last(o + 0x23C, 8, 128), through_last(o + 0x2FC, 1, 16), through_last(o + 0x27C, 32, 64)}; },
        [](const std::uint8_t*, const Word* options) { return options[0] == 2; }},
    {"42d3ec29a0560fb2", 0x238, 0x1A8, 0x1B4, 0x228, true, 0x1C8, 0x1D8, 20,
        [](const std::uint8_t* e) { return Read{bits(word_at(e), 0, 8), word_at(e) >> 8, bits(word_at(e + 4), 8, 8), word_at(e + 8) >> 28 != 0}; },
        [](Word e) { return Input{std::uint8_t(bits(e, 8, 8)), std::uint8_t(bits(e, 20, 8)), std::uint8_t(bits(e, 16, 4) ? bits(e, 28, 2) + 1 : 0)}; },
        [](const std::uint8_t* o) {
            return Used{through_last(o + 0x1A4, 1, 20), (std::min)(bits(word_at(o + 0x198), 16, 16) - bits(word_at(o + 0x198), 0, 16), 128u), through_last(o + 0x1A0, 1, 16), (std::min)(bits(word_at(o + 0x19C), 0, 16), 64u)}; },
        [](const std::uint8_t* o, const Word*) { return word_at(o + 0x194) == 2; }}};
const Revision* revision = nullptr;
using Compile = int(*)(const Word*, const void*, Word, void**, void*, void*, void*);
using Object = const std::uint8_t*(*)(void*);
Compile compile = nullptr;
Object shader_object = nullptr;
struct Made { void* handle = nullptr; std::shared_ptr<const ShaderSource> shader; Word kind = 0; };
thread_local Made made; // the driver asks for the object right after compiling

// The same order in which umd.dll builds the table: first what the compiler lists one by one, then, for programs that
// choose a slot while they run, all slots of a kind up to the last one used.
std::shared_ptr<const Places> places_of(const std::uint8_t* object) {
    const auto list = [&](std::size_t where) {
        const std::uint8_t* at;
        std::memcpy(&at, object + where + 8, sizeof at);
        std::vector<Read> out;
        for (Word i = 0, count = at ? word_at(object + where) : 0; i < count; ++i) out.push_back(revision->read(at + i * revision->entry));
        return out;
    };
    auto out = std::make_shared<Places>();
    const auto take = [&](auto& slots, Word slot, Word words) {
        if (slot < slots.size() && slots[slot] == Places::absent) slots[slot] = static_cast<std::uint16_t>(out->bytes);
        out->bytes += words * 4;
    };
    for (const Read& read : list(revision->listed)) {
        if (read.in_registers) continue;
        const Word words = read.words;
        switch (read.kind) {
        case 0: if (read.slot < out->whole_textures.size()) out->whole_textures[read.slot] = words != 4; take(out->textures, read.slot, words != 4 ? 8 : 4); break;
        case 1: take(out->samplers, read.slot, 4); break;
        case 2: take(out->constants, read.slot, 4); break;
        case 4: if (read.slot < out->whole_images.size()) out->whole_images[read.slot] = words != 4; take(out->images, read.slot, words != 4 ? 8 : 4); break;
        case 7: case 8: case 0x1E: out->bytes += 4; break; // one word of the driver's own
        default: std::fprintf(stderr, "xone-era: original driver: unsupported program input %u\n", read.kind); out->known = false;
        }
    }
    const Used used = revision->used(object);
    unsigned constants = 0, textures = 0, samplers = 0, images = 0;
    for (const Read& read : list(revision->registers)) switch (read.kind) {
        case 0x14: constants = used.constants; break;
        case 0x11: textures = used.textures; break;
        case 0x13: samplers = used.samplers; break;
        case 0x17: images = used.images; break;
        default: break;
    }
    for (unsigned i = 0; i < constants; ++i) take(out->constants, i, 4);
    for (unsigned i = 0; i < textures; ++i) { if (out->textures[i] == Places::absent) out->whole_textures[i] = true; take(out->textures, i, 8); }
    for (unsigned i = 0; i < samplers; ++i) take(out->samplers, i, 4);
    for (unsigned i = 0; i < images; ++i) { if (out->images[i] == Places::absent) out->whole_images[i] = true; take(out->images, i, 8); }
    return out;
}

int recorded_compile(const Word* options, const void* code, Word bytes, void** out, void* a, void* b, void* c) {
    const int result = compile(options, code, bytes, out, a, b, c);
    made = {};
    if (result || !out) return result;
    const std::lock_guard lock(guard);
    const auto found = sources.find(hash_of(code, bytes));
    if (found == sources.end()) { std::fprintf(stderr, "xone-era: original driver: unsupported compilation of a shader the title did not create\n"); return result; }
    made = {revision->nested ? *static_cast<void**>(*out) : *out, found->second.back(), options[0]};
    return result;
}
constexpr std::size_t key_words = 6;
std::uint64_t key_of(const Word* after_first) { return hash_of(after_first, key_words * 4); }
const std::uint8_t* recorded_object(void* handle) {
    const std::uint8_t* const object = shader_object(handle);
    if (!object || !handle || handle != made.handle) return object;
    for (std::size_t part = 0; part < (revision->geometry(object, &made.kind) ? 2u : 1u); ++part) { // a geometry program comes with the one that copies its output
        const std::uint8_t* const at = object + part * revision->part;
        const auto field = [&](std::size_t where) { Word v; std::memcpy(&v, at + where, 4); return v; };
        const Word* code; std::memcpy(&code, at + revision->code, sizeof code);
        const std::size_t words = field(revision->size) / 4;
        if (!code || words <= key_words) continue;
        auto entry = std::make_shared<Compiled>();
        entry->shader = made.shader;
        entry->code.assign(code, code + words);
        entry->places = places_of(at);
        if (made.shader->stage == stage_vertex) for (Word i = 0, count = (std::min)(field(revision->inputs), 32u); i < count; ++i) {
            if (const Input input = revision->input(field(revision->inputs + 4 + i * 4)); input.components) entry->inputs.push_back(input);
        }
        const std::lock_guard lock(guard);
        const std::uint64_t key = key_of(entry->code.data() + 1);
        const auto [first, last] = compiled.equal_range(key);
        if (std::none_of(first, last, [&](const auto& known) { return known.second->shader == entry->shader && known.second->code == entry->code; })) { compiled.emplace(key, std::move(entry)); ++recorded; }
    }
    made = {};
    return object;
}

// ---- reading the program back
bool copy_out(std::uint64_t address, void* to, std::size_t bytes) { // the title may have released it
    __try { std::memcpy(to, reinterpret_cast<const void*>(address), bytes); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool still(std::uint64_t address, const void* code, std::size_t bytes) {
    __try { return !std::memcmp(reinterpret_cast<const void*>(address), code, bytes); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Follows the reads the driver wrote (only the instructions it uses) up to where the compiled program goes on.
class Reads {
public:
    bool step(const Word* code, std::size_t& at) { // false: something else stands here
        const Word i = code[at];
        const Word to = bits(i, 17, 8);
        if (i >> 23 == 0x17F) ++at; // wait, no operation
        else if ((i & 0xFE000000) == 0x4A000000) { // first element + number
            const Word first = i & 0x1FF, number = bits(i, 9, 8);
            if (first == 0 && number == 0) index_[to] = {VertexRead::by_vertex, 0};
            else if (first == 1 && number == 3) index_[to] = {VertexRead::by_instance, 1};
            else if (first == 1 && (number == 1 || number == 2) && !(index_[to].divided && to == number)) index_[to] = {number == 1 ? VertexRead::by_first_rate : VertexRead::by_second_rate, 0};
            else if (first == 1 && number == to && index_[to].divided) index_[to] = {VertexRead::by_instance, index_[to].instances};
            else return false;
            ++at;
        }
        else if ((i & 0xFE01FE00) == 0x2C000600 && bits(i, 0, 9) > 0x80 && bits(i, 0, 9) <= 0x9F) { index_[to] = {VertexRead::by_instance, 1u << (bits(i, 0, 9) - 0x80), true}; ++at; }
        else if ((i & 0xFE01FFFF) == 0x7E000D03) { index_[to] = {VertexRead::by_instance, 0, true}; ++at; }
        else if ((i & 0xFE0001FF) == 0x100000FF && index_[to].divided && bits(i, 9, 8) == to) { index_[to].instances = Word(std::lround(1.0 / std::bit_cast<float>(code[at + 1]))); at += 2; }
        else if ((i & 0xFE01FE00) == 0x7E000E00 && index_[to].divided) ++at;
        else if ((i & 0xFFC00000) == 0xC0800000) { // four words of a table: one buffer
            const Word where = i & 0x100 ? bits(i, 0, 8) : bits(i, 0, 8) == 0xFF ? code[at + 1] / 4 : ~0u;
            if (where == ~0u) return false;
            table_[bits(i, 15, 7) / 4 % table_.size()] = where * 4;
            at += i & 0x100 ? 1 : 2;
        }
        else if ((i & 0xFC00F000) == 0xE8002000 && bits(i, 16, 3) < 4) { // typed read by index
            const Word more = code[at + 1], index = bits(more, 0, 8), data = bits(more, 8, 8);
            if (more >> 24 != 0x80 || !index_[index].set()) return false;
            const Format format = format_of(bits(i, 19, 4), bits(i, 23, 3));
            loads_.push_back({data, bits(i, 16, 3) + 1, {0, table_[bits(more, 16, 5) % table_.size()], 0, bits(i, 0, 12), format.view, index_[index].how, index_[index].instances}, bits(i, 19, 4)});
            at += 2;
        }
        else if ((i & 0xFE01FE00) == 0x7E000200) { // constants for what the layout lacks, and changed component order
            const Word from = i & 0x1FF;
            if (from == 1) index_[to] = {VertexRead::by_instance, 0};
            else if (from >= 0x100) moves_.push_back({to, from - 0x100});
            else if (from != 0x80 && from != 0x81 && from != 0xF2) return false;
            ++at;
        }
        else return false;
        return true;
    }
    std::optional<std::vector<VertexRead>> finish(const std::vector<Input>& inputs) const {
        std::vector<VertexRead> out;
        Word slots = 0;
        for (const Load& load : loads_) {
            VertexRead read = load.read;
            const auto direct = std::ranges::find(inputs, load.to, &Input::vgpr);
            const auto moved = std::ranges::find_if(moves_, [&](const Move& m) { return m.from >= load.to && m.from < load.to + load.components; });
            if (moved != moves_.end() && direct == inputs.end()) { // blue first: the one order that also has a name in DXGI
                const auto input = std::ranges::find_if(inputs, [&](const Input& in) { return moved->to >= in.vgpr && moved->to < Word{in.vgpr} + in.components; });
                if (input == inputs.end() || load.data != 10) return {};
                for (const Move& m : moves_) if (m.from >= load.to && m.from < load.to + load.components) {
                    constexpr Word order[]{2, 1, 0, 3};
                    if (m.to != input->vgpr + order[(m.from - load.to) & 3]) return {};
                }
                read.input = input->reg;
                read.format = read.format == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_UNKNOWN;
            } else if (direct != inputs.end()) read.input = direct->reg;
            else return {};
            if (read.format == DXGI_FORMAT_UNKNOWN) return {};
            const auto same = std::ranges::find(out, read.table, &VertexRead::table);
            read.slot = same != out.end() ? same->slot : slots++;
            out.push_back(read);
        }
        return out;
    }

private:
    struct Index { VertexRead::Index how = VertexRead::by_vertex; Word instances = ~0u; bool divided = false; bool set() const { return instances != ~0u; } };
    struct Load { Word to, components; VertexRead read; Word data; };
    struct Move { Word to, from; };
    std::array<Index, 256> index_{};
    std::array<Word, 32> table_{};
    std::vector<Load> loads_;
    std::vector<Move> moves_;
};

// The driver fits the last instructions of a pixel program to the format of its target: it may export whole numbers
// where the compiler packed halves, and then nothing is left to pack.
bool matches(const Compiled& c, const Word* code, std::size_t from) {
    const auto exports = [](Word i) { return i >> 26 == 0x3E; };
    const auto packs = [](Word i) { return (i >> 25 >= 0x2C && i >> 25 <= 0x31) || (i >> 26 == 0x34 && bits(i, 17, 9) >= 0x12C && bits(i, 17, 9) <= 0x131); };
    constexpr Word nothing = 0xBF800000;
    for (std::size_t i = from; i < c.code.size(); ++i) {
        const Word mine = c.code[i], there = code[i - from];
        if (mine == there) continue;
        if (c.shader->stage != stage_pixel) return false;
        if (exports(mine) && exports(there)) ++i; // which registers is its second word
        else if (packs(mine) && (packs(there) || there == nothing)) { if (mine >> 26 == 0x34) ++i; }
        else return false;
    }
    return true;
}

bool search(Stage stage, std::uint64_t address, Known& out) {
    constexpr std::size_t page = 1024, longest_reads = 1024; // words
    std::vector<Word> code;
    const auto have = [&](std::size_t words) { // reads no further than needed: the next page may not exist
        if (code.size() >= words) return true;
        const std::size_t old = code.size(), size = (address / 4 + words + page - 1) / page * page - address / 4;
        code.resize(size);
        if (copy_out(address + old * 4, code.data() + old, (size - old) * 4)) return true;
        code.resize(old);
        return false;
    };
    Reads reads;
    for (std::size_t at = 0; at < longest_reads;) {
        if (!have(at + 1 + key_words)) return false;
        // The compiled program stands here from its second instruction on; without reads, whole.
        for (const bool whole : {true, false}) {
            if (whole ? at != 0 : at == 0) continue;
            const auto [first, last] = compiled.equal_range(key_of(code.data() + at + whole));
            for (auto i = first; i != last; ++i) {
                const Compiled& c = *i->second;
                if (c.shader->stage != stage || !have(at + c.code.size() - !whole)) continue;
                if (!matches(c, code.data() + at, !whole)) continue;
                out.compiled = i->second;
                out.program.shader = c.shader;
                out.program.compiled = i->second;
                out.program.places = c.places;
                out.code.assign(code.begin(), code.begin() + at + c.code.size() - !whole);
                if (stage != stage_vertex) return true;
                auto found = reads.finish(c.inputs);
                if (!found) { std::fprintf(stderr, "xone-era: original driver: unsupported vertex read of shader %llu\n", c.shader->id); out = {}; return false; }
                std::uint64_t& id = read_ids[hash_of(code.data(), at * 4) ^ c.shader->id * 0x9E3779B97F4A7C15ull];
                if (!id) id = next_id++;
                out.program.reads = std::make_shared<const std::vector<VertexRead>>(std::move(*found));
                out.program.reads_id = id;
                return true;
            }
        }
        if (stage != stage_vertex || !have(at + 2) || !reads.step(code.data(), at)) return false;
    }
    return false;
}
} // namespace

void record_shaders(void* device) {
    void** const table = *static_cast<void***>(device);
    observe<stage_vertex>(table, 12); observe<stage_geometry>(table, 13); observe<stage_pixel>(table, 15);
    observe<stage_hull>(table, 16); observe<stage_domain>(table, 17); observe<stage_compute>(table, 18);
}

bool compiler_revision(std::string_view sha256) {
    const auto found = std::ranges::find_if(revisions, [&](const Revision& known) { return sha256.starts_with(known.sha256); });
    revision = found == std::end(revisions) ? nullptr : found;
    return revision != nullptr;
}

void* resolve_compiler_import(const ImportRequest& request) {
    if (request.name == "SCSimpleCompileShader") { compile = reinterpret_cast<Compile>(resolve_title_module(request)); return compile ? reinterpret_cast<void*>(&recorded_compile) : nullptr; }
    if (request.name == "SC_OutputHandle_GetShaderObject") { shader_object = reinterpret_cast<Object>(resolve_title_module(request)); return shader_object ? reinterpret_cast<void*>(&recorded_object) : nullptr; }
    return nullptr;
}

std::uint64_t recorded_shaders() { return recorded; }
std::vector<std::shared_ptr<const ShaderSource>> new_shaders() { const std::lock_guard lock(guard); return std::exchange(fresh, {}); }
std::vector<Alike> shaders_alike(const Program& program) {
    std::vector<Alike> out;
    const auto* const mine = static_cast<const Compiled*>(program.compiled.get());
    if (!mine) return out;
    const std::lock_guard lock(guard);
    const auto [first, last] = compiled.equal_range(key_of(mine->code.data() + 1));
    for (auto i = first; i != last; ++i) {
        const Compiled& c = *i->second;
        if (c.shader->stage != mine->shader->stage || c.code != mine->code || c.inputs != mine->inputs) continue;
        const Span body = instructions(c.shader->code.data(), c.shader->code.size());
        for (const auto& source : sources[hash_of(body.data, body.bytes)])
            if (source->stage == c.shader->stage && std::ranges::find(out, source, &Alike::shader) == out.end()) out.push_back({source, c.places});
    }
    return out;
}
Program find_program(Stage stage, std::uint64_t address) {
    const std::lock_guard lock(guard);
    auto& known = programs[stage][address];
    if (known.program.shader && still(address, known.code.data(), known.code.size() * 4)) return known.program; // GPU memory is reused
    known = {};
    (void)search(stage, address, known);
    known.program.code_bytes = known.code.size() * 4;
    return known.program;
}
} // namespace xboxone::era::graphics::original
