// SPDX-License-Identifier: BSD-3-Clause
#include "copy_engine.h"
#include "render_queue.h"

namespace xboxone::era::graphics::original {
namespace {
enum Operation : Word { op_nop = 0, op_copy = 1, op_write = 2, op_fence = 5, op_trap = 6, op_poll = 8, op_fill = 11 };
enum Copy : Word { copy_linear = 0, copy_tiles = 6, copy_unpacked = 9 };
constexpr std::uint64_t unpack_error = 0xC01334; // a register of the engine: how unpacking went, zero for well
std::uint64_t address(const Word* low) { return low[0] | (std::uint64_t{bits(low[1], 0, 16)} << 32); }
TiledPart part(const Word* at) { // address, corner, then the size of the whole and how it is laid out
    TiledPart out;
    out.address = address(at);
    out.x = bits(at[2], 0, 14); out.y = bits(at[2], 16, 14); out.z = bits(at[3], 0, 11);
    out.pitch = (bits(at[3], 16, 11) + 1) * 8;
    out.rows = (bits(at[4], 0, 22) + 1) * 64 / out.pitch;
    out.bytes = 1u << bits(at[5], 0, 3);
    out.layout = at[5];
    return out;
}
} // namespace

void run_copies(RenderQueue& renderer, Commands commands, const std::function<void(const std::function<bool()>&, std::uint64_t)>& wait_for) {
    const Word* at = reinterpret_cast<const Word*>(commands.address);
    const Word* const end = at + commands.words;
    static Word error = 0; // only the engine that unpacks has it
    while (at < end) {
        const Word operation = bits(at[0], 0, 8), kind = bits(at[0], 8, 8);
        const Word left = static_cast<Word>(end - at);
        Word words = 0; // of this packet: the engine's packets do not tell
        switch (operation) {
        case op_nop: words = 1 + bits(at[0], 16, 14); break;
        case op_trap: words = 2; break; // only wakes the kernel
        case op_write: words = left < 4 ? left + 1 : 4 + at[3]; break;
        case op_fence: words = 4; break;
        case op_poll: words = 6; break;
        case op_fill: words = 5; break;
        case op_copy: words = kind == copy_linear || kind == copy_unpacked ? 7 : kind == copy_tiles ? 15 : 0; break;
        default: break;
        }
        if (!words || words > left) { renderer.unsupported("copy engine packet", at[0]); break; }
        switch (operation) {
        case op_write:
            if (kind) { renderer.unsupported("copy engine packet", at[0]); break; }
            for (Word i = 0; i < at[3]; ++i) renderer.write({address(at + 1) + i * 4, at[4 + i]});
            break;
        case op_fence:
            if (address(at + 1) == unpack_error) { error = at[3]; break; }
            renderer.write({address(at + 1), at[3]}); renderer.flush(); break;
        case op_poll: {
            if (!bits(at[0], 31, 1)) { renderer.unsupported("copy engine wait", at[0]); break; }
            const auto* const value = reinterpret_cast<const volatile Word*>(address(at + 1));
            const Word compare = bits(at[0], 28, 3), wanted = at[3], mask = at[4];
            renderer.flush();
            wait_for([=] { return compares(compare, *value & mask, wanted); }, address(at + 1));
            break;
        }
        case op_fill: renderer.fill_range(address(at + 1), at[3], bits(at[4], 0, 22)); break;
        case op_copy:
            if (kind == copy_linear && address(at + 3) == unpack_error) renderer.write({address(at + 5), error});
            else if (kind == copy_linear) renderer.move_range(address(at + 5), address(at + 3), bits(at[1], 0, 22));
            else if (kind == copy_unpacked) {
                if (bits(at[0], 27, 1)) renderer.unsupported("compression by the copy engine", at[1]);
                else {
                    const auto job = std::make_shared<Renderer::Unpacking>();
                    job->to = address(at + 5); job->from = address(at + 3); job->bytes = bits(at[1], 0, 22);
                    renderer.unpack(job);
                    wait_for([&] { return job->done.load(std::memory_order_acquire); }, job->from);
                    if (FAILED(job->hr)) error = 1;
                    renderer.unpacked(job);
                }
            } else renderer.move_tiles(part(at + 7), part(at + 1), bits(at[13], 0, 14) + 8, bits(at[13], 16, 14) + 8, bits(at[14], 0, 11) + 1);
            break;
        default: break;
        }
        at += words;
    }
    renderer.flush();
}
} // namespace xboxone::era::graphics::original
