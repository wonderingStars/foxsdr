// vehicle_drive.cpp - vehicle_drive.hpp. SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vehicle_drive.hpp"

#include <cstdlib>
#include <cstring>

#include "core/app_commands.hpp"

namespace foxsdr::slintvehicle {

namespace cmd = cascade::core::cmd;

std::string Driver::fact(const std::string& key) {
    char buf[512];
    buf[0] = '\0';
    const std::int32_t n = api_->get_setting(session_, key.c_str(), buf, sizeof(buf));
    if (n < 0) { return std::string(); }
    buf[sizeof(buf) - 1] = '\0';
    return std::string(buf);   // every fact read here is short; a longer one is cut, and a cut device id matches nothing
}

void Driver::send(std::uint32_t op, int radio, std::int64_t ival, const std::string& text) {
    cmd::QueuedCommand q = text.empty() ? cmd::QueuedCommand{cmd::makeInt(op, ival), std::string()} : cmd::makeText(op, text, ival);
    q.c.target = static_cast<std::uint32_t>(radio);
    FoxSubmitResult r{};
    r.structSize = sizeof(r);
    if (!q.longText.empty() && FOXAPI_HAS(api_, submit_text)) {
        (void)api_->submit_text(session_, &q.c, q.longText.data(), static_cast<std::uint32_t>(q.longText.size()), &r);
    } else {
        (void)api_->submit(session_, &q.c, 1, &r);
    }
}

bool Driver::readLook(int radio, RadioLook& out) {
    FoxReceiverState st{};
    st.structSize = sizeof(st);
    if (radio == 1) {
        if (!FOXAPI_HAS(api_, read_radio_state)) {
            if (api_->read_state(session_, &st) < 0) { return false; }
        } else if (api_->read_radio_state(session_, 1u, &st) < 0) {
            return false;
        }
    } else {
        if (!FOXAPI_HAS(api_, read_radio_state)) { return false; }
        if (api_->read_radio_state(session_, static_cast<std::uint32_t>(radio), &st) < 0) { return false; }
    }
    out = RadioLook{};
    out.running = (st.flags & FOXAPI_RX_RUNNING) != 0u;
    out.faulted = (st.flags & FOXAPI_RX_FAULTED) != 0u;
    out.deviceOpen = (st.flags & FOXAPI_RX_DEVICE_OPEN) != 0u;
    out.opening = (st.flags & FOXAPI_RX_DEVICE_OPENING) != 0u;
    if (out.deviceOpen) {
        // the id of the source list's row in force: "<kind>:<args>"
        const std::string row = fact(radio == 1 ? std::string("fact.source.row") : "fact.radio." + std::to_string(radio) + ".source.row");
        if (!row.empty()) {
            const std::string id = fact("fact.source.id." + std::to_string(std::atoi(row.c_str()) + 1));
            const std::size_t colon = id.find(':');
            if (colon != std::string::npos) {
                const std::string kind = id.substr(0, colon);
                if (kind != "row" && kind != "file" && kind != "file-raw" && kind != "soundcard") { out.sourceId = id; }
            }
        }
    }
    return true;
}

void Driver::enter(const std::string& savedRadioId, bool atStart) {
    active_ = true;
    receive_ = true;
    orders_ = 0;
    send(FOXAPP_OP_RECEIVE_ONLY, 0, 1);   // first: nothing queued after it can key
    for (int radio = 1; radio <= kVehicleRadios; ++radio) {
        const std::size_t i = static_cast<std::size_t>(radio - 1);
        watch_[i] = ReceiveWatchdog{};
        watched_[i] = false;
        RadioLook look;
        if (!readLook(radio, look)) { continue; }
        if (radio == 1) {
            watched_[i] = true;
            watch_[i].want(atStart && !look.deviceOpen ? savedRadioId : std::string());
        } else if (look.running) {
            watched_[i] = true;
            watch_[i].want();
        }
    }
}

void Driver::leave() {
    if (!active_) { return; }
    active_ = false;
    receive_ = false;
    for (std::size_t i = 0; i < watch_.size(); ++i) {
        watch_[i].disarm();
        watched_[i] = false;
    }
    send(FOXAPP_OP_RECEIVE_ONLY, 0, 0);
}

void Driver::setReceive(bool on) {
    if (!active_ || on == receive_) { return; }
    receive_ = on;
    for (std::size_t i = 0; i < watch_.size(); ++i) {
        if (!watched_[i]) { continue; }
        if (on) {
            watch_[i].want(watch_[i].radioId());
        } else {
            watch_[i].userStop();
        }
    }
    if (!on) { send(FOXAPI_OP_RUN, static_cast<int>(FOXAPI_TARGET_ALL_RADIOS), 0); }
}

void Driver::tick(double nowS) {
    if (!active_) { return; }
    for (int radio = 1; radio <= kVehicleRadios; ++radio) {
        const std::size_t i = static_cast<std::size_t>(radio - 1);
        if (!watched_[i]) { continue; }
        RadioLook look;
        if (!readLook(radio, look)) { continue; }
        const Order o = watch_[i].look(look, nowS);
        switch (o.step) {
            case Step::None:
                break;
            case Step::Start:
                ++orders_;
                send(FOXAPI_OP_RUN, radio, 1);
                break;
            case Step::Reopen:
                ++orders_;
                send(FOXAPP_OP_UNATTENDED_SELECT, radio, o.attempt, o.sourceId);
                break;
            case Step::Rescan:
                ++orders_;
                send(FOXAPI_OP_SCAN_DEVICES, 0, 0);
                break;
        }
    }
    // STOP RECEIVE pressed on the vehicle screen stays true until START; a stop made elsewhere leaves radio 1's watchdog stopped and the key offers START.
    if (receive_ && watched_[0] && !watch_[0].wanted()) { receive_ = false; }
}

bool Driver::holdConfirmed() { return fact("fact.receiveOnly") == "1"; }

WatchState Driver::state() const {
    if (!receive_) { return WatchState::Stopped; }
    WatchState worst = WatchState::Receiving;
    for (std::size_t i = 0; i < watch_.size(); ++i) {
        if (!watched_[i] || !watch_[i].wanted()) { continue; }
        if (watch_[i].state() == WatchState::Fault) { return WatchState::Fault; }
        if (watch_[i].state() == WatchState::Starting) { worst = WatchState::Starting; }
    }
    return worst;
}

int Driver::attempts() const {
    int most = 0;
    for (std::size_t i = 0; i < watch_.size(); ++i) {
        if (watched_[i] && watch_[i].state() == WatchState::Fault && watch_[i].attempts() > most) { most = watch_[i].attempts(); }
    }
    return most;
}

}  // namespace foxsdr::slintvehicle
