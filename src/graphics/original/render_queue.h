// SPDX-License-Identifier: BSD-3-Clause
// The renderer as the thread that reads the title's commands sees it. What they ask for is carried out by another
// thread, in order: on the console the command processor is not the one that draws either.
#pragma once
#include "renderer.h"
#include "step_stream.h"

#include <bit>
#include <functional>
#include <span>

namespace xboxone::era::graphics::original {
class RenderQueue {
public:
    struct Player {
        Renderer* renderer = nullptr;
        const std::atomic<bool>* call = nullptr;
        void (*serve)(Renderer&) = nullptr;
        State state; // as of the step being played
        bool called() const { return call && call->load(std::memory_order_acquire); }
        void answer() { serve(*renderer); }
    };
    // Bindings stay where they were written until the steps that name them were played.
    struct Block { std::unique_ptr<std::uint8_t[]> bytes; std::size_t size = 0, used = 0, tables = 0; std::uint64_t piece = 0; };
    struct Held { Table table; Block* block = nullptr; };

    void start(const std::atomic<bool>& call, void (*serve)(Renderer&)) { renderer_ = std::make_unique<Renderer>(); Player player; player.renderer = renderer_.get(); player.call = &call; player.serve = serve; steps_.start(std::move(player)); }
    void call() { steps_.call(); } // any thread: `call` was set
    void step(std::function<void(Renderer&)> what) { add([what = std::move(what)](Renderer& r, const State&) { what(r); }); steps_.publish(); }
    std::uint64_t played() const { return steps_.played(); }

    std::uint8_t* make(Held& held, std::size_t bytes) { // room for a table instead of the one before
        drop(held);
        if (block_ && block_->size - block_->used < bytes) { full_.push_back(std::move(block_)); }
        if (!block_) {
            const std::uint64_t played = steps_.played();
            const auto free = std::ranges::find_if(full_, [&](const auto& b) { return !b->tables && b->piece <= played && b->size >= bytes; });
            if (free != full_.end()) { block_ = std::move(*free); full_.erase(free); block_->used = 0; }
            else { block_ = std::make_unique<Block>(); block_->size = (std::max)(bytes, block_bytes); block_->bytes = std::make_unique_for_overwrite<std::uint8_t[]>(block_->size); }
        }
        std::uint8_t* const at = block_->bytes.get() + block_->used;
        block_->used = (std::min)(block_->size, block_->used + (bytes + 15) / 16 * 16);
        ++block_->tables;
        held = {{at, bytes}, block_.get()};
        return at;
    }
    static void drop(Held& held) { if (held.block) --held.block->tables; held = {}; }

