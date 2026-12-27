// SPDX-License-Identifier: BSD-3-Clause
#include "command_processor.h"

#include "../../era/memory/era_memory.h"
#include "copy_engine.h"
#include "render_queue.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace xboxone::era::graphics::original {
namespace {
enum Packet : Word { // PM4 type 3; the ones from 0x9B up exist only on the console
    nop = 0x10, dispatch_direct = 0x15, context_control = 0x28, index_type = 0x2A, draw_auto = 0x2D, draw_instances = 0x2C, instances = 0x2F, draw_indexed = 0x30,
    index_base = 0x26, write_data = 0x37, wait_memory = 0x3C, indirect_buffer = 0x3F, indirect_constant = 0x33, event = 0x46, event_end = 0x47, copy_data = 0x40,
    surface_sync = 0x43, dma = 0x50, context_registers = 0x69, shader_registers = 0x76, user_registers = 0x79, load_constants = 0x80,
    direct_write = 0x100, write_constants = 0x81, save_constants = 0x83, load_addresses = 0x98, copy_address = 0x99, switch_buffer = 0x8B, count_tables = 0x84, table_ring = 0x90, draw_table_ring = 0x95, index_size = 0x13, stream_out = 0x34, unused_buffer = 0x9A, shader_end = 0x48, recorded_buffer = 0x97, indirect_base = 0x11, draw_many_indirect = 0x38, dispatch_indirect = 0x16, draw_indirect = 0x24, draw_indexed_indirect = 0x25, draw_indices = 0x35, wait_constants = 0x86, count_draws = 0x85, table_address = 0x96, dump_constants = 0x9B, dump_table = 0xAE, shader_limits = 0xBE, draw_modifier = 0x9D,
    primitive = 0x9E, draw_preamble = 0x36, vertex_block = 0xA0, pixel_block = 0xA1, program = 0xA2, end_tables = 0xA7, begin_operation = 0xAB, end_operation = 0xAC };
enum Operation : Word { op_none = 0, op_copy = 0x08, op_resolve = 0x0A, op_clear_color = 0x0D, op_clear_depth = 0x0F, op_fast_clear = 0x14, op_generate = 0x16, op_clear_view = 0x19, op_expand_samples = 0x11 };
constexpr std::pair<Word, Stage> program_registers[]{{shader::vertex_program, stage_vertex}, {shader::pixel_program, stage_pixel}, {shader::geometry_program, stage_geometry}, {shader::compute_program, stage_compute}};
constexpr Word fast_clear_note = 0xE4; // marks a clear that goes to the target's compression metadata

struct Reader { // one buffer of packets
    const Word* at = nullptr; const Word* end = nullptr;
    bool next(Word& operation, const Word*& body, Word& count) {
        while (at < end) {
            const Word header = *at;
            if (header == 0 || header >> 30 == 2) { ++at; continue; }
            count = bits(header, 16, 14) + 1;
            if (header >> 30 == 0 && at + 1 + count <= end) { operation = direct_write; body = at; at += ++count; return true; } // place in the header itself
            if (header >> 30 != 3 || at + 1 + count > end) { bad = header; at = end; return false; }
            operation = bits(header, 8, 8); body = at + 1; at += 1 + count;
            return true;
        }
        return false;
    }
    Word bad = 0;
    std::uint64_t base = 0; // where the tables of recorded commands stand
};

// The GPU's engines work side by side. Here one thread reads their commands: an engine that has to wait lets the
// others go on, so each has a stack of its own.
struct Engine { std::deque<std::function<void()>> jobs; std::function<void()> job; void* stack = nullptr; bool busy = false, finished = false; };
// Memory the title is giving back; its thread waits until the renderer let go, whatever the engines are doing.
struct Releases {
    std::mutex guard;
    std::condition_variable done;
    std::vector<std::uintptr_t> asked;
    std::atomic<bool> any{false};
    void serve(Renderer& renderer) {
        if (!any.load(std::memory_order_acquire)) return;
        { const std::lock_guard lock(guard); any = false; for (const auto memory : std::exchange(asked, {})) renderer.release(memory); }
        done.notify_all();
    }
} releases;
void* scheduler = nullptr; // where the thread picks the next engine
std::uint64_t moves = 0;   // pieces of work the engines finished
void wait_for(RenderQueue& renderer, const std::function<bool()>& reached, std::uint64_t address) {
    auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (auto seen = moves + renderer.played(); !reached();) {
        if (const auto now = moves + renderer.played(); seen != now) { seen = now; limit = std::chrono::steady_clock::now() + std::chrono::seconds(5); } // another engine or the renderer may still get there
        if (std::chrono::steady_clock::now() > limit) { renderer.unsupported("wait for memory that never came", address); return; }
        SwitchToFiber(scheduler);
    }
    renderer.reached(address);
}
// What the title wrote before it submitted has to be seen. One look serves all that was submitted before it.
std::atomic<std::uint64_t> submissions;
void notice(RenderQueue& renderer, std::uint64_t submission) {
    static std::uint64_t seen = 0;
    if (submission <= seen) return;
    seen = submissions;
    renderer.look_again();
}

class Processor {
public:
    explicit Processor(RenderQueue& shared) : renderer(shared) {}
    void run(Commands draw, Commands constant) {
        constants_.assign(1, reader(constant));
        tables_done_ = draws_done_ = 0;
        while (!recorded_tables_.empty()) { spare_tables_.push_back(recorded_tables_.extract(recorded_tables_.begin())); RenderQueue::drop(spare_tables_.back().mapped()); }
        execute(reader(draw), 0);
        while (advance_tables()) {}
        renderer.flush();
    }
    RenderQueue& renderer;

private:
    static Reader reader(Commands commands, std::uint64_t base = 0) {
        const auto* const at = reinterpret_cast<const Word*>(commands.address);
        return {at, at + commands.words, 0, base};
    }
    static std::uint64_t address(const Word* low) { return low[0] | (std::uint64_t{bits(low[1], 0, 16)} << 32); }

