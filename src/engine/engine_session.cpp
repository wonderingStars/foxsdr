// engine_session.cpp - SESSIONS in the engine (0.99.121, lane RB1): record sound and map together, the buffer ("keep the last N minutes"), and the player.
//
//   ops      block 0x8C00-0x8C0F (FOXAPP_OP_SESSION_*, core/app_commands.hpp). The buffer's switch and length are two settings of the recording registry (session.buffer_on,
//            session.buffer_min: wirec.json), set with the ordinary WIREC_SETTING; this file's pump follows them.
//   facts    session.state, session.list, session.play, session.tracks (LOCAL: a person's own recordings). Nothing here names a path.
//   pump     once a pass (pumpSession): starts and stops the buffer to follow its switch, hands each radio that makes sound a tap into each running writer, hands the writers the
//            tracks the front end polled (a quarter of a second apart), moves a stopped writer out of the way, and keeps the player's radios, lead and facts current.
//
// WHEN NOTHING IS ON, NOTHING IS HERE: no writer, no thread, no file, no folder. The engine holds one empty shared pointer; the pass reads one setting and returns. The pipeline holds
// three null pointers. A SessionRt is made by the first thing a person does (a list, a record, the buffer's switch).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/pipeline.hpp"
#include "core/session_format.hpp"
#include "core/session_player.hpp"
#include "core/session_writer.hpp"
#include "engine/engine.hpp"
#include "engine/wire_c.hpp"
#include "sink/audio_out.hpp"

namespace cascade::engine {

namespace ss = cascade::core::session;
namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace {

constexpr int kRec = 0;
constexpr int kBuf = 1;

struct Att {
    cascade::core::Pipeline* pipeline = nullptr;
    std::shared_ptr<ss::SoundTap> tap[2];
};

struct SessionRt {
    std::unique_ptr<ss::SessionWriter> w[2];
    std::string recId;                       // the folder name of the recording under way
    std::string stopWhy[2];                  // why a writer ended on its own ("low_disk", "disk_error"), kept until the person acts
    bool bufLatchedOff = false;              // the buffer stopped on its own: it stays stopped until the switch is turned off and on
    bool bufOnSeen = false;
    std::map<int, Att> att;
    std::unique_ptr<ss::SessionPlayer> player;
    std::string playId;
    std::vector<ss::Summary> list;
    bool listDirty = true;
    std::string saveWord;                    // "", "working", "done", "failed"
    std::string savedId;
    std::int64_t lastPushMs = 0, lastFactMs = 0;
    std::string stateJson, listJson, playJson, tracksJson;
    std::string lastSig;
    std::int64_t recStartMs = 0;
    std::uint64_t seenSaves = 0;
};

std::int64_t steadyMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::string dump(const Json& j) { return j.dump(-1, ' ', false, Json::error_handler_t::replace); }

}  // namespace

static SessionRt* sessRt(Engine& e, std::shared_ptr<void>& slot, bool create) {
    (void)e;
    if (!slot && create) { slot = std::make_shared<SessionRt>(); }
    return static_cast<SessionRt*>(slot.get());
}

// ============================================================ the radios' taps ============================================================
void Engine::sessionReconcile() {
    SessionRt* rt = sessRt(*this, sessionRt_, false);
    if (rt == nullptr) { return; }
    const bool any = rt->w[kRec] != nullptr || rt->w[kBuf] != nullptr;
    // a radio that is gone, or nothing left to write: its taps are let go (a radio that is gone has no pipeline to touch; nothing is written to it)
    for (auto it = rt->att.begin(); it != rt->att.end();) {
        const std::uint32_t n = static_cast<std::uint32_t>(it->first);
        const bool live = receiverLive(n) && it->second.pipeline == &receivers_[n - 1u]->pipeline_;
        if (!any || !live) {
            for (int s = 0; s < 2; ++s) {
                if (live && it->second.tap[s]) { it->second.pipeline->setSessionTap(s, nullptr); }
                if (rt->w[s]) { rt->w[s]->detachRadio(it->first); }
            }
            it = rt->att.erase(it);
        } else {
            ++it;
        }
    }
    if (!any) { return; }
    for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) {
        if (!receiverLive(n)) { continue; }
        Receiver& r = *receivers_[n - 1u];
        cascade::core::Pipeline& p = r.pipeline_;
        // A RADIO THAT MAKES SOUND: it plays (its route is not "none") and is not muted. A radio that only feeds a plugin (an ADS-B receiver) is not recorded.
        const bool audible = r.audioRoute_ != cascade::sink::AudioOut::kRouteNone && !p.audioMuted();
        Att& a = rt->att[static_cast<int>(n)];
        if (a.pipeline != &p) { a = Att{}; a.pipeline = &p; }   // a radio made again in the same slot
        for (int s = 0; s < 2; ++s) {
            ss::SessionWriter* w = rt->w[s].get();
            if (w == nullptr || !w->running()) {
                if (a.tap[s]) { p.setSessionTap(s, nullptr); a.tap[s].reset(); }
                continue;
            }
            if (audible) {
                if (!a.tap[s]) { a.tap[s] = w->attachRadio(static_cast<int>(n)); }
                if (a.tap[s] && p.sessionTap(s) != a.tap[s].get()) { p.setSessionTap(s, a.tap[s].get()); }
            } else if (a.tap[s]) {
                p.setSessionTap(s, nullptr);
                w->detachRadio(static_cast<int>(n));
                a.tap[s].reset();
            }
        }
    }
}

