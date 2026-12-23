// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "../../platform/session_surface_windows.h"

namespace xboxone::era {
bool bind_session_surface(HWND parent);
HWND session_parent();
bool session_title_input();
} // namespace xboxone::era
