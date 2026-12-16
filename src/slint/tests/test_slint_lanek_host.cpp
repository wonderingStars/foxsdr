// Screen lane K's pure rules (src/slint/lanek_logic.hpp; docs/multi-radio-records/screen-k.md): the row builders, the saved record, and the settings keeper over the sysmodels lane's
// bundle, profile and reset models. Scratch folders only (the PID in the name, a folder NAMED foxsdr because the reset's guard demands it); the real settings folder is never named.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <cmath>
#include <map>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include <nlohmann/json.hpp>

#include "lanek_logic.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using namespace foxsdr::slintlanek;
using nlohmann::json;

namespace {

fs::path g_base;

std::string slurp(const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); }
void spit(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream f(p, std::ios::binary | std::ios::trunc); f << s; }

const char* kConfigA = R"({"schemaVersion":1,"centerHz":98000000,"volume":0.5,"webPasswordRecord":"pbkdf2$1$SECRETSALT$SECRETHASH","telemetryInstallId":"fedcba9876543210fedcba9876543210"})";
const char* kConfigB = R"({"schemaVersion":1,"centerHz":145500000,"volume":0.25})";

// a fresh scratch tree: <base>/<tag>/foxsdr (settings), <tag>/data/foxsdr, exports, backups, profiles
KeeperDirs freshDirs(const std::string& tag) {
    KeeperDirs d;
    const fs::path root = g_base / tag;
    std::error_code ec;
    fs::remove_all(root, ec);
    d.settings = root / "foxsdr";
    d.data = root / "local" / "foxsdr";
    d.exports = root / "exports";
    d.backups = d.settings / "backups";
    d.profiles = d.settings / "profiles";
    fs::create_directories(d.settings);
    fs::create_directories(d.data);
    return d;
}

void rows() {
    CHECK(rHeading("H").kind == kHeading);
    CHECK(rNote("n", kWarn).tone == kWarn);
    {   // a refusal is put directly under the row it names; anything else goes last
        std::vector<Row> v{rHeading("H"), rField("a", "Port", "1"), rField("b", "Other", "2"), rKey("k", "Open the stream"), rNote("tail")};
        placeNote(v, "Port: type a whole number", kErr);
        CHECK(v.size() == 6 && v[2].kind == kNote && v[2].label == "Port: type a whole number" && v[2].tone == kErr && v[1].id == "a" && v[3].id == "b");
        placeNote(v, "Open the stream: bad", kErr);
        CHECK(v.size() == 7 && v[5].label == "Open the stream: bad" && v[4].id == "k");
        placeNote(v, "nobody: bad", kErr);
        CHECK(v.size() == 8 && v.back().label == "nobody: bad");
        placeNote(v, "Port: sent", kDim);
        CHECK(v.size() == 9 && v.back().label == "Port: sent" && v[2].label == "Port: type a whole number");
    }
    const Row k = rKey("id", "Label", false, "tip", true);
    CHECK(k.kind == kKey && k.id == "id" && !k.enabled && k.on && k.note == "tip");
    const Row c = rChoice("c", "L", {"a", "b", "c"}, 2);
    CHECK(c.options.size() == 3 && c.pick == 2);
    CHECK(rSlider("s", "L", 3.0f, "x").level == 1.0f);     // clamped
    CHECK(rSlider("s", "L", -3.0f, "x").level == 0.0f);
    CHECK(rBar("L", 0.5f, "50%").kind == kBar);
    // a signature moves when anything the screen shows moves, and only then
    std::vector<Row> a = {rKey("x", "X"), rTick("t", "T", false)};
    std::vector<Row> b = a;
    CHECK(signatureOf(a) == signatureOf(b));
    b[1].on = true;
    CHECK(signatureOf(a) != signatureOf(b));
    b = a; b[0].enabled = false;
    CHECK(signatureOf(a) != signatureOf(b));
    b = a; b.push_back(rNote("more"));
    CHECK(signatureOf(a) != signatureOf(b));
    CHECK(!wizardStrings().empty());
    // WHAT A REPUBLISH MAY KEEP (drive fixes 2, item 2): the same rows with other figures change only the rows that differ; any change of shape publishes whole
    {
        std::vector<Row> last = {rField("f", "Speed", "1"), rReadout("Position", "10 s"), rKey("k", "Set")};
        std::vector<Row> now = last;
        std::vector<std::size_t> changed;
        CHECK(sameRowShape(last, now, changed) && changed.empty());                         // nothing moved
        now[1].value = "11 s";
        CHECK(sameRowShape(last, now, changed) && changed.size() == 1 && changed[0] == 1);   // one figure moved: only that row is new data (the field keeps its keyboard)
        now[0].value = "5";
        CHECK(sameRowShape(last, now, changed) && changed.size() == 2 && changed[0] == 0 && changed[1] == 1);
        now = last; now.push_back(rNote("more"));
        CHECK(!sameRowShape(last, now, changed));                                           // a row more: the panel is published whole
        now = last; now[2].id = "other";
        CHECK(!sameRowShape(last, now, changed));                                           // another control in the same place
        now = last; now[0].kind = kReadout;
        CHECK(!sameRowShape(last, now, changed));
        now = last; now[0].options = {"a"};
        CHECK(sameRowShape(last, now, changed) && changed.size() == 1);
        CHECK(!sameRowShape({}, last, changed));                                             // nothing published yet
    }
}

