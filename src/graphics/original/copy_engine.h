// SPDX-License-Identifier: BSD-3-Clause
// The console GPU's copy engine: fills and moves memory beside the drawing, in step with it only through the numbers
// both leave in memory.
#pragma once
#include "command_processor.h"

#include <functional>

namespace xboxone::era::graphics::original {
class RenderQueue;
// wait_for returns once its condition holds; the other engines go on meanwhile.
void run_copies(RenderQueue& renderer, Commands commands, const std::function<void(const std::function<bool()>& reached, std::uint64_t address)>& wait_for);
} // namespace xboxone::era::graphics::original
