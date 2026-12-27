// SPDX-License-Identifier: BSD-3-Clause
// The console GPU as its commands describe it: registers, resource descriptors and the tables drawn from them.
// Names and bit fields follow AMD's public GFX7 register documentation; the layout of the constant memory is the
// original driver's and was measured on its commands (umd.dll 6.2.11295).
#pragma once
#include "shader_programs.h"

#include <array>
#include <cstdint>
#include <cstring>

namespace xboxone::era::graphics::original {
using Word = std::uint32_t;
constexpr Word bits(Word value, unsigned first, unsigned count) { return (value >> first) & ((1u << count) - 1); }

namespace reg { // context registers, relative to 0xA000
enum : Word { db_render_control = 0x000, db_depth_view = 0x002, db_tiles_base = 0x005, db_stencil_clear = 0x00A, db_depth_clear = 0x00B, db_z_info = 0x010,
    db_stencil_info = 0x011, db_z_base = 0x012, db_stencil_base = 0x013, db_depth_size = 0x016, screen_scissor = 0x00D, target_scissor = 0x090, scissor = 0x094,
    depth_range = 0x0B4, step_rates = 0x2A8, blend_constant = 0x105, cb_target_mask = 0x08E, cb_shader_mask = 0x08F, stencil_control = 0x10B, stencil_reference = 0x10C,
    viewport = 0x10F, pixel_depth_format = 0x1C4, pixel_color_format = 0x1C5, blend = 0x1E0, depth_control = 0x200, color_control = 0x202, db_shader_control = 0x203, clip_control = 0x204, raster_control = 0x205,
    offset_clamp = 0x2DF, offset_front_scale = 0x2E0, offset_front = 0x2E1, restart_enable = 0x2A5, stages = 0x2D5, sample_mask = 0x30E, alpha_to_mask = 0x2DC,
    color_base = 0x318, color_stride = 0xF, color_pitch = 1, color_view = 3, color_info = 4, color_attributes = 5, color_cmask = 7, color_fragments = 9, color_fragments_size = 0xA, color_clear = 0xB };
}
namespace shader { // shader registers, relative to 0x2C00
enum : Word { pixel_program = 0x008, pixel_data = 0x00C, vertex_program = 0x048, vertex_data = 0x04C, geometry_program = 0x088, geometry_data = 0x08C, export_program = 0x0C8, export_data = 0x0CC,
    hull_program = 0x108, hull_data = 0x10C, local_program = 0x148, local_data = 0x14C, thread_groups = 0x207, compute_program = 0x20C, compute_data = 0x240 };
}
constexpr Word constant_memory_bytes = 0x10000;

// Titles and the driver have windows of their own onto the same ESRAM; here each piece of it goes by one address.
struct EsramWindow { std::uint64_t first, bytes, place; };
inline std::vector<EsramWindow> esram_windows; // the renderer's thread keeps and reads them
inline std::uint64_t place_of(std::uint64_t address) {
    for (const auto& window : esram_windows) if (address - window.first < window.bytes) return address - window.first + window.place;
    return address;
}
struct BufferDescriptor { // V#
    std::array<Word, 4> w{};
    std::uint64_t address() const { return place_of(w[0] | (std::uint64_t{bits(w[1], 0, 16)} << 32)); }
    Word stride() const { return bits(w[1], 16, 14); }
    Word records() const { return w[2]; }
    std::uint64_t bytes() const { return stride() ? std::uint64_t{stride()} * w[2] : w[2]; }
    Word number_format() const { return bits(w[3], 12, 3); }
    Word data_format() const { return bits(w[3], 15, 4); }
    bool empty() const { return !address() || !w[2]; }
};
struct TextureDescriptor { // T#
    std::array<Word, 8> w{};
    std::uint64_t address() const { return place_of((w[0] | (std::uint64_t{bits(w[1], 0, 8)} << 32)) << 8); }
    Word data_format() const { return bits(w[1], 20, 6); }
    Word number_format() const { return bits(w[1], 26, 4); }
    float least_level() const { return float(bits(w[1], 8, 12)) / 256; } // more detailed ones are not in memory yet
    Word width() const { return bits(w[2], 0, 14) + 1; }
    Word height() const { return bits(w[2], 14, 14) + 1; }
    Word swizzle(unsigned component) const { return bits(w[3], component * 3, 3); }
    Word first_level() const { return bits(w[3], 12, 4); }
    Word last_level() const { return bits(w[3], 16, 4); }
    Word tile_mode() const { return bits(w[3], 20, 5); }
    Word type() const { return bits(w[3], 28, 4); } // 8 1D, 9 2D, 10 3D, 11 cube, 12 1D array, 13 2D array, 14 MSAA, 15 MSAA array
    Word depth() const { return bits(w[4], 0, 13) + 1; }
    Word pitch() const { return bits(w[4], 13, 14) + 1; }
    Word first_slice() const { return bits(w[5], 0, 13); }
    Word last_slice() const { return bits(w[5], 13, 13); }
    bool texture() const { return type() >= 8; }
    bool empty() const { return !w[0] && !bits(w[1], 0, 8); }
};

// Bindings the driver copied for one draw, packed: where each one stands is the program's affair.
struct Table {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    template <class T> bool read(Word at, T& out) const {
        if (at + sizeof(T) > size) return false;
        std::memcpy(&out, data + at, sizeof(T));
        return true;
    }
};
struct Settings { // told by commands of their own
    std::array<std::uint64_t, stage_count> programs{};
    std::uint64_t index_address = 0;
    Word index_type = 0, restart_index = 0xffffffff, primitive = 0, instances = 1;
    bool operator==(const Settings&) const = default;
};
struct State : Settings {
    std::array<Word, 0x400> context{};
    std::array<Word, 0x400> shader{};
};
// Which of the console's stages run. The one before a geometry program exports to it, and the one before a hull program
// stays local; what is left of the three goes to the rasterizer.
struct Stages {
    Word word = 0;
    bool tessellation() const { return bits(word, 2, 1) != 0; }
    bool geometry() const { return bits(word, 5, 1) != 0; }
};
template <class T> using PerStage = std::array<T, stage_compute>; // of a draw
struct Draw {
    bool indexed = false;
    Word count = 0, first = 0, instances = 1, first_instance = 0;
    std::int32_t base_vertex = 0;
    PerStage<const Table*> tables{};
    std::uint64_t arguments = 0; // where the GPU finds the amounts above, when they are not in the commands
    Word most = 1, stride = 0; // of draws with amounts of their own, that far apart
    std::uint64_t number = 0; // where the GPU finds how many those are
};
struct TiledPart { std::uint64_t address = 0; Word x = 0, y = 0, z = 0, pitch = 0, rows = 0, bytes = 0, layout = 0; }; // of a texture, for the copy engine
constexpr bool compares(Word how, Word value, Word wanted) { // as the GPU's waits number it
    switch (how) {
    case 1: return value < wanted; case 2: return value <= wanted; case 3: return value == wanted; case 4: return value != wanted;
    case 5: return value >= wanted; case 6: return value > wanted; default: return true;
    }
}
struct MemoryWrite { std::uint64_t address = 0, value = 0; bool wide = false, clock = false; }; // done when the GPU gets there
struct Frame { std::uint64_t address = 0; Word width = 0, height = 0; MemoryWrite replaced; Word interval = 0; bool srgb_to_709 = false; }; // what the title asks to show; written once it does
} // namespace xboxone::era::graphics::original
