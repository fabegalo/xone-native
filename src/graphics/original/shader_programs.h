// SPDX-License-Identifier: BSD-3-Clause
// Which of the title's shaders a GPU program is. GPU commands name a program by its address; Direct3D 12 needs the
// original DXBC. The title's own compiler made every program, so what it returned identifies the code in GPU memory.
#pragma once
#include <dxgiformat.h>
#include <array>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace xboxone::era { struct ImportRequest; }
namespace xboxone::era::graphics::original {
enum Stage : unsigned { stage_vertex, stage_pixel, stage_geometry, stage_hull, stage_domain, stage_compute, stage_count };
struct ShaderSource {
    std::uint64_t id = 0; // never reused
    Stage stage{};
    std::vector<std::uint8_t> code;
};
// Where a program finds what is bound to it: byte in the memory of its table, or absent when it reads no such slot.
// The driver packs a table in the order in which the compiler lists what the program reads.
struct Places {
    static constexpr std::uint16_t absent = 0xffff;
    std::array<std::uint16_t, 16> samplers{};
    std::array<std::uint16_t, 20> constants{};
    std::array<std::uint16_t, 128> textures{};
    std::array<std::uint16_t, 64> images{};
    std::array<bool, 128> whole_textures{}; // eight words, not a buffer's four
    std::array<bool, 64> whole_images{};
    std::uint32_t bytes = 0;
    bool known = true; // false: it reads something of a kind not understood
    Places() { samplers.fill(absent); constants.fill(absent); textures.fill(absent); images.fill(absent); }
};
// The driver writes the reads of vertex buffers in front of the compiled program, for one input layout.
struct VertexRead {
    std::uint32_t input = 0;  // the shader's input register
    std::uint32_t table = 0;  // byte in the memory of the program's table where the buffer is described
    std::uint32_t slot = 0;   // number of that buffer among those of the program
    std::uint32_t offset = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    enum Index : std::uint8_t { by_vertex, by_instance, by_first_rate, by_second_rate } index = by_vertex; // rates: GPU state divides the instance number
    std::uint32_t instances = 0; // that share one element; 0: all of them
};
struct Program {
    std::shared_ptr<const ShaderSource> shader; // empty: not a program of the title's compiler
    std::shared_ptr<const std::vector<VertexRead>> reads; // vertex programs only
    std::uint64_t reads_id = 0;
    std::shared_ptr<const Places> places;
    std::shared_ptr<const void> compiled;
    std::uint64_t code_bytes = 0;
};
void record_shaders(void* device); // before the title sees the device
// What the title created since the last call, for those who want to have it ready before a draw asks.
std::vector<std::shared_ptr<const ShaderSource>> new_shaders();
bool compiler_revision(std::string_view sha256); // false: what it returns is not known
void* resolve_compiler_import(const ImportRequest& request); // nullptr for anything but the calls observed here
Program find_program(Stage stage, std::uint64_t address);
// Shaders may differ in nothing but the names of what passes between the stages or the slots they read, and then their
// programs are one and the same: these are all it may be. Grows with recorded_shaders().
struct Alike { std::shared_ptr<const ShaderSource> shader; std::shared_ptr<const Places> places; };
std::vector<Alike> shaders_alike(const Program& program);
std::uint64_t recorded_shaders();
} // namespace xboxone::era::graphics::original
