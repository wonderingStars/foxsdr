// test_engine_api_session.cpp - SESSIONS in a real Engine (0.99.121, lane RB1; src/engine/engine_session.cpp): the feature is INERT until it is switched on, then a recording, the rolling
// buffer with Save, and the player work through the ops and facts, with the radios' stand-in (the built-in generator) as the sound and a made-up aircraft as the map object.
//
//   I1  nothing switched on: no session state is made, no folder or file appears under the recordings folder, no thread is added, and no fact is published
//   B1  the buffer on: its folder appears, the radio is tapped and its sound lands in a chunk file; the made-up aircraft lands in the map file
//   B2  Save: the session is kept (a folder of its own, listed), the buffer carries on from empty, and the kept session's files are not touched
//   B3  the buffer off: the buffer's own files go (by its manifest), a kept session stays
//   R1  a recording of two radios: both radios are in the manifest; stop ends it
//   P1  open, play, seek, pause, a radio's sound is the player's while open and the radios' own sound is back when it is closed; the map objects of the player follow the position
//   P2  the refusals: a path as a session name, a session that is not there, no session open, an action that does not exist, save with the buffer off
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <thread>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#endif

#include "core/plugin_ui_port.hpp"
#include "wire_c_rig.hpp"

using namespace wirec_test;
using nlohmann::json;

namespace {

FoxCommand op(std::uint32_t o, std::int64_t a = 0) { return testing::cmd(o, 0.0, a, nullptr); }

json factJson(Rig& r, const char* name) {
    const std::string t = r.fact(name);
    if (t == "<absent>") { return json(); }
    return json::parse(t, nullptr, false);
}

template <class Pred>
bool waitFor(Rig& r, Pred p, int ms = 8000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        r.pass(1);
        if (p()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return p();
}

int threadCount() {
#if defined(_WIN32)
    HANDLE h = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (h == INVALID_HANDLE_VALUE) { return -1; }
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    int n = 0;
    const DWORD me = GetCurrentProcessId();
    if (Thread32First(h, &te)) {
        do { if (te.th32OwnerProcessID == me) { ++n; } } while (Thread32Next(h, &te));
    }
    CloseHandle(h);
    return n;
#else
    return 0;
#endif
}

fs::path recordings() {
    const char* root = std::getenv("USERPROFILE");
    return fs::path(root != nullptr ? root : ".") / "Documents" / "SDR-recordings";
}
fs::path sessionsDir() { return recordings() / "sessions"; }

int countFiles(const fs::path& dir, const char* ext = nullptr) {
    int n = 0;
    std::error_code ec;
    if (!fs::exists(dir, ec)) { return 0; }
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file() && (ext == nullptr || e.path().extension() == ext)) { ++n; }
    }
    return n;
}

void feedAircraft(Rig& r, double lat, const char* id = "ABC123") {
    auto f = std::make_shared<cascade::core::TrackFeed>();
    cascade::core::HostTrack h;
    std::snprintf(h.t.id, sizeof(h.t.id), "%s", id);
    std::snprintf(h.t.label, sizeof(h.t.label), "%s", id);
    h.t.latDeg = lat;
    h.t.lonDeg = -0.5;
    h.t.altM = 9000.0;
    h.t.courseDeg = 90.0;
    h.t.speedMps = 200.0;
    h.t.ageMs = 0;
    h.t.kind = CASCADE_TRACK_AIRCRAFT;
    h.plugin = "adsb";
    f->polled.push_back(h);
    cascade::engine::FrontEndFacts facts;
    facts.trackFeed = f;
    r.eng.setFrontEndFacts(std::move(facts));
}

std::string playJson(const std::string& action, const std::string& extra = std::string()) { return "{\"action\":\"" + action + "\"" + extra + "}"; }
std::int32_t playOp(Rig& r, const std::string& text, std::string* msg = nullptr) { return r.status(textOp(FOXAPP_OP_SESSION_PLAY, text), msg); }