    // The constant engine runs ahead of the draws and leaves them their tables. It moves here only as far as the
    // next draw needs, so a table is never replaced before it is used. False at the end of its commands.
    bool advance_tables() {
        Word operation = 0, count = 0;
        const Word* body = nullptr;
        while (!constants_.empty()) {
        if (!constants_.back().next(operation, body, count)) {
            if (constants_.back().bad) renderer.unsupported("constant engine stream", constants_.back().bad);
            constants_.pop_back();
            continue;
        }
        switch (operation) {
        case write_constants: case direct_write: {
            const Word to = bits(body[0], 0, 16), bytes = (count - 1) * 4;
            if (to + bytes > memory_.size()) { renderer.unsupported("constant memory write", to); break; }
            std::memcpy(memory_.data() + to, body + 1, bytes);
            break;
        }
        case load_constants: {
            const Word to = bits(body[3], 0, 16), bytes = bits(body[2], 0, 15) * 4;
            if (count < 4 || to + bytes > memory_.size()) { renderer.unsupported("constant memory load", to); break; }
            if (const auto saved = saved_.find(address(body)); saved == saved_.end() || saved->second < bytes) renderer.settle(address(body), bytes);
            std::memcpy(memory_.data() + to, reinterpret_cast<const void*>(address(body)), bytes);
            break;
        }
        case dump_constants: {
            std::size_t all = 0;
            for (Word i = 1; i < count; ++i) all += body[i] >> 16;
            std::uint8_t* to = renderer.make(new_table(constants_.back().base, body[0]), all);
            for (Word i = 1; i < count; ++i) {
                const Word from = bits(body[i], 0, 16), bytes = body[i] >> 16;
                if (!bytes) continue;
                if (from + bytes > memory_.size()) { renderer.unsupported("constant memory table", body[i]); std::memset(to, 0, bytes); }
                else std::memcpy(to, memory_.data() + from, bytes);
                to += bytes;
            }
            break;
        }
        case dump_table: { // the same in newer packages, which count here too
            if (count < 2) { renderer.unsupported("constant memory table", count); break; }
            std::size_t all = 0;
            for (Word i = 0; i < count; i = i ? i + 1 : 2) all += body[i] >> 21;
            std::uint8_t* to = renderer.make(new_table(constants_.back().base, body[1]), all);
            Word last = 0;
            for (Word i = 0; i < count; i = i ? i + 1 : 2) {
                last = body[i];
                const Word from = bits(last, 0, 16), bytes = last >> 21;
                if (from + bytes > memory_.size()) { renderer.unsupported("constant memory table", last); std::memset(to, 0, bytes); }
                else std::memcpy(to, memory_.data() + from, bytes);
                to += bytes;
            }
            if (bits(last, 20, 1)) { ++tables_done_; return true; }
            break;
        }
        case write_data: write(body, count); break;
        case indirect_constant: case indirect_buffer: // recorded commands bring their own; the draws that need them follow in step
            if (constants_.size() > 4) { renderer.unsupported("nested constants", constants_.size()); break; }
            constants_.push_back(reader({address(body) & ~std::uint64_t{3}, bits(body[2], 0, 20)}, constants_.back().base));
            break;
        case recorded_buffer:
            if (count < 4 || constants_.size() > 4) { renderer.unsupported("recorded constants", count); break; }
            constants_.push_back(reader({address(body) & ~std::uint64_t{3}, bits(body[2], 0, 20)}, std::uint64_t{body[3]} << 32));
            break;
        case end_tables: case count_tables: ++tables_done_; return true;
        case load_addresses: // buffers whose place is only known when the commands are submitted ...
            if (count < 1 || body[0] + count - 1 > late_.size()) { renderer.unsupported("late buffer addresses", count); break; }
            std::copy(body + 1, body + count, late_.begin() + body[0]);
            break;
        case copy_address: { // ... reach the descriptors of the tables that use them
            const Word words = count < 3 ? 0 : body[0], from = body[1], to = bits(body[2], 0, 16);
            if (!words || words > late_.size() || from > late_.size() - words || to + words * 4 > memory_.size()) { renderer.unsupported("late buffer address", from); break; }
            std::memcpy(memory_.data() + to, late_.data() + from, words * 4);
            break;
        }
        case save_constants: {
            const Word from = bits(body[0], 0, 16), bytes = bits(body[1], 0, 15) * 4;
            if (count < 4 || from + bytes > memory_.size()) { renderer.unsupported("constant memory save", from); break; }
            std::memcpy(reinterpret_cast<void*>(address(body + 2)), memory_.data() + from, bytes);
            if (saved_.size() >= 1024) saved_.clear();
            saved_[address(body + 2)] = bytes;
            break;
        }
        case nop: case 0x88: case surface_sync: case switch_buffer: case table_ring: break; // counters: the order above already holds
        default: renderer.unsupported("constant engine packet", operation);
        }
        }
        return false;
    }
    // Both engines count: the draws wait until the constant engine is one table ahead.
    void wait_tables() {
        while (tables_done_ <= draws_done_) if (!advance_tables()) { renderer.unsupported("draw without tables", draws_done_); tables_done_ = draws_done_ + 1; }
    }
    using Held = RenderQueue::Held;
    const Held* table(std::uint64_t offset) {
        const auto& tables = tables_of(offset);
        const auto found = tables.find(offset);
        return found == tables.end() ? nullptr : &found->second;
    }
    Held& new_table(std::uint64_t base, Word place) {
        auto& tables = tables_of(base);
        const std::uint64_t offset = base | place;
        if (!base || spare_tables_.empty()) return tables[offset];
        if (const auto found = tables.find(offset); found != tables.end()) return found->second;
        auto spare = std::move(spare_tables_.back()); // with the room it had
        spare_tables_.pop_back();
        spare.key() = offset;
        return tables.insert(std::move(spare)).position->second;
    }
    std::unordered_map<std::uint64_t, Held>& tables_of(std::uint64_t offset) { return offset >> 32 ? recorded_tables_ : tables_; }

