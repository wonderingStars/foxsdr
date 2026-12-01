// test_quit_record_windows.cpp - BOTH WINDOWS' QUIT ON THE RUN'S RECORD (lane E26; core/run_mark.hpp, engine/shutdown_guard.hpp), through the
// REAL programs: the Legacy window (cascade) and the new one (foxsdr-slint), each started for a few frames.
//
// THE THREE QUITS, for each window:
//   N  a normal one: the program exits 0, its record says `quit-asked` and `clean`, and the settings file says the run ended cleanly.
//   S  the same with the radio's close taking 1.5 s (inside the budget): still clean.
//   W  a quit that never returns (the plugin unload wedged for 60 s, the quit's budget shrunk to 2 s): the PROGRAM ENDS ITSELF with exit code 3,
//      the record says `quit-asked` and `quit-bound` and NOT `clean`, and the settings file still says the run never ended - so the next start
//      counts it (what it counts is tests/test_run_exit_cases.cpp's).
//   D  a quit that never returns AFTER the engine's stop() has: the engine's destructor wedged for 60 s, the budget shrunk to 2 s. The bound
//      still ends it (exit 3, `quit-bound`) - and the run, which had finished closing, stays `clean`.
//
// AND, for each, the session ending under a running window (E): WM_ENDSESSION sent to the program's own windows must put `session-ending` on
// its record while it runs.
//
// HOW THIS IS KEPT SILENT AND TO ITSELF. Every run's settings file, written before the program starts and checked after: volume 0, Usage
// reporting OFF, the update check OFF, the signal generator. A bounded --frames run never starts the receiver. Every per-user folder is a
// scratch tree, the report address a closed local port. It opens windows: it runs on the hidden desktop (the `gui` label).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "core/config.hpp"
#include "core/run_mark.hpp"
#include "engine_main_proc.hpp"
#include "test_check.hpp"

namespace emt = engine_main_test;
namespace fs = std::filesystem;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
namespace runmark = cascade::core::runmark;

