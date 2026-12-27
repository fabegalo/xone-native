// SPDX-License-Identifier: BSD-3-Clause
// Portable regressions for the console state, the session result reported to the system UI
// and the bounded log view.
#include "xboxone_native/console_state.h"
#include "xboxone_native/session_supervisor.h"
#include "../src/platform/diagnostic_console.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <string>

namespace fs = std::filesystem;
using namespace xboxone;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) { ++failures; std::cerr << "FAIL: " << what << '\n'; }
}

struct Scratch {
    fs::path path;
    Scratch() {
        std::random_device device;
        path = fs::canonical(fs::temp_directory_path()) / ("xone-console-state-test-" + std::to_string(device()));
        fs::create_directories(path);
    }
    ~Scratch() { std::error_code ec; fs::remove_all(path, ec); }
};

void test_state_roundtrip() {
    Scratch scratch;
    console::State state;
    state.settings.language = "pt-BR";
    state.settings.ui_volume = 30;
    check(state.settings.original_driver, "the original driver is the default");
    state.settings.original_driver = false;
    state.settings.library_folders = {"C:\\Jogos\\Pacotes\tcom tab", "/home/deck/Títulos"};
    state.profiles.push_back({console::new_profile_id(), "Ana\nLinha", 3, 10, 20});
    console::Title t;
    t.id = std::string(64, 'a');
    t.name = "Jogo \\ ção";
    t.executable = "D:\\x\\y.exe";
    t.readiness = console::Readiness::blocked;
    t.check_detail = "Not mapped: 2 imports unresolved";
    t.pinned = true;
    t.play_count = 4;
    state.titles.push_back(t);
    std::string error;
    check(console::save(scratch.path, state, error), "state saves");
    console::State loaded;
    check(console::load(scratch.path, loaded, error) && error.empty(), "state loads");
    check(loaded.settings.language == "pt-BR" && loaded.settings.ui_volume == 30 && !loaded.settings.original_driver, "settings persist");
    check(loaded.settings.library_folders == state.settings.library_folders, "folders with tabs/Unicode persist");
    check(loaded.profiles.size() == 1 && loaded.profiles[0].name == "Ana\nLinha" && loaded.profiles[0].avatar == 3, "profile persists");
    check(loaded.titles.size() == 1 && loaded.titles[0].name == t.name && loaded.titles[0].pinned &&
          loaded.titles[0].readiness == console::Readiness::blocked && loaded.titles[0].play_count == 4 &&
          loaded.titles[0].check_detail == t.check_detail, "title persists");

    std::ofstream(scratch.path / "console-state.txt", std::ios::binary) << "xone-console-state 1\nsetting\toriginal_driver\t0\n";
    check(console::load(scratch.path, loaded, error) && error.empty() && loaded.settings.original_driver, "the old default is not read as a choice");
    std::ofstream(scratch.path / "console-state.txt", std::ios::trunc) << "xone-console-state 1\nprofile\tnot-hex\tX\t0\t0\t0\n";
    check(console::load(scratch.path, loaded, error) && !error.empty() && loaded.profiles.empty(), "malformed state reported, defaults used");
    bool preserved = false;
    for (const auto& entry : fs::directory_iterator(scratch.path))
        preserved |= entry.path().filename().string().rfind("console-state.txt.corrupt-", 0) == 0;
    check(preserved && !fs::exists(scratch.path / "console-state.txt"), "malformed state preserved, not overwritten");

    const auto& p = state.profiles[0];
    const auto storage = console::title_storage(scratch.path, p, t);
    check(storage == scratch.path / "users" / p.id / "titles" / std::string(16, 'a'), "per-profile title storage layout");
    check(console::prepare_title_storage(storage, p, error), "ERA profile record written");
    std::ifstream record(storage / ".xone-local-profile", std::ios::binary);
    std::vector<unsigned char> bytes{std::istreambuf_iterator<char>(record), {}};
    check(bytes.size() == 32 && std::string(bytes.begin(), bytes.begin() + 8) == "XONEUSR1" && bytes[8] == 1 && bytes[12] == 0,
          "ERA record header matches ProfileRecord");
    char hex[3];
    std::snprintf(hex, sizeof hex, "%02x", bytes.size() == 32 ? bytes[16] : 0);
    check(p.id.substr(0, 2) == hex, "ERA record identity is the profile id");
    const auto name = [&] {
        std::ifstream in(storage / ".xone-local-profile-name", std::ios::binary);
        return std::string{std::istreambuf_iterator<char>(in), {}};
    };
    check(name() == p.name, "profile name written for the title's GameDisplayName");
    auto renamed = p;
    renamed.name = "Jogadora Dois";
    check(console::prepare_title_storage(storage, renamed, error) && name() == "Jogadora Dois", "renamed profile updates the name");
}

