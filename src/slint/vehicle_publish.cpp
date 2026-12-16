// vehicle_publish.cpp - vehicle_publish.hpp. This unit writes no log line: nothing about the notice may reach a log, and so none a report.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vehicle_publish.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <source_location>
#include <utility>

#include "core/app_commands.hpp"
#include "core/i18n.hpp"
#include "core/plugin_ui_data.hpp"
#include "core/utf8_text.hpp"
#include "kit_logic.hpp"
#include "mapicons_logic.hpp"
#include "plugin_kit.hpp"
#include "safe_text.hpp"

namespace foxsdr::slintvehicle {

namespace cmd = cascade::core::cmd;
using cascade::i18n::tr;

namespace {

constexpr double kMinSpanDeg = 0.02;
constexpr double kMaxSpanDeg = 300.0;
constexpr double kHomeSpanDeg = 1.0;      // the first view about the receiver: roughly 100 km across
constexpr double kZoomStep = 1.5;
constexpr double kHoldWaitS = 5.0;        // the engine confirms the receive-only hold within this, or the mode is left
constexpr std::size_t kMaxTargets = 300;
constexpr int kAircraftPx = 40;           // larger than the desk's: read from across a cab

// a name from the air or from a driver is not always UTF-8: it goes to the window through safe_text (a bad byte would end the program)
slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }

}  // namespace

Publisher::Publisher(MainWindow& ui, Env env)
    : ui_(ui), env_(std::move(env)), store_(settingsPathFor(env_.configPath)), gate_(store_), driver_(env_.api, env_.session) {}

std::string Publisher::today() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    if (localtime_s(&tm, &now) != 0) { return std::string("unknown"); }
#else
    if (localtime_r(&now, &tm) == nullptr) { return std::string("unknown"); }
#endif
    char buf[16];
    return std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm) > 0 ? std::string(buf) : std::string("unknown");
}

void Publisher::send(const FoxCommand& c) {
    FoxCommand one = c;
    FoxSubmitResult r{};
    r.structSize = sizeof(r);
    (void)env_.api->submit(env_.session, &one, 1, &r);
}

void Publisher::wire() {
    auto& m = ui_.global<VehicleModel>();
    m.on_tick_changed([this](bool on) {
        gate_.setTick(on);
        ui_.global<VehicleModel>().set_ticked(gate_.ticked());
    });
    m.on_confirm([this] {
        if (gate_.confirm(today(), env_.version) == GateState::On) { enter(atStart_); }
        publishGate();
    });
    m.on_cancel([this] {
        gate_.cancel();
        publishGate();
    });
    m.on_receive_clicked([this] {
        driver_.setReceive(!driver_.receiveWanted());
        ui_.global<VehicleModel>().set_receive_wanted(driver_.receiveWanted());
    });
    m.on_night_clicked([this] {
        Settings s = store_.get();
        s.night = !s.night;
        (void)store_.set(s);
        ui_.global<VehicleModel>().set_night(s.night);
        mapDirty_ = true;
        targetsSignature_.clear();
    });
    m.on_volume_step([this](int direction) { send(cmd::makeNum(FOXAPI_OP_SET_VOLUME, std::clamp(volume_ + 0.1 * direction, 0.0, 1.0))); });
    m.on_mute_clicked([this] { send(cmd::makeInt(FOXAPI_OP_SET_MUTED, muted_ ? 0 : 1)); });
    m.on_zoom_step([this](int steps) {
        spanDeg_ = std::clamp(spanDeg_ * std::pow(kZoomStep, -static_cast<double>(std::clamp(steps, -8, 8))), kMinSpanDeg, kMaxSpanDeg);
        viewChosen_ = true;
        mapDirty_ = true;
    });
    m.on_centre_clicked([this] {
        follow_ = true;
        viewChosen_ = false;
        mapDirty_ = true;
    });
    m.on_map_panned([this](float dx, float dy) {
        double lat = centreLat_, lon = centreLon_;
        map_.unproject(0.5 - static_cast<double>(dx), 0.5 - static_cast<double>(dy), lat, lon);
        if (!std::isfinite(lat) || !std::isfinite(lon)) { return; }
        centreLat_ = std::clamp(lat, -85.0, 85.0);
        centreLon_ = std::remainder(lon, 360.0);
        follow_ = false;
        viewChosen_ = true;
        mapDirty_ = true;
        map_.setView(centreLat_, centreLon_, spanDeg_);
    });
    m.on_autostart_clicked([this] {
        const bool now = autostartOn(*env_.autostart, env_.exePath);
        autostartTrouble_ = setAutostart(*env_.autostart, env_.exePath, !now) ? std::string() : std::string(tr("Windows would not change the start-up entry."));
        publishAutostart();
    });
    m.on_exit_clicked([this] { leave(); });
    m.set_notice(ss(tr(kNotice)));
    m.set_notice_line(ss(tr(kNoticeLine)));
    m.set_tick_label(ss(tr(kNoticeTick)));
}