void record() {
    Record r;
    CHECK(!r.loadText(""));
    CHECK(!r.loadText("not json"));
    CHECK(!r.loadText("[1,2]"));
    CHECK(r.getBool("a", true) == true);                    // missing: the default
    CHECK(r.setBool("a", false));
    CHECK(!r.setBool("a", false));                          // unchanged: not dirty again
    CHECK(r.dirty());
    CHECK(r.setInt("n", 7));
    CHECK(r.setNum("x", 1.5));
    CHECK(!r.setNum("x", std::nan("")));                    // a non-finite number is refused
    CHECK(r.setStr("s", "hello"));
    CHECK(r.getBool("a", true) == false);
    CHECK(r.getInt("n", 0, 0, 100) == 7);
    CHECK(r.getInt("n", 0, 0, 5) == 5);                     // clamped
    CHECK(r.getNum("x", 0, 0, 10) == 1.5);
    CHECK(r.getStr("s") == "hello");
    CHECK(r.getInt("s", 3, 0, 10) == 3);                    // wrong type: the default
    CHECK(r.getBool("n", false) == false);
    CHECK(!r.setStr("", "x"));                              // an empty key
    CHECK(!r.setStr(std::string(65, 'k'), "x"));            // a key over 64 characters
    r.setMap("m", {{"p", "1"}, {"q", "2"}});
    Record r2;
    CHECK(r2.loadText(r.toText()));
    CHECK(r2.getBool("a", true) == false && r2.getInt("n", 0, 0, 100) == 7 && r2.getStr("s") == "hello");
    CHECK(r2.getMap("m").size() == 2 && r2.getMap("m").at("q") == "2");
    CHECK(!r2.dirty());                                     // a loaded record is clean
    // hostile input: a huge text is refused, nested junk is bounded, a long string is cut
    Record r3;
    CHECK(!r3.loadText(std::string(300 * 1024, ' ')));
    Record r4;
    r4.setStr("long", std::string(5000, 'z'));
    CHECK(r4.getStr("long").size() == 2048);
    CHECK(r4.getStr("long", "", 10).size() == 10);
    json big = json::object();
    for (int i = 0; i < 2000; ++i) { big["k" + std::to_string(i)] = i; }
    Record r5;
    CHECK(r5.loadText(big.dump(-1, ' ', false, json::error_handler_t::replace)));
    int kept = 0;
    for (int i = 0; i < 2000; ++i) { if (r5.getInt("k" + std::to_string(i), -1, -1, 5000) >= 0) { ++kept; } }
    CHECK(kept <= 512 && kept > 0);                         // the key count is bounded
}

