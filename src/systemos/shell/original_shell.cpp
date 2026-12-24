// SPDX-License-Identifier: BSD-3-Clause
#include "xboxone_native/original_shell.h"
#include "xboxone_native/appmodel.h"
#include "xboxone_native/inventory.h"
#include "xboxone_native/title_catalog.h"
#include "../../content/sha256.h"
#include "../../platform/file_path.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <span>
#include <sstream>
#include <string_view>

namespace xboxone::shell {
namespace fs = std::filesystem;
namespace {
fs::path to_path(const std::string& utf8) { return fs::path(std::u8string(utf8.begin(), utf8.end())); }

std::string field(std::string text) { // one TSV cell
    std::replace_if(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }, ' ');
    return text;
}

// The package folder is the closest ancestor whose manifest is the imported one.
bool find_package(const console::Title& title, fs::path& package, appmodel::Manifest& manifest, std::string& error) {
    package = to_path(title.executable).parent_path();
    for (int depth = 0; depth < 8 && !package.empty(); ++depth) {
        std::error_code ec;
        const auto path = package / "AppxManifest.xml";
        if (fs::is_regular_file(detail::file_path(path), ec)) return appmodel::read_manifest(path, title.manifest_sha256, manifest, error);
        if (package == package.parent_path()) break;
        package = package.parent_path();
    }
    error = "package manifest not found";
    return false;
}

// Stable local identifier; the store ContentId is not part of an extracted package.
std::string local_guid(const std::string& name) {
    detail::Sha256 hash;
    const auto text = "xone-native:local-content:" + name;
    hash.update({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
    auto hex = hash.finish().substr(0, 32);
    hex[12] = '8'; // RFC 9562 version 8 (custom), variant 1
    hex[16] = '8';
    return hex.substr(0, 8) + '-' + hex.substr(8, 4) + '-' + hex.substr(12, 4) + '-' + hex.substr(16, 4) + '-' + hex.substr(20);
}
} // namespace

Artwork artwork(const console::Title& title) {
    fs::path package;
    appmodel::Manifest manifest;
    std::string error;
    if (!find_package(title, package, manifest, error)) return {};
    return {catalog::resolve_image(package, manifest.wide_logo), catalog::resolve_image(package, manifest.splash_screen)};
}

bool verify_stage(const fs::path& stage, std::string& source, std::string& error) {
    std::ifstream in(detail::file_path(stage / "stage.tsv"), std::ios::binary);
    std::string line;
    if (!in || !std::getline(in, line)) { error = "the original dashboard is not prepared; run tools/systemos_shell.py"; return false; }
    if (line != "xone-native-systemos-stage\t9") { error = "the preparation is from another version; run tools/systemos_shell.py again"; return false; }
    source.clear();
    std::size_t files = 0;
    while (std::getline(in, line)) {
        std::vector<std::string> f;
        std::istringstream cells(line);
        for (std::string cell; std::getline(cells, cell, '\t');) f.push_back(cell);
        if (f.size() == 2 && f[0] == "source") { source = f[1]; continue; }
        fs::path relative;
        std::uint64_t size = 0;
        if (f.size() != 4 || f[0] != "file" || !appmodel::package_relative_path(f[3], relative) ||
            std::from_chars(f[2].data(), f[2].data() + f[2].size(), size).ec != std::errc{}) {
            error = "malformed preparation record";
            return false;
        }
        std::string hash, detail;
        if (!inventory::fingerprint(stage / relative, hash, detail, size) || hash != f[1]) {
            error = "prepared file changed: " + f[3] + (detail.empty() ? "" : " (" + detail + ")");
            return false;
        }
        ++files;
    }
    if (source.empty() || !files) { error = "incomplete preparation record"; return false; }
    return true;
}

bool write_catalog(const console::State& state, const fs::path& folder, std::vector<CatalogEntry>& entries,
                   std::vector<std::string>& skipped, std::string& error) {
    entries.clear();
    std::ostringstream rows;
    bool disk = false;
    for (const auto& title : state.titles) {
        fs::path package;
        appmodel::Manifest m;
        std::string reason;
        if (!find_package(title, package, m, reason)) { skipped.push_back(title.name + ": " + reason); continue; }
        const auto app = std::find_if(m.applications.begin(), m.applications.end(), [&](const auto& a) { return a.id == title.application_id; });
        if (app == m.applications.end()) { skipped.push_back(title.name + ": application is not in its manifest"); continue; }
        std::error_code ec;
        if (!disk) {
            const auto space = fs::space(detail::file_path(package), ec);
            if (!ec) rows << "#disk\t" << (state.settings.language == "pt-BR" ? "Interno" : "Internal") << '\t' << space.capacity << '\t' << space.available << '\n';
            disk = !ec;
        }
        const auto image = [&](const std::string& path, const char* role) -> std::string {
            if (path.empty()) return {};
            const auto from = to_path(path);
            const auto name = title.id.substr(0, 16) + '_' + role + from.extension().string();
            std::error_code failed;
            fs::copy_file(detail::file_path(from), detail::file_path(folder / name), fs::copy_options::overwrite_existing, failed);
            return failed ? std::string{} : name;
        };
        std::uint64_t size = 0;
        for (fs::directory_iterator it(detail::file_path(package), ec), end; !ec && it != end; it.increment(ec))
            if (std::error_code other; it->is_regular_file(other)) size += it->file_size(other);
        std::uint32_t color = 0xFF107C10; // console green when the package declares none
        const auto& declared = title.background_color;
        if (declared.size() == 7 && declared[0] == '#') color = 0xFF000000u | static_cast<std::uint32_t>(std::strtoul(declared.c_str() + 1, nullptr, 16));
        rows << field(app->aumid) << '\t' << field(m.family_name) << '\t' << field(m.full_name) << '\t' << field(title.name) << '\t'
             << field(title.publisher) << '\t' << field(title.name) << '\t' << image(title.logo, "logo") << '\t'
             << image(catalog::resolve_image(package, m.wide_logo), "wide") << '\t' << image(catalog::resolve_image(package, m.small_logo), "small") << '\t'
             << image(catalog::resolve_image(package, m.splash_screen), "splash") << '\t' << color << '\t'
             << std::strtoul(m.title_id.c_str(), nullptr, 16) << '\t' << local_guid(m.family_name) << '\t'
             << (m.service_config_id.empty() ? "00000000-0000-0000-0000-000000000000" : field(m.service_config_id)) << "\t1\t" << size << '\t'
             << m.version << '\t' << title.last_played << "\t1\n";
        entries.push_back({app->aumid, title.id});
    }
    std::ofstream out(detail::file_path(folder / "games.tsv"), std::ios::binary | std::ios::trunc);
    out << rows.str();
    out.close();
    if (!out) error = "cannot write the games catalog";
    return static_cast<bool>(out);
}

TitleSession::TitleSession(fs::path root, fs::path runtime, console::State& state, const console::Profile& profile,
                           std::vector<CatalogEntry> entries, session::Host& host, std::uintptr_t session_window)
    : root_(std::move(root)), runtime_(std::move(runtime)), state_(state), profile_(profile), entries_(std::move(entries)), host_(host), session_window_(session_window) {}

void TitleSession::persist() {
    std::string failure;
    if (!console::save(root_, state_, failure)) error = "console state was not saved: " + failure;
}

std::optional<std::uint32_t> TitleSession::start(const std::string& id, std::int64_t now, double clock) {
    auto* title = console::find_title(state_, id);
    if (!title) return not_registered;
    std::string failure;
    if (!catalog::verify(*title, failure) ||
        !session::start_title(host_, {root_, runtime_, state_.settings.time_limit_minutes, session_window_, now}, profile_, *title, failure)) {
        title->last_result = failure;
        error = title->name + ": " + failure;
        persist();
        returned_ = true;
        return activation_failed;
    }
    running_ = id;
    returned_ = false;
    loading_ = true;
    loaded_at_ = clock + load_seconds;
    persist();
    return std::nullopt;
}

std::optional<std::uint32_t> TitleSession::request(const std::string& aumid, std::int64_t now, double clock) {
    if (waiting()) return activation_failed; // the dashboard waits for one launch at a time
    const auto entry = std::find_if(entries_.begin(), entries_.end(), [&](const auto& e) { return e.aumid == aumid; });
    if (entry == entries_.end()) return not_registered;
    if (running_.empty()) return start(entry->title, now, clock);
    if (entry->title == running_) {
        host_.focus_title();
        return launched;
    }
    pending_ = entry->title;
    host_.terminate();
    return std::nullopt;
}

std::optional<std::uint32_t> TitleSession::tick(std::int64_t now, double clock) {
    session::Result result;
    if (running_.empty()) return std::nullopt;
    if (!host_.poll(result)) {
        if (!loading_ || clock < loaded_at_) return std::nullopt;
        loading_ = false;
        return launched;
    }
    auto* title = console::find_title(state_, running_);
    if (title) title->last_result = session::result_text(result);
    const bool loading = std::exchange(loading_, false);
    running_.clear();
    returned_ = true;
    persist();
    if (!pending_.empty()) return start(std::exchange(pending_, {}), now, clock);
    if (!loading) return std::nullopt;
    if (result.normal) return launched;
    if (title) error = title->name + ": " + title->last_result;
    return activation_failed;
}

#ifndef _WIN32
bool session_open() { return false; }

int run_host(const std::string&) {
    std::fputs("xone-native: the original dashboard needs Windows\n", stderr);
    return 1;
}
#endif
} // namespace xboxone::shell