    void write(const Word* body, Word count) {
        if (count < 4 || bits(body[0], 8, 4) != 5) { renderer.unsupported("data write", body[0]); return; }
        for (Word i = 3; i < count; ++i) renderer.write({address(body + 1) + (i - 3) * 4, body[i]});
    }

    void draw(bool indexed, const Word* body, std::uint64_t base = 0) {
        Draw call;
        auto held = tables();
        call.indexed = indexed;
        if (indexed) wait_tables();
        if (indexed) {
            call.instances = body[0] == 0xffffffff ? 1 : body[0];
            call.first = body[1]; call.count = body[2]; call.base_vertex = static_cast<std::int32_t>(body[3]); call.first_instance = body[4];
            held[stage_vertex] = table(base | body[5]); held[stage_pixel] = table(base | (body[5] + 0x200));
        } else {
            call.count = body[0]; call.instances = state_.instances;
            call.first = state_.shader[first_data()]; call.first_instance = state_.shader[first_data() + 1];
        }
        renderer.draw(state_, call, held);
        if (indexed) ++draws_done_; // this packet does the counting itself
    }

    // Commands that find their tables in the registers instead of naming them; the title counts these itself.
    void draw_from_registers(const Draw& call) { renderer.draw(state_, call, tables()); }
    Word first_data() const { // of the program that reads the vertices
        const Stages stages{state_.context[reg::stages]};
        return stages.tessellation() ? shader::local_data : stages.geometry() ? shader::export_data : shader::vertex_data;
    }
    PerStage<const Held*> tables() {
        const Stages stages{state_.context[reg::stages]};
        const std::uint64_t last = stages.geometry() ? export_table_ : vertex_table_;
        PerStage<const Held*> out{};
        out[stage_vertex] = table(stages.tessellation() ? local_table_ : last);
        out[stage_pixel] = table(pixel_table_);
        if (stages.geometry()) out[stage_geometry] = table(geometry_table_);
        if (stages.tessellation()) { out[stage_hull] = table(hull_table_); out[stage_domain] = table(domain_table_); }
        return out;
    }

