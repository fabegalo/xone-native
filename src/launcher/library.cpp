// SPDX-License-Identifier: BSD-3-Clause
#include "library.h"
#include "xboxone_native/session_supervisor.h"
#include "xboxone_native/title_catalog.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <thread>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace xboxone::library {
namespace fs = std::filesystem;
namespace {
// The runtime maps each new title without running it, so a missing service shows up here.
void check_title(const fs::path& root, console::Title& title) {
    const auto host = session::create_host();
    session::Result result;
    std::string error;
    std::error_code ec;
    fs::create_directories(root / "logs", ec);
    if (!host->start({session::Mode::check, program_folder() / "xone-era.exe", to_path(title.executable), {}, root / "logs" / "last-check.log"}, error)) {
        title.check_detail = error;
        return;
    }
    for (int i = 0; !host->poll(result); ++i) {
        if (i == 4800) host->terminate(); // 120 s
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    title.readiness = result.mapped ? console::Readiness::ready : console::Readiness::blocked;
    title.resolved = result.resolved;
    title.unresolved = result.unresolved;
    title.check_detail = result.summary;
}

bool store(const fs::path& root, const console::State& state, std::string& error) {
    if (console::save(root, state, error)) return true;
    error = "Console state was not saved: " + error;
    return false;
}
} // namespace

std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}
fs::path to_path(const std::string& text) { return fs::path(std::u8string(text.begin(), text.end())); }

fs::path program_folder() {
#ifdef _WIN32
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    return fs::path(self).parent_path();
#else
    return {};
#endif
}

bool select_profile(const fs::path& root, std::string name, bool& created, std::string& error) {
    name.erase(0, std::min(name.find_first_not_of(' '), name.size()));
    name.erase(name.find_last_not_of(' ') + 1);
    if (name.empty()) { error = "The profile needs a name"; return false; }
    console::State state;
    if (!console::load(root, state, error)) return false;
    const auto now = static_cast<std::int64_t>(std::time(nullptr));
    auto known = std::find_if(state.profiles.begin(), state.profiles.end(), [&](const auto& p) { return p.name == name; });
    created = known == state.profiles.end();
    if (created) {
        console::Profile profile;
        profile.id = console::new_profile_id();
        profile.name = name;
        profile.avatar = static_cast<std::uint32_t>(state.profiles.size() % 12);
        profile.created = now;
        known = state.profiles.insert(state.profiles.end(), profile);
    }
    known->last_signin = now;
    state.settings.last_profile = known->id;
    return store(root, state, error);
}

bool import_titles(const fs::path& root, const fs::path& folder, Import& result, std::string& error) {
    console::State state;
    if (!console::load(root, state, error)) return false;
    const auto found = catalog::scan(folder);
    result.errors = found.errors;
    if (found.titles.empty()) { error = "No usable title packages (AppxManifest.xml) in " + utf8(folder); return false; }
    result.added = catalog::merge(state, found, static_cast<std::int64_t>(std::time(nullptr)));
    const auto source = utf8(fs::absolute(folder));
    auto& folders = state.settings.library_folders;
    if (std::find(folders.begin(), folders.end(), source) == folders.end()) folders.push_back(source);
    for (const auto& scanned : found.titles) {
        auto* title = console::find_title(state, scanned.id);
        if (!title) continue;
        check_title(root, *title);
        result.names.push_back(title->name);
        result.details.push_back(title->check_detail);
    }
    return store(root, state, error);
}

bool check_blocked(const fs::path& root, std::string& error) {
    console::State state;
    if (!console::load(root, state, error)) return false;
    bool changed = false;
    for (auto& title : state.titles) {
        if (title.readiness != console::Readiness::blocked || !catalog::verify(title, error)) continue;
        check_title(root, title);
        changed = true;
    }
    error.clear(); // a title that is gone or different says so when it is opened
    return !changed || store(root, state, error);
}
} // namespace xboxone::library