    // The registers a command changed, for the steps that follow.
    enum Registers { context_registers, shader_registers };
    void touched(Registers which, Word first, Word count) { if (count) for (Word i = first / part; i <= (first + count - 1) / part; ++i) touched_[which] |= std::uint64_t{1} << i; }
    void draw(const State& state, const Draw& draw, const Held* vertex, const Held* pixel, const Held* geometry) {
        settle(state);
        const auto copy = [](const Held* held) { return held ? held->table : Table{}; };
        steps_.add([call = Draw(draw), v = copy(vertex), p = copy(pixel), g = copy(geometry)](Player& player) mutable { call.vertex = &v; call.pixel = &p; call.geometry = &g; player.renderer->draw(player.state, call); });
        for (const Held* const held : {vertex, pixel, geometry}) keep(held);
    }
    void dispatch(const State& state, const Held* held, Word x, Word y, Word z, std::uint64_t arguments = 0) {
        settle(state);
        add([=, table = held ? held->table : Table{}](Renderer& r, const State& s) { r.dispatch(s, &table, x, y, z, arguments); });
        keep(held);
    }
    void clear_color(const State& state, bool compressed) { settle(state); add([=](Renderer& r, const State& s) { r.clear_color(s, compressed); }); }
    void clear_view(const State& state) { settle(state); add([](Renderer& r, const State& s) { r.clear_view(s); }); }
    void clear_depth(const State& state) { settle(state); add([](Renderer& r, const State& s) { r.clear_depth(s); }); }
    void finish_fast_clear(const State& state) { settle(state); add([](Renderer& r, const State& s) { r.finish_fast_clear(s); }); }
    void resolve(const State& state) { settle(state); add([](Renderer& r, const State& s) { r.resolve(s); }); }
    void generate_level(const State& state) { settle(state); add([](Renderer& r, const State& s) { r.generate_level(s); }); }
    void copy_texture(const TextureDescriptor& from, const TextureDescriptor& to, Word width, Word height, Word depth) { add([=](Renderer& r, const State&) { r.copy_texture(from, to, width, height, depth); }); }
    void copy_memory(std::uint64_t to, std::uint64_t from, Word bytes) { add([=](Renderer& r, const State&) { r.copy_memory(to, from, bytes); }); }
    void fill_memory(std::uint64_t to, Word value, Word bytes) { add([=](Renderer& r, const State&) { r.fill_memory(to, value, bytes); }); }
    void fill_range(std::uint64_t to, Word value, Word bytes) { add([=](Renderer& r, const State&) { r.fill_range(to, value, bytes); }); }
    void move_range(std::uint64_t to, std::uint64_t from, Word bytes) { add([=](Renderer& r, const State&) { r.move_range(to, from, bytes); }); }
    void move_tiles(const TiledPart& to, const TiledPart& from, Word width, Word height, Word depth) { add([=](Renderer& r, const State&) { r.move_tiles(to, from, width, height, depth); }); }
    void fill_shared(Word to, Word value, Word bytes) { add([=](Renderer& r, const State&) { r.fill_shared(to, value, bytes); }); }
    void copy_shared(std::uint64_t memory, Word shared, Word bytes, bool out) { add([=](Renderer& r, const State&) { r.copy_shared(memory, shared, bytes, out); }); }
    void unpack(const std::shared_ptr<Renderer::Unpacking>& job) { add([job](Renderer& r, const State&) { r.unpack(job); }); steps_.publish(); }
    void unpacked(const std::shared_ptr<Renderer::Unpacking>& job) { add([job](Renderer& r, const State&) { r.unpacked(*job); }); }
    void write(const MemoryWrite& write, bool event = false) { // event: only to tell that everything before it is finished
        ++writes_;
        signal(write.address) = {write, event ? writes_ : 0};
        add([=](Renderer& r, const State&) { r.write(write); });
    }
    // Whether the commands wait for a value of their own that is on its way: the GPU works in order, so what follows
    // only has to stay behind what came before.
    bool ordered(std::uint64_t address, Word mask, Word& value) {
        const Signal& own = signal(address);
        if (own.write.address != address || own.number <= renderer_->written()) return false;
        value = static_cast<Word>(own.write.value) & mask;
        return true;
    }
    void order() { add([](Renderer& r, const State&) { r.order(); }); }
    void look_again() { add([](Renderer& r, const State&) { r.look_again(); }); }
    void reached(std::uint64_t address) { // the commands waited for this; if the title answered, it may have written more
        address &= ~std::uint64_t{3};
        const Signal& own = signal(address);
        if (own.write.address != address || static_cast<Word>(own.write.value) != *reinterpret_cast<const volatile Word*>(address)) look_again();
    }
    void settle(std::uint64_t address, std::uint64_t bytes) { add([=](Renderer& r, const State&) { r.settle(address, bytes); }); steps_.finish(); } // before this thread reads what commands may have written
    void present(const Frame& frame) { add([=](Renderer& r, const State&) { r.present(frame); }); }
    void flush() { add([](Renderer& r, const State&) { r.flush(); }); steps_.publish(); }
    void unsupported(const char* what, std::uint64_t detail) { renderer_->unsupported(what, detail); }

private:
    static constexpr Word part = 16; // registers
    static constexpr std::size_t block_bytes = 256u << 10;
    // The last values the commands themselves wrote: when one is waited for, the title had nothing to do with it.
    struct Signal { MemoryWrite write; std::uint64_t number = 0; };

    template <class Step> void add(Step step) { steps_.add([step = std::move(step)](Player& player) mutable { step(*player.renderer, std::as_const(player.state)); }); }
    void keep(const Held* held) { if (held && held->block) held->block->piece = steps_.piece(); }
    Signal& signal(std::uint64_t address) { return signals_[(address >> 2) % signals_.size()]; }
    void settle(const State& state) { // the player's copy follows by what changed
        std::array<Word, 0x800> words;
        std::array<std::uint64_t, 2> parts{};
        std::size_t count = 0;
        for (const Registers which : {context_registers, shader_registers}) {
            const auto& now = which == context_registers ? state.context : state.shader;
            auto& sent = which == context_registers ? sent_.context : sent_.shader;
            for (auto left = std::exchange(touched_[which], 0); left; left &= left - 1) {
                const std::size_t at = std::countr_zero(left) * part;
                if (!std::memcmp(&now[at], &sent[at], part * sizeof(Word))) continue;
                std::copy_n(&now[at], part, &sent[at]);
                std::copy_n(&now[at], part, &words[count]);
                count += part; parts[which] |= left & (~left + 1);
            }
        }
        const Settings &settings = state, &known = sent_;
        if (!count && settings == known) return;
        static_cast<Settings&>(sent_) = settings;
        steps_.add(words.data(), count, [parts, settings](Player& player, const Word* from) {
            static_cast<Settings&>(player.state) = settings;
            for (const Registers which : {context_registers, shader_registers})
                for (auto left = parts[which]; left; left &= left - 1, from += part) std::copy_n(from, part, &(which == context_registers ? player.state.context : player.state.shader)[std::countr_zero(left) * part]);
        });
    }

    std::unique_ptr<Renderer> renderer_;
    StepStream<Player> steps_;
    State sent_;
    std::array<std::uint64_t, 2> touched_{};
    std::array<Signal, 256> signals_{};
    std::uint64_t writes_ = 0;
    std::unique_ptr<Block> block_;
    std::vector<std::unique_ptr<Block>> full_;
};
} // namespace xboxone::era::graphics::original