// ---------------------------------------------------------------- I1
void testIdle(const fs::path& dir) {
    Rig r(dir);
    CHECK(r.status(op(FOXAPI_OP_RUN, 1)) == FOXAPI_OK);
    r.pass(20);
    // the engine's own start-up threads finish in their own time: take the count once it has held still for half a second, then ask that no thread is ADDED
    int threadsBefore = threadCount();
    for (int still = 0, guard = 0; still < 5 && guard < 100; ++guard) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const int now = threadCount();
        still = (now == threadsBefore) ? still + 1 : 0;
        threadsBefore = now;
    }
    for (int i = 0; i < 300; ++i) {
        feedAircraft(r, 51.0 + i * 1e-4);
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(!Access::sessionMade(r.eng));                         // I1: not even the state is made
    CHECK(!fs::exists(sessionsDir()));                           // no folder
    CHECK(countFiles(recordings()) == 0);                        // no file under the recordings folder at all
    CHECK(r.fact("session.state") == "<absent>");               // nothing published
    CHECK(r.fact("session.list") == "<absent>");
    CHECK(!Access::tapSet(r.eng, 1, 0) && !Access::tapSet(r.eng, 1, 1) && !Access::playbackSet(r.eng, 1));
    const int threadsAfter = threadCount();
    if (threadsAfter > threadsBefore) { std::printf("      threads before %d, after %d\n", threadsBefore, threadsAfter); }
    CHECK(threadsAfter <= threadsBefore);                        // no thread added
    // the two settings exist and are off
    CHECK(r.fact("wirec.session.buffer_on") == "0");
    CHECK(r.fact("wirec.session.buffer_min") == "15");
}

// ---------------------------------------------------------------- B1, B2, B3, P2 (buffer)
void testBuffer(const fs::path& dir) {
    Rig r(dir);
    CHECK(r.status(op(FOXAPI_OP_RUN, 1)) == FOXAPI_OK);
    std::string msg;
    CHECK(r.status(op(FOXAPP_OP_SESSION_SAVE), &msg) == FOXAPI_NO_CHANGE);   // P2: nothing to save, the buffer is off
    CHECK(r.status(setting("session.buffer_min", "3")) != FOXAPI_OK);          // below the 5 minute floor: refused by the registry
    CHECK(r.status(setting("session.buffer_on", "1")) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { return Access::tapSet(r.eng, 1, 1); }));
    const fs::path bufDir = sessionsDir() / ".buffer";
    CHECK(fs::exists(bufDir));
    CHECK(!Access::tapSet(r.eng, 1, 0));                                         // not recording a session, only the buffer
    json st = factJson(r, "session.state");
    CHECK(st.is_object() && st["buf"]["on"].get<bool>());
    // sound and an aircraft for a few seconds
    const auto t0 = std::chrono::steady_clock::now();
    int i = 0;
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(3500)) { feedAircraft(r, 51.0 + 0.001 * i++); r.pass(1); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
    CHECK(countFiles(bufDir, ".wav") >= 1);
    CHECK(countFiles(bufDir, ".jsonl") >= 1);
    CHECK(fs::exists(bufDir / "session.json"));

    // B2: Save
    CHECK(r.status(op(FOXAPP_OP_SESSION_SAVE)) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { const json s = factJson(r, "session.state"); return s.is_object() && s["buf"]["save"] == "done"; }));
    json lst = factJson(r, "session.list");
    CHECK(lst.is_array() && lst.size() == 1);
    std::string savedId;
    if (lst.is_array() && lst.size() == 1) { savedId = lst[0]["id"].get<std::string>(); CHECK(lst[0]["ok"].get<bool>()); CHECK(lst[0]["len_ms"].get<long long>() > 1000); CHECK(lst[0]["objects"].get<int>() >= 1); }
    const fs::path kept = sessionsDir() / savedId;
    CHECK(!savedId.empty() && fs::exists(kept / "session.json"));
    const int keptWavs = countFiles(kept, ".wav");
    CHECK(keptWavs >= 1);
    CHECK(fs::exists(bufDir));                                                  // the buffer carries on...
    CHECK(waitFor(r, [&] { return countFiles(bufDir, ".wav") <= 1; }));         // ...from empty (at most the chunk just opened)
    CHECK(Access::tapSet(r.eng, 1, 1));

    // B3: the buffer off: its files go, the kept session stays
    CHECK(r.status(setting("session.buffer_on", "0")) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { return !Access::tapSet(r.eng, 1, 1); }));
    CHECK(countFiles(bufDir, ".wav") == 0 && countFiles(bufDir, ".jsonl") == 0);
    CHECK(countFiles(kept, ".wav") == keptWavs);
    CHECK(fs::exists(kept / "session.json"));

    // P2: the refusals
    CHECK(playOp(r, playJson("open", ",\"id\":\"..\\\\x\"")) == FOXAPI_BAD_ARGUMENT);
    CHECK(playOp(r, playJson("open", ",\"id\":\"../x\"")) == FOXAPI_BAD_ARGUMENT);
    CHECK(playOp(r, playJson("open", ",\"id\":\".buffer\"")) == FOXAPI_BAD_ARGUMENT);
    CHECK(playOp(r, playJson("open", ",\"id\":\"20200101_000000\"")) == FOXAPI_FAILED);
    CHECK(playOp(r, playJson("play")) == FOXAPI_NO_CHANGE);                      // none open
    CHECK(playOp(r, "not json") == FOXAPI_BAD_ARGUMENT);
    CHECK(playOp(r, playJson("open", ",\"id\":\"" + savedId + "\"")) == FOXAPI_OK);
    CHECK(playOp(r, playJson("dance")) == FOXAPI_BAD_ARGUMENT);
    CHECK(playOp(r, playJson("close")) == FOXAPI_OK);
}

