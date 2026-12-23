// SPDX-License-Identifier: BSD-3-Clause
#include "xboxone_native/inspection.h"
#include "xboxone_native/inventory.h"
#include "xboxone_native/original_shell.h"
#include "xboxone_native/title_catalog.h"
#include "platform/diagnostic_console.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <array>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#endif

namespace {
std::string escape_json(std::string_view s) {
    std::string result;
    result.reserve(s.size() + 8);
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { result += '\\'; result += static_cast<char>(c); }
        else if (c < 0x20) {
            result += "\\u00";
            result += hex[c >> 4];
            result += hex[c & 15];
        } else result += static_cast<char>(c);
    }
    return result;
}

void print_report(const xboxone::inspection::Report& report, bool json) {
    using xboxone::inspection::Kind;
    if (json) {
        std::cout << "{\"kind\":\"" << (report.kind == Kind::xvd ? "xvd" : "pe64")
                  << "\",\"file_size\":" << report.file_size;
        if (report.kind == Kind::xvd) {
            const auto& x = report.xvd;
            std::cout << ",\"format_version\":" << x.format_version
                      << ",\"volume_flags\":" << x.volume_flags
                      << ",\"content_type\":" << x.content_type
                      << ",\"block_size\":" << x.block_size
                      << ",\"declared_drive_size\":" << x.declared_drive_size
                      << ",\"required_system_version\":" << x.required_system_version
                      << ",\"package_version_raw\":" << x.package_version_raw
                      << ",\"created_filetime_raw\":" << x.created_filetime_raw
                      << ",\"signature_verified\":false,\"decrypted\":false";
        } else {
            std::cout << ',';
            xboxone::inspection::write_pe_json_fields(std::cout, report.pe);
        }
        std::cout << "}\n";
        return;
    }
    std::cout << "File size: " << report.file_size << " bytes\n";
    if (report.kind == Kind::xvd) {
        const auto& x = report.xvd;
        std::cout << "XVD header recognized (not authenticated/decrypted)\n"
                  << "Format version: " << x.format_version << "\n"
                  << "Content type: " << x.content_type << "\n"
                  << "Block size: " << x.block_size << "\n"
                  << "Declared drive size: " << x.declared_drive_size << "\n"
                  << "Required system version (raw): " << x.required_system_version << "\n";
        std::cout << "Volume flags (raw): " << x.volume_flags << "\n"
                  << "Package version (raw): " << x.package_version_raw << "\n"
                  << "Created FILETIME (raw): " << x.created_filetime_raw << "\n";
    } else {
        const auto& p = report.pe;
        std::cout << "PE32+ x86-64 image (not identified as an Xbox executable by itself)\n"
                  << "Machine: 0x" << std::hex << p.machine << std::dec << "\n"
                  << "Subsystem: " << p.subsystem << "\n"
                  << "Sections: " << p.sections << "\n"
                  << "Entry point RVA: 0x" << std::hex << p.entry_point_rva << std::dec << "\n";
        for (const auto& library : p.imports) {
            std::cout << "Import: " << library.library << "\n";
            for (const auto& symbol : library.functions) std::cout << "  " << symbol << "\n";
        }
    }
}

void help() {
    std::cout << "xone-native: Xbox One original dashboard and read-only content inspector\n"
              << "Usage: xone-native                    (original dashboard; prepare it with tools/systemos_shell.py)\n"
              << "       xone-native profile <name>     (selects the local profile, creating it when new)\n"
              << "       xone-native import <folder>    (adds extracted title packages, kept in place)\n"
              << "       xone-native library            (lists profiles and titles)\n"
              << "       xone-native inspect <file> [--json]\n"
#ifdef _WIN32
              << "       xone-native logs <session.log>   (live diagnostic console)\n"
#endif
              << "       xone-native inventory <directory> [--json]\n"
              << "           [--max-file-bytes N] [--max-total-bytes N]\n"
              << "       xone-native verify-xvd-metadata <file> (JSON, no mount or decryption)\n"
              << "       xone-native inspect-xvd-header <declared-file-size> [--json]\n"
              << "           (archive adapter: reads exactly 0xE00 binary bytes from stdin)\n"
              << "Inventory: .exe/.dll/.sys/.xvd; SHA-256, imports, local candidates.\n"
              << "Defaults: 256 MiB/file, 1 GiB total, 10000 files, 100000 entries, depth 64.\n"
              << "No symlink traversal, execution, decryption or source copies.\n";
}