void Publisher::publishGate() {
    auto& m = ui_.global<VehicleModel>();
    m.set_notice_open(gate_.state() == GateState::AskingNotice);
    m.set_ticked(gate_.ticked());
    m.set_active(gate_.state() == GateState::On);
}

void Publisher::request(bool atStart) {
    if (active() || noticeUp()) { return; }
    atStart_ = atStart;
    // the words are lettered afresh: the language may have changed since the wiring
    auto& m = ui_.global<VehicleModel>();
    m.set_notice(ss(tr(kNotice)));
    m.set_notice_line(ss(tr(kNoticeLine)));
    m.set_tick_label(ss(tr(kNoticeTick)));
    if (gate_.requestEnter() == GateState::On) { enter(atStart); }
    publishGate();
}

void Publisher::enter(bool atStart) {
    enteredAtS_ = -1.0;
    holdSeen_ = false;
    autostartTrouble_.clear();
    follow_ = true;
    viewChosen_ = false;
    spanDeg_ = 180.0;
    centreLat_ = 0.0;
    centreLon_ = 0.0;
    mapDirty_ = true;
    targetsSignature_.clear();
    driver_.enter(store_.get().radioId, atStart);
    auto& m = ui_.global<VehicleModel>();
    m.set_night(store_.get().night);
    m.set_receive_wanted(driver_.receiveWanted());
    m.set_status(ss(tr("STARTING")));
    m.set_status_tone(1);
    publishAutostart();
    if (env_.fullscreen) { env_.fullscreen(true); }
}

void Publisher::leave() {
    const bool was = active();
    if (was) { driver_.leave(); }
    gate_.leave();
    publishGate();
    if (was && env_.fullscreen) { env_.fullscreen(false); }
}

void Publisher::publishAutostart() {
    auto& m = ui_.global<VehicleModel>();
    std::string note = autostartTrouble_;
    bool enabled = true;
    if (env_.storeCopy) {
        enabled = false;
        note = tr("Start with Windows: in the Microsoft Store copy, use Windows Settings > Apps > Startup.");
    } else if (!env_.autostart->supported()) {
        enabled = false;
        note = tr("Start with Windows is not available on this system.");
    } else if (!autostartCommand(env_.exePath)) {
        enabled = false;
        note = tr("Start with Windows: this program's folder path is too long for a start-up entry.");
    }
    m.set_autostart_enabled(enabled);
    m.set_autostart_on(enabled && autostartOn(*env_.autostart, env_.exePath));
    m.set_autostart_note(ss(note));
}

bool Publisher::shortcut(const std::string& id) {
    if (noticeUp()) {   // nothing is worked from the keyboard under the notice; Esc closes it, as it closes every other box (0.99.122)
        if (id == "escape") { gate_.cancel(); publishGate(); }
        return true;
    }
    if (!active()) { return false; }
    if (id == "startStop") {
        driver_.setReceive(!driver_.receiveWanted());
        ui_.global<VehicleModel>().set_receive_wanted(driver_.receiveWanted());
        return true;
    }
    // the sound keys and the screenshot key keep their meaning; every other shortcut works on something the vehicle screen covers
    return !(id == "mute" || id == "volumeUp" || id == "volumeDown" || id == "screenshot");
}

void Publisher::tick(const FoxReceiverState& state, double nowS) {
    volume_ = state.volume;
    muted_ = (state.flags & FOXAPI_RX_MUTED) != 0u;
    if (!active()) { return; }
    if (enteredAtS_ < 0.0) { enteredAtS_ = nowS; }
    driver_.tick(nowS);
    // FAIL CLOSED: an engine that does not confirm the receive-only hold gives no vehicle mode
    if (!holdSeen_) {
        holdSeen_ = driver_.holdConfirmed();
        if (!holdSeen_ && nowS - enteredAtS_ > kHoldWaitS) {
            leave();
            return;
        }
    }
    if (!driver_.radioId().empty() && driver_.radioId() != store_.get().radioId) {
        Settings s = store_.get();
        s.radioId = driver_.radioId();
        (void)store_.set(s);
    }
    publishFigures(state);
    publishMap(state);
}