void exportAndBackup() {
    const KeeperDirs d = freshDirs("export");
    SettingsKeeper k(d);
    std::vector<cascade::core::sys::BundleFile> files;
    std::string err;
    CHECK(!k.readCurrent(files, err));                      // nothing there yet
    CHECK(!err.empty());
    ExportOut none = k.exportTo(d.exports, "20261112-100000", "0.99.108");
    CHECK(!none.ok && !none.error.empty());
    spit(d.settings / "config.json", kConfigA);
    spit(d.settings / "bookmarks.json", R"({"bookmarks":[]})");
    const ExportOut o = k.exportTo(d.exports, "20261112-100000", "0.99.108");
    CHECK(o.ok);
    CHECK(o.stripped >= 2);                                 // the password record and the install id
    const std::string bundle = slurp(o.path);
    CHECK(bundle.find("SECRETHASH") == std::string::npos);  // never in the file ...
    CHECK(bundle.find("fedcba9876543210") == std::string::npos);
    // (the bundle holds base64 of each file: decode by importing it)
    const ImportPreview pv = k.previewImport(o.path);
    CHECK(pv.ok);
    bool sawSecret = false;
    for (const auto& f : pv.res.files) { if (f.bytes.find("SECRETHASH") != std::string::npos) { sawSecret = true; } }
    CHECK(!sawSecret);
    CHECK(pv.replace + pv.identical + pv.added == 2 && pv.replace >= 1 && pv.added == 0);   // both files are on disk; config.json differs by the stripped keys (the bundle also re-writes each file's JSON, so a byte-for-byte match is not expected)
    const auto names = k.listBundles(d.exports);
    CHECK(names.size() == 1 && names[0] == "foxsdr-settings-20261112-100000.foxsdr-bundle");
    // backups: pruned to the newest N, by their own names only
    spit(d.backups / "not-ours.txt", "keep me");
    for (int i = 0; i < 5; ++i) {
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "20261112-10%02d00", 10 + i);
        CHECK(k.backupNow(stamp, "0.99.108", 3).ok);
    }
    const auto kept = k.listBundles(d.backups);
    CHECK(kept.size() == 3);
    CHECK(kept[0].find("101400") != std::string::npos);      // the newest survives
    CHECK(fs::exists(d.backups / "not-ours.txt"));
    CHECK(k.backupNow("20261112-102000", "v", 0).ok);        // keep 0 is clamped to 1
    CHECK(k.listBundles(d.backups).size() == 1);
}

void importAndPending() {
    const KeeperDirs d = freshDirs("import");
    SettingsKeeper k(d);
    spit(d.settings / "config.json", kConfigA);
    const ExportOut o = k.exportTo(d.exports, "20261112-110000", "v");
    CHECK(o.ok);
    // change the live settings, then plan the import of the exported file
    spit(d.settings / "config.json", kConfigB);
    ImportPreview pv = k.previewImport(o.path);
    CHECK(pv.ok && pv.replace == 1);
    CHECK(!pv.plan.confirmToken.empty());
    Pending p;
    p.op = Op::Import; p.staged = pv.res; p.token = pv.plan.confirmToken; p.stamp = "20261112-110500"; p.what = "import";
    std::string detail;
    // the engine's last save changes the file between the plan and the apply: the apply plans again, so it still goes through
    spit(d.settings / "config.json", R"({"schemaVersion":1,"centerHz":123456789,"volume":0.75})");
    CHECK(k.apply(p, detail));
    const json now = json::parse(slurp(d.settings / "config.json"));
    CHECK(now["centerHz"] == 98000000);                      // the exported value came back
    CHECK(!now.contains("webPasswordRecord"));               // and the secret was never in it
    bool hadBefore = false;
    for (auto it = fs::directory_iterator(d.settings); it != fs::directory_iterator(); ++it) { if (it->path().filename().string().find("before-import") != std::string::npos) { hadBefore = true; } }
    CHECK(hadBefore);                                        // the old file is kept
    // files that are not bundles
    spit(g_base / "junk.foxsdr-bundle", "this is not json");
    CHECK(!k.previewImport(g_base / "junk.foxsdr-bundle").ok);
    CHECK(!k.previewImport(g_base / "missing.foxsdr-bundle").ok);
    spit(g_base / "empty.foxsdr-bundle", "");
    CHECK(!k.previewImport(g_base / "empty.foxsdr-bundle").ok);
    spit(g_base / "notabundle.foxsdr-bundle", R"({"format":"something-else"})");
    CHECK(!k.previewImport(g_base / "notabundle.foxsdr-bundle").ok);
    CHECK(k.apply(Pending{}, detail));                       // nothing pending: nothing to do
}

