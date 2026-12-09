// test_engine_api_record_off_pass.cpp - THE PASS DOES NOT WAIT FOR THE RECORDINGS DISK (lane FR1, control-thread file work part 2).
//
//   D1  DAILY FOLDERS, an audio take: the day's folder (looked at, made and proved to be inside the recordings folder) is the open worker's work, not the pass's. With the disk
//       held, the Record is answered and the passes go on; when it is let go, the take lands in <recordings>/<today, UTC>/.
//   D2  DAILY FOLDERS, a rollover: the next file of a take that goes on is placed the same way.
//   D3  DAILY FOLDERS, a folder that cannot be made: the take, with a file-name template's own folder, keeps its default place.
//   S1  THE MULTIPLEX TAKE'S STOP and S2 THE IF TAKE'S STOP: finalising the file (flush, header patch, close) is the finisher's, as it is for the audio and I/Q takes. The stop is
//       answered while the close is still held, and the file's header is patched when the close is let go.
//
// THE HELD DISK is a gate in Engine::setDiskHookForTest (called immediately before the day's folder is touched) and in Recorder::setFinishHookForTest (called inside the close), with
// the real files, folders and WAV writer behind them. Nothing here is a time limit: the control thread of a stepped rig is this test's own thread, so a call that arrives on it is the
// pass doing the disk's work, and that is what fails. A worker's call is held until the test lets it go. (A limit in milliseconds measured the machine instead: a stop also waits
// for the DSP thread's lock, and that thread writes takes to the real disk.)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/recorder.hpp"
#ifndef _WIN32
#include <unistd.h>
#define _getpid getpid
#endif
#include "wire_a_rig.hpp"

using namespace wire_a_rig;

namespace {

fs::path g_dir;

// The stand-in disk. A worker that calls hold() stays until release(); the pass (the thread that made the gate) is not held but remembered, and so is a worker nobody let go in 60 s
// (a pass waiting for that worker would never reach release()).
struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    const std::thread::id pass = std::this_thread::get_id();
    std::atomic<int> entered{0};
    std::atomic<bool> onPass{false};
    std::atomic<bool> gaveUp{false};
    void hold() {
        if (std::this_thread::get_id() == pass) {
            onPass = true;
            return;
        }
        ++entered;
        std::unique_lock<std::mutex> lk(m);
        if (!cv.wait_for(lk, std::chrono::seconds(60), [this] { return open; })) { gaveUp = true; }
    }
    void release() {
        { std::lock_guard<std::mutex> lk(m); open = true; }
        cv.notify_all();
    }
    void shut() {
        std::lock_guard<std::mutex> lk(m);
        open = false;
        entered = 0;
        onPass = false;
        gaveUp = false;
    }
};
Gate g_gate;   // (the finish hook is a plain function pointer)

void heldDisk() { g_gate.hold(); }
void heldClose(std::FILE*) { g_gate.hold(); }

std::vector<fs::path> wavsUnder(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    if (!fs::exists(dir, ec)) { return out; }
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file() && e.path().extension() == ".wav") { out.push_back(e.path()); }
    }
    return out;
}

std::string today() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[16];
    std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
    return buf;
}

// True when the WAV's data size field says what the file holds: the close has landed.
bool headerPatched(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    const std::vector<unsigned char> v((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (v.size() <= 44) { return false; }
    const std::uint32_t data = static_cast<std::uint32_t>(v[40]) | (static_cast<std::uint32_t>(v[41]) << 8) | (static_cast<std::uint32_t>(v[42]) << 16) | (static_cast<std::uint32_t>(v[43]) << 24);
    return data == static_cast<std::uint32_t>(v.size() - 44);
}

void dailyOn(Rig& r) {
    const std::string s1 = R"({"style":1,"utc":true})";
    CHECK_EQ(r.send(testing::cmd(FOXAPP_OP_SET_RECORD_DAILY), &s1).status(), FOXAPI_OK);
}

void testDailyTake() {
    std::printf("D1: a take into the day's folder, with the disk held\n");
    const fs::path rec = g_dir / "rec1", user = g_dir / "user1";
    fs::create_directories(rec);
    Rig r(user, rec);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RUN, 0, 1)).status(), FOXAPI_OK);
    dailyOn(r);
    r.settle(300);
    g_gate.shut();
    Access::diskHook(r.eng, &heldDisk);
    const std::string day = today();
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RECORD_AUDIO, 0, 1)).status(), FOXAPI_OK);
    CHECK(r.until([] { return g_gate.entered.load() > 0 || g_gate.onPass.load(); }, 8000));
    r.settle(600);   // the passes go on while the disk is held
    CHECK(!g_gate.onPass.load() && !g_gate.gaveUp.load());
    CHECK(wavsUnder(rec).empty());
    g_gate.release();
    CHECK(r.until([&] { return !wavsUnder(rec).empty(); }, 15000));
    r.settle(600);
    Access::diskHook(r.eng, {});
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RECORD_AUDIO, 0, 0)).status(), FOXAPI_OK);
    r.settle(700);
    const std::vector<fs::path> w = wavsUnder(rec);
    CHECK_EQ(w.size(), std::size_t(1));
    if (!w.empty()) {
        CHECK(w[0].parent_path().filename().string() == day || w[0].parent_path().filename().string() == today());
        CHECK(r.until([&] { return headerPatched(w[0]); }, 10000));
    }
}