void Publisher::publishFigures(const FoxReceiverState& state) {
    auto& m = ui_.global<VehicleModel>();
    static const char* const kModes[] = {"", "NFM", "WFM", "AM", "DSB", "USB", "CW", "LSB", "RAW"};   // not-translated: mode names are radio vocabulary
    m.set_frequency(ss(cascade::core::formatText("%.4f MHz", state.tunedHz / 1.0e6)));
    m.set_mode(ss(state.demodMode < 9u ? std::string(kModes[state.demodMode]) : std::string()));
    m.set_source(ss(std::string(state.deviceName)));
    m.set_muted(muted_);
    m.set_volume(ss(cascade::core::formatText("%.0f %%", state.volume * 100.0)));
    m.set_receive_wanted(driver_.receiveWanted());
    std::string status;
    int tone = 0;
    switch (driver_.state()) {
        case WatchState::Receiving: status = tr("RECEIVING"); tone = 0; break;
        case WatchState::Starting: status = tr("STARTING"); tone = 1; break;
        case WatchState::Fault:
            status = driver_.attempts() > 0 ? cascade::core::formatText(tr("RECEIVE FAULT - TRYING AGAIN (%d)"), driver_.attempts()) : std::string(tr("RECEIVE FAULT - TRYING AGAIN"));
            tone = 1;
            break;
        case WatchState::Idle:
        case WatchState::Stopped: status = tr("RECEIVE STOPPED"); tone = 2; break;
    }
    m.set_status(ss(status));
    m.set_status_tone(tone);
}