void profiles() {
    const KeeperDirs d = freshDirs("profiles");
    SettingsKeeper k(d);
    spit(d.settings / "config.json", kConfigA);
    std::string err;
    CHECK(k.profileNames().empty());
    CHECK(!k.saveProfile("", true, "v", err));
    CHECK(!k.saveProfile("../evil", true, "v", err));        // a name that is a path
    CHECK(k.saveProfile("Home desk", true, "v", err));
    spit(d.settings / "config.json", kConfigB);
    CHECK(k.saveProfile("Portable", true, "v", err));
    CHECK(!k.saveProfile("Portable", false, "v", err));      // no overwrite when not asked
    auto names = k.profileNames();
    CHECK(names.size() == 2);
    // switch to "Home desk": the file is staged, then applied at exit; this computer's secret stays
    spit(d.settings / "config.json", R"({"schemaVersion":1,"centerHz":1,"webPasswordRecord":"KEEPME"})");
    const auto sw = k.planSwitch("Home desk");
    CHECK(sw.error.empty());
    Pending p;
    p.op = Op::Switch; p.sw = sw; p.profile = "Home desk"; p.token = sw.plan.confirmToken; p.stamp = "20261112-120000"; p.what = "switch";
    spit(d.settings / "config.json", R"({"schemaVersion":1,"centerHz":2,"webPasswordRecord":"KEEPME-AFTER-SAVE"})");   // the engine's last save changed the file after the plan
    std::string detail;
    CHECK(k.apply(p, detail));
    const json now = json::parse(slurp(d.settings / "config.json"));
    CHECK(now["centerHz"] == 98000000);
    CHECK(now.contains("webPasswordRecord") && now["webPasswordRecord"] == "KEEPME-AFTER-SAVE");   // this computer's own value, as the last save left it
    CHECK(!k.planSwitch("No such").error.empty());
    CHECK(k.deleteProfile("Portable", err));
    CHECK(!k.deleteProfile("Portable", err));
    CHECK(k.profileNames().size() == 1);
    // sync with a shared folder: push, then pull, then a conflict is reported and left alone
    const fs::path shared = g_base / "profiles" / "shared";
    fs::create_directories(shared);
    std::map<std::string, std::string> base;
    SyncReport r = k.sync(shared, base);
    CHECK(r.ok && r.pushed == 1 && r.pulled == 0);
    r = k.sync(shared, base);
    CHECK(r.ok && r.pushed == 0 && r.pulled == 0 && r.same == 1);
    CHECK(!k.sync(g_base / "no-such-folder", base).ok);
    // both sides change: a conflict, neither is overwritten
    spit(d.settings / "config.json", kConfigB);
    CHECK(k.saveProfile("Home desk", true, "v2", err));
    spit(d.settings / "config.json", kConfigA);
    // make the shared copy differ by saving another profile there directly
    SettingsKeeper other(KeeperDirs{d.settings, d.data, d.exports, d.backups, shared});
    CHECK(other.saveProfile("Home desk", true, "v3", err));
    const std::string localBefore = slurp(d.profiles / "Home desk.foxsdr-profile");
    const std::string sharedBefore = slurp(shared / "Home desk.foxsdr-profile");
    r = k.sync(shared, base);
    CHECK(r.ok && r.conflicts == 1 && r.conflictNames.size() == 1);
    CHECK(slurp(d.profiles / "Home desk.foxsdr-profile") == localBefore && slurp(shared / "Home desk.foxsdr-profile") == sharedBefore);
}