namespace {

AppConfig silentSettings() {
    AppConfig c;
    c.volume = 0.0f;
    c.sourceKind = "siggen";
    c.telemetryEnabled = false;
    c.updateCheckEnabled = false;
    c.diagnosticsEnabled = true;
    return c;
}

struct Quit {
    const char* tag;
    int shutdownStallMs;
    int unloadStallMs;
    int budgetMs;
    int destroyStallMs;
};

void runOne(const fs::path& exe, const char* window, const Quit& q, const fs::path& root) {
    const std::string name = std::string(window) + "-" + q.tag;
    const fs::path dir = root / name;
    fs::create_directories(dir / "diag");
    const fs::path cfg = dir / "config.json";
    {
        std::ofstream out(cfg, std::ios::binary);
        out << ConfigStore::serialize(silentSettings());
    }
    // THE SETTINGS THE PROGRAM WILL READ, read back before it starts: a run whose settings cannot be shown silent is not started.
    AppConfig check;
    std::string err;
    const bool silent = ConfigStore::load(cfg.string(), check, err) && check.volume == 0.0f && !check.telemetryEnabled &&
                        !check.updateCheckEnabled && check.sourceKind == "siggen";
    CHECK(silent);
    if (!silent) { return; }
    const auto set = [](const char* var, int ms) {
        if (ms > 0) {
            emt::setEnv(var, std::to_string(ms));
        } else {
            emt::unsetEnv(var);
        }
    };
    emt::setEnv("CASCADE_CONFIG_TEST", cfg.string());
    emt::setEnv("FOXSDR_DIAG_DIR", (dir / "diag").string());
    set("CASCADE_DIAG_SHUTDOWN_STALL_MS", q.shutdownStallMs);
    set("CASCADE_DIAG_UNLOAD_STALL_MS", q.unloadStallMs);
    set("CASCADE_DIAG_QUIT_BUDGET_MS", q.budgetMs);
    set("CASCADE_DIAG_DESTROY_STALL_MS", q.destroyStallMs);
    emt::Child run;
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(run.start(exe, {"--frames", "5"}, dir, dir / "out.txt", dir / "err.txt"));
    const bool ended = run.waitExit(90000);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    for (const char* v : {"CASCADE_CONFIG_TEST", "FOXSDR_DIAG_DIR", "CASCADE_DIAG_SHUTDOWN_STALL_MS", "CASCADE_DIAG_UNLOAD_STALL_MS",
                          "CASCADE_DIAG_QUIT_BUDGET_MS", "CASCADE_DIAG_DESTROY_STALL_MS"}) {
        emt::unsetEnv(v);
    }
    CHECK(ended);
    if (!ended) {
        run.kill();
        return;
    }
    AppConfig after;
    CHECK(ConfigStore::load(cfg.string(), after, err));
    CHECK(after.volume == 0.0f && !after.telemetryEnabled && !after.updateCheckEnabled);
    const runmark::State record = runmark::read(runmark::pathFor(cfg.string()), after.telemetrySessionStarted);
    std::printf("  %-18s exit %d after %lld ms; record: quit-asked %d, clean %d, quit-bound %d; settings say ended %d\n", name.c_str(),
                run.code(), ms, record.quitAsked ? 1 : 0, record.clean ? 1 : 0, record.quitBound ? 1 : 0, after.telemetryCleanExit ? 1 : 0);
    CHECK(record.quitAsked);
    if (q.budgetMs > 0 && q.destroyStallMs > 0) {
        // The wedge is after the clean mark: the bound ends the program and the run it ended had finished closing.
        CHECK(run.code() == 3);
        CHECK(record.quitBound);
        CHECK(record.clean);
    } else if (q.budgetMs > 0) {
        CHECK(run.code() == 3);
        CHECK(record.quitBound);
        CHECK(!record.clean);
        CHECK(!after.telemetryCleanExit);
        const std::string text = emt::readText(dir / "err.txt");
        CHECK(emt::contains(text, "cascade: the shutdown did not finish within its budget of 2000 ms"));
    } else {
        CHECK(run.code() == 0);
        CHECK(record.clean);
        CHECK(!record.quitBound);
        CHECK(after.telemetryCleanExit);
    }
}

#if defined(_WIN32)
// The top-level windows of process `pid` on this desktop.
std::vector<HWND> windowsOf(unsigned long pid) {
    struct Look {
        unsigned long pid;
        std::vector<HWND> found;
    } look{pid, {}};
    ::EnumWindows(
        [](HWND w, LPARAM p) -> BOOL {
            auto* l = reinterpret_cast<Look*>(p);
            DWORD owner = 0;
            ::GetWindowThreadProcessId(w, &owner);
            if (owner == l->pid) { l->found.push_back(w); }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&look));
    return look.found;
}

// WINDOWS SAYS THE SESSION IS ENDING, to a REAL running window: the message a log off or a shutdown sends is sent to the program's own windows
// while its frame loop runs, and its record must say so at once. (The program is then ended from outside, as Windows would.)
void sessionEndOne(const fs::path& exe, const char* window, const fs::path& root) {
    const std::string name = std::string(window) + "-session-end";
    const fs::path dir = root / name;
    fs::create_directories(dir / "diag");
    const fs::path cfg = dir / "config.json";
    {
        std::ofstream out(cfg, std::ios::binary);
        out << ConfigStore::serialize(silentSettings());
    }
    AppConfig check;
    std::string err;
    const bool silent = ConfigStore::load(cfg.string(), check, err) && check.volume == 0.0f && !check.telemetryEnabled &&
                        !check.updateCheckEnabled && check.sourceKind == "siggen";
    CHECK(silent);
    if (!silent) { return; }
    emt::setEnv("CASCADE_CONFIG_TEST", cfg.string());
    emt::setEnv("FOXSDR_DIAG_DIR", (dir / "diag").string());
    emt::Child run;
    CHECK(run.start(exe, {"--frames", "1000000"}, dir, dir / "out.txt", dir / "err.txt"));
    emt::unsetEnv("CASCADE_CONFIG_TEST");
    emt::unsetEnv("FOXSDR_DIAG_DIR");
    const std::string recordPath = runmark::pathFor(cfg.string());
    std::uint64_t started = 0;
    bool recorded = false;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < until && !recorded && !run.waitExit(0)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        if (started == 0) {
            AppConfig now;
            if (emt::contains(emt::readFile(cfg), "\"telemetryCleanExit\": false") && ConfigStore::load(cfg.string(), now, err)) {
                started = now.telemetrySessionStarted;
            }
            continue;
        }
        for (HWND w : windowsOf(run.pid())) {
            DWORD_PTR answer = 0;
            (void)::SendMessageTimeoutW(w, WM_ENDSESSION, TRUE, 0, SMTO_ABORTIFHUNG, 2000, &answer);
        }
        recorded = runmark::read(recordPath, started).sessionEnding;
    }
    const runmark::State record = runmark::read(recordPath, started);
    std::printf("  %-18s record: session-ending %d, clean %d\n", name.c_str(), record.sessionEnding ? 1 : 0, record.clean ? 1 : 0);
    CHECK(started != 0);
    CHECK(record.sessionEnding);
    CHECK(!record.clean);
    run.kill();
}
#endif

}  // namespace

int main() {
#if defined(_WIN32)
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // a run ctest has to end must have left what it had said
    std::printf("test_quit_record_windows\n");
    const fs::path root = emt::scratch("quit-record");
    const fs::path home = root / "home";
    fs::create_directories(home / "tmp");
    emt::isolate(home);
    const fs::path cascade = emt::appExe("cascade");
    const fs::path slint = fs::path(CASCADE_APP_BINDIR).parent_path() / "src" / "slint" / "Release" / "foxsdr-slint.exe";
    const Quit quits[] = {{"normal", 0, 0, 0, 0}, {"slow-close", 1500, 0, 0, 0}, {"wedged", 0, 60000, 2000, 0}, {"wedged-late", 0, 0, 2000, 60000}};
    CHECK(fs::exists(cascade));
    for (const Quit& q : quits) { runOne(cascade, "legacy", q, root); }
    sessionEndOne(cascade, "legacy", root);
    if (fs::exists(slint)) {
        for (const Quit& q : quits) { runOne(slint, "new", q, root); }
        sessionEndOne(slint, "new", root);
    } else {
        std::printf("  SKIP the new window: %s is not built\n", slint.string().c_str());
    }
#else
    SKIP_LINUX("the window quit runs use the Windows programs");
#endif
    return testSummary("test_quit_record_windows");
}