void print_strings(const std::vector<std::string>& strings) {
    std::cout << '[';
    bool first = true;
    for (const auto& value : strings) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << '"' << escape_json(value) << '"';
    }
    std::cout << ']';
}

void print_inventory(const xboxone::inventory::Report& report, bool json) {
    if (!json) {
        std::cout << "Inventory: " << report.files.size() << " files, " << report.hashed_bytes
                  << " hashed bytes, complete: " << (report.complete ? "yes" : "no") << '\n';
        for (const auto& file : report.files) {
            std::cout << file.path << "  SHA256 " << file.sha256 << '\n';
            if (!file.error.empty()) std::cout << "  Inspection failed: " << file.error << '\n';
        }
        for (const auto& excluded : report.excluded)
            std::cout << "Excluded: " << excluded.path << " (" << excluded.reason << ")\n";
        for (const auto& dependency : report.dependencies) {
            std::cout << "Dependency: " << dependency.library << " [" << dependency.status << "]\n";
            for (const auto& path : dependency.candidates) std::cout << "  Candidate: " << path << '\n';
        }
        std::cout << "Candidates are unverified; no version, export, ABI or execution compatibility established.\n";
        return;
    }
    std::cout << "{\"schema_version\":1,\"complete\":" << (report.complete ? "true" : "false")
              << ",\"hashed_bytes\":" << report.hashed_bytes << ",\"files\":[";
    bool first = true;
    for (const auto& file : report.files) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << "{\"path\":\"" << escape_json(file.path) << "\",\"sha256\":\"" << file.sha256 << '"';
        if (!file.error.empty()) {
            std::cout << ",\"error\":\"" << escape_json(file.error) << '"';
        } else {
            std::cout << ",\"inspection\":";
            print_report(file.image, true);
        }
        std::cout << '}';
    }
    std::cout << "],\"excluded\":[";
    first = true;
    for (const auto& excluded : report.excluded) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << "{\"path\":\"" << escape_json(excluded.path) << "\",\"reason\":\""
                  << escape_json(excluded.reason) << "\"}";
    }
    std::cout << "],\"dependencies\":[";
    first = true;
    for (const auto& dependency : report.dependencies) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << "{\"library\":\"" << escape_json(dependency.library) << "\",\"status\":\""
                  << dependency.status << "\",\"required_by\":";
        print_strings(dependency.required_by);
        std::cout << ",\"symbols\":";
        print_strings(dependency.symbols);
        std::cout << ",\"candidates\":";
        print_strings(dependency.candidates);
        std::cout << '}';
    }
    std::cout << "]}\n";
}

bool positive_integer(const auto* text, std::uint64_t& value) {
    std::string ascii;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return false;
        ascii += static_cast<char>(*text);
    }
    if (ascii.empty()) return false;
    const auto result = std::from_chars(ascii.data(), ascii.data() + ascii.size(), value);
    return result.ec == std::errc{} && result.ptr == ascii.data() + ascii.size() && value > 0;
}

namespace fs = std::filesystem;
std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

bool open_state(const fs::path& root, xboxone::console::State& state) {
    std::string error;
    const bool open = xboxone::console::load(root, state, error);
    if (!error.empty()) std::cerr << error << '\n';
    return open;
}

bool save_state(const fs::path& root, const xboxone::console::State& state) {
    std::string error;
    if (xboxone::console::save(root, state, error)) return true;
    std::cerr << "Console state was not saved: " << error << '\n';
    return false;
}