    void end_operation_now() {
        switch (operation_) {
        case op_clear_color: renderer.clear_color(state_, compressed_); break;
        case op_clear_depth: renderer.clear_depth(state_); break;
        case op_fast_clear: renderer.finish_fast_clear(state_); break;
        case op_resolve: renderer.resolve(state_); break;
        default: break;
        }
        state_.context = outside_; // the title's own registers come back by themselves
        renderer.touched(RenderQueue::context_registers, 0, Word(outside_.size()));
        operation_ = op_none;
        compressed_ = false;
    }

    void execute(Reader reader, int depth) {
        Word operation = 0, count = 0;
        const Word* body = nullptr;
        while (reader.next(operation, body, count)) switch (operation) {
        case nop: if (body[0] == fast_clear_note) compressed_ = true; break;
        case context_registers: case shader_registers: {
            auto& to = operation == context_registers ? state_.context : state_.shader;
            const Word at = bits(body[0], 0, 16);
            if (at + count - 1 > to.size()) { renderer.unsupported("register", at); break; }
            std::copy(body + 1, body + count, to.begin() + at);
            renderer.touched(operation == context_registers ? RenderQueue::context_registers : RenderQueue::shader_registers, at, count - 1);
            if (operation == shader_registers) for (const auto& [where, stage] : program_registers)
                if (where >= at && where < at + count - 1 && operation_ == op_none) state_.programs[stage] = std::uint64_t{to[where]} << 8;
            break;
        }
        case program:
            switch (bits(body[0], 0, 16)) {
            case 0x08: state_.programs[stage_vertex] = std::uint64_t{body[1]} << 8; break;
            case 0x04: state_.programs[stage_pixel] = std::uint64_t{body[1]} << 8; break;
            default: renderer.unsupported("shader stage", body[0]);
            }
            break;
        case index_base: state_.index_address = address(body); break;
        case index_type: state_.index_type = body[0]; break;
        case instances: state_.instances = body[0]; break;
        case primitive: state_.primitive = body[0]; break;
        case draw_preamble: state_.primitive = bits(body[0], 0, 6) << 9 | (count > 2 ? bits(body[2], 8, 6) << 20 : 0); break; // the same registers, and the corners of a patch
        // A program's fixed registers travel packed; these are the places umd.dll itself unpacks them to.
        case vertex_block:
            if (count < 3) { renderer.unsupported("vertex program registers", count); break; }
            for (const Word at : {0x290, 0x1B1, 0x2A1, 0x2AD, 0x1C3, 0x2E5, 0x207}) renderer.touched(RenderQueue::context_registers, at, 1);
            state_.context[0x290] = body[0] >> 9; state_.context[0x1B1] = body[0] >> 2 & 0x7E; state_.context[0x2A1] = body[0] >> 2 & 1; state_.context[0x2AD] = body[0] >> 1 & 1;
            state_.context[0x1C3] = body[1] >> 16; state_.context[0x2E5] = (body[1] & 0xFFFF) | body[0] << 31; state_.context[0x207] = body[2];
            break;
        case pixel_block:
            if (count < 6) { renderer.unsupported("pixel program registers", count); break; }
            for (const Word at : {0x1B0, 0x1C0, 0x200, 0x290, 0x080}) renderer.touched(RenderQueue::context_registers, at, 16);
            state_.context[0x1B3] = state_.context[0x1B4] = body[0] >> 16; state_.context[0x1B6] = body[1] & 0x407F; state_.context[0x1C4] = body[1] >> 8 & 0xF;
            state_.context[0x1B5] = body[1] >> 16 & 0x7FFF; state_.context[0x203] = body[2] & 0x7FFF; state_.context[0x1B8] = (body[2] >> 18 & 0x1111) | (body[2] & 0x1130000);
            state_.context[0x1C5] = body[3]; state_.context[0x293] = body[4]; state_.context[0x08F] = body[5]; state_.context[reg::color_control] = 0xCC0010;
            break;
        case table_address:
            if (body[0] == shader::vertex_data + 2) vertex_table_ = reader.base | body[1];
            else if (body[0] == shader::pixel_data) pixel_table_ = reader.base | body[1];
            else if (body[0] == shader::compute_data) compute_table_ = reader.base | body[1];
            else if (body[0] == shader::export_data + 2) export_table_ = reader.base | body[1]; // the program ahead of a geometry program
            else if (body[0] == shader::local_data + 2) local_table_ = reader.base | body[1]; // the one ahead of a hull program
            else if (body[0] == shader::hull_data) hull_table_ = reader.base | body[1];
            else if (body[0] == shader::geometry_data) geometry_table_ = reader.base | body[1];
            else if (body[0] == shader::vertex_data || body[0] == shader::export_data) domain_table_ = reader.base | body[1]; // of a program without vertices of its own: the domain program, or the one that only copies a geometry program's output
            else renderer.unsupported("table of a stage", body[0]);
            break;
        case draw_auto: if (operation_ == op_none) draw(false, body); else if (operation_ == op_generate) renderer.generate_level(state_); else if (operation_ == op_clear_view) renderer.clear_view(state_); break;
        case draw_indexed: draw(true, body, reader.base); break;
        case draw_indices: case draw_instances: {
            if (count < 3 || operation_ != op_none) { renderer.unsupported("indexed draw", operation_); break; }
            Draw call;
            call.indexed = true; call.first = body[1]; call.count = body[2];
            call.instances = operation == draw_indices ? state_.instances : body[0] == 0xffffffff ? 1 : body[0];
            call.base_vertex = static_cast<std::int32_t>(state_.shader[first_data()]); call.first_instance = state_.shader[first_data() + 1];
            draw_from_registers(call);
            break;
        }
        case indirect_base: if (count < 3 || body[0] != 1) renderer.unsupported("indirect base", body[0]); else indirect_base_ = address(body + 1); break;
        case draw_indirect: case draw_indexed_indirect: {
            if (operation_ != op_none) { renderer.unsupported("indirect draw", operation_); break; }
            Draw call;
            call.indexed = operation == draw_indexed_indirect; call.arguments = indirect_base_ + body[0];
            draw_from_registers(call);
            break;
        }
        case draw_many_indirect: { // the number of draws is in the command, or where the base points and then the command has the address of the amounts
            Draw call;
            const bool counted = count >= 6 && bits(body[1], 8, 1);
            call.indexed = count >= 6 && !bits(body[3], 0, 2);
            const Word how = count >= 6 ? body[1] & 0xFFFFFE00 : 0; // which of the amounts go to which registers
            if (operation_ != op_none || how != (call.indexed ? 0x18A00u : 0x10200u) || body[2] != 0x10 || body[4]) { renderer.unsupported("indirect draws", count > 1 ? body[1] : count); break; }
            call.stride = body[5];
            if (counted) { call.arguments = body[0] | std::uint64_t{bits(body[1], 0, 8)} << 32; call.number = indirect_base_; }
            else { call.arguments = indirect_base_; call.most = bits(body[0], 0, 16); }
            if (counted || call.most) draw_from_registers(call);
            break;
        }
        case dispatch_indirect:
            if (operation_ != op_none) renderer.unsupported("indirect dispatch", operation_);
            else renderer.dispatch(state_, table(compute_table_), 0, 0, 0, indirect_base_ + body[0]);
            break;
        case dispatch_direct:
            if (operation_ == op_none) {
                const bool threads = bits(body[3], 5, 1) != 0;
                Word groups[3]{};
                for (int i = 0; i < 3; ++i) { const Word size = threads ? (std::max)(1u, bits(state_.shader[shader::thread_groups + i], 0, 16)) : 1; groups[i] = (body[i] + size - 1) / size; }
                renderer.dispatch(state_, table(compute_table_), groups[0], groups[1], groups[2]);
            } else if (operation_ == op_copy) {
                TextureDescriptor from, to;
                std::copy_n(state_.shader.begin() + shader::compute_data, 8, from.w.begin());
                std::copy_n(state_.shader.begin() + shader::compute_data + 8, 8, to.w.begin());
                renderer.copy_texture(from, to, body[0], body[1], body[2]);
            } else if (operation_ == op_expand_samples) {
                TextureDescriptor first;
                std::copy_n(state_.shader.begin() + shader::compute_data, 6, first.w.begin());
                // Writes out samples the console keeps folded in a mask; Direct3D 12 textures hold every one already.
                if (first.data_format() < 44 || first.data_format() > 56) renderer.unsupported("copy of folded samples", first.data_format());
            } else renderer.unsupported("compute operation", operation_);
            break;
        case begin_operation:
            operation_ = static_cast<Operation>(body[0]);
            outside_ = state_.context;
            if (operation_ != op_copy && operation_ != op_resolve && operation_ != op_clear_color && operation_ != op_clear_depth && operation_ != op_fast_clear && operation_ != op_generate && operation_ != op_clear_view && operation_ != op_expand_samples)
                renderer.unsupported("driver operation", body[0]);
            break;
        case end_operation: if (operation_ != op_none) end_operation_now(); break;
        case event_end:
            if (count < 5) { renderer.unsupported("end of work event", count); break; }
            if (const Word kind = body[2] >> 29) renderer.write({address(body + 1) & ~std::uint64_t{3}, body[3] | (kind == 2 ? std::uint64_t{body[4]} << 32 : 0), kind != 1, kind > 2}, true);
            break;
        case wait_constants: wait_tables(); break;
        case count_draws: ++draws_done_; break;
        case shader_end: // a value written once the shaders before it are done
            if (count >= 4 && body[2] >> 29 == 2) { renderer.write({address(body + 1) & ~std::uint64_t{3}, body[3]}, true); break; }
            if (count >= 4 && body[2] >> 29 == 1) { renderer.copy_shared(address(body + 1) & ~std::uint64_t{3}, bits(body[3], 0, 16) * 4, bits(body[3], 16, 16) * 4, true); break; }
            renderer.unsupported("end of shader event", body[2]);
            break;
        case write_data: write(body, count); break;
        case wait_memory: wait(body, count); break;
        case dma: {
            const Word bytes = bits(body[5], 0, 21);
            const Word source = bits(body[0], 29, 2), place = bits(body[0], 20, 2);
            if (source == 2 && place == 0) renderer.fill_memory(address(body + 3), body[1], bytes);
            else if (source == 0 && place == 0) renderer.copy_memory(address(body + 3), address(body + 1), bytes);
            else if (source == 2 && place == 1) renderer.fill_shared(body[3], body[1], bytes);
            else if (source == 0 && place == 1) renderer.copy_shared(address(body + 1), body[3], bytes, false);
            else if (source == 1 && place == 0) renderer.copy_shared(address(body + 3), body[1], bytes, true);
            else renderer.unsupported("memory copy", body[0]);
            break;
        }
        case unused_buffer: if (body[0] | body[1]) renderer.unsupported("packet", operation); break;
        case stream_out: if (bits(body[0], 0, 1)) renderer.unsupported("stream output", body[0]); break; // otherwise it only resets an offset
        case indirect_buffer:
            if (depth > 3) renderer.unsupported("nested commands", depth);
            else execute(Processor::reader({address(body) & ~std::uint64_t{3}, bits(body[2], 0, 20)}, reader.base), depth + 1);
            break;
        case recorded_buffer: // the same commands may run many times, each time with tables of its own
            if (count < 4 || depth > 3) renderer.unsupported("recorded commands", depth);
            else execute(Processor::reader({address(body) & ~std::uint64_t{3}, bits(body[2], 0, 20)}, std::uint64_t{body[3]} << 32), depth + 1);
            break;
        // What these settle on the console (caches, counters, hardware set-up) the renderer derives by itself.
        case context_control: case event: case surface_sync: case user_registers: case draw_modifier: case 0x12: case switch_buffer: case draw_table_ring: case index_size: case shader_limits: break;
        default: renderer.unsupported("packet", operation);
        }
        if (reader.bad) renderer.unsupported("command stream", reader.bad);
    }

