// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "xboxone_native/session_surface.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <optional>
#include <string>

namespace xboxone::session {
// Tells the supervised ERA process whether it owns the screen. The supervisor creates it
// before the title's first instruction.
class SurfaceChannel {
    struct Shared {
        std::uint32_t version;
        volatile LONG mode;
        std::uint64_t parent;
    };
    static constexpr std::uint32_t version = 2;
    HANDLE mapping_ = nullptr;
    Shared* shared_ = nullptr;
public:
    SurfaceChannel() = default;
    SurfaceChannel(const SurfaceChannel&) = delete;
    SurfaceChannel& operator=(const SurfaceChannel&) = delete;
    ~SurfaceChannel() { reset(); }
    void reset() {
        if (shared_) UnmapViewOfFile(shared_);
        if (mapping_) CloseHandle(mapping_);
        shared_ = nullptr; mapping_ = nullptr;
    }
    bool connect(DWORD pid, HWND parent, bool producer) {
        reset();
        if (!IsWindow(parent)) return false;
        const auto name = L"Local\\xone-session-surface-" + std::to_wstring(pid);
        if (producer) {
            mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name.c_str());
            if (GetLastError() == ERROR_ALREADY_EXISTS) { reset(); return false; }
        } else mapping_ = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
        if (!mapping_) return false;
        shared_ = static_cast<Shared*>(MapViewOfFile(mapping_, producer ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, sizeof(Shared)));
        if (!shared_) { reset(); return false; }
        if (producer) {
            shared_->version = version;
            shared_->parent = reinterpret_cast<std::uintptr_t>(parent);
            select(SurfaceMode::title);
        } else if (shared_->version != version || shared_->parent != reinterpret_cast<std::uintptr_t>(parent)) {
            reset(); return false;
        }
        return true;
    }
    bool select(SurfaceMode mode) {
        if (!shared_) return false;
        InterlockedExchange(&shared_->mode, static_cast<LONG>(mode));
        return true;
    }
    [[nodiscard]] std::optional<SurfaceMode> mode() const {
        if (!shared_) return std::nullopt;
        return static_cast<SurfaceMode>(shared_->mode);
    }
};
} // namespace xboxone::session
