// A SAVE THAT WAS LEFT BEHIND MAY NOT LAND ON A NEWER WRITE (lane E29; first seen as a log line in lane E24's slint_drive_lanek-backup run:
// "config: final save abandoned - the disk did not answer within 1500 ms", written as the pending settings import was applied).
//
// A save the disk does not answer in time is abandoned: its thread is left to itself and its rename still happens whenever the disk comes
// back. The window applies a pending settings import (also: a restore from a backup, a profile switch, a reset) AFTER the engine's last
// save, so an abandoned one could rename the old session's file over what was just imported. Here the disk is slow through the writers' own
// test seams (just before the rename), the save is abandoned exactly as the teardown abandons it (ConfigWriter::finishOrAbandon,
// BackgroundSaver::finishOrAbandon), the real settings keeper applies, and only then does the disk answer.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/background_saver.hpp"
#include "core/config.hpp"
#include "core/config_writer.hpp"
#include "core/freq_manager.hpp"
#include "core/freq_markers.hpp"
#include "core/write_fault.hpp"
#include "lanek_logic.hpp"
#include "test_check.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
using cascade::core::FreqManager;
using cascade::core::FreqMarkers;
namespace lk = foxsdr::slintlanek;

namespace {

// THE SLOW DISK: while g_hold is set, a writer that reaches the point just before its rename stays there. Both seams are plain function
// pointers, null in the product.
std::atomic<bool> g_hold{false};
std::atomic<int> g_held{0};
std::atomic<int> g_finished{0};   // writes whose writer function has returned
std::atomic<int> g_landed{0};     // ... of which said they replaced the file

void stayWhileHeld() {
    if (!g_hold.load()) { return; }
    ++g_held;
    while (g_hold.load()) { std::this_thread::sleep_for(2ms); }
}
void configSeam(const std::string&) { stayWhileHeld(); }
void listSeam(const char* writer, std::ostream&) {
    if (std::string(writer) != "config") { stayWhileHeld(); }
}

bool waitFor(const std::atomic<int>& what, int atLeast) {
    for (int i = 0; i < 5000 && what.load() < atLeast; ++i) { std::this_thread::sleep_for(2ms); }
    return what.load() >= atLeast;
}

using WriteFn = bool (*)(const std::string&, const std::string&, std::string&);
cascade::gui::ConfigWriter::Writer counted(WriteFn real) {
    return [real](const std::string& path, const std::string& text, std::string& error) {
        const bool ok = real(path, text, error);
        if (ok) { ++g_landed; }
        ++g_finished;
        return ok;
    };
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string settingsText(const char* theme) {
    AppConfig c;
    c.uiTheme = theme;
    c.telemetryEnabled = false;
    return ConfigStore::serialize(c);
}
std::string bookmarksText(const char* name) {
    FreqManager m;
    cascade::core::Bookmark b;
    b.name = name;
    b.freqHz = 145.5e6;
    m.add(b);
    return m.serialize();
}
std::string markersText(const char* note) {
    FreqMarkers m;
    const int n = m.add(144.8e6, 1700000000);
    m.setNote(n, note);
    return m.serialize();
}

void putThree(const fs::path& dir, const char* theme, const char* tag) {
    std::string err;
    CHECK(ConfigStore::writeFile((dir / "config.json").string(), settingsText(theme), err));
    CHECK(FreqManager::writeFile((dir / "bookmarks.json").string(), bookmarksText(tag), err));
    CHECK(FreqMarkers::writeFile((dir / "markers.json").string(), markersText(tag), err));
}

// The bytes of the theme and of the two lists a folder holds.
bool holds(const fs::path& file, const char* word) { return slurp(file).find(std::string("\"") + word + "\"") != std::string::npos; }

struct Folders {
    fs::path root, settings, other;
    lk::KeeperDirs dirs;
};
Folders makeFolders(const fs::path& base, const char* name) {
    Folders f;
    f.root = base / name;
    f.settings = f.root / "foxsdr";   // the reset's guard: a folder named foxsdr
    f.other = f.root / "other" / "foxsdr";
    fs::create_directories(f.settings);
    fs::create_directories(f.other);
    f.dirs.settings = f.settings;
    f.dirs.exports = f.root / "exports";
    f.dirs.backups = f.settings / "backups";
    f.dirs.profiles = f.settings / "profiles";
    fs::create_directories(f.dirs.exports);
    return f;
}

// A pending IMPORT of a bundle made from `from` (theme night, lists tagged "imported"), exactly as the window stages one.
lk::Pending stagedImport(const Folders& f) {
    lk::KeeperDirs source = f.dirs;
    source.settings = f.other;
    putThree(f.other, "night", "imported");
    const lk::ExportOut out = lk::SettingsKeeper(source).exportTo(f.dirs.exports, "20261201-120000", "0.99.118");
    CHECK(out.ok);
    const lk::ImportPreview preview = lk::SettingsKeeper(f.dirs).previewImport(fs::path(out.path));
    CHECK(preview.ok);
    lk::Pending p;
    p.op = lk::Op::Import;
    p.staged = preview.res;
    p.token = preview.plan.confirmToken;
    p.stamp = "20261201-120001";
    p.what = "bundle";
    return p;
}

}  // namespace

int main() {
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path base = fs::temp_directory_path() / ("late-save-" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(base, ec);
    ConfigStore::setSaveStepHookForTest(&configSeam);
    cascade::core::setWriteFaultHookForTest(&listSeam);

    // ---- 1. THE IMPORT: the settings file, the bookmarks and the markers, each with a last save left behind ----
    {
        const Folders f = makeFolders(base, "import");
        putThree(f.settings, "today", "before");
        const lk::Pending pending = stagedImport(f);
        g_held = 0;
        g_finished = 0;
        g_landed = 0;
        g_hold = true;
        cascade::gui::ConfigWriter settings;
        settings.bind(counted(&ConfigStore::writeFile));
        settings.requestAsync((f.settings / "config.json").string(), settingsText("today"));
        cascade::gui::BackgroundSaver bookmarks("bookmarks", counted(&FreqManager::writeFile));
        bookmarks.request((f.settings / "bookmarks.json").string(), bookmarksText("session"));
        cascade::gui::BackgroundSaver markers("markers", counted(&FreqMarkers::writeFile));
        markers.request((f.settings / "markers.json").string(), markersText("session"));
        CHECK(waitFor(g_held, 3));                          // all three are inside the slow disk, just before the rename
        CHECK(!settings.finishOrAbandon(20ms));             // the teardown's bound runs out: abandoned
        CHECK(!bookmarks.finishOrAbandon(0ms));
        CHECK(!markers.finishOrAbandon(0ms));
        std::string detail;
        const bool applied = lk::SettingsKeeper(f.dirs).apply(pending, detail);
        if (!applied) { std::printf("  apply said: %s\n", detail.c_str()); }
        CHECK(applied);
        CHECK(holds(f.settings / "config.json", "night"));
        CHECK(holds(f.settings / "bookmarks.json", "imported"));
        CHECK(holds(f.settings / "markers.json", "imported"));
        g_hold = false;                                     // the disk answers, after the import
        CHECK(waitFor(g_finished, 3));
        CHECK(holds(f.settings / "config.json", "night"));              // the late save did not land
        CHECK(holds(f.settings / "bookmarks.json", "imported"));
        CHECK(holds(f.settings / "markers.json", "imported"));
        CHECK(g_landed.load() == 0);                                    // and each writer said it did not
        // nothing of the dropped saves stays behind
        int leftovers = 0;
        for (const auto& e : fs::directory_iterator(f.settings, ec)) {
            if (e.path().extension() == ".tmp") { ++leftovers; }
        }
        CHECK(leftovers == 0);
        // A WRITE ASKED FOR AFTER THE IMPORT still lands: only what was asked for before it is shut out.
        cascade::gui::ConfigWriter later;
        later.bind(counted(&ConfigStore::writeFile));
        later.requestAsync((f.settings / "config.json").string(), settingsText("after"));
        CHECK(later.finishOrAbandon(5000ms));
        CHECK(later.lastOk());
        CHECK(holds(f.settings / "config.json", "after"));
        std::string err;
        CHECK(ConfigStore::writeFile((f.settings / "config.json").string(), settingsText("direct"), err));   // and a direct save
        CHECK(holds(f.settings / "config.json", "direct"));
    }

    // ---- 2. WHAT THE IMPORT DOES NOT TOUCH IS NOT SHUT OUT: a bundle of the settings file alone leaves a late bookmarks save to land ----
    {
        const Folders f = makeFolders(base, "partial");
        putThree(f.settings, "today", "before");
        lk::Pending pending = stagedImport(f);
        std::erase_if(pending.staged.files, [](const cascade::core::sys::BundleFile& b) { return b.name != "config.json"; });
        g_held = 0;
        g_finished = 0;
        g_landed = 0;
        g_hold = true;
        cascade::gui::BackgroundSaver bookmarks("bookmarks", counted(&FreqManager::writeFile));
        bookmarks.request((f.settings / "bookmarks.json").string(), bookmarksText("session"));
        CHECK(waitFor(g_held, 1));
        CHECK(!bookmarks.finishOrAbandon(0ms));
        std::string detail;
        CHECK(lk::SettingsKeeper(f.dirs).apply(pending, detail));
        g_hold = false;
        CHECK(waitFor(g_finished, 1));
        CHECK(g_landed.load() == 1);
        CHECK(holds(f.settings / "bookmarks.json", "session"));
    }

    // ---- 3. THE RESET: a late save does not bring the old settings file back into the folder the reset just emptied ----
    {
        const Folders f = makeFolders(base, "reset");
        putThree(f.settings, "today", "before");
        lk::Pending pending;
        pending.op = lk::Op::Reset;
        pending.stamp = "20261201-120002";
        pending.what = "reset";
        g_held = 0;
        g_finished = 0;
        g_landed = 0;
        g_hold = true;
        cascade::gui::ConfigWriter settings;
        settings.bind(counted(&ConfigStore::writeFile));
        settings.requestAsync((f.settings / "config.json").string(), settingsText("today"));
        CHECK(waitFor(g_held, 1));
        CHECK(!settings.finishOrAbandon(0ms));
        std::string detail;
        const bool applied = lk::SettingsKeeper(f.dirs).apply(pending, detail);
        if (!applied) { std::printf("  apply said: %s\n", detail.c_str()); }
        CHECK(applied);
        CHECK(!fs::exists(f.settings / "config.json"));
        g_hold = false;
        CHECK(waitFor(g_finished, 1));
        CHECK(!fs::exists(f.settings / "config.json"));
        CHECK(g_landed.load() == 0);
    }

    // ---- 4. A LATE SAVE WITH NOTHING NEWER STILL LANDS: abandoning alone drops nothing (a slow disk at quit keeps the settings) ----
    {
        const Folders f = makeFolders(base, "alone");
        putThree(f.settings, "today", "before");
        g_held = 0;
        g_finished = 0;
        g_landed = 0;
        g_hold = true;
        cascade::gui::ConfigWriter settings;
        settings.bind(counted(&ConfigStore::writeFile));
        settings.requestAsync((f.settings / "config.json").string(), settingsText("late"));
        CHECK(waitFor(g_held, 1));
        CHECK(!settings.finishOrAbandon(0ms));
        g_hold = false;
        CHECK(waitFor(g_finished, 1));
        CHECK(g_landed.load() == 1);
        CHECK(holds(f.settings / "config.json", "late"));
    }

    // ---- 5. A SAVE ASKED FOR BEFORE THE IMPORT WHOSE WORKER ONLY REACHES THE FILE AFTER IT (a worker that waited for a thread, or for the disk to open
    // anything at all): what counts is when it was ASKED FOR, not when the writer began. The second request is the one queued behind a write in flight.
    {
        const Folders f = makeFolders(base, "notbegun");
        putThree(f.settings, "today", "before");
        const lk::Pending pending = stagedImport(f);
        std::atomic<bool> gate{true};
        std::atomic<int> waiting{0};
        g_finished = 0;
        g_landed = 0;
        const auto beforeTheWriterBegins = [&](const std::string& path, const std::string& text, std::string& error) {
            ++waiting;
            while (gate.load()) { std::this_thread::sleep_for(2ms); }
            return counted(&ConfigStore::writeFile)(path, text, error);
        };
        cascade::gui::ConfigWriter settings;
        settings.bind(beforeTheWriterBegins);
        settings.requestAsync((f.settings / "config.json").string(), settingsText("today"));
        CHECK(waitFor(waiting, 1));
        CHECK(!settings.finishOrAbandon(0ms));
        std::string detail;
        CHECK(lk::SettingsKeeper(f.dirs).apply(pending, detail));
        gate = false;
        CHECK(waitFor(g_finished, 1));
        CHECK(g_landed.load() == 0);
        CHECK(holds(f.settings / "config.json", "night"));
    }
    // ... and the one QUEUED behind a write in flight keeps the ticket of its own request, also when its worker is started after the fence.
    {
        const Folders f = makeFolders(base, "queued");
        putThree(f.settings, "today", "before");
        const lk::Pending pending = stagedImport(f);
        std::atomic<bool> gate{true};
        std::atomic<int> waiting{0};
        g_finished = 0;
        g_landed = 0;
        cascade::gui::ConfigWriter settings;
        settings.bind([&](const std::string& path, const std::string& text, std::string& error) {
            ++waiting;
            while (gate.load()) { std::this_thread::sleep_for(2ms); }
            return counted(&ConfigStore::writeFile)(path, text, error);
        });
        settings.requestAsync((f.settings / "config.json").string(), settingsText("today"));
        settings.requestAsync((f.settings / "config.json").string(), settingsText("queued"));   // waits behind the first
        CHECK(settings.hasQueued());
        CHECK(waitFor(waiting, 1));
        std::string detail;
        CHECK(lk::SettingsKeeper(f.dirs).apply(pending, detail));
        gate = false;
        CHECK(settings.finishOrAbandon(5000ms));   // the first lands nowhere, then the queued one is started - after the fence
        CHECK(g_finished.load() == 2);
        CHECK(g_landed.load() == 0);
        CHECK(holds(f.settings / "config.json", "night"));
    }

    ConfigStore::setSaveStepHookForTest(nullptr);
    cascade::core::setWriteFaultHookForTest(nullptr);
    if (g_checksFailed.load() == 0) { fs::remove_all(base, ec); }
    return testSummary("test_late_save_import");
}