void reset() {
    const KeeperDirs d = freshDirs("reset");
    SettingsKeeper k(d);
    spit(d.settings / "config.json", kConfigA);
    spit(d.settings / "bookmarks.json", R"({"bookmarks":[]})");
    spit(d.settings / "lanek.json", "{}");                    // ours? no: left alone
    spit(d.settings / "unrelated.txt", "x");
    spit(d.data / "plugins" / "p.dll", "x");
    spit(d.data / "logs" / "l.txt", "x");
    cascade::core::sys::ResetOptions o;
    auto plan = k.planReset(o);
    CHECK(plan.error.empty());
    CHECK(plan.items.size() == 2);                            // config.json and bookmarks.json only
    CHECK(plan.leftAlone >= 2);
    o.includePlugins = true;
    plan = k.planReset(o);
    CHECK(plan.items.size() == 3);
    Pending p;
    p.op = Op::Reset; p.reset = o; p.token = plan.confirmToken; p.stamp = "20261112-130000"; p.what = "reset";
    std::string detail;
    spit(d.settings / "config.json", R"({"schemaVersion":1,"centerHz":5})");           // the last save changed it after the plan: still planned again and done
    CHECK(k.apply(p, detail));
    CHECK(!fs::exists(d.settings / "config.json") && !fs::exists(d.settings / "bookmarks.json"));
    CHECK(fs::exists(d.settings / "unrelated.txt") && fs::exists(d.settings / "lanek.json"));
    CHECK(fs::exists(d.data / "logs" / "l.txt") && !fs::exists(d.data / "plugins"));
    const auto stamps = k.resetStamps();
    CHECK(stamps.size() == 1 && stamps[0] == "20261112-130000");
    Pending u;
    u.op = Op::UndoReset; u.undoStamp = stamps[0]; u.what = "undo";
    CHECK(k.apply(u, detail));
    CHECK(slurp(d.settings / "config.json") == R"({"schemaVersion":1,"centerHz":5})" && fs::exists(d.data / "plugins" / "p.dll"));
    CHECK(k.resetStamps().empty());
    // the folder guard: a settings folder that is not named foxsdr is refused
    KeeperDirs wrongName = d;
    wrongName.settings = g_base / "reset" / "notours";
    fs::create_directories(wrongName.settings);
    CHECK(!SettingsKeeper(wrongName).planReset({}).error.empty());
}

void stamp() {
    const std::string s = stampOf(1700000000);
    CHECK(s.size() == 15 && s[8] == '-');
    for (std::size_t i = 0; i < s.size(); ++i) { if (i != 8) { CHECK(s[i] >= '0' && s[i] <= '9'); } }
    CHECK(cascade::core::sys::isBackupFileName(cascade::core::sys::backupFileName(s)));   // the models accept it
}