// ============================================================ the pass ============================================================
static std::string recFolderOf(const std::string& recordDir, const std::string& name) { return (fs::path(recordDir) / ss::kSessionsFolder / name).string(); }

void Engine::pumpSession() {
    SessionRt* rt = sessRt(*this, sessionRt_, false);
    wirec::State& ws = wireC();
    const bool bufOn = ws.settings().getBool("session.buffer_on");
    if (rt == nullptr && !bufOn) { return; }   // THE IDLE PATH: one setting read
    if (rt == nullptr) { rt = sessRt(*this, sessionRt_, true); }
    const std::int64_t now = ss::systemNowMs();

    // ---- the buffer follows its switch
    if (!bufOn) {
        rt->bufLatchedOff = false;
        if (rt->w[kBuf]) {
            rt->w[kBuf]->stop(true);   // switched off: what it kept is thrown away, by the exact paths its manifest names
            rt->w[kBuf].reset();
            sessionReconcile();
            rt->saveWord.clear();
            ++wireCVersion_;
        }
        rt->stopWhy[kBuf].clear();
    } else if (!rt->w[kBuf] && !rt->bufLatchedOff && !recordDir_.empty()) {
        ss::WriterConfig c;
        c.folder = (fs::path(recordDir_) / ss::kSessionsFolder / ss::kBufferFolder).string();
        c.buffer = true;
        c.bufferMinutes = static_cast<int>(ws.settings().getInt("session.buffer_min"));
        auto w = std::make_unique<ss::SessionWriter>(c);
        std::string err;
        if (w->start(err)) {
            rt->w[kBuf] = std::move(w);
            rt->stopWhy[kBuf].clear();
        } else {
            rt->stopWhy[kBuf] = w->stopReason() != ss::StopReason::None ? ss::stopReasonWord(w->stopReason()) : "disk_error";
            rt->bufLatchedOff = true;
        }
        ++wireCVersion_;
    }
    if (rt->w[kBuf]) { rt->w[kBuf]->setBufferMinutes(static_cast<int>(ws.settings().getInt("session.buffer_min"))); }

    // ---- a writer that stopped by itself (the disk): its radios are let go, the reason kept, the list refreshed
    for (int s = 0; s < 2; ++s) {
        if (rt->w[s] && !rt->w[s]->running() && rt->w[s]->stopReason() != ss::StopReason::None) {
            rt->stopWhy[s] = ss::stopReasonWord(rt->w[s]->stopReason());
            rt->w[s]->stop(false);
            rt->w[s].reset();
            if (s == kBuf) { rt->bufLatchedOff = true; }
            rt->listDirty = true;
            ++wireCVersion_;
        }
    }
    sessionReconcile();

    // ---- the map objects, a quarter of a second apart
    if ((rt->w[kRec] || rt->w[kBuf]) && now - rt->lastPushMs >= 250) {
        rt->lastPushMs = now;
        const std::shared_ptr<const TrackFeed> feed = trackFeed();
        if (feed != nullptr && !feed->polled.empty()) {
            for (int s = 0; s < 2; ++s) { if (rt->w[s] && rt->w[s]->running()) { rt->w[s]->pushTracks(feed->polled); } }
        }
    }

    // ---- a Save under way
    if (rt->w[kBuf]) {
        const auto st = rt->w[kBuf]->saveState();
        const char* word = st == ss::SessionWriter::SaveState::Working ? "working" : st == ss::SessionWriter::SaveState::Done ? "done" : st == ss::SessionWriter::SaveState::Failed ? "failed" : "";
        if (rt->saveWord != word) {
            rt->saveWord = word;
            if (st == ss::SessionWriter::SaveState::Done) {
                rt->savedId = fs::path(rt->w[kBuf]->savedFolder()).filename().string();
                rt->listDirty = true;
            }
            ++wireCVersion_;
        }
    }

    // ---- the player
    if (rt->player && rt->player->isOpen()) {
        std::uint32_t carrier = 0;
        for (std::uint32_t n = 1; n <= kMaxReceivers && carrier == 0; ++n) {
            if (receiverLive(n) && receivers_[n - 1u]->audioRoute_ != cascade::sink::AudioOut::kRouteNone) { carrier = n; }
        }
        for (std::uint32_t n = 1; n <= kMaxReceivers && carrier == 0; ++n) { if (receiverLive(n)) { carrier = n; } }
        for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) {
            if (!receiverLive(n)) { continue; }
            cascade::core::Pipeline& p = receivers_[n - 1u]->pipeline_;
            if (p.playbackFeed() != rt->player.get() || p.playbackCarrier() != (n == carrier)) { p.setPlayback(rt->player.get(), n == carrier); }
            if (n == carrier) { rt->player->setLeadMs(p.soundLeadMs()); }
        }
    }

    if (rt->listDirty) {
        rt->listDirty = false;
        rt->list = ss::listSessions(recordDir_);
        ++wireCVersion_;
    }

    // ---- the facts, rebuilt when something moved (the player's position about five times a second while it plays)
    Json st = Json::object();
    {
        Json rec = Json::object();
        rec["on"] = rt->w[kRec] != nullptr;
        if (rt->w[kRec]) {
            const ss::WriterStats s = rt->w[kRec]->stats();
            rec["held_s"] = s.heldMs / 1000;
            rec["records"] = s.records;
            rec["dropped"] = s.droppedFrames;
            rec["id"] = rt->recId;
        }
        rec["stopped"] = rt->stopWhy[kRec];
        st["rec"] = rec;
        Json buf = Json::object();
        buf["on"] = rt->w[kBuf] != nullptr;
        buf["wanted"] = bufOn;
        buf["min"] = ws.settings().getInt("session.buffer_min");
        if (rt->w[kBuf]) {
            const ss::WriterStats s = rt->w[kBuf]->stats();
            buf["held_s"] = s.heldMs / 1000;
            buf["dropped"] = s.droppedFrames;
        }
        buf["stopped"] = rt->stopWhy[kBuf];
        buf["save"] = rt->saveWord;
        buf["saved"] = rt->savedId;
        st["buf"] = buf;
    }
    rt->stateJson = dump(st);
    {
        Json l = Json::array();
        for (const ss::Summary& s : rt->list) {
            Json o = Json::object();
            o["id"] = s.id;
            o["ok"] = s.ok;
            o["start_ms"] = s.startMs;
            o["len_ms"] = s.lengthMs;
            o["radios"] = s.radios;
            o["objects"] = s.objects;
            l.push_back(std::move(o));
        }
        rt->listJson = dump(l);
    }
    if (rt->player && rt->player->isOpen()) {
        ss::SessionPlayer& pl = *rt->player;
        Json o = Json::object();
        o["open"] = true;
        o["id"] = rt->playId;
        o["playing"] = pl.playing();
        o["at_end"] = pl.atEnd();
        o["start_ms"] = pl.startMs();
        o["len_ms"] = pl.lengthMs();
        o["pos_ms"] = pl.positionMs() - pl.startMs();
        o["radio"] = pl.soundRadio();
        o["radios"] = pl.radios();
        rt->playJson = dump(o);
        Json t = Json::array();
        if (const auto snap = pl.tracks()) {
            for (const ss::TrackRec& r : *snap) {
                const CascadeTrack& c = r.track.t;
                Json x = Json::object();
                x["p"] = r.track.plugin;
                x["id"] = std::string(c.id, strnlen(c.id, CASCADE_TRACK_ID_CHARS));
                x["l"] = std::string(c.label, strnlen(c.label, CASCADE_TRACK_LABEL_CHARS));
                x["kd"] = c.kind;
                x["fl"] = c.flags;
                auto num = [](double v) { return std::isfinite(v) ? Json(v) : Json(nullptr); };
                x["lat"] = num(c.latDeg); x["lon"] = num(c.lonDeg); x["alt"] = num(c.altM); x["crs"] = num(c.courseDeg); x["spd"] = num(c.speedMps);
                x["age"] = c.ageMs;
                t.push_back(std::move(x));
            }
        }
        rt->tracksJson = dump(t);
    } else {
        rt->playJson = "{\"open\":false}";
        rt->tracksJson = "[]";
    }
    const std::string sig = rt->stateJson + rt->listJson + (rt->player && rt->player->isOpen() ? (rt->player->playing() ? std::to_string(now / 200) : std::string("p")) + rt->playJson : rt->playJson);
    if (sig != rt->lastSig) { rt->lastSig = sig; ++wireCVersion_; }
}

