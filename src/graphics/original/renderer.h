// SPDX-License-Identifier: BSD-3-Clause
// Carries out what the commands describe on Direct3D 12. Used by the command thread only.
#pragma once
#include "gpu_state.h"

#include <memory>

namespace xboxone::era::graphics::original {
class Renderer {
public:
    Renderer();
    ~Renderer();
    void draw(const State& state, const Draw& draw);
    void dispatch(const State& state, const Table* table, Word x, Word y, Word z, std::uint64_t arguments = 0); // arguments: where the GPU finds x, y, z
    void clear_color(const State& state, bool compressed); // compressed: only marks the target's clear metadata
    void clear_view(const State& state); // each draw of the operation clears one part
    void clear_depth(const State& state);
    void finish_fast_clear(const State& state);
    void copy_texture(const TextureDescriptor& from, const TextureDescriptor& to, Word width, Word height, Word depth);
    void resolve(const State& state);
    void generate_level(const State& state);
    void copy_memory(std::uint64_t to, std::uint64_t from, Word bytes);
    void fill_memory(std::uint64_t to, Word value, Word bytes);
    // Of the copy engine: done at once, since it only starts when the numbers in memory say the GPU is ready.
    void fill_range(std::uint64_t to, Word value, Word bytes);
    void move_range(std::uint64_t to, std::uint64_t from, Word bytes);
    bool unpack(std::uint64_t to, std::uint64_t from, Word bytes);
    void move_tiles(const TiledPart& to, const TiledPart& from, Word width, Word height, Word depth);
    // The small memory all shaders share holds the counters of append and consume buffers.
    void fill_shared(Word to, Word value, Word bytes);
    void copy_shared(std::uint64_t memory, Word shared, Word bytes, bool out);
    void write(const MemoryWrite& write, bool event = false); // when everything before it is finished; event: only to tell that
    bool ordered(std::uint64_t address, Word mask, Word& value); // whether an earlier write() of this value is on its way
    void order(); // what follows stays behind what came before
    void settle(std::uint64_t address, std::uint64_t bytes); // before the processor reads what commands may have written
    void look_again(); // the title may have written its memory
    void reached(std::uint64_t address); // the commands waited for this; if the title answered, it may have written more
    void release(std::uintptr_t memory); // a piece of it the title gives back
    void flush();
    void wait();
    void present(const Frame& frame);
    bool read_target(std::uint64_t address, std::vector<std::uint8_t>& pixels, Word& row_bytes);
    bool failed() const;
    void unsupported(const char* what, std::uint64_t detail); // reported once per cause; the result is not faithful
private:
    struct Device;
    std::unique_ptr<Device> device_;
};
} // namespace xboxone::era::graphics::original