// THE "YOUR SETTINGS WERE RESTORED" SHEET (review core-1 finding 2): what it says, when, and the two ways out of it.
void restoredSheet() {
    CHECK(datedCopyWhen("config.json.20261126-101500.bak") == "2026-11-26 10:15");
    CHECK(datedCopyWhen("config.json.20271231-235959.bak") == "2027-12-31 23:59");
    CHECK(datedCopyWhen("config.json").empty());
    CHECK(datedCopyWhen("config.json.2026112-101500.bak").empty());     // not the shape of a stamp
    CHECK(datedCopyWhen("config.json.20261126x101500.bak").empty());
    CHECK(datedCopyWhen("").empty());
    std::string title;
    const std::vector<Row> v = restoredSheetRows("config.json.20261126-101500.bak", title);
    CHECK(!title.empty());
    bool keep = false, fresh = false, sentenceHasDate = false, hasPath = false;
    for (const Row& r : v) {
        if (r.kind == kKey && r.id == "sheet-keep" && r.enabled) { keep = true; }
        if (r.kind == kKey && r.id == "sheet-fresh" && r.enabled) { fresh = true; }
        if (r.kind == kNote && r.label.find("2026-11-26 10:15") != std::string::npos) { sentenceHasDate = true; }
        if (r.label.find("config.json") != std::string::npos || r.label.find(std::string(1, char(92))) != std::string::npos || r.label.find('/') != std::string::npos) { hasPath = true; }
    }
    CHECK(keep);
    CHECK(fresh);
    CHECK(sentenceHasDate);
    CHECK(!hasPath);   // a file name and a folder are not for the screen: only the date
    // a name with no stamp still says it, without a date
    std::string t2;
    const std::vector<Row> w = restoredSheetRows("config.json.bak", t2);
    CHECK(!t2.empty() && !w.empty());
    bool both = false;
    int keys = 0;
    for (const Row& r : w) { if (r.kind == kKey) { ++keys; } }
    both = keys == 2;
    CHECK(both);
}

