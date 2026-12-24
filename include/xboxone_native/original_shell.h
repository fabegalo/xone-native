// SPDX-License-Identifier: BSD-3-Clause
#pragma once
// Original retail dashboard as a system UI backend. tools/systemos_shell.py prepares
// <console root>/systemos from the user's own console image; the dashboard runs in its own
// Windows app container and its title launches come back through the console's own chain
// (XboxUI.Api.dll) to the shared session supervisor.
#include "xboxone_native/console_state.h"
#include "xboxone_native/session_supervisor.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace xboxone::shell {

// Checks every file recorded by the preparation (size and SHA-256).
bool verify_stage(const std::filesystem::path& stage, std::string& source, std::string& error);

struct CatalogEntry { std::string aumid, title; }; // title: console::Title::id
// games.tsv and artwork for provider.cpp, from the library's own package manifests.
// Titles whose package is gone or changed are left out and reported in skipped.
bool write_catalog(const console::State&, const std::filesystem::path& folder, std::vector<CatalogEntry>& entries,
                   std::vector<std::string>& skipped, std::string& error);

// Launch results returned to the dashboard (HRESULT values of the console contract).
inline constexpr std::uint32_t launched = 0;
inline constexpr std::uint32_t not_registered = 0x80270254;   // E_APPLICATION_NOT_REGISTERED
inline constexpr std::uint32_t activation_failed = 0x8027025B; // E_APPLICATION_ACTIVATION_EXEC_FAILURE

// One title at a time, as on the console: launching another suspends and ends the current
// one, launching the current one returns to it. Requests are untrusted guest input.
class TitleSession {
public:
    TitleSession(std::filesystem::path root, std::filesystem::path runtime, console::State& state, const console::Profile& profile,
                 std::vector<CatalogEntry> entries, session::Host& host, std::uintptr_t session_window = 0);
    // Returns the result, or nothing while it is not known yet; tick() then delivers it. A launch
    // succeeds once the runtime has kept the title alive for load_seconds.
    static constexpr double load_seconds = 2.0;
    std::optional<std::uint32_t> request(const std::string& aumid, std::int64_t now, double clock);
    std::optional<std::uint32_t> tick(std::int64_t now, double clock);
    [[nodiscard]] const std::string& running() const { return running_; }
    [[nodiscard]] bool waiting() const { return !pending_.empty() || loading_; }
    // True once after a title ends with no other waiting: the system UI takes the screen back.
    bool take_returned() { return std::exchange(returned_, false); }
    std::string error; // last failure, for the host log

private:
    std::optional<std::uint32_t> start(const std::string& id, std::int64_t now, double clock);
    void persist();
    std::filesystem::path root_, runtime_;
    console::State& state_;
    console::Profile profile_;
    std::vector<CatalogEntry> entries_;
    session::Host& host_;
    std::uintptr_t session_window_; // the console's one screen, where titles are drawn
    std::string running_, pending_;
    bool returned_ = false, loading_ = false;
    double loaded_at_ = 0;
};

// Package pictures of a title: the wide tile and the start-up screen. Empty when absent.
struct Artwork { std::string wide, splash; };
Artwork artwork(const console::Title&);

// Opens the prepared dashboard and serves it until it closes. Failures are shown to the user.
// `title` (console::Title::id) is started as soon as the dashboard is up.
int run_host(const std::string& title = {});
// The open session owns the console state; others must not change it meanwhile.
bool session_open();

} // namespace xboxone::shell