void Publisher::publishMap(const FoxReceiverState& state) {
    auto& m = ui_.global<VehicleModel>();
    const int w = static_cast<int>(ui_.get_win_w());
    const int h = static_cast<int>(ui_.get_win_h());
    if (w < 64 || h < 64 || w > 8192 || h > 8192) { return; }
    const bool night = store_.get().night;
    const bool home = (state.flags & FOXAPI_RX_POSITION_SET) != 0u;

    // the targets any plugin with a map page has: what its own map page shows, all of them on one
    std::vector<const cascade::core::HostTrack*> mine;
    if (env_.kit != nullptr) {
        for (const cascade::core::HostTrack& t : env_.kit->tracks()) {
            if (t.t.kind == CASCADE_TRACK_SATELLITE) { continue; }   // an orbit is no help on a road or at sea
            if (!cascade::core::trackHasPosition(t.t) || !cascade::core::trackPresentation(t.t).visible) { continue; }
            if (foxsdr::slintkit::findMapPage(env_.kit->mapPages(), t.plugin) == nullptr) { continue; }
            mine.push_back(&t);
        }
    }

    // the view: about the receiver, and moving with it, until somebody pans; with no position, about the first target heard
    if (home && follow_) {
        if (!viewChosen_) { spanDeg_ = kHomeSpanDeg; viewChosen_ = true; mapDirty_ = true; }
        if (state.rxLatDeg != centreLat_ || state.rxLonDeg != centreLon_) {
            centreLat_ = state.rxLatDeg;
            centreLon_ = state.rxLonDeg;
            mapDirty_ = true;
        }
    } else if (!viewChosen_ && !mine.empty()) {
        centreLat_ = mine.front()->t.latDeg;
        centreLon_ = mine.front()->t.lonDeg;
        spanDeg_ = 4.0;
        viewChosen_ = true;
        mapDirty_ = true;
    }

    // the basemap plugin's tiles when one is attached, else the coastline
    if (env_.kit != nullptr) {
        auto& bm = env_.kit->basemap();
        const bool tiles = foxsdr::slintkit::mapDrawsTiles(bm.active(), false);
        if (tiles != tilesSet_ || (tiles && bm.attribution() != tilesAttribution_)) {
            tilesSet_ = tiles;
            tilesAttribution_ = tiles ? bm.attribution() : std::string();
            if (tiles) {
                map_.setTileSource([&bm](std::uint32_t z, std::uint32_t x, std::uint32_t y, std::vector<std::uint8_t>& rgb) { return static_cast<int>(bm.rawTile(z, x, y, rgb)); },
                                   bm.tileSize(), bm.minZoom(), bm.maxZoom());
            } else {
                map_.setTileSource(slintmap::TileSource{}, 256, 0, 0);
            }
            map_.setMercator(tiles);
            mapDirty_ = true;
        }
    }
    if (w != mapW_ || h != mapH_) {
        mapW_ = w;
        mapH_ = h;
        mapPixels_.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0u);
        mapDirty_ = true;
        targetsSignature_.clear();
    }
    map_.setSize(w, h);
    map_.setView(centreLat_, centreLon_, spanDeg_);
    map_.setLayers(true, true);
    map_.setHome(home, state.rxLatDeg, state.rxLonDeg);
    const bool composed = map_.compose(mapPixels_.data(), w, h);
    if (composed || mapDirty_ || night != mapNightShown_) {
        slint::SharedPixelBuffer<slint::Rgba8Pixel> buf(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
        std::copy(mapPixels_.begin(), mapPixels_.end(), reinterpret_cast<std::uint8_t*>(buf.begin()));
        if (night) { nightTint(reinterpret_cast<std::uint8_t*>(buf.begin()), static_cast<std::size_t>(w) * static_cast<std::size_t>(h)); }
        m.set_map_base(slint::Image(buf));
        mapDirty_ = false;
        mapNightShown_ = night;
        targetsSignature_.clear();
    }
    m.set_map_attribution(ss(tilesAttribution_));

    // the scale bar: the longest round distance that fits a fifth of the width
    const double metresAcross = map_.metresPerPixel() * w;
    if (std::isfinite(metresAcross) && metresAcross > 0.0) {
        double nice = 1.0;
        for (double decade = 1.0; decade <= 1.0e7; decade *= 10.0) {
            for (const double k : {1.0, 2.0, 5.0}) {
                if (k * decade <= metresAcross / 5.0) { nice = k * decade; }
            }
        }
        m.set_map_scale_text(ss(nice >= 1000.0 ? cascade::core::formatText("%.0f km", nice / 1000.0) : cascade::core::formatText("%.0f m", nice)));
        m.set_map_scale_frac(static_cast<float>(nice / metresAcross));
    }

    std::vector<MapTarget> targets;
    std::string signature = night ? "n" : "d";
    for (const cascade::core::HostTrack* t : mine) {
        if (targets.size() >= kMaxTargets) { break; }
        double fx = -1.0, fy = -1.0;
        if (!map_.project(t->t.latDeg, t->t.lonDeg, fx, fy)) { continue; }
        const cascade::core::TrackPresentation pres = cascade::core::trackPresentation(t->t);
        MapTarget mt{};
        mt.id = ss(t->t.id);
        mt.x = static_cast<float>(fx);
        mt.y = static_cast<float>(fy);
        mt.heading = std::isfinite(t->t.courseDeg) ? static_cast<float>(t->t.courseDeg) : -1.f;
        mt.kind = static_cast<int>(t->t.kind);
        mt.label = ss(t->t.label[0] != '\0' ? std::string(t->t.label) : std::string(t->t.id));
        mt.alpha = pres.alpha;
        mt.estimated = cascade::core::trackIsEstimated(t->t);
        mt.emergency = (t->t.flags & CASCADE_TRACK_FLAG_EMERGENCY) != 0u;
        mt.category = t->t.kind == CASCADE_TRACK_AIRCRAFT ? foxsdr::slinthost::aircraftIconIndex(CASCADE_TRACK_CATEGORY(t->t.flags), nullptr) : -1;
        mt.alt_known = std::isfinite(t->t.altM);
        mt.size = t->t.kind == CASCADE_TRACK_AIRCRAFT ? static_cast<float>(kAircraftPx) : 0.f;
        if (night) {
            mt.color = slint::Color::from_rgb_uint8(255, 92, 92);   // one red: the shape says what it is
        } else if (t->t.kind == CASCADE_TRACK_AIRCRAFT) {
            mt.color = slint::Color::from_rgb_uint8(245, 165, 36);
        } else if (t->t.kind == CASCADE_TRACK_VESSEL) {
            mt.color = slint::Color::from_rgb_uint8(122, 215, 255);
        } else {
            mt.color = slint::Color::from_rgb_uint8(61, 220, 132);
        }
        signature += std::string(t->t.id) + cascade::core::formatText("%.4f,%.4f,%.2f,%d;", fx, fy, static_cast<double>(pres.alpha), mt.emergency ? 1 : 0);
        targets.push_back(std::move(mt));
    }
    if (signature != targetsSignature_) {
        targetsSignature_ = std::move(signature);
        m.set_map_targets(std::make_shared<slint::VectorModel<MapTarget>>(std::move(targets)));
    }
}

}  // namespace foxsdr::slintvehicle
