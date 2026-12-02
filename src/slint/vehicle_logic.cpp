// vehicle_logic.cpp - vehicle_logic.hpp. This unit writes no log line: nothing about the notice may reach a log, and so none a report.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vehicle_logic.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

namespace foxsdr::slintvehicle {

namespace fs = std::filesystem;
using json = nlohmann::json;

// ---- what is kept ---------------------------------------------------------------------------------------------------------------------

bool noticeAccepted(const Settings& s, const char* notice, const char* line) {
    return s.accepted && s.accepted->notice == notice && s.accepted->line == line && !s.accepted->date.empty() && !s.accepted->version.empty();
}

std::string serialiseSettings(const Settings& s) {
    json doc = json::object();
    if (s.accepted) {
        doc["accepted"] = {{"notice", s.accepted->notice}, {"line", s.accepted->line}, {"date", s.accepted->date}, {"version", s.accepted->version}};
    }
    doc["night"] = s.night;
    if (!s.radioId.empty()) { doc["radioId"] = s.radioId; }
    return doc.dump(2, ' ', false, json::error_handler_t::replace) + "\n";
}

Settings parseSettings(const std::string& text) {
    Settings s;
    const json doc = json::parse(text, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) { return s; }
    const auto textOf = [](const json& o, const char* key) {
        const auto it = o.find(key);
        return it != o.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    const auto a = doc.find("accepted");
    if (a != doc.end() && a->is_object()) {
        Acceptance got{textOf(*a, "notice"), textOf(*a, "line"), textOf(*a, "date"), textOf(*a, "version")};
        if (!got.notice.empty() && !got.line.empty() && !got.date.empty() && !got.version.empty()) { s.accepted = std::move(got); }
    }
    const auto night = doc.find("night");
    if (night != doc.end() && night->is_boolean()) { s.night = night->get<bool>(); }
    s.radioId = textOf(doc, "radioId");
    return s;
}

std::string settingsPathFor(const std::string& configPath) {
    if (configPath.empty()) { return std::string(); }
    return (fs::path(configPath).parent_path() / "vehicle.json").string();   // the settings file's own folder, spelt as ConfigStore spells paths
}

SettingsStore::SettingsStore(std::string path) : path_(std::move(path)) {
    if (path_.empty()) { return; }
    std::ifstream in(fs::path(path_), std::ios::binary);
    if (!in) { return; }
    std::string text;
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (text.size() > 64u * 1024u) { return; }
    s_ = parseSettings(text);
}

bool SettingsStore::set(const Settings& s) {
    s_ = s;
    if (path_.empty()) { return true; }
    const fs::path target(path_);
    std::error_code ec;
    if (!target.parent_path().empty()) { fs::create_directories(target.parent_path(), ec); }
    fs::path tmp = target;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) { return false; }
        const std::string text = serialiseSettings(s_);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) { return false; }
    }
    ec.clear();
    fs::rename(tmp, target, ec);   // replaces the old file
    if (ec) {
        std::error_code gone;
        fs::remove(tmp, gone);
        return false;
    }
    return true;
}

// ---- the gate -------------------------------------------------------------------------------------------------------------------------

GateState Gate::requestEnter(const char* notice, const char* line) {
    if (state_ == GateState::On) { return state_; }
    ticked_ = false;
    state_ = noticeAccepted(store_.get(), notice, line) ? GateState::On : GateState::AskingNotice;
    return state_;
}

void Gate::setTick(bool on) {
    if (state_ == GateState::AskingNotice) { ticked_ = on; }
}

GateState Gate::confirm(const std::string& date, const std::string& version, const char* notice, const char* line) {
    if (state_ != GateState::AskingNotice || !ticked_) { return state_; }
    Settings s = store_.get();
    s.accepted = Acceptance{notice, line, date, version};
    (void)store_.set(s);   // a disk that refuses: the mode is entered for this run and the notice is asked again at the next
    ticked_ = false;
    state_ = GateState::On;
    return state_;
}

void Gate::cancel() {
    if (state_ == GateState::AskingNotice) { state_ = GateState::Off; }
    ticked_ = false;
}

void Gate::leave() {
    state_ = GateState::Off;
    ticked_ = false;
}

// ---- the receive watchdog -------------------------------------------------------------------------------------------------------------

namespace {
constexpr double kAfterOrderS = 2.0;   // a stopped receiver whose radio is back is started; not again before this
}

void ReceiveWatchdog::want(const std::string& wantedRadioId) {
    wanted_ = true;
    startNow_ = true;
    wasHealthy_ = false;
    trouble_ = false;
    attempts_ = 0;
    dueS_ = -1.0;
    healthySinceS_ = -1.0;
    if (!wantedRadioId.empty()) {
        radioId_ = wantedRadioId;
        wantRadio_ = true;
    }
    state_ = WatchState::Starting;
}

void ReceiveWatchdog::userStop() {
    wanted_ = false;
    startNow_ = false;
    dueS_ = -1.0;
    attempts_ = 0;
    state_ = WatchState::Stopped;
}

void ReceiveWatchdog::disarm() {
    userStop();
    radioId_.clear();
    wantRadio_ = false;
    state_ = WatchState::Idle;
}