// ---------------------------------------------------------------- R1, P1
void testRecordAndPlay(const fs::path& dir) {
    Rig r(dir);
    CHECK(r.status(op(FOXAPI_OP_RUN, 1)) == FOXAPI_OK);
    FoxCommand add = op(FOXAPI_OP_RADIO_ADD, 2);                                 // a second stand-in radio (the built-in generator), running
    add.ival[1] = 1;
    CHECK(r.status(add) == FOXAPI_OK);
    CHECK(r.status(op(FOXAPP_OP_SESSION_RECORD, 0)) == FOXAPI_NO_CHANGE);       // nothing to stop
    CHECK(r.status(op(FOXAPP_OP_SESSION_RECORD, 1)) == FOXAPI_OK);
    CHECK(r.status(op(FOXAPP_OP_SESSION_RECORD, 1)) == FOXAPI_NO_CHANGE);       // already
    CHECK(waitFor(r, [&] { return Access::tapSet(r.eng, 1, 0) && Access::tapSet(r.eng, 2, 0); }));
    CHECK(!Access::tapSet(r.eng, 1, 1));                                         // the buffer is not on
    const auto t0 = std::chrono::steady_clock::now();
    int i = 0;
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(4000)) { feedAircraft(r, 51.0 + 0.001 * i++); r.pass(1); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
    CHECK(r.status(op(FOXAPP_OP_SESSION_RECORD, 0)) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { return !Access::tapSet(r.eng, 1, 0) && !Access::tapSet(r.eng, 2, 0); }));
    CHECK(waitFor(r, [&] { const json l = factJson(r, "session.list"); return l.is_array() && l.size() == 1; }));
    const json lst = factJson(r, "session.list");
    std::string id;
    if (lst.is_array() && lst.size() == 1) {
        id = lst[0]["id"].get<std::string>();
        CHECK(lst[0]["ok"].get<bool>());
        CHECK(lst[0]["radios"].size() == 2);                                     // R1: both radios are in the manifest
        CHECK(lst[0]["len_ms"].get<long long>() > 2500);
        CHECK(lst[0]["objects"].get<int>() >= 1);
    }
    CHECK(countFiles(sessionsDir() / id, ".wav") >= 2);

    // P1: the player
    CHECK(!Access::playbackSet(r.eng, 1));
    CHECK(playOp(r, playJson("open", ",\"id\":\"" + id + "\"")) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { return Access::playbackSet(r.eng, 1) && Access::playbackSet(r.eng, 2); }));   // the radios' sound is the session's (and silence on the other)
    json pl = factJson(r, "session.play");
    CHECK(pl.is_object() && pl["open"].get<bool>() && !pl["playing"].get<bool>());
    CHECK(playOp(r, playJson("seek", ",\"t_ms\":1500")) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { const json p = factJson(r, "session.play"); return p.is_object() && std::llabs(p["pos_ms"].get<long long>() - 1500) < 400; }));
    CHECK(playOp(r, playJson("play")) == FOXAPI_OK);
    long long p0 = -1;
    CHECK(waitFor(r, [&] { const json p = factJson(r, "session.play"); if (!p.is_object()) { return false; } p0 = p["pos_ms"].get<long long>(); return p["playing"].get<bool>() && p0 > 1700; }));
    // the recorded aircraft is on the player's map, at the latitude it had at the player's time (51 + 0.001 * the sample number at 20 ms a step: within a step or two)
    const json tr = factJson(r, "session.tracks");
    CHECK(tr.is_array() && tr.size() == 1);
    if (tr.is_array() && tr.size() == 1) {
        CHECK(tr[0]["id"] == "ABC123" && tr[0]["p"] == "adsb");
        const double lat = tr[0]["lat"].get<double>();
        CHECK(lat > 51.0 && lat < 51.3);
    }
    CHECK(playOp(r, playJson("pause")) == FOXAPI_OK);
    CHECK(playOp(r, playJson("seekf", ",\"f\":0.0")) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { const json p = factJson(r, "session.play"); return p.is_object() && p["pos_ms"].get<long long>() < 300 && !p["playing"].get<bool>(); }));
    CHECK(playOp(r, playJson("close")) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { return !Access::playbackSet(r.eng, 1) && !Access::playbackSet(r.eng, 2); }));   // the radios' own sound is back at once
    pl = factJson(r, "session.play");
    CHECK(pl.is_object() && !pl["open"].get<bool>());
    CHECK(factJson(r, "session.tracks").is_array() && factJson(r, "session.tracks").empty());
}

