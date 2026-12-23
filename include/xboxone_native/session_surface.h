// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <cstdint>

namespace xboxone::session {
// Who owns the console's one screen and its input: the system UI or the active title.
enum class SurfaceMode : std::uint32_t { system_ui, title };
} // namespace xboxone::session