int select_profile(std::string name) {
    name.erase(0, std::min(name.find_first_not_of(' '), name.size()));
    name.erase(name.find_last_not_of(' ') + 1);
    if (name.empty()) { std::cerr << "The profile needs a name\n"; return 2; }
    const auto root = xboxone::console::default_root();
    xboxone::console::State state;
    if (!open_state(root, state)) return 1;
    const auto now = static_cast<std::int64_t>(std::time(nullptr));
    auto known = std::find_if(state.profiles.begin(), state.profiles.end(), [&](const auto& p) { return p.name == name; });
    const bool created = known == state.profiles.end();
    if (created) {
        xboxone::console::Profile profile;
        profile.id = xboxone::console::new_profile_id();
        profile.name = name;
        profile.avatar = static_cast<std::uint32_t>(state.profiles.size() % 12);
        profile.created = now;
        known = state.profiles.insert(state.profiles.end(), profile);
    }
    known->last_signin = now;
    state.settings.last_profile = known->id;
    if (!save_state(root, state)) return 1;
    std::cout << (created ? "Created and selected: " : "Selected: ") << name << '\n';
    return 0;
}

// The runtime maps each new title without running it, so a missing service shows up here.
void check_title(const fs::path& root, xboxone::console::Title& title) {
    using namespace xboxone;
    fs::path program;
#ifdef _WIN32
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    program = fs::path(self).parent_path();
#endif
    const auto host = session::create_host();
    session::Result result;
    std::string error;
    std::error_code ec;
    fs::create_directories(root / "logs", ec);
    if (!host->start({session::Mode::check, program / "xone-era.exe", fs::path(std::u8string(title.executable.begin(), title.executable.end())),
                      {}, root / "logs" / "last-check.log"}, error)) {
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

int import_titles(const fs::path& folder) {
    using namespace xboxone;
    const auto root = console::default_root();
    console::State state;
    if (!open_state(root, state)) return 1;
    const auto found = catalog::scan(folder);
    for (const auto& error : found.errors) std::cerr << error << '\n';
    if (found.titles.empty()) { std::cerr << "No usable title packages (AppxManifest.xml) in " << utf8(folder) << '\n'; return 1; }
    const auto added = catalog::merge(state, found, static_cast<std::int64_t>(std::time(nullptr)));
    const auto source = utf8(fs::absolute(folder));
    auto& folders = state.settings.library_folders;
    if (std::find(folders.begin(), folders.end(), source) == folders.end()) folders.push_back(source);
    for (const auto& scanned : found.titles) {
        auto* title = console::find_title(state, scanned.id);
        if (!title) continue;
        check_title(root, *title);
        std::cout << title->name << ": " << title->check_detail << '\n';
    }
    if (!save_state(root, state)) return 1;
    std::cout << added << " added, " << found.titles.size() << " found\n";
    return 0;
}

int list_library() {
    xboxone::console::State state;
    if (!open_state(xboxone::console::default_root(), state)) return 1;
    for (const auto& profile : state.profiles)
        std::cout << "Profile: " << profile.name << (profile.id == state.settings.last_profile ? " (selected)" : "") << '\n';
    for (const auto& title : state.titles)
        std::cout << "Title: " << title.name << ' ' << title.version << "  " << title.executable << '\n';
    return 0;
}

bool argument_is(const auto* text, std::string_view expected) {
    for (const auto c : expected) {
        if (*text == 0 || *text++ != c) return false;
    }
    return *text == 0;
}

int run(int argc, const auto* const* argv) {
#ifdef _WIN32
    if(argc==3 && argument_is(argv[1],"logs"))return xboxone::diagnostics::run_console(std::filesystem::path(argv[2]));
#endif
    if (argc == 1) return xboxone::shell::run_host();
    const bool profile = argc == 3 && argument_is(argv[1], "profile"), import = argc == 3 && argument_is(argv[1], "import");
    if (profile || import) {
        if (xboxone::shell::session_open()) { std::cerr << "Close the dashboard first\n"; return 1; }
        return profile ? select_profile(utf8(argv[2])) : import_titles(argv[2]);
    }
    if (argc == 2 && argument_is(argv[1], "library")) return list_library();
    if (argc == 2 && (argument_is(argv[1], "--help") || argument_is(argv[1], "-h"))) {
        help(); return 0;
    }
    if (argc == 3 && argument_is(argv[1], "verify-xvd-metadata")) {
        xboxone::inspection::XvdMetadata layout;
        std::string error;
        if (!xboxone::inspection::verify_xvd_metadata(argv[2], layout, error)) {
            std::cerr << error << '\n';
            return 2;
        }
        std::cout << "{\"tree_pages\":" << layout.tree_pages
                  << ",\"metadata_pages\":" << layout.metadata_pages
                  << ",\"sector_bytes\":" << layout.sector_bytes
                  << ",\"user_offset\":" << layout.user_offset
                  << ",\"allocation_offset\":" << layout.allocation_offset
                  << ",\"data_offset\":" << layout.data_offset
                  << ",\"signature_verified\":false,\"decrypted\":false}\n";
        return 0;
    }
    if ((argc == 3 || argc == 4) && argument_is(argv[1], "inspect-xvd-header")) {
        std::uint64_t declared_size = 0;
        const bool json = argc == 4;
        if (!positive_integer(argv[2], declared_size) || (json && !argument_is(argv[3], "--json"))) {
            help(); return 2;
        }
#ifdef _WIN32
        if (_setmode(_fileno(stdin), _O_BINARY) == -1) {
            std::cerr << "Cannot set binary stdin mode\n"; return 1;
        }
#endif
        std::array<std::uint8_t, xboxone::inspection::xvd_probe_size> prefix{};
        std::cin.read(reinterpret_cast<char*>(prefix.data()), static_cast<std::streamsize>(prefix.size()));
        xboxone::inspection::Report report;
        std::string error;
        if (std::cin.gcount() != static_cast<std::streamsize>(prefix.size()) ||
            !xboxone::inspection::inspect_xvd_prefix(prefix, declared_size, report, error)) {
            std::cerr << "XVD prefix inspection failed: " << (error.empty() ? "truncated stdin" : error) << '\n';
            return 1;
        }
        print_report(report, json);
        return 0;
    }
    if (argc >= 3 && argument_is(argv[1], "inventory")) {
        bool json = false, file_limit_seen = false, total_limit_seen = false;
        xboxone::inventory::Limits limits;
        for (int i = 3; i < argc; ++i) {
            if (argument_is(argv[i], "--json") && !json) { json = true; continue; }
            const bool file_limit = argument_is(argv[i], "--max-file-bytes");
            const bool total_limit = argument_is(argv[i], "--max-total-bytes");
            if ((!file_limit && !total_limit) || i + 1 >= argc ||
                (file_limit && file_limit_seen) || (total_limit && total_limit_seen)) {
                help(); return 2;
            }
            auto& limit = file_limit ? limits.max_file_bytes : limits.max_total_bytes;
            if (!positive_integer(argv[++i], limit)) { help(); return 2; }
            (file_limit ? file_limit_seen : total_limit_seen) = true;
        }
        xboxone::inventory::Report report;
        std::string error;
        if (!xboxone::inventory::scan(std::filesystem::path(argv[2]), report, error, limits)) {
            std::cerr << "Inventory failed: " << error << '\n'; return 1;
        }
        print_inventory(report, json);
        return report.complete ? 0 : 1;
    }
    if (argc != 3 && argc != 4) { help(); return 2; }
    if (!argument_is(argv[1], "inspect")) { help(); return 2; }
    const bool json = argc == 4;
    if (json && !argument_is(argv[3], "--json")) { help(); return 2; }
    xboxone::inspection::Report report;
    std::string error;
    if (!xboxone::inspection::inspect(std::filesystem::path(argv[2]), report, error)) {
        std::cerr << "Inspection failed: " << error << "\n";
        return 1;
    }
    print_report(report, json);
    return 0;
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return run(argc, argv); }
#else
int main(int argc, char** argv) { return run(argc, argv); }
#endif