void Engine::sessionFacts(const std::function<void(const std::string&, const std::string&)>& put) const {
    const SessionRt* rt = static_cast<const SessionRt*>(sessionRt_.get());
    if (rt == nullptr || rt->stateJson.empty()) { return; }
    put("session.state", rt->stateJson);
    put("session.list", rt->listJson);
    put("session.play", rt->playJson);
    put("session.tracks", rt->tracksJson);
}

void Engine::sessionShutdown() {
    SessionRt* rt = sessRt(*this, sessionRt_, false);
    if (rt == nullptr) { return; }
    for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) {
        if (!receiverLive(n)) { continue; }
        cascade::core::Pipeline& p = receivers_[n - 1u]->pipeline_;
        p.setSessionTap(0, nullptr);
        p.setSessionTap(1, nullptr);
        p.setPlayback(nullptr, false);
    }
    rt->att.clear();
    for (int s = 0; s < 2; ++s) { if (rt->w[s]) { rt->w[s]->stop(false); rt->w[s].reset(); } }   // the buffer keeps its files: the next start adopts them
    if (rt->player) { rt->player->close(); rt->player.reset(); }
}

// ============================================================ the ops ============================================================
FoxCommandResult Engine::applySession(const FoxCommand& c, const std::string& text, FoxCommandResult res) {
    const auto refuse = [&res](std::int32_t status, const char* why) {
        res.status = status;
        res.flags |= FOXAPI_RESULT_REFUSED;
        std::snprintf(res.message, sizeof(res.message), "%s", why);
        return res;
    };
    SessionRt* rt = sessRt(*this, sessionRt_, true);
    const std::int64_t now = ss::systemNowMs();
    switch (c.op) {
        case FOXAPP_OP_SESSION_RECORD: {
            if (c.ival[0] == 0) {
                if (!rt->w[kRec]) { return refuse(FOXAPI_NO_CHANGE, "no session is being recorded"); }
                rt->w[kRec]->stop(false);
                rt->w[kRec].reset();
                sessionReconcile();
                rt->listDirty = true;
                ++wireCVersion_;
                return res;
            }
            if (rt->w[kRec]) { return refuse(FOXAPI_NO_CHANGE, "a session is being recorded already"); }
            if (recordDir_.empty()) { return refuse(FOXAPI_FAILED, "there is no recordings folder"); }
            std::string name = ss::folderNameFor(now);
            for (int i = 2; fs::exists(fs::path(recordDir_) / ss::kSessionsFolder / name) && i < 100; ++i) { name = ss::folderNameFor(now) + "-" + std::to_string(i); }
            ss::WriterConfig cfg;
            cfg.folder = recFolderOf(recordDir_, name);
            auto w = std::make_unique<ss::SessionWriter>(cfg);
            std::string err;
            if (!w->start(err)) {
                rt->stopWhy[kRec] = w->stopReason() != ss::StopReason::None ? ss::stopReasonWord(w->stopReason()) : "disk_error";
                ++wireCVersion_;
                return refuse(FOXAPI_FAILED, err.c_str());
            }
            rt->w[kRec] = std::move(w);
            rt->recId = name;
            rt->stopWhy[kRec].clear();
            rt->recStartMs = now;
            sessionReconcile();
            ++wireCVersion_;
            return res;
        }
        case FOXAPP_OP_SESSION_SAVE: {
            if (!rt->w[kBuf]) { return refuse(FOXAPI_NO_CHANGE, "the buffer is off"); }
            if (rt->w[kBuf]->saveState() == ss::SessionWriter::SaveState::Working) { return refuse(FOXAPI_BUSY, "a save is under way"); }
            rt->w[kBuf]->requestSave(recFolderOf(recordDir_, ss::folderNameFor(now)));
            ++wireCVersion_;
            return res;
        }
        case FOXAPP_OP_SESSION_PLAY: {
            Json p = text.empty() ? Json::object() : Json::parse(text, nullptr, false);
            if (p.is_discarded() || !p.is_object()) { return refuse(FOXAPI_BAD_ARGUMENT, "the parameters are not a JSON object"); }
            const std::string action = p.value("action", std::string());
            if (action == "list") { rt->listDirty = true; ++wireCVersion_; return res; }
            if (action == "open") {
                const std::string id = p.value("id", std::string());
                if (id.empty() || id[0] == '.' || id.find_first_of("/\\") != std::string::npos) { return refuse(FOXAPI_BAD_ARGUMENT, "that is not a session"); }
                const std::string folder = recFolderOf(recordDir_, id);
                auto pl = std::make_unique<ss::SessionPlayer>();
                std::string err;
                if (!pl->open(folder, err)) { return refuse(FOXAPI_FAILED, err.c_str()); }
                if (rt->player) { rt->player->close(); }
                for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) { if (receiverLive(n)) { receivers_[n - 1u]->pipeline_.setPlayback(nullptr, false); } }
                rt->player = std::move(pl);
                rt->playId = id;
                ++wireCVersion_;
                return res;
            }
            if (!rt->player || !rt->player->isOpen()) { return refuse(FOXAPI_NO_CHANGE, "no session is open"); }
            if (action == "close") {
                for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) { if (receiverLive(n)) { receivers_[n - 1u]->pipeline_.setPlayback(nullptr, false); } }   // the radios' own sound is back at once
                rt->player->close();
                rt->player.reset();
                rt->playId.clear();
            } else if (action == "play") {
                rt->player->play();
            } else if (action == "pause") {
                rt->player->pause();
            } else if (action == "seek") {
                rt->player->seek(rt->player->startMs() + p.value("t_ms", static_cast<std::int64_t>(0)));
            } else if (action == "seekf") {
                rt->player->seekFraction(p.value("f", 0.0));
            } else if (action == "radio") {
                rt->player->setSoundRadio(p.value("radio", 0));
            } else {
                return refuse(FOXAPI_BAD_ARGUMENT, "no such action");
            }
            ++wireCVersion_;
            return res;
        }
        default:
            break;
    }
    return refuse(FOXAPI_UNSUPPORTED, "this build has no such operation");
}

}  // namespace cascade::engine
