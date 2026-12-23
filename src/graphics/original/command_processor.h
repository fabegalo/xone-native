// SPDX-License-Identifier: BSD-3-Clause
// Reads the commands the title's graphics driver wrote for the console's GPU, in the order the GPU would, on a
// thread of its own.
#pragma once
#include "gpu_state.h"

namespace xboxone::era::graphics::original {
struct Commands { std::uint64_t address = 0; Word words = 0; };
void submit(Commands draw, Commands constant); // returns at once, like the console's kernel
void submit_copies(unsigned engine, Commands commands); // one of the two copy engines
void present(const Frame& frame);              // after everything submitted before it
void wait_idle();                              // tests and shutdown
bool failed();                                 // a command could not be carried out faithfully
// The pixels of a color target, tightly packed; for tests.
bool read_target(std::uint64_t address, std::vector<std::uint8_t>& pixels, Word& row_bytes);
} // namespace xboxone::era::graphics::original