Order ReceiveWatchdog::orderFor(bool radioLost, const RadioLook&) {
    ++attempts_;
    Order o;
    o.attempt = attempts_;
    const bool canReopen = wantRadio_ && !radioId_.empty();
    // A lost radio is opened again at once. One that is still installed and faulted gets a plain start first; a start that did not mend it, opening it again.
    const int opening = radioLost ? attempts_ : attempts_ - 1;
    if (canReopen && opening >= 1) {
        // every other try looks for radios first: one that was pulled out and put back may not be in the list yet
        o.step = opening % 2 == 0 ? Step::Rescan : Step::Reopen;
    } else {
        o.step = Step::Start;
    }
    if (o.step == Step::Reopen) {
        o.sourceId = radioId_;
        // THE REOPENS ARE NUMBERED FROM 1 (review R3, engine 7). The engine files a failed-open report only for try number 1 of an unattended series and counts the rest; numbered by
        // the watchdog's own order count, the first reopen of a faulted radio that is still installed (after the plain Start) was number 2, so a vehicle whose every reopen failed
        // filed no report at all. Reopens fall on the odd `opening` counts (1, 3, 5, ...), the Rescans between them.
        o.attempt = (opening + 1) / 2;
    }
    return o;
}

Order ReceiveWatchdog::look(const RadioLook& r, double nowS) {
    if (!wanted_) { return Order{}; }
    if (r.opening) {
        // an open in flight is waited for; the delay runs again from its end
        dueS_ = -1.0;
        healthySinceS_ = -1.0;
        state_ = WatchState::Starting;
        return Order{};
    }
    // a radio found open before any trouble is the one to hold to
    const bool radioLost = wantRadio_ && !r.deviceOpen;

    if (!r.faulted && !radioLost && r.running) {
        if (r.deviceOpen) {
            wantRadio_ = true;
            if (!r.sourceId.empty()) { radioId_ = r.sourceId; }
        }
        startNow_ = false;
        wasHealthy_ = true;
        trouble_ = false;
        dueS_ = -1.0;
        if (healthySinceS_ < 0.0) { healthySinceS_ = nowS; }
        if (attempts_ > 0 && nowS - healthySinceS_ >= kHealthyResetS) { attempts_ = 0; }
        state_ = WatchState::Receiving;
        return Order{};
    }
    healthySinceS_ = -1.0;

    if (!r.faulted && !radioLost) {
        // stopped, nothing wrong with it
        if (startNow_) {
            startNow_ = false;
            dueS_ = nowS + kAfterOrderS;
            state_ = WatchState::Starting;
            Order o;
            o.step = Step::Start;
            return o;
        }
        if (!trouble_ && wasHealthy_) {
            // it was receiving and was stopped without a fault: somebody's STOP, not ours to undo
            wanted_ = false;
            state_ = WatchState::Stopped;
            return Order{};
        }
        // part of putting a fault right (the radio has been opened again), or a start that has not taken yet: start it
        state_ = attempts_ == 0 ? WatchState::Starting : WatchState::Fault;
        if (dueS_ >= 0.0 && nowS < dueS_) { return Order{}; }
        dueS_ = nowS + kAfterOrderS;
        if (attempts_ == 0) { attempts_ = 1; }
        Order o;
        o.step = Step::Start;
        o.attempt = attempts_;
        return o;
    }

    // A FAULT, or the radio is gone
    startNow_ = false;
    trouble_ = true;
    state_ = WatchState::Fault;
    const int last = static_cast<int>(std::size(kDelaysS)) - 1;
    const double delay = kDelaysS[std::min(attempts_, last)];
    if (dueS_ < 0.0) {
        dueS_ = nowS + delay;
        return Order{};
    }
    if (nowS < dueS_) { return Order{}; }
    const Order o = orderFor(radioLost, r);
    dueS_ = nowS + kDelaysS[std::min(attempts_, last)];
    return o;
}

// ---- night ----------------------------------------------------------------------------------------------------------------------------

void nightTint(std::uint8_t* rgba, std::size_t pixels) {
    if (rgba == nullptr || pixels == 0) { return; }
    const auto grey = [](const std::uint8_t* p) { return (static_cast<unsigned>(p[0]) * 77u + static_cast<unsigned>(p[1]) * 150u + static_cast<unsigned>(p[2]) * 29u) >> 8; };
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < pixels; ++i) { sum += grey(rgba + i * 4u); }
    const bool light = sum / pixels > 127u;
    for (std::size_t i = 0; i < pixels; ++i) {
        std::uint8_t* p = rgba + i * 4u;
        unsigned g = grey(p);
        if (light) { g = 255u - g; }
        p[0] = static_cast<std::uint8_t>(std::min(175u, g * 8u / 5u));   // dim map colours are lifted so land still shows from sea; nothing brighter than 175
        p[1] = 0;
        p[2] = 0;
    }
}

// ---- start with Windows ---------------------------------------------------------------------------------------------------------------

std::optional<std::string> autostartCommand(const std::string& exePath) {
    if (exePath.empty() || exePath.find('"') != std::string::npos) { return std::nullopt; }
    std::string c = "\"" + exePath + "\" " + kVehicleArgument;
    // the limit is in characters: a UTF-8 path's continuation bytes are not characters
    const auto chars = std::count_if(c.begin(), c.end(), [](char ch) { return (static_cast<unsigned char>(ch) & 0xC0u) != 0x80u; });
    if (static_cast<std::size_t>(chars) > kRunCommandMax) { return std::nullopt; }
    return c;
}

bool autostartOn(Autostart& a, const std::string& exePath) {
    const auto want = autostartCommand(exePath);
    if (!want || !a.supported()) { return false; }
    const auto have = a.read();
    return have && *have == *want;
}

bool setAutostart(Autostart& a, const std::string& exePath, bool on) {
    if (!a.supported()) { return false; }
    if (!on) { return a.remove(); }
    const auto command = autostartCommand(exePath);
    return command && a.write(*command);
}

}  // namespace foxsdr::slintvehicle