    void wait(const Word* body, Word count) {
        if (count >= 6 && !bits(body[0], 4, 1) && body[1] == 0xC03F) return; // cache flush finished
        if (count < 6 || !bits(body[0], 4, 1)) { renderer.unsupported("register wait", body[0]); return; }
        const auto* const at = reinterpret_cast<const volatile Word*>(address(body + 1) & ~std::uint64_t{3});
        const Word compare = bits(body[0], 0, 3), mask = body[4], wanted = body[3];
        const auto reached = [=] { return compares(compare, *at & mask, wanted); };
        if (Word value = 0; renderer.ordered(address(body + 1) & ~std::uint64_t{3}, mask, value) && compares(compare, value, wanted)) { renderer.order(); return; }
        if (reached()) { renderer.reached(address(body + 1)); return; }
        renderer.flush();
        wait_for(renderer, reached, address(body + 1));
    }

    State state_;
    std::array<Word, 0x400> outside_{};
    std::vector<Reader> constants_; // the innermost buffer last
    std::vector<std::uint8_t> memory_ = std::vector<std::uint8_t>(constant_memory_bytes);
    std::unordered_map<std::uint64_t, Held> tables_, recorded_tables_; // by place in the driver's ring, which is small; those of recorded commands last as long as what was submitted with them
    std::vector<std::unordered_map<std::uint64_t, Held>::node_type> spare_tables_;
    std::uint64_t vertex_table_ = 0, pixel_table_ = 0, export_table_ = 0, geometry_table_ = 0, local_table_ = 0, hull_table_ = 0, domain_table_ = 0, compute_table_ = 0;
    std::unordered_map<std::uint64_t, Word> saved_; // where this engine itself put its memory: the GPU has no part in that
    std::array<Word, 32> late_{};
    std::uint64_t indirect_base_ = 0;
    Operation operation_ = op_none;
    bool compressed_ = false;
    Word tables_done_ = 0, draws_done_ = 0;
};

// Work reaches an engine in the order the title handed it over.
struct Worker {
    std::mutex guard;
    std::condition_variable wake, done;
    enum { draws, copies, count = copies + 4 }; // two that move data, one that unpacks it, one that packs it
    std::array<Engine, count> engines;
    RenderQueue renderer;
    std::unique_ptr<Processor> processor;
    void post(unsigned engine, std::function<void()> job) {
        { const std::lock_guard lock(guard); engines[engine].jobs.push_back(std::move(job)); }
        wake.notify_one();
    }
    static void CALLBACK work(void* self) {
        auto& engine = *static_cast<Engine*>(self);
        for (;;) { engine.job(); engine.job = nullptr; engine.finished = true; SwitchToFiber(scheduler); }
    }
    bool idle_now() const { return std::ranges::all_of(engines, [](const Engine& e) { return e.jobs.empty() && !e.busy; }); }
    [[noreturn]] void run() {
        renderer.start(releases.any, [](Renderer& all) { releases.serve(all); });
        processor = std::make_unique<Processor>(renderer);
        scheduler = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        for (auto& engine : engines) engine.stack = CreateFiberEx(0, 0, FIBER_FLAG_FLOAT_SWITCH, &work, &engine);
        std::unique_lock lock(guard);
        for (unsigned waits = 0;;) {
            if (idle_now()) { done.notify_all(); wake.wait(lock, [&] { return !idle_now(); }); }
            bool moved = false;
            for (auto& engine : engines) {
                if (!engine.busy) {
                    if (engine.jobs.empty()) continue;
                    engine.job = std::move(engine.jobs.front());
                    engine.jobs.pop_front();
                    engine.busy = true;
                }
                lock.unlock();
                SwitchToFiber(engine.stack);
                lock.lock();
                if (engine.finished) { engine.finished = engine.busy = false; moved = true; ++moves; }
            }
            if (moved) { waits = 0; continue; }
            lock.unlock(); // every engine waits for the title or for the renderer
            if (++waits < 2000) std::this_thread::yield(); else std::this_thread::sleep_for(std::chrono::milliseconds(1));
            lock.lock();
        }
    }
    void idle() { std::unique_lock lock(guard); done.wait(lock, [&] { return idle_now(); }); }
};
void release(std::uintptr_t memory);
Worker& worker() { // lives as long as the title: its threads may still submit while the process ends
    static Worker* const one = [] { auto* const w = new Worker; set_title_memory_release(&release); std::thread([w] { w->run(); }).detach(); return w; }();
    return *one;
}
void release(std::uintptr_t memory) {
    std::unique_lock lock(releases.guard);
    releases.asked.push_back(memory);
    releases.any = true;
    worker().renderer.call();
    releases.done.wait(lock, [&] { return std::ranges::find(releases.asked, memory) == releases.asked.end(); });
}
void post(std::function<void(Processor&)> job) { worker().post(Worker::draws, [job = std::move(job)] { job(*worker().processor); }); }
} // namespace