void testDailyRollover() {
    std::printf("D2: a take that goes on into a new file, in the day's folder, with the disk held\n");
    const fs::path rec = g_dir / "rec2", user = g_dir / "user2";
    fs::create_directories(rec);
    Rig r(user, rec);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RUN, 0, 1)).status(), FOXAPI_OK);
    dailyOn(r);
    // 0.1 MB of samples: about a second of 48 kHz 16-bit audio.
    CHECK_EQ(r.send(testing::cmd(FOXAPP_OP_WIREC_SETTING, 0.0, 0, "rec.roll_mb\x1F" "0.1")).status(), FOXAPI_OK);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RECORD_AUDIO, 0, 1)).status(), FOXAPI_OK);
    CHECK(r.until([&] { return !wavsUnder(rec).empty(); }, 8000));
    g_gate.shut();
    Access::diskHook(r.eng, &heldDisk);
    CHECK(r.until([] { return g_gate.entered.load() > 0 || g_gate.onPass.load(); }, 15000));   // the next file has been asked for
    r.settle(600);
    CHECK(!g_gate.onPass.load() && !g_gate.gaveUp.load());
    CHECK_EQ(wavsUnder(rec).size(), std::size_t(1));
    g_gate.release();
    CHECK(r.until([&] { return wavsUnder(rec).size() >= 2; }, 20000));
    Access::diskHook(r.eng, {});
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RECORD_AUDIO, 0, 0)).status(), FOXAPI_OK);
    r.settle(3500);   // (an open of a next file that was out when the take stopped has come back and been removed)
    for (const fs::path& p : wavsUnder(rec)) {
        CHECK(p.parent_path().filename().string() == today());
    }
    // The size is kept in the process's own settings folder, not the rig's: left on, a later section's take would roll over too, once it ran for a second.
    CHECK_EQ(r.send(testing::cmd(FOXAPP_OP_WIREC_SETTING, 0.0, 0, "rec.roll_mb\x1F" "0")).status(), FOXAPI_OK);
}

// The folder is made after the take is named, so a folder that cannot be made must move the whole name, a template's own folders with it, back to the recordings folder.
void testDailyBlocked() {
    std::printf("D3: a day's folder that cannot be made (a file is in the way): the take keeps its default place\n");
    const fs::path rec = g_dir / "rec3", user = g_dir / "user3";
    fs::create_directories(rec);
    std::ofstream(rec / today()) << "x";
    Rig r(user, rec);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RUN, 0, 1)).status(), FOXAPI_OK);
    dailyOn(r);
    CHECK_EQ(r.send(testing::cmd(FOXAPP_OP_SET_RECORD_NAME, 0.0, 0, "own/{year}")).status(), FOXAPI_OK);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RECORD_AUDIO, 0, 1)).status(), FOXAPI_OK);
    CHECK(r.until([&] { return !wavsUnder(rec).empty(); }, 8000));
    r.settle(500);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RECORD_AUDIO, 0, 0)).status(), FOXAPI_OK);
    r.settle(700);
    const std::vector<fs::path> w = wavsUnder(rec);
    CHECK_EQ(w.size(), std::size_t(1));
    if (!w.empty()) { CHECK(w[0].parent_path() == rec / "own"); }
    CHECK(fs::is_regular_file(rec / today()));   // what was in the way is left alone
}

void testStop(std::uint32_t op, const char* title, const char* tag, const char* prefix) {
    std::printf("%s\n", title);
    const fs::path rec = g_dir / (std::string("rec_") + tag), user = g_dir / (std::string("user_") + tag);
    fs::create_directories(rec);
    Rig r(user, rec);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RUN, 0, 1)).status(), FOXAPI_OK);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_WFM)).status(), FOXAPI_OK);
    r.settle(500);
    CHECK_EQ(r.send(testing::cmd(op, 0.0, 1)).status(), FOXAPI_OK);
    r.settle(1200);
    g_gate.shut();
    cascade::core::Recorder::setFinishHookForTest(&heldClose);
    CHECK_EQ(r.send(testing::cmd(op, 0.0, 0)).status(), FOXAPI_OK);
    CHECK(r.until([] { return g_gate.entered.load() > 0 || g_gate.onPass.load(); }, 8000));
    r.settle(300);
    CHECK(!g_gate.onPass.load() && !g_gate.gaveUp.load());   // the stop was answered, and the passes ran, with the close still held
    const std::vector<fs::path> w = wavsUnder(rec);
    CHECK_EQ(w.size(), std::size_t(1));
    if (!w.empty()) {
        CHECK(w[0].filename().string().rfind(prefix, 0) == 0);
        CHECK(!headerPatched(w[0]));
        g_gate.release();
        CHECK(r.until([&] { return headerPatched(w[0]); }, 10000));
    }
    g_gate.release();
    cascade::core::Recorder::setFinishHookForTest(nullptr);
}

}  // namespace

int main() {
    engine_api_test::hermetic("record_off_pass");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // That scratch profile is named by the process id and nothing removes it: a run that is given a used id would start with an earlier run's settings (a file-name template, say).
    if (const char* profile = std::getenv("APPDATA"); profile != nullptr && std::string(profile).find("foxsdr_engine_api_record_off_pass_") != std::string::npos) {
        std::error_code gone;
        fs::remove_all(profile, gone);
    }
    g_dir =fs::temp_directory_path() / ("foxsdr_record_off_pass_" + std::to_string(::_getpid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    testDailyTake();
    testDailyRollover();
    testDailyBlocked();
    testStop(FOXAPP_OP_MPX_RECORD, "S1: the multiplex take's stop, with the close held", "mpx", "mpx_");
    testStop(FOXAPP_OP_IF_RECORD, "S2: the IF take's stop, with the close held", "if", "if_");
    fs::remove_all(g_dir, ec);
    return check::finish("test_engine_api_record_off_pass");
}