// ---------------------------------------------------------------- COST (not a check: a measurement, run only when FOXSDR_SESSION_MEASURE_S names the seconds each phase lasts)
// Two stand-in radios running, a made-up aircraft fed ten times a second; once with the buffer off, once with it on. Prints the process CPU as a share of one core, the working set, and the
// bytes the buffer holds on disk per minute and per radio.
struct Use { double cpuSec = 0.0; double wallSec = 0.0; std::size_t workingSet = 0; };
double processCpuSeconds() {
#if defined(_WIN32)
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) { return 0.0; }
    const auto ticks = [](const FILETIME& t) { return static_cast<double>((static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime) * 1e-7; };
    return ticks(k) + ticks(u);
#else
    return 0.0;
#endif
}
std::size_t workingSetBytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) { return static_cast<std::size_t>(pmc.WorkingSetSize); }
#endif
    return 0;
}
Use runPhase(Rig& r, int seconds) {
    Use u;
    const double c0 = processCpuSeconds();
    const auto t0 = std::chrono::steady_clock::now();
    int i = 0;
    while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(seconds)) {
        feedAircraft(r, 51.0 + 1e-5 * i++);
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    u.wallSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    u.cpuSec = processCpuSeconds() - c0;
    u.workingSet = workingSetBytes();
    return u;
}
void measureCost(const fs::path& dir, int seconds) {
    Rig r(dir);
    CHECK(r.status(op(FOXAPI_OP_RUN, 1)) == FOXAPI_OK);
    FoxCommand add = op(FOXAPI_OP_RADIO_ADD, 2);
    add.ival[1] = 1;
    CHECK(r.status(add) == FOXAPI_OK);
    r.pass(50);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    const Use off = runPhase(r, seconds);
    CHECK(r.status(setting("session.buffer_on", "1")) == FOXAPI_OK);
    CHECK(waitFor(r, [&] { return Access::tapSet(r.eng, 1, 1) && Access::tapSet(r.eng, 2, 1); }));
    const Use on = runPhase(r, seconds);
    std::uint64_t bytes = 0;
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(sessionsDir() / ".buffer", ec)) { if (e.is_regular_file()) { bytes += e.file_size(ec); } }
    const double minutes = on.wallSec / 60.0;
    std::printf("MEASURE two radios, one aircraft ten times a second, %d s a phase\n", seconds);
    std::printf("MEASURE buffer OFF: cpu %.3f s in %.1f s = %.2f %% of one core, working set %.1f MB\n", off.cpuSec, off.wallSec, 100.0 * off.cpuSec / off.wallSec, off.workingSet / 1048576.0);
    std::printf("MEASURE buffer ON : cpu %.3f s in %.1f s = %.2f %% of one core, working set %.1f MB\n", on.cpuSec, on.wallSec, 100.0 * on.cpuSec / on.wallSec, on.workingSet / 1048576.0);
    std::printf("MEASURE buffer ON : extra cpu %.2f %% of one core, extra working set %.1f MB\n", 100.0 * (on.cpuSec / on.wallSec - off.cpuSec / off.wallSec), (static_cast<double>(on.workingSet) - static_cast<double>(off.workingSet)) / 1048576.0);
    std::printf("MEASURE disk: %llu bytes in the buffer after %.1f s = %.2f MB a minute for the two radios = %.2f MB a minute a radio (sound and map together)\n", static_cast<unsigned long long>(bytes), on.wallSec,
                bytes / 1048576.0 / minutes, bytes / 1048576.0 / minutes / 2.0);
}

}  // namespace

int main() {
    engine_api_test::hermetic("session_engine");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path root = scratch("session");
    std::error_code ec;
    if (const char* m = std::getenv("FOXSDR_SESSION_MEASURE_S")) {
        const fs::path d = root / "measure";
        fs::create_directories(d, ec);
        measureCost(d, std::max(5, std::atoi(m)));
        fs::remove_all(root, ec);
        return check::finish("test_engine_api_session (measurement)");
    }
    for (int k = 0; k < 3; ++k) {
        if (const char* profile = std::getenv("USERPROFILE")) { fs::remove_all(profile, ec); }   // each part starts from an empty profile
        const fs::path d = root / std::to_string(k);
        fs::create_directories(d, ec);
        if (k == 0) { testIdle(d); } else if (k == 1) { testBuffer(d); } else { testRecordAndPlay(d); }
    }
    fs::remove_all(root, ec);
    return check::finish("test_engine_api_session");
}