void test_interpret() {
    auto r = session::interpret(0, false, "resolved 2, unresolved 0\nrunning title at 0x1 (deadline 2000 ms)\nxone-era: title entry returned\n");
    check(r.normal && r.mapped && r.resolved == 2, "normal title exit");
    r = session::interpret(0, false, "resolved 2, unresolved 0\nmapped: ready for entry (not executed)\n");
    check(!r.normal && r.mapped && r.unresolved == 0 && r.summary == "2 imports resolved, 0 missing", "check ready");
    r = session::interpret(1, false, "resolved 0, unresolved 2\n  missing.dll: 2 missing\nmissing missing.dll!Sleep\nnot mapped\n");
    check(!r.normal && r.unresolved == 2 && r.summary.find("missing.dll!Sleep") != std::string::npos, "unmapped title reports first missing import");
    r = session::interpret(125, false, "xone-era: unimplemented kernelx.dll!Foo ordinal=0 at title+0x10; stopped\n");
    check(r.summary.find("unimplemented kernelx.dll!Foo") != std::string::npos, "missing service stop");
    r = session::interpret(static_cast<int>(0xC0000005u), false, "xone-era: exception 0xC0000005 at title+0x20\n");
    check(r.summary.find("0xC0000005") != std::string::npos && r.summary.find("title+0x20") != std::string::npos, "crash keeps real exception");
    r = session::interpret(124, false, "");
    check(r.summary.find("Time limit") == 0, "deadline");
    r = session::interpret(1, true, "");
    check(r.terminated && !r.normal && r.summary == "Closed by the system UI", "terminated by system UI");
    r = session::interpret(0, true, "xone-era: system UI requested suspend\nxone-era: title suspended\n");
    check(r.terminated && r.summary == "Closed by the system UI after the title suspended", "suspended before quit");
    r = session::interpret(0, false, "mapped: ready for entry\nxone-era: system UI requested suspend\nxone-era: title suspended\n");
    check(r.summary == "Closed by the system UI after the title suspended", "closing the title window reports the same suspend path");
    r = session::interpret(0, true, "xone-era: suspend deadline reached; terminating title\n");
    check(r.summary.find("did not finish suspending") != std::string::npos, "suspend deadline reported");
    r = session::interpret(0, true, "xone-era: title has no Suspending handler; terminating\n");
    check(r.summary.find("no Suspending handler") != std::string::npos, "title without handler reported");
}

void test_log_buffer() {
    diagnostics::LogBuffer log;
    log.append("original GPU ");log.append("bytes\r\npartial");
    check(log.lines.size()==1 && log.lines.front()=="original GPU bytes" && log.fragment=="partial",
          "live console retains incomplete writes until the original line is complete");
    log.append("\n");
    for(std::size_t i=0;i<diagnostics::LogBuffer::line_limit;++i)log.append("line\n");
    check(log.lines.size()==diagnostics::LogBuffer::line_limit && log.omitted==2,"console history reports bounded eviction");
    log.clear();log.append(std::string(diagnostics::LogBuffer::byte_limit+32,'x'));
    check(log.lines.size()<=diagnostics::LogBuffer::line_limit && log.fragment.size()<diagnostics::LogBuffer::fragment_limit,
          "unterminated guest output cannot grow the console without bound");
    log.clear();check(log.lines.empty() && log.fragment.empty() && !log.omitted,"clear view resets only the retained model");
}
} // namespace

int main() {
    test_state_roundtrip();
    test_interpret();
    test_log_buffer();
    if (failures) { std::cerr << failures << " console state check(s) failed\n"; return 1; }
    std::cout << "console state regressions: passed\n";
    return 0;
}