// ROW 79 (0.99.120 field report): the window thread stood 5.3 s inside the settings-bundles folder's directory_iterator. The lister asks and takes: a listing that blocks (a stand-in
// that waits for a gate) must not hold the caller, a second ask must not start a second listing, and the names arrive once the listing ends.
void bundleListerOffThread() {
    struct Gate {
        std::mutex m;
        std::condition_variable cv;
        bool open = false;
        std::atomic<int> entered{0};
        void release() { { std::lock_guard<std::mutex> lk(m); open = true; } cv.notify_all(); }
    };
    auto gate = std::make_shared<Gate>();
    BundleLister lister([gate] {
        gate->entered.fetch_add(1);
        std::unique_lock<std::mutex> lk(gate->m);
        gate->cv.wait_for(lk, std::chrono::seconds(10), [&] { return gate->open; });
        return std::vector<std::string>{"a.foxsdr-bundle", "b.foxsdr-bundle"};
    }, false);
    const auto t0 = std::chrono::steady_clock::now();
    lister.ask();
    lister.ask();                                            // a second ask while one is running starts nothing
    std::vector<std::string> out;
    CHECK(!lister.take(out));                                // nothing yet: the listing is blocked
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 1500);                                        // the caller was never held by the blocked listing
    CHECK(lister.busy());
    for (int i = 0; i < 200 && gate->entered.load() == 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(gate->entered.load() == 1);                        // one listing only
    gate->release();
    for (int i = 0; i < 300 && !lister.take(out); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(out.size() == 2 && out[0] == "a.foxsdr-bundle");
    CHECK(!lister.busy());
    CHECK(!lister.take(out));                                // taken once only
    // a bounded run lists inline: the names are there at once
    BundleLister inl([] { return std::vector<std::string>{"x"}; }, true);
    inl.ask();
    std::vector<std::string> got;
    CHECK(inl.take(got) && got.size() == 1);
    // a listing that throws gives an empty list and frees the lister for the next ask
    BundleLister thrower([] () -> std::vector<std::string> { throw std::runtime_error("disk"); }, false);
    thrower.ask();
    std::vector<std::string> none{"stale"};
    for (int i = 0; i < 300 && !thrower.take(none); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(none.empty() && !thrower.busy());
    // a real folder through the same path
    const KeeperDirs d = freshDirs("lister");
    spit(d.exports / "foxsdr-settings-20261112-100000.foxsdr-bundle", "{}");
    BundleLister real([dir = d.exports] { return SettingsKeeper::listBundlesIn(dir); }, false);
    real.ask();
    std::vector<std::string> names;
    for (int i = 0; i < 300 && !real.take(names); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(names.size() == 1);
}

// THE BACKUP SHEET'S OTHER TWO LISTS (0.99.122): profiles and reset folders are read off the window thread too, and arrive later.
void backupFoldersOffThread() {
    struct Gate {
        std::mutex m;
        std::condition_variable cv;
        bool open = false;
        std::atomic<int> reads{0};
        std::thread::id readOn;
        void release() { { std::lock_guard<std::mutex> lk(m); open = true; } cv.notify_all(); }
    };
    auto gate = std::make_shared<Gate>();
    auto read = [gate] {
        gate->reads.fetch_add(1);
        std::unique_lock<std::mutex> lk(gate->m);
        gate->readOn = std::this_thread::get_id();
        gate->cv.wait_for(lk, std::chrono::seconds(4), [&] { return gate->open; });
        return BackupListing{{"a.foxsdr-bundle"}, {"Home desk", "Portable"}, {"20261216-010101"}};
    };
    {
        BackupFolders f(read, false);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(!f.refresh());                                 // nothing yet, and the caller was not held
        CHECK(!f.refresh());
        CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 1500);
        CHECK(f.shown().profiles.empty() && f.shown().resetStamps.empty());
        for (int i = 0; i < 200 && gate->reads.load() == 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        CHECK(gate->reads.load() == 1);                      // one read at a time
        gate->release();
        bool got = false;
        for (int i = 0; i < 300 && !got; ++i) { got = f.refresh(); if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); } }
        CHECK(got);
        { std::lock_guard<std::mutex> lk(gate->m); CHECK(gate->readOn != std::this_thread::get_id()); }
        CHECK(f.shown().profiles.size() == 2 && f.shown().resetStamps.size() == 1 && f.shown().bundles.size() == 1);   // the late answer is shown
        f.forgetProfile("Portable");
        CHECK(f.shown().profiles.size() == 1 && f.shown().profiles[0] == "Home desk");
    }
    // the page (and its reader) gone while a read is still out: the read finishes on its own and touches nothing of the page
    gate->open = false;
    { BackupFolders gone(read, false); CHECK(!gone.refresh()); }
    gate->release();
    // a bounded (scripted) run reads inline: the lists are there at once
    BackupFolders inl([] { return BackupListing{{}, {"x"}, {}}; }, true);
    CHECK(inl.refresh() && inl.shown().profiles.size() == 1);
    // the window reads neither list itself any more
    std::ifstream src(fs::path(__FILE__).parent_path().parent_path() / "lanek_publish.cpp", std::ios::binary);
    const std::string publish((std::istreambuf_iterator<char>(src)), std::istreambuf_iterator<char>());
    CHECK(publish.size() > 10000);
    CHECK(publish.find("keeper->profileNames()") == std::string::npos);
    CHECK(publish.find("keeper->resetStamps()") == std::string::npos);
}

// THE CHOSEN PROFILE WHILE A READ IS OUT (0.99.122): the first read that arrives after a save decides; a choice the person makes meanwhile stands. Driven through the calls the
// window makes (lanek_publish.cpp: saved, choose, forgetProfile, refresh, pick).
void backupProfileChoice() {
    struct Disk {
        std::mutex m;
        std::condition_variable cv;
        bool open = true;
        std::vector<std::string> names{"Alpha", "Bravo"};
        void set(bool o) { { std::lock_guard<std::mutex> lk(m); open = o; } cv.notify_all(); }
        void put(std::vector<std::string> n) { std::lock_guard<std::mutex> lk(m); names = std::move(n); }
    };
    auto disk = std::make_shared<Disk>();
    auto read = [disk] {
        std::unique_lock<std::mutex> lk(disk->m);
        disk->cv.wait_for(lk, std::chrono::seconds(4), [&] { return disk->open; });
        return BackupListing{{}, disk->names, {}};
    };
    auto arrive = [](BackupFolders& f) {
        for (int i = 0; i < 300; ++i) {
            if (f.refresh()) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    auto picked = [](const BackupFolders& f) {
        const int i = f.pick();
        return i >= 0 && i < static_cast<int>(f.shown().profiles.size()) ? f.shown().profiles[static_cast<std::size_t>(i)] : std::string();
    };
    // saved, and the read brings it: it is chosen
    {
        BackupFolders f(read, false);
        CHECK(arrive(f));
        disk->put({"Alpha", "Bravo", "Charlie"});
        f.saved("Charlie");
        CHECK(arrive(f) && picked(f) == "Charlie");
    }
    // saved and gone again before the read (the profile was deleted): the next choice stays through later reads
    {
        disk->put({"Alpha", "Bravo"});
        BackupFolders f(read, false);
        CHECK(arrive(f));
        disk->set(false);
        f.saved("Charlie");
        f.forgetProfile("Charlie");
        disk->set(true);
        CHECK(arrive(f));
        f.choose(1);
        CHECK(arrive(f) && picked(f) == "Bravo");
        CHECK(arrive(f) && picked(f) == "Bravo");
    }
    // a read that does not bring the saved name decides too: what the person chooses afterwards stays
    {
        disk->put({"Alpha", "Bravo"});
        BackupFolders f(read, false);
        CHECK(arrive(f));
        f.saved("Never there");
        CHECK(arrive(f) && f.pick() == -1);
        disk->put({"Alpha", "Bravo", "Never there"});   // the name turns up later (a sync): that read was not the one that decides
        CHECK(arrive(f) && f.pick() == -1);
        f.choose(0);
        CHECK(arrive(f) && picked(f) == "Alpha");
    }
    // a row chosen while the read after a save is still out wins over the saved name
    {
        disk->put({"Alpha", "Bravo"});
        BackupFolders f(read, false);
        CHECK(arrive(f));
        disk->set(false);
        disk->put({"Alpha", "Bravo", "Charlie"});
        f.saved("Charlie");
        CHECK(!f.refresh());
        f.choose(1);                                    // Bravo, on the list still shown
        disk->set(true);
        CHECK(arrive(f) && picked(f) == "Bravo");
    }
    // SAVING "Home" OVER "home" with the program's own files: the saved profile is the chosen one, under whatever spelling the file system kept
    {
        const KeeperDirs d = freshDirs("pickcase");
        SettingsKeeper k(d);
        std::string err;
        spit(d.settings / "config.json", "{}");
        CHECK(k.saveProfile("home", true, "1.0", err));
        BackupFolders f([d] { const SettingsKeeper r(d); return BackupListing{{}, r.profileNames(), {}}; }, true);
        CHECK(f.refresh());
        CHECK(k.saveProfile("Home", true, "1.0", err));
        f.saved("Home");
        CHECK(f.refresh());
        const std::vector<std::string> names = k.profileNames();
        for (const std::string& n : names) { std::printf("profile on disk after saving \"Home\" over \"home\": %s\n", n.c_str()); }
#ifdef _WIN32
        CHECK(names.size() == 1);
        CHECK(f.pick() == 0);
#else
        CHECK(names.size() == 2 && picked(f) == "Home");
#endif
    }
}

}  // namespace

int main() {
    g_base = fs::temp_directory_path() / ("sk-lanek-" + std::to_string(TEST_GETPID()));
    std::error_code ec;
    fs::remove_all(g_base, ec);
    fs::create_directories(g_base);
    rows();
    record();
    exportAndBackup();
    backupProfileChoice();
    importAndPending();
    profiles();
    reset();
    stamp();
    restoredSheet();
    bundleListerOffThread();
    backupFoldersOffThread();
    fs::remove_all(g_base, ec);
    return testSummary("test_slint_lanek_host");
}
