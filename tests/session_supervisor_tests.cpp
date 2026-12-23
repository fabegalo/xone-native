// SPDX-License-Identifier: BSD-3-Clause
// Windows x64: the session supervisor over the real ERA launcher, and the catalog that
// identifies titles from their own package.
#include "xboxone_native/session_supervisor.h"
#include "xboxone_native/title_catalog.h"
#include "../src/content/sha256.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cwchar>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

namespace fs = std::filesystem;
using namespace xboxone;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) { ++failures; std::cerr << "FAIL: " << what << '\n'; }
}

bool wait(session::Host& host, session::Result& result) {
    for (int i = 0; i < 400; ++i) {
        if (host.poll(result)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    host.terminate();
    return false;
}

// Stand-in for xone-era's suspend watch, used to test the supervisor's side of the
// contract: the event named after this process, then the line xone-era prints.
int fake_runtime(const std::wstring& title) {
    const auto name = L"Local\\xone-era-suspend-" + std::to_wstring(GetCurrentProcessId());
    HANDLE event = OpenEventW(SYNCHRONIZE, FALSE, name.c_str());
    if (!event) { std::puts("fake-era: no suspend event"); return 3; }
    if (title.find(L"hang") != std::wstring::npos) Sleep(INFINITE);
    if (WaitForSingleObject(event, 20000) != WAIT_OBJECT_0) return 4;
    std::puts("xone-era: system UI requested suspend\nxone-era: title suspended");
    return 0;
}

long long elapsed_ms(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

std::vector<char> read(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && std::wstring(argv[1]) == L"run") return fake_runtime(argv[2]);
    if (argc != 5) { std::cerr << "usage: session_supervisor_tests <xone-era> <era_component> <AppxManifest.xml> <era_suspend_component>\n"; return 2; }
    const fs::path runtime = argv[1], component = argv[2], manifest = argv[3];
    std::random_device device;
    const auto scratch = fs::canonical(fs::temp_directory_path()) / ("xone-session-supervisor-" + std::to_string(device()));
    fs::create_directories(scratch / "library" / "Owned Package");
    struct Cleanup { fs::path p; ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); } } cleanup{scratch};

    // Supervisor over the real launcher.
    auto host = session::create_host();
    std::string error;
    session::Request run{session::Mode::run, runtime, component, scratch / "storage", scratch / "logs" / "run.log", 0};
    session::Result result;
    check(host->start(run, error), "supervisor starts xone-era run");
    check(wait(*host, result) && result.normal && result.exit_code == 0 && result.mapped, "fixture title runs and returns");

    // A deadline must not disable the system UI's suspend channel in the real launcher.
    for (const auto deadline : {0u, 60000u}) {
        auto suspend = run;
        suspend.title = argv[4];
        suspend.time_limit_ms = deadline;
        suspend.suspend_grace_ms = 1000;
        check(host->start(suspend, error), "start waiting fixture through ERA");
        bool entered = false;
        for (int i = 0; i < 400 && !entered; ++i) {
            const auto output = read(suspend.log);
            entered = std::string(output.begin(), output.end()).find("running title") != std::string::npos;
            if (!entered) Sleep(10);
        }
        check(entered, "waiting fixture reached entry");
        host->terminate();
        check(wait(*host, result) && result.terminated &&
              result.summary.find("no Suspending handler") != std::string::npos,
              "ERA receives the suspend request with and without a deadline");
    }
    session::Request probe{session::Mode::check, runtime, component, {}, scratch / "logs" / "check.log", 0};
    check(host->start(probe, error) && wait(*host, result) && result.mapped && result.resolved == 2 && result.unresolved == 0,
          "check reports a ready fixture");
    auto bytes = read(component);
    const std::string needle("kernelx.dll\0", 12), replacement("missing.dll\0", 12);
    const auto at = std::search(bytes.begin(), bytes.end(), needle.begin(), needle.end());
    check(at != bytes.end(), "fixture imports kernelx.dll");
    if (at != bytes.end()) std::copy(replacement.begin(), replacement.end(), at);
    std::ofstream(scratch / "missing.exe", std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    probe.title = scratch / "missing.exe";
    check(host->start(probe, error) && wait(*host, result) && result.exit_code == 1 && result.unresolved == 2 &&
          result.summary.find("missing.dll") != std::string::npos, "unresolved imports reported with their real names");
    probe.mode = session::Mode::run;
    probe.storage = scratch / "storage";
    check(host->start(probe, error) && wait(*host, result) && !result.normal && result.exit_code == 1,
          "a title that cannot map is never reported as running");

    // Ending a title: the title is asked to suspend before the supervisor ends it.
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    session::Request quit{session::Mode::run, self, scratch / "suspend.exe", scratch / "storage", scratch / "logs" / "quit.log", 0};
    check(host->start(quit, error), "supervisor starts a run session");
    auto since = std::chrono::steady_clock::now();
    host->terminate();
    check(wait(*host, result) && result.terminated && result.summary == "Closed by the system UI after the title suspended" &&
          elapsed_ms(since) < 5000, "quit lets the title suspend, then reports it");
    quit.title = scratch / "hang.exe";
    quit.suspend_grace_ms = 300;
    check(host->start(quit, error), "supervisor starts a title that ignores suspension");
    since = std::chrono::steady_clock::now();
    host->terminate();
    check(wait(*host, result) && result.terminated && result.summary == "Closed by the system UI" && elapsed_ms(since) >= 300,
          "a title that never suspends is ended after the grace period");
    quit.suspend_grace_ms = 20000;
    check(host->start(quit, error), "supervisor starts a title for forced quit");
    since = std::chrono::steady_clock::now();
    host->terminate();
    host->terminate();
    check(wait(*host, result) && result.terminated && elapsed_ms(since) < 5000, "a second quit ends the title at once");

    // Catalog identification from the package's own metadata.
    const auto package = scratch / "library" / "Owned Package";
    fs::copy_file(manifest, package / "AppxManifest.xml");
    fs::copy_file(component, package / "owned.exe");
    const auto scan = catalog::scan(scratch / "library");
    check(scan.titles.size() == 1 && scan.errors.empty(), "package identified");
    if (!scan.titles.empty()) {
        const auto& t = scan.titles[0];
        detail::Sha256 sha;
        const auto exe = read(package / "owned.exe");
        sha.update(std::span(reinterpret_cast<const std::uint8_t*>(exe.data()), exe.size()));
        check(t.name == "Owned activation test" && t.publisher == "XboxOneNative owned test" && t.version == "1.0.0.0" &&
              t.package_name == "XboxOneNative.OwnedLifecycleTest" && t.application_id == "OwnedLifecycle" && t.id == sha.finish(),
              "title metadata comes from the manifest and executable hash");
        check(catalog::verify(t, error), "unchanged title verifies");
    }
    console::State state;
    catalog::merge(state, scan, 1);
    check(catalog::merge(state, scan, 2) == 0 && state.titles.size() == 1, "rescan does not duplicate titles");

    if (failures) { std::cerr << failures << " session supervisor check(s) failed\n"; return 1; }
    std::cout << "session supervisor lifecycle: passed\n";
    return 0;
}