void submit(Commands draw, Commands constant) { post([=, submission = ++submissions](Processor& p) { notice(p.renderer, submission); p.run(draw, constant); }); }
void submit_copies(unsigned engine, Commands commands) {
    worker().post(Worker::copies + (engine & 3), [=] { // reads the memory itself
        RenderQueue& renderer = worker().renderer;
        run_copies(renderer, commands, [&](const auto& reached, std::uint64_t address) { wait_for(renderer, reached, address); });
    });
}
void present(const Frame& frame) { post([=](Processor& p) { p.renderer.present(frame); if (frame.replaced.address) p.renderer.write(frame.replaced); p.renderer.flush(); }); }
void ask(const std::function<void(Renderer&)>& what) { // after everything that was submitted
    std::promise<void> done;
    post([&](Processor& p) { p.renderer.step([&](Renderer& r) { what(r); done.set_value(); }); });
    done.get_future().wait();
}
void wait_idle() { post([](Processor& p) { p.renderer.step([](Renderer& r) { r.wait(); }); }); worker().idle(); ask([](Renderer&) {}); }
bool failed() { bool out = false; ask([&](Renderer& r) { out = r.failed(); }); return out; }
bool read_target(std::uint64_t address, std::vector<std::uint8_t>& pixels, Word& row_bytes) {
    bool out = false;
    ask([&](Renderer& r) { out = r.read_target(address, pixels, row_bytes); });
    return out;
}
} // namespace xboxone::era::graphics::original
