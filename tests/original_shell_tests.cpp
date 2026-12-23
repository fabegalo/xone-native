// SPDX-License-Identifier: BSD-3-Clause
// Original dashboard backend without firmware: preparation record, games catalog and the
// launch contract over a recording session host. Real guests are never started here.
#include "xboxone_native/original_shell.h"
#include "../src/content/sha256.h"
#ifdef _M_X64
#include "../src/systemos/shell/compositor_internal.h"
#endif
#ifdef _WIN32
#include "../src/systemos/shell/console_state.h"
#include "../src/systemos/shell/provider_state.h"
void log(const char*, ...) {} // provider.log
#endif

#include <algorithm>
#include <atomic>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <thread>
#include <vector>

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
        path = fs::canonical(fs::temp_directory_path()) / ("xone-shell-test-" + std::to_string(device()));
        fs::create_directories(path);
    }
    ~Scratch() { std::error_code ec; fs::remove_all(path, ec); }
};

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}
void write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
std::string sha256(const std::string& text) {
    detail::Sha256 hash;
    hash.update({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
    return hash.finish();
}

struct FakeHost : session::Host {
    std::vector<session::Request> requests;
    bool running = false, fail = false;
    int terminated = 0, focused = 0;
    std::optional<session::Result> finish;
    bool start(const session::Request& r, std::string& error) override {
        if (fail) { error = "cannot start ERA runtime: Win32 2"; return false; }
        requests.push_back(r);
        return running = true;
    }
    [[nodiscard]] bool active() const override { return running; }
    bool poll(session::Result& result) override {
        if (!running || !finish) return false;
        result = *finish;
        finish.reset();
        running = false;
        return true;
    }
    void terminate() override { ++terminated; }
    bool focus_title() override { ++focused; return running; }
};

void test_stage() {
    Scratch scratch;
    std::string source, error;
    check(!shell::verify_stage(scratch.path / "systemos", source, error) && !error.empty(),
          "an unprepared root reports why the original dashboard cannot open");
    const auto stage = scratch.path / "systemos";
    write(stage / "dashboard" / "a.bin", "payload");
    const auto record = [&](const std::string& file) { write(stage / "stage.tsv", "xone-native-systemos-stage\t9\nsource\tDash_1\n" + file); };
    record("file\t" + sha256("payload") + "\t7\tdashboard/a.bin\n");
    check(shell::verify_stage(stage, source, error) && source == "Dash_1", "an intact stage is accepted with its source");
    write(stage / "dashboard" / "a.bin", "Payload");
    check(!shell::verify_stage(stage, source, error) && error.find("a.bin") != std::string::npos, "a changed file is named and refused");
    record("file\t" + sha256("payload") + "\t7\t../a.bin\n");
    check(!shell::verify_stage(stage, source, error), "a record cannot leave the stage");
    record("");
    check(!shell::verify_stage(stage, source, error), "an empty record is not a prepared dashboard");
}

console::Title add_title(const fs::path& root, const std::string& name, const std::string& manifest) {
    write(root / name / "AppxManifest.xml", manifest);
    write(root / name / "owned.exe", "content of " + name);
    write(root / name / "square150.png", "image");
    console::Title t;
    t.id = sha256("content of " + name);
    t.name = name + "\twith tab";
    t.application_id = "OwnedLifecycle";
    const auto path = (root / name / "owned.exe").u8string();
    t.executable.assign(path.begin(), path.end());
    t.executable_size = fs::file_size(root / name / "owned.exe");
    t.executable_mtime = fs::last_write_time(root / name / "owned.exe").time_since_epoch().count();
    t.manifest_sha256 = sha256(manifest);
    const auto logo = (root / name / "square150.png").u8string();
    t.logo.assign(logo.begin(), logo.end());
    return t;
}

void test_launches() {
    Scratch scratch;
    console::State state;
    console::Profile profile;
    profile.id = std::string(32, 'a');
    profile.name = "Player";
    state.profiles.push_back(profile);
    state.titles = {add_title(scratch.path, "one", "x"), add_title(scratch.path, "two", "y")};
    FakeHost host;
    shell::TitleSession session(scratch.path / "root", "xone-era", state, profile, {{"One!App", state.titles[0].id}, {"Two!App", state.titles[1].id}}, host);

    check(session.request("Other!App", 1, 0) == shell::not_registered && host.requests.empty(), "only library titles can be launched");
    check(!session.request("One!App", 5, 0) && session.running() == state.titles[0].id, "a library title starts");
    check(host.requests.size() == 1 && host.requests[0].session_window == 0 &&
              host.requests[0].storage == console::title_storage(scratch.path / "root", profile, state.titles[0]) &&
              fs::is_directory(host.requests[0].storage),
          "the title uses the profile's own storage root");
    check(state.titles[0].last_played == 5 && state.titles[0].play_count == 1, "the launch is recorded in the library");
    check(!session.tick(5, 1) && session.request("Two!App", 5, 1) == shell::activation_failed, "one launch is answered at a time");
    check(session.tick(6, 2) == shell::launched && !session.tick(6, 3), "a title that keeps running is reported launched once");
    check(session.request("One!App", 6, 4) == shell::launched && host.focused == 1 && host.requests.size() == 1, "launching the running title returns to it");

    check(!session.request("Two!App", 7, 5) && host.terminated == 1 && session.waiting(), "another title waits for the current one to close");
    check(!session.tick(8, 9), "no result before the current title ends");
    host.finish = session::interpret(1, true, "");
    check(!session.tick(9, 10) && session.running() == state.titles[1].id && host.requests.size() == 2 && session.tick(9, 12) == shell::launched,
          "the waiting title starts after it");
    check(!session.take_returned() && !state.titles[0].last_result.empty(), "switching titles keeps the screen with the new one");

    host.finish = session::interpret(0, false, "title entry returned\n");
    check(!session.tick(10, 20) && session.running().empty() && session.take_returned() && !session.take_returned(), "an ended title returns to the dashboard once");

    check(!session.request("One!App", 11, 30), "the title starts again");
    host.finish = session::interpret(1, false, "xone-era: not mapped\n");
    check(session.tick(11, 31) == shell::activation_failed && !session.error.empty() && session.take_returned(), "a title refused by the runtime is not reported as launched");

    host.fail = true;
    session.error.clear();
    check(session.request("One!App", 12, 40) == shell::activation_failed && !session.error.empty() && state.titles[0].play_count == 2,
          "a failed start is reported to the dashboard and not counted");
    host.fail = false;
    write(scratch.path / "two" / "owned.exe", "different content");
    check(session.request("Two!App", 13, 41) == shell::activation_failed && host.requests.size() == 3, "changed content is not started");

    console::State saved;
    std::string error;
    check(console::load(scratch.path / "root", saved, error) && saved.titles.size() == 2 && saved.titles[0].play_count == 2, "results persist in the shared console state");
}

void test_catalog(const char* fixture) {
#ifdef _WIN32
    Scratch scratch;
    const auto manifest = read(fixture);
    console::State state;
    state.titles = {add_title(scratch.path, "one", manifest), add_title(scratch.path, "two", manifest)};
    write(scratch.path / "two" / "AppxManifest.xml", manifest + " ");
    const auto folder = scratch.path / "catalog";
    fs::create_directories(folder);
    std::vector<shell::CatalogEntry> entries;
    std::vector<std::string> skipped;
    std::string error;
    check(shell::write_catalog(state, folder, entries, skipped, error), "the games catalog is written");
    check(entries.size() == 1 && entries[0].title == state.titles[0].id && entries[0].aumid.ends_with("!OwnedLifecycle"), "entries carry the application identity");
    check(skipped.size() == 1, "a package with another manifest is left out and reported");
    const auto text = read(folder / "games.tsv");
    const auto row = text.substr(text.find('\n') + 1);
    check(text.starts_with("#disk\t") && std::count(row.begin(), row.end(), '\t') == 18 && row.find("one with tab") != std::string::npos,
          "one row of 19 cells per game, with separators removed from names");
    check(fs::exists(folder / (state.titles[0].id.substr(0, 16) + "_logo.png")), "package artwork is copied next to the catalog");
#else
    (void)fixture;
#endif
}

#ifdef _M_X64
// The compositor itself needs console files; these are the pieces of its host that do not.
void* original_code = nullptr;
int replaced_code() { return reinterpret_cast<int (*)()>(original_code)() + 1; }
void test_compositor_host() {
    namespace compositor = shell::compositor;
    constexpr unsigned char code[] = {0xb8, 41, 0, 0, 0, 0x0f, 0x1f, 0x80, 0, 0, 0, 0, 0x66, 0x90, 0xc3}; // mov eax, 41; nops; ret
    auto* const function = static_cast<unsigned char*>(VirtualAlloc(nullptr, sizeof code, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    std::copy(std::begin(code), std::end(code), function);
    DWORD protection = 0;
    VirtualProtect(function, sizeof code, PAGE_EXECUTE_READ, &protection);
    original_code = compositor::detour(function, 14, compositor::address(replaced_code));
    check(reinterpret_cast<int (*)()>(function)() == 42, "a replaced console function still reaches the original");
    check(VirtualProtect(function, 1, PAGE_EXECUTE_READ, &protection) && protection == PAGE_EXECUTE_READ, "replaced code does not stay writable");

    const auto here = fs::current_path();
    Scratch scratch;
    std::string error;
    check(!compositor::start(scratch.path / "missing", scratch.path / "log", nullptr, {}, error) && !error.empty(), "a missing compositor folder is reported, not skipped");
    fs::current_path(here);
    check(!compositor::dashboard() && !compositor::dashboard_shown() && !compositor::process(0), "no dashboard is reported before one opens");
}
#endif
#ifdef _WIN32
void test_console_settings() { // the console's library keeps its settings in its own file, never in the user's registry
    Scratch scratch;
    const auto call = [](const char* name) {
        for (const auto& c : provider_state::registry_calls) if (!strcmp(c.name, name)) return c.function;
        return static_cast<void*>(nullptr);
    };
    const auto set = reinterpret_cast<decltype(&RegSetKeyValueW)>(call("RegSetKeyValueW"));
    const auto get = reinterpret_cast<decltype(&RegGetValueW)>(call("RegGetValueW"));
    const auto create = reinterpret_cast<decltype(&RegCreateKeyExW)>(call("RegCreateKeyExW"));
    constexpr wchar_t console_key[] = L"Software\\Microsoft\\Durango\\Settings\\Test", user_key[] = L"Software\\xone-native-test";
    DWORD value = 7, read_back = 0, size = sizeof read_back;
    check(set(HKEY_LOCAL_MACHINE, console_key, L"Value", REG_DWORD, &value, sizeof value) == ERROR_ACCESS_DENIED, "without its file a setting is refused");
    provider_state::open_registry((scratch.path / "settings.hiv").wstring());
    check(!set(HKEY_LOCAL_MACHINE, console_key, L"Value", REG_DWORD, &value, sizeof value), "a console setting is kept");
    check(!get(HKEY_LOCAL_MACHINE, console_key, L"Value", RRF_RT_REG_DWORD, nullptr, &read_back, &size) && read_back == 7, "a console setting is read back");
    check(RegGetValueW(HKEY_LOCAL_MACHINE, console_key, L"Value", RRF_RT_REG_DWORD, nullptr, &read_back, &size) == ERROR_FILE_NOT_FOUND, "the user's registry does not have it");
    // Another program of the session opens the same settings, and a key's two names on a console are one.
    HKEY other = nullptr;
    size = sizeof read_back;
    read_back = 0;
    check(!RegLoadAppKeyW((scratch.path / "settings.hiv").c_str(), &other, KEY_ALL_ACCESS, 0, 0) &&
          !RegGetValueW(other, (std::wstring(L"XBOX\\") + console_key).c_str(), L"Value", RRF_RT_REG_DWORD, nullptr, &read_back, &size) && read_back == 7, "the setting is shared");
    RegCloseKey(other);
    check(!get(HKEY_LOCAL_MACHINE, (std::wstring(L"XBOX\\") + console_key).c_str(), L"Value", RRF_RT_REG_DWORD, nullptr, &read_back, &size), "both names of a setting reach it");
    BYTE flag = 9;
    DWORD one = sizeof flag;
    check(!get(HKEY_LOCAL_MACHINE, L"System\\XConfig\\Missing", L"Version1", RRF_RT_REG_BINARY, nullptr, &flag, &one) && !flag && one == 1, "a configuration value nobody set is zero");
    wchar_t words[8];
    one = sizeof words;
    check(get(HKEY_LOCAL_MACHINE, L"System\\XConfig\\Missing", L"Version1", RRF_RT_REG_SZ, nullptr, words, &one) == ERROR_FILE_NOT_FOUND, "a missing text is not made up");
    HKEY key = nullptr;
    for (const HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE})
        check(create(root, user_key, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr) == ERROR_ACCESS_DENIED && !key, "a key of the user's registry is never created");
    size = sizeof read_back;
    check(!get(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentMajorVersionNumber", RRF_RT_REG_DWORD, nullptr, &read_back, &size), "Windows' own values can be read");
}
void test_console_states() { // the compositor may hand over the console's own states and never one of the user's Windows
    check(console_state::console_only(0x19890c35a3bea875) && console_state::console_only(0x18950c35a3bc0875), "the console's own states are recognized");
    check(!console_state::console_only(0x0d83063ea3bc7075) && !console_state::console_only(0x048b0639a3bc0875) && !console_state::console_only(0),
          "a state of Windows is never taken for a console's");
    check(console_state::file(0x19890c35a3bea875) == L"19890c35a3bea875.state", "each state has its own file");
    check(console_state::registry_key(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\DurangoOther").empty() && console_state::registry_key(HKEY_CURRENT_USER, L"XBOX\\A").empty(),
          "only the console's own keys are shared");
    Scratch scratch;
    const auto folder = scratch.path.wstring();
    check(!console_state::write(folder, 0x0d83063ea3bc7075, "x", 1), "a state of Windows is not written");
    // Several programs may change the same state at once: no change is lost or half written.
    constexpr std::uint64_t name = 0x19890c35a3bea875;
    std::vector<std::thread> writers;
    std::atomic<int> failed{0};
    for (int i = 0; i < 4; ++i) writers.emplace_back([&] {
        for (int n = 0; n < 25; ++n) {
            const std::vector<unsigned char> data(100 + n, static_cast<unsigned char>(n));
            if (!console_state::write(folder, name, data.data(), static_cast<DWORD>(data.size()))) ++failed;
            const auto state = console_state::read(folder + L"\\" + console_state::file(name));
            if (state.data.empty() || state.data.size() != 100u + state.data.front() || state.data.front() != state.data.back()) ++failed;
        }
    });
    for (auto& writer : writers) writer.join();
    check(!failed && console_state::read(folder + L"\\" + console_state::file(name)).change == 100, "states written at the same time are all kept");
}
#endif
} // namespace

int main(int argc, char** argv) {
    test_stage();
#ifdef _M_X64
    test_compositor_host();
#endif
    test_launches();
#ifdef _WIN32
    test_console_states();
    test_console_settings();
#endif
    if (argc == 2) test_catalog(argv[1]);
    if (!failures) std::cout << "original shell regressions passed\n";
    return failures ? 1 : 0;
}
