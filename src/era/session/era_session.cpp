// SPDX-License-Identifier: BSD-3-Clause
#include "era_session.h"

namespace xboxone::era {
namespace {
session::SurfaceChannel channel;
HWND parent_window = nullptr;
}
bool bind_session_surface(HWND parent) {
    if (!channel.connect(GetCurrentProcessId(), parent, false)) return false;
    parent_window = parent;
    return true;
}
HWND session_parent() { return parent_window; }
bool session_title_input() {
    if (!parent_window) return true; // Standalone ERA retains its existing input contract.
    return IsWindow(parent_window) && GetForegroundWindow() == parent_window && channel.mode() == session::SurfaceMode::title;
}
} // namespace xboxone::era
