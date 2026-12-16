// simple_view_publish.cpp - see simple_view_publish.hpp. THE SIMPLE VIEW'S PUBLISHER (0.99.121, lane SV1).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "simple_view_publish.hpp"
#include "simple_view_choice.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <set>
#include <string>
#include <utility>

#include "core/i18n.hpp"
#include "core/plugin_ui_data.hpp"
#include "core/utf8_text.hpp"
#include "gui/tuning_reads.hpp"
#include "host_logic.hpp"
#include "safe_text.hpp"
#include "view3d_prefs.hpp"

namespace foxsdr::simpleview {

namespace {

slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }

static_assert(kDemodWfm == FOXAPI_DEMOD_WFM, "the logic's WFM number is the engine's");

// THE LOCATION SENTENCE (a DRAFT for the owner's reading; one constant, so changing it is one edit and the translators see one key). It says what the position is for and that it stays here.
constexpr const char* kPlaceBodyDraft = FOX_TR_NOOP("FoxSDR uses it to work out how far away each aircraft is. It is kept on this PC. Street maps come from OpenStreetMap, whose server sees your internet address and which area the map shows.");

}  // namespace

SimpleViewPublisher::SimpleViewPublisher(MainWindow& ui, foxsdr::slintkit::KitPublisher& kit, foxsdr::slintkit::PluginKit& plugins, Hooks hooks)
    : ui_(ui), kit_(kit), plugins_(plugins), hooks_(std::move(hooks)), session_(std::string()), stations_(hooks_.band), bins_(8192) {}

bool SimpleViewPublisher::changed(const std::string& key, const std::string& sig) {
    auto it = sigs_.find(key);
    if (it != sigs_.end() && it->second == sig) { return false; }
    sigs_[key] = sig;
    return true;
}

RadioIn SimpleViewPublisher::radioIn(const FoxReceiverState& state) const {
    RadioIn in;
    in.running = (state.flags & FOXAPI_RX_RUNNING) != 0u;
    in.tunedHz = state.tunedHz;
    in.centreHz = state.centreHz;
    in.spanHz = state.sampleRateHz;
    in.volume = state.volume;
    in.demod = state.demodMode;
    in.bandwidthHz = state.bandwidthHz;
    return in;
}

void SimpleViewPublisher::setSimple(bool simple) {
    const bool was = session_.simple();
    (void)session_.setSimple(simple);   // no acts: the engine is not touched
    ui_.global<::SimpleView>().set_active(simple);
    if (was == simple) { return; }
    if (!simple) {
        // "Show all controls": everything keeps running and is the person's now; Simple forgets what it started and where the radio was
        memory_.started.clear();
        memory_.haveRadio = false;
        resume_ = false;
        keepMemory();
    }
    if (hooks_.loadText && hooks_.saveText) {
        const std::string before = hooks_.loadText();
        const std::string text = withSimpleChoice(before, simple);   // the one writer of the saved entry (simple_view_choice.hpp), shared with the first-run setup
        if (text != before) { hooks_.saveText(text); }
    }
    if (!simple && wasUp_) {
        release(true);
        wasUp_ = false;
    }
}

void SimpleViewPublisher::release(bool leaving) {
    kit_.faceRelease(leaving);
    if (leaving) {
        shownFile_.clear();
        rateSetFor_.clear();
    }
}

void SimpleViewPublisher::wire() {
    if (wired_) { return; }
    wired_ = true;
    namespace v3 = foxsdr::slintview3d;
    const std::string saved = hooks_.loadText ? v3::ViewPrefs::parse(hooks_.loadText()).raw(v3::kRawSimpleView) : std::string();
    session_ = Session(saved);
    memorySaved_ = hooks_.loadMemory ? hooks_.loadMemory() : std::string();
    memory_ = memoryOf(memorySaved_);
    resume_ = !memory_.started.empty();
    gain_.load(memory_.gainHeld);
    auto& g = ui_.global<::SimpleView>();
    g.set_active(session_.simple());
    g.set_rail(railRows_.model());
    g.set_everything(moreRows_.model());
    g.set_stations(chipRows_.model());
    g.set_sel_facts(factRows_.model());
    g.on_show_all([this] { setSimple(false); });
    g.on_face_key([this](int i) { pressFaceKey(i); });
    g.on_face_allow([this] { if (!shownFile_.empty()) { plugins_.setGrant(shownFile_, 1, true); } });   // the person's own press: the grant of the plugin's page
    g.on_pick([this](slint::SharedString id) { pick(std::string(id)); });
    g.on_search([this](slint::SharedString typed) { typed_ = std::string(typed); sigs_.erase("more"); });
    g.on_tune_typed([this](slint::SharedString typed) {
        double hz = 0.0;
        bool comma = false;
        freqNote_.clear();
        if (!foxsdr::slinthost::parseFrequencyHz(std::string(typed), hz, &comma)) {
            freqNote_ = comma ? cascade::i18n::tr("A comma followed by three digits could be a decimal point or a thousands mark. Type a dot for a decimal point, and leave thousands marks out.")
                              : cascade::i18n::tr("That is not a frequency. Type a number such as 98.4.");
        } else if (hooks_.act) {
            hooks_.act(actsForStation(radioIn(state_), stations_.band(), hz));
        }
        sigs_.erase("radio");
    });
    g.on_sound_stop([this] {
        const std::vector<std::string> files = muteFiles();
        if (files.empty()) { return; }
        plugins_.stopList(files, true);
        // the plugin had moved the radio: back to the last station, so that what returns can be heard
        const double back = band_.am ? 0.0 : returnAfterSoundStop(stations_.band(), state_.tunedHz, lastBandHz_);
        if (back > 0.0 && hooks_.act) { hooks_.act(actsForStation(radioIn(state_), stations_.band(), back)); }
    });
    g.on_play_toggled([this] { if (hooks_.act) { hooks_.act(actsForPlay((state_.flags & FOXAPI_RX_RUNNING) != 0u)); } });
    g.on_previous_station([this] {
        lookNote_.clear();
        stepStation(-1);
    });
    g.on_next_station([this] {
        lookNote_.clear();
        stepStation(1);
    });
    g.on_station_picked([this](int i) {
        lookNote_.clear();
        // the station the KEY shows, not the i-th of a list that may have grown since it was drawn
        if (i < 0 || i >= static_cast<int>(chipStations_.size()) || !hooks_.act) { return; }
        const double hz = chipStations_[static_cast<std::size_t>(i)].hz;
        hooks_.act(band_.am ? actsForBandStation(radioIn(state_), hz) : actsForStation(radioIn(state_), stations_.band(), hz));
    });
    g.on_quieter([this] { if (hooks_.act) { hooks_.act(actsForVolume(radioIn(state_), -1)); } });
    g.on_louder([this] { if (hooks_.act) { hooks_.act(actsForVolume(radioIn(state_), 1)); } });
    g.on_gain_less([this] { pressGain(-1); });
    g.on_gain_more([this] { pressGain(1); });
    g.on_gain_auto_pressed([this] { pressGain(0); });
    g.on_look_again([this] {
        if (band_.am) { return; }   // the look is an FM look: in AM it would take the radio away from what is being listened to
        // the list is emptied only when a sweep can follow (a source that cannot look keeps what was found)
        if ((state_.flags & (FOXAPI_RX_DEVICE_OPEN | FOXAPI_RX_DEVICE_OPENING)) != 0u) { stations_.clear(); }
        lookAsked_ = true;
        lookNote_.clear();
        if (hooks_.lookAgain) { hooks_.lookAgain(); }
    });
    g.on_face_toggled([this] {
        if (shownFile_.empty()) { return; }
        const foxsdr::slintkit::PluginRow* row = foxsdr::slintkit::rowByFile(plugins_.lists().rows, shownFile_);
        if (row == nullptr) { return; }
        const foxsdr::slintkit::SimpleKey key = foxsdr::slintkit::simpleKey(*row);
        if (key == foxsdr::slintkit::SimpleKey::None) { return; }
        if (key != foxsdr::slintkit::SimpleKey::Stop) { carryOut(railIdOf(shownFile_)); return; }   // Start: the same switch as choosing it
        const std::vector<std::string> muting = muteFiles();
        if (std::find(muting.begin(), muting.end(), shownFile_) != muting.end()) { plugins_.stopList({shownFile_}, true); }
        else { plugins_.startStop(shownFile_, true); }   // the same call the Standard view's Stop key makes
    });
    g.on_place_open([this] { if (hooks_.placeOpen) { hooks_.placeOpen(); } });
    g.on_setup_radio([this] { if (hooks_.setupRadio) { hooks_.setupRadio(); } });
}

void SimpleViewPublisher::gainTick(const std::optional<simplegain::Page>& page) {
    const std::optional<simplegain::Dev> dev = hooks_.gain ? hooks_.gain() : std::nullopt;
    const std::vector<simplegain::Send> sends = gain_.tick(page, dev, memory_.gains);
    memory_.gainHeld = gain_.held();
    keepMemory();   // before the writes: what has to be given back is on record first
    if (!sends.empty() && hooks_.gainSend) { hooks_.gainSend(sends); }
    gainPage_ = page && dev && simplegain::adjustable(*dev) ? page->id : std::string();
    auto& g = ui_.global<::SimpleView>();
    if (gainPage_.empty()) {
        if (changed("gain", "-")) { g.set_gain_shown(false); }
        return;
    }
    const simplegain::Setting now = gain_.shown(*dev);
    const int bars = simplegain::barsOf(*dev);
    const int lit = simplegain::litOf(*dev, now.autoOn ? dev->db : now.db);
    if (!changed("gain", std::to_string(bars) + "|" + std::to_string(lit) + (now.autoOn ? "a" : "") + (dev->autoHas ? "h" : ""))) { return; }
    g.set_gain_shown(true);
    g.set_gain_steps(lit);
    g.set_gain_step_count(bars);
    g.set_gain_label(ss(cascade::i18n::tr("Gain")));
    g.set_gain_auto_shown(dev->autoHas);
    g.set_gain_auto(now.autoOn);
    g.set_gain_auto_tip(ss(cascade::i18n::tr("Automatic gain - the radio sets its own gain")));
}

void SimpleViewPublisher::pressGain(int dir) {
    const std::optional<simplegain::Dev> dev = hooks_.gain ? hooks_.gain() : std::nullopt;
    if (!dev || gainPage_.empty()) { return; }
    const std::optional<simplegain::Choice> choice = simplegain::pressed(gainPage_, *dev, gain_.shown(*dev), dir);
    if (!choice) { return; }
    noteGain(memory_, *choice);
    gain_.again();
    keepMemory();
}

void SimpleViewPublisher::closing() {
    quiet(std::string());
    const std::vector<simplegain::Send> sends = gain_.closing(hooks_.gain ? hooks_.gain() : std::nullopt);
    if (!sends.empty() && hooks_.gainSend) { hooks_.gainSend(sends); }
}

std::vector<std::string> SimpleViewPublisher::muteFiles() const {
    std::vector<std::string> out;
    for (const foxsdr::slintkit::MuteCause& c : plugins_.lists().muteCauses) { out.push_back(c.key); }
    return out;
}

void SimpleViewPublisher::keepMemory() {
    const std::string text = memoryText(memory_);
    if (text == memorySaved_) { return; }
    memorySaved_ = text;
    if (hooks_.saveMemory) { hooks_.saveMemory(text); }
}

void SimpleViewPublisher::pick(const std::string& id) {
    // the key that is already chosen does nothing (the face's own Start / Stop is the control); Radio again still puts away anything Simple left running
    if (id == session_.chosen() && !(id == kRadioId && !memory_.started.empty())) { return; }
    freqNote_.clear();
    lookNote_.clear();
    lookAsked_ = false;   // an answer to the look that was asked on another page is not shown later
    if (id != kMoreId) { carryOut(id); }   // looking through "More" stops nothing
    session_.choose(id);
    sigs_.clear();
}

void SimpleViewPublisher::carryOut(const std::string& id) {
    const std::vector<std::string> muting = muteFiles();
    const SwitchPlan plan = planSwitch(memory_, plugins_.lists().rows, muting, radioIn(state_), id);
    std::string file;
    if (isPluginId(id, &file)) {
        if (const foxsdr::slintkit::PluginRow* row = foxsdr::slintkit::rowByFile(plugins_.lists().rows, file)) { noteRecent(memory_, row->runId.empty() ? row->file : row->runId); }
    }
    // the pages of the activity being left are closed, so a plugin left on Auto goes back to sleep
    SwitchSteps steps;
    if (!shownFile_.empty() && shownFile_ != file) {
        steps.closePages = [this] { release(true); };
        steps.reportPages = [this] { plugins_.reportPluginUse(); };
    }
    steps.act = hooks_.act;
    steps.run = [this](const PluginOp& op) {
        switch (op.kind) {
            case PluginOpKind::Stop:
                if (op.endMute) { plugins_.stopList({op.file}, true); }
                else { plugins_.startStop(op.file, true); }
                break;
            case PluginOpKind::RunMode: plugins_.setRunMode(op.file, op.mode); break;
            case PluginOpKind::Start: plugins_.startStop(op.file, false); break;
        }
    };
    runSwitch(plan, steps);
    keepMemory();
    sigs_.clear();
}

// A plugin holds the sound: one line in the page and the key that brings it back. Never a box over the page (main.slint does not draw the question while this view is up).
std::vector<KnownStation> SimpleViewPublisher::knownStations() const {
    std::vector<KnownStation> out;
    for (const Station& s : stations_.listed()) {
        const auto it = names_.find(static_cast<std::int64_t>(std::llround(s.hz / 1e5)));
        out.push_back({s.hz, it == names_.end() ? std::string() : it->second, s.snrDb});
    }
    return out;
}

void SimpleViewPublisher::publishNote(const FoxReceiverState& state) {
    std::string note, key;
    if (cascade::gui::pluginMuteDown(state) && soundNoteWanted(session_.chosen(), muteFiles())) {
        note = cascade::core::formatText(cascade::i18n::tr("%s has the sound, so the radio is silent."), state.audioMutedBy);
        if (!muteFiles().empty()) { key = cascade::core::formatText(cascade::i18n::tr("Stop %s and resume sound"), state.audioMutedBy); }
    }
    if (!changed("note", note + "|" + key)) { return; }
    auto& g = ui_.global<::SimpleView>();
    g.set_radio_note(ss(note));
    g.set_sound_stop_label(ss(key));
}

void SimpleViewPublisher::publishSource() {
    const SourceKind now = hooks_.source ? hooks_.source() : SourceKind::Radio;
    if (now != source_) {   // another source: what was found or heard on the last one is not this one's
        source_ = now;
        stations_.clear();
        names_.clear();
        lookNote_.clear();
        lookAsked_ = false;
        sigs_.erase("radio");
    }
    const SourceFace face = sourceFace(source_);
    if (!changed("source", face.note + "|" + face.key)) { return; }
    auto& g = ui_.global<::SimpleView>();
    g.set_source_note(ss(face.note));
    g.set_source_key(ss(face.key));
    g.set_search_shown(face.search);
    g.set_steps_shown(face.steps);
}

void SimpleViewPublisher::publishMore() {
    const std::vector<RailItem> found = searchRail(rail_, typed_);
    std::string sig;
    for (const RailItem& r : found) { sig += r.id + (r.running ? "r" : "") + ";"; }
    ui_.global<::SimpleView>().set_face(5);
    if (!changed("more", sig)) { return; }
    std::vector<SimpleRailRow> rows;
    for (const RailItem& r : found) {
        SimpleRailRow x{};
        x.id = ss(r.id);
        x.label = ss(r.label);
        x.full = ss(r.full.empty() ? r.label : r.full);
        x.running = r.running;
        rows.push_back(x);
    }
    moreRows_.set(rows);
}

void SimpleViewPublisher::publishRail(const std::vector<RailItem>& rail) {
    std::string sig;
    for (const RailItem& r : rail) { sig += r.id + "|" + r.label + "|" + (r.id == session_.chosen() ? "s" : "") + (r.running ? "r" : "") + ";"; }
    if (!changed("rail", sig)) { return; }
    std::vector<SimpleRailRow> rows;
    for (const RailItem& r : rail) {
        SimpleRailRow x{};
        x.id = ss(r.id);
        x.label = ss(r.label);
        x.full = ss(r.full.empty() ? r.label : r.full);
        x.selected = r.id == session_.chosen();
        x.running = r.running;
        rows.push_back(x);
    }
    railRows_.set(rows);
}

void SimpleViewPublisher::feedStations(const FoxReceiverState& state) {
    if (!hooks_.spectrum) { return; }
    FoxSpectrumInfo info{};
    info.structSize = sizeof(info);
    if (hooks_.spectrum(spectrumSeq_, info, bins_.data(), static_cast<std::uint32_t>(bins_.size())) != FOXAPI_OK) { return; }
    spectrumSeq_ = info.seq;
    if ((state.flags & FOXAPI_RX_RUNNING) == 0u) { return; }
    if (sourceFace(source_).stations) { stations_.addFrame(bins_.data(), info.copied, info.centreHz, info.spanHz, hooks_.looking && hooks_.looking()); }   // (none are collected from the test signal)
    // the meter: the tuned channel over the noise of this frame, eased over a few frames and started afresh on another channel
    const double width = state.bandwidthHz > 0.0 ? state.bandwidthHz : 180e3;
    if (const std::optional<double> snr = channelSnrDb(bins_.data(), info.copied, info.centreHz, info.spanHz, state.tunedHz, width)) {
        const bool same = meterSnrDb_ && std::fabs(state.tunedHz - meterHz_) < 10e3;
        meterSnrDb_ = same ? *meterSnrDb_ + 0.3 * (*snr - *meterSnrDb_) : *snr;
        meterHz_ = state.tunedHz;
    } else {
        meterSnrDb_.reset();
    }
}

void SimpleViewPublisher::publishRadio(const FoxReceiverState& state) {
    auto& g = ui_.global<::SimpleView>();
    feedStations(state);
    band_ = hooks_.bandList ? hooks_.bandList() : BandList{};
    const bool playing = (state.flags & FOXAPI_RX_RUNNING) != 0u;
    const FrequencyText f = band_.am ? FrequencyText{kiloText(state.tunedHz), "kHz"} : frequencyText(state.tunedHz);
    const int bars = meterBars(meterSnrDb_, state.sMeter, playing);
    std::vector<Station> listed = stations_.listed();
    if (band_.am) {
        listed.clear();
        for (const BandStation& b : band_.stations) { Station one; one.hz = b.hz; listed.push_back(one); }
    }
    const SourceFace real = sourceFace(source_);
    if (!real.stations) { listed.clear(); }
    const int on = band_.am ? bandStationOn(band_.stations, state.tunedHz) : stationOn(listed, state.tunedHz);
    const bool looking = hooks_.looking ? hooks_.looking() : false;
    // the name the tuned station sends (RDS), believed once the tuning has stayed on the channel a few ticks
    const std::int64_t channel = static_cast<std::int64_t>(std::llround(state.tunedHz / 1e5));
    tunedTicks_ = channel == tunedChannel_ ? tunedTicks_ + 1 : 0;
    tunedChannel_ = channel;
    if (playing && tunedTicks_ >= 5 && (state.rdsFlags & FOXAPI_RDS_PS_VALID) != 0u) {
        std::string name(state.rdsPs, std::find(state.rdsPs, state.rdsPs + sizeof(state.rdsPs), '\0'));
        while (!name.empty() && name.back() == ' ') { name.pop_back(); }
        while (!name.empty() && name.front() == ' ') { name.erase(0, 1); }
        if (!name.empty()) { names_[channel] = name; }
    }
    const auto nameOf = [this](double hz) {
        const auto it = names_.find(static_cast<std::int64_t>(std::llround(hz / 1e5)));
        return it == names_.end() ? std::string() : it->second;
    };
    if (lookAsked_ && !looking) {   // what the look the person asked for came to
        lookAsked_ = false;
        lookNote_ = hooks_.lookNote ? simpleLookNote(hooks_.lookNote()) : std::string();
        if (lookNote_.empty() && !listed.empty()) { lookNote_ = cascade::core::formatText(cascade::i18n::tr("Stations found: %d"), static_cast<int>(listed.size())); }
    }
    std::string sig = lookNote_ + "|" + std::string(playing ? "p" : "s") + "|" + f.value + f.unit + "|" + std::to_string(bars) + "|" + std::to_string(on) + "|" + (looking ? "l" : "") + "|" + freqNote_;
    const std::string trouble = hooks_.radioTrouble ? hooks_.radioTrouble() : std::string();
    sig += "|" + trouble;
    if (band_.am) {
        sig += "|am";
        for (const BandStation& b : band_.stations) { sig += "|" + kiloText(b.hz) + b.name; }
    } else {
        for (const Station& s : listed) { sig += "|" + stationLabel(s.hz) + nameOf(s.hz); }
    }
    if (!changed("radio", sig)) { return; }
    g.set_face(0);
    g.set_title(ss(everydayRadio()));
    g.set_playing(playing);
    g.set_radio_line(ss(!playing ? std::string(cascade::i18n::tr("Stopped")) : real.playing.empty() ? std::string(cascade::i18n::tr("Playing")) : real.playing));
    g.set_freq_note(ss(freqNote_));
    g.set_radio_trouble(ss(trouble));
    g.set_freq_value(ss(f.value));
    g.set_freq_unit(ss(f.unit));
    g.set_signal_bars(bars);
    g.set_signal_bar_count(kSignalBars);
    g.set_signal_label(ss(cascade::core::formatText(cascade::i18n::tr("Signal %d of %d"), bars, kSignalBars)));
    g.set_stations_title(ss(cascade::i18n::tr("Stations found near you")));
    std::vector<SimpleChip> chips;
    for (std::size_t i = 0; i < listed.size(); ++i) {
        SimpleChip c{};
        if (band_.am) {   // the name, else "1089 kHz"
            const std::string khz = kiloText(listed[i].hz);
            const std::string& called = band_.stations[i].name;
            const std::string tune = cascade::core::formatText(cascade::i18n::tr("Tune %s kHz"), khz.c_str());
            c.label = ss(called.empty() ? khz + " kHz" : called);
            c.accessible = ss(called.empty() ? tune : tune + ", " + called);
            c.on = static_cast<int>(i) == on;
            chips.push_back(c);
            continue;
        }
        const std::string mhz = stationLabel(listed[i].hz);
        const std::string name = nameOf(listed[i].hz);
        c.label = ss(name.empty() ? mhz : mhz + "  " + name);
        const std::string tune = cascade::core::formatText(cascade::i18n::tr("Tune %s MHz"), mhz.c_str());
        c.accessible = ss(name.empty() ? tune : tune + ", " + name);
        c.on = static_cast<int>(i) == on;
        chips.push_back(c);
    }
    chipRows_.set(chips);
    chipStations_ = listed;
    // one line under the keys: it is looking; what the look asked for came to; or, with nothing listed, what to do (while playing the list fills as stations are heard)
    std::string note;
    if (band_.am) { note.clear(); }   // the FM look's sentences do not belong under AM stations
    else if (looking) { note = cascade::i18n::tr("Looking for stations..."); }
    else if (!lookNote_.empty()) { note = lookNote_; }
    else if (listed.empty()) {
        note = playing ? cascade::i18n::tr("Listening for stations. Look for stations again searches the whole band.")
                       : cascade::i18n::tr("No stations found so far. Press Play, then choose Look for stations again.");
    }
    g.set_stations_note(ss(real.search ? note : std::string()));
    g.set_looking(looking);
}

void SimpleViewPublisher::stepStation(int dir) {
    if (!hooks_.act) { return; }
    if (band_.am) {
        if (!band_.stations.empty()) { hooks_.act(actsForBandStation(radioIn(state_), bandNeighbour(band_.stations, state_.tunedHz, dir))); }
        return;
    }
    hooks_.act(actsForStation(radioIn(state_), stations_.band(), neighbourStation(stations_.listed(), stations_.band(), state_.tunedHz, dir)));
}

// EVERY AIRCRAFT THE PLUGIN HAS. The host keeps those with a position and those without in two lists (the map page's table reads both). The page read only the first, so its
// heading said none was heard beside a list that showed one. One row each, never twice; the chosen one's type comes from typeOf.
std::vector<AircraftIn> aircraftHeard(const std::vector<cascade::core::HostTrack>& placed, const std::vector<cascade::core::HostTrack>& unplaced, const std::string& plugin,
                                      const std::function<std::string(const std::string&, std::uint32_t)>& typeOf) {
    std::vector<AircraftIn> in;
    std::set<std::string> seen;   // an aircraft is one row, whichever list holds it
    const auto add = [&](const cascade::core::HostTrack& tr) {
        if (tr.plugin != plugin || !cascade::core::trackPresentation(tr.t).visible || !seen.insert(tr.t.id).second) { return; }
        AircraftIn a;
        a.id = tr.t.id;
        a.label = tr.t.label;
        a.hasPosition = cascade::core::trackHasPosition(tr.t);
        a.latDeg = tr.t.latDeg;
        a.lonDeg = tr.t.lonDeg;
        a.altM = tr.t.altM;
        a.speedMps = tr.t.speedMps;
        a.courseDeg = tr.t.courseDeg;
        a.typeName = typeOf(a.id, tr.t.kind);
        in.push_back(std::move(a));
    };
    for (const cascade::core::HostTrack& tr : placed) { add(tr); }
    for (const cascade::core::HostTrack& tr : unplaced) { add(tr); }
    return in;
}

void SimpleViewPublisher::publishAircraft(const foxsdr::slintkit::PluginRow& row, const FoxReceiverState& state) {
    auto& g = ui_.global<::SimpleView>();
    const cascade::core::access::UnitSystem units = kit_.faceUnits(row.file);
    Home home;
    home.known = (state.flags & FOXAPI_RX_POSITION_SET) != 0u;
    home.latDeg = state.rxLatDeg;
    home.lonDeg = state.rxLonDeg;
    const std::string selected = kit_.faceSelectedId(row.file);
    std::string who;
    const auto typeOf = [this, &selected, &who](const std::string& id, std::uint32_t kind) {   // the type of the one chosen aircraft, as the Standard view's details card asks for it
        if (id != selected || !plugins_.trackInfo().active()) { return std::string(); }
        const cascade::gui::TrackInfoCache::Info* info = plugins_.trackInfo().get(id, kind);
        if (info == nullptr || !info->known) { return std::string(); }
        who = aircraftWhoText(info->operatorName, info->registration);
        return std::string(!info->typeName.empty() ? info->typeName : info->typeCode);
    };
    const std::vector<AircraftIn> in = aircraftHeard(plugins_.tracks(), plugins_.unplacedTracks(), row.name, typeOf);
    const std::vector<AircraftRow> rows = aircraftListOf(in, home, units);
    const AircraftRow* chosen = nullptr;
    for (const AircraftRow& r : rows) { if (!selected.empty() && r.id == selected) { chosen = &r; } }
    const std::string head = aircraftCountText(rows, home.known);
    const std::string hint = aircraftHintText(rows, chosen != nullptr);
    std::string sig = head + "|" + hint + "|" + farthestText(rows, units);   // the very words shown, so that none of them can go stale
    if (chosen != nullptr) { sig += "|" + who + "|" + chosen->flight + chosen->type + chosen->height + chosen->speed + chosen->distance + chosen->direction; }
    if (!changed("aircraft", sig)) { return; }
    g.set_count_text(ss(head));
    g.set_farthest_text(ss(farthestText(rows, units)));
    g.set_have_selected(chosen != nullptr);
    if (chosen != nullptr) {
        g.set_sel_flight(ss(chosen->flight));
        g.set_sel_type(ss(chosen->type));
        g.set_sel_who(ss(who));
        std::vector<SimpleFact> facts;
        const auto add = [&](const char* name, const std::string& value) {
            if (value.empty()) { return; }
            SimpleFact f{};
            f.name = ss(name);
            f.value = ss(value);
            facts.push_back(f);
        };
        add(cascade::i18n::tr("Height"), chosen->height);
        add(cascade::i18n::tr("Speed"), chosen->speed);
        add(cascade::i18n::tr("Distance"), chosen->distance);
        add(cascade::i18n::tr("Direction"), chosen->direction);
        factRows_.set(facts);
    }
    g.set_hint_text(ss(hint));
}

// THE PAGE'S KEYS and, once per opening, the rate the plugin waits for (only one the radio offers; a person's later choice is not fought)
void SimpleViewPublisher::publishFaceKeys(const foxsdr::slintkit::PluginRow& row, const FoxReceiverState& state) {
    const FaceKeys face = faceKeysOf(row, state.centreHz, state.tunedHz);
    std::string sig = face.askTune ? "?" : "";
    for (const FaceKey& k : face.keys) { sig += k.label + (k.lit ? "*" : "") + (k.preset ? "p" : "c") + ";"; }
    if (changed("face-keys", sig)) {
        std::vector<::SimpleChip> chips;
        for (const FaceKey& k : face.keys) {
            ::SimpleChip c{};
            c.label = ss(k.label);
            c.accessible = ss(k.label);
            c.on = k.lit;
            chips.push_back(std::move(c));
        }
        auto& g = ui_.global<::SimpleView>();
        g.set_face_keys(std::make_shared<slint::VectorModel<::SimpleChip>>(std::move(chips)));
        g.set_face_ask(ss(face.askTune ? std::string(cascade::i18n::tr("Allow it to move the receiver")) : std::string()));
    }
    const double rate = faceRateToSet(row, plugins_.lists().sampleRatesHz);
    if (rate > 0.0 && rateSetFor_ != row.file) {
        rateSetFor_ = row.file;
        plugins_.submit(cascade::core::cmd::makeNum(FOXAPI_OP_SET_SAMPLE_RATE, rate));
    }
}

// A KEY OF THE PAGE, PRESSED: the same commands as on the plugin's Standard page
void SimpleViewPublisher::pressFaceKey(int index) {
    const foxsdr::slintkit::PluginRow* r = foxsdr::slintkit::rowByFile(plugins_.lists().rows, shownFile_);
    if (r == nullptr) { return; }
    const FaceKeys face = faceKeysOf(*r, state_.centreHz, state_.tunedHz);
    if (index < 0 || index >= static_cast<int>(face.keys.size())) { return; }
    const FaceKey k = face.keys[static_cast<std::size_t>(index)];
    if (k.preset) { plugins_.applyPreset(r->file, r->presets[static_cast<std::size_t>(k.index)]); }
    else { kit_.pressPlateKey(r->file, k.index); }
}

void SimpleViewPublisher::publishPlugin(const RailItem& item, const FoxReceiverState& state) {
    auto& g = ui_.global<::SimpleView>();
    const foxsdr::slintkit::PluginRow* found = foxsdr::slintkit::rowByFile(plugins_.lists().rows, item.file);
    if (found == nullptr || !hasFace(*found)) {
        release(false);
        shownFile_.clear();
        if (changed("face", "gone")) {
            g.set_face(4);
            g.set_page_index(-1);
            g.set_face_running(false);
            g.set_face_can_run(false);
            g.set_face_note(ss(cascade::i18n::tr("Nothing to show at the moment.")));
            publishFaceKeys({}, state);
        }
        return;
    }
    const foxsdr::slintkit::PluginRow row = *found;   // (the kit's list may move under the calls below)
    const foxsdr::slintkit::Section section = faceSectionOf(row);
    const FaceKind kind = faceKindOf(row);
    const foxsdr::slintkit::SimpleKey key = foxsdr::slintkit::simpleKey(row);
    const bool running = key == foxsdr::slintkit::SimpleKey::Stop;
    shownFile_ = row.file;
    // the Aircraft face asks where the receiver is, in a strip above the map, only while no position is saved; the map is never held back for it
    const bool haveHome = (state.flags & FOXAPI_RX_POSITION_SET) != 0u;
    const bool askPlace = faceNeedsPlace(kind, section) && !haveHome;
    int index = kit_.faceIndex(row.file, section);
    // the text page is one page for every plugin in Standard: asked every time, so that it lists this plugin's lines, newest on top
    if (index < 0 || section == foxsdr::slintkit::Section::Output) { index = kit_.faceOpen(row.file, section, kind == FaceKind::Aircraft); }
    const bool lcd = dab_.publish(row, running, state);   // a plugin with the RADIO instrument: the LCD radio (lane LR1), over the same page the kit keeps for it
    std::string sig = "plugin|" + std::string(lcd ? "lcd|" : "") + row.file + "|" + std::to_string(index) + "|" + (running ? "r" : "s") + (key == foxsdr::slintkit::SimpleKey::None ? "n" : "") + (askPlace ? "?" : "");
    if (changed("face", sig)) {
        g.set_face(lcd ? 6 : kind == FaceKind::Aircraft ? 1 : 2);
        g.set_title(ss(item.label));
        g.set_page_index(index);
        g.set_place_title(ss(askPlace ? std::string(cascade::i18n::tr("Where you are")) : std::string()));
        g.set_place_body(ss(askPlace ? std::string(cascade::i18n::tr(kPlaceBodyDraft)) : std::string()));
        g.set_place_key(ss(askPlace ? std::string(cascade::i18n::tr("Tell FoxSDR where you are")) : std::string()));
        g.set_face_running(running);
        g.set_face_can_run(key != foxsdr::slintkit::SimpleKey::None);
        g.set_face_note(ss(index < 0 ? (running ? std::string(cascade::i18n::tr("Waiting for the first results...")) : std::string(cascade::i18n::tr("Press Start to see results here."))) : std::string()));
        sigs_.erase("aircraft");
    }
    if (kind != FaceKind::Aircraft && !lcd) {
        publishFaceKeys(row, state);
    }
    if (kind == FaceKind::Aircraft) {
        kit_.faceFrameMap(row.file, haveHome, state.rxLatDeg, state.rxLonDeg);   // once per opening: around the receiver, or around what is heard
        publishAircraft(row, state);
    }
}

void SimpleViewPublisher::tick(const FoxReceiverState& state) {
    state_ = state;
    // remembered in every view: a plugin started in Standard may be stopped from here
    if ((state.flags & FOXAPI_RX_RUNNING) != 0u && !cascade::gui::pluginMuteDown(state) && state.tunedHz >= stations_.band().loHz && state.tunedHz <= stations_.band().hiHz) { lastBandHz_ = state.tunedHz; }
    const bool up = session_.simple();
    auto& g = ui_.global<::SimpleView>();
    if (g.get_active() != up) { g.set_active(up); }
    if (!up) {
        gainTick(simplegain::Page{});
        quiet(std::string());   // the Standard view: the radio gets its own gain back
        if (wasUp_) {
            release(true);
            wasUp_ = false;
        }
        return;
    }
    if (!wasUp_) { sigs_.clear(); }
    wasUp_ = true;
    rail_ = railOf(plugins_.lists().rows);
    if (resume_ && !memory_.started.empty() && !plugins_.lists().rows.empty()) {
        // open on what Simple left running the last time, so that it is seen and one press puts it away; nothing is started or stopped here
        resume_ = false;
        for (const RailItem& r : rail_) {
            if (r.running && r.runId == memory_.started.back().runId) { session_.choose(r.id); }
        }
    }
    const std::string before = session_.chosen();
    shown_ = shortRailOf(rail_, before, memory_.recent);
    const std::string chosen = before == kMoreId ? railChoiceAfter(shown_, before) : railChoiceAfter(rail_, before);
    if (chosen != before) {
        session_.choose(chosen);
        shown_ = shortRailOf(rail_, chosen, memory_.recent);
    }
    publishRail(shown_);
    publishSource();
    publishNote(state);
    const foxsdr::slintkit::PluginRow* gainRow = nullptr;
    std::string gainFile;
    if (isPluginId(chosen, &gainFile)) { gainRow = foxsdr::slintkit::rowByFile(plugins_.lists().rows, gainFile); }
    gainTick(gainPageOf(chosen, gainRow, hooks_.source ? hooks_.source() : SourceKind::Radio));
    // the one volume of FoxSDR, on every page with sound (so it is published here, not by the Radio page)
    bool running = false;
    for (const RailItem& r : rail_) { if (r.id == chosen) { running = r.running; } }
    const bool silent = pageSilences(gainRow, running);
    quiet(silent ? gainRow->file : std::string());
    const std::string note = silent ? cascade::core::formatText(cascade::i18n::tr("Sound is off while %s is decoding; it has no sound to play."), gainRow->name.c_str()) : std::string();
    if (changed("soundnote", note)) { ui_.global<::SimpleView>().set_sound_note(ss(note)); }
    const bool sound = !silent && soundOnPage(chosen, gainRow);
    const int vol = volumeStepsOf(state.volume);
    if (changed("volume", std::to_string(vol) + (sound ? "s" : ""))) {
        g.set_volume_shown(sound);
        g.set_volume_steps(vol);
        g.set_volume_step_count(kVolumeSteps);
        g.set_volume_label(ss(cascade::core::formatText(cascade::i18n::tr("Volume %d of %d"), vol, kVolumeSteps)));
    }
    if (chosen == kMoreId) {
        sigs_.erase("face");
        sigs_.erase("radio");
        publishMore();
        return;
    }
    sigs_.erase("more");
    if (chosen == kRadioId) {
        release(false);
        shownFile_.clear();
        sigs_.erase("face");
        publishRadio(state);
        return;
    }
    sigs_.erase("radio");
    for (const RailItem& r : rail_) {
        if (r.id == chosen) { publishPlugin(r, state); return; }
    }
}

std::string SimpleViewPublisher::stateLine() const {
    std::string rail;
    for (const RailItem& r : shown_) { rail += (rail.empty() ? "" : ",") + r.id; }
    return std::string("view=") + (session_.simple() ? "simple" : "standard") + ";face=" + std::to_string(ui_.global<::SimpleView>().get_face()) + ";rail=" + rail + ";chosen=" + session_.chosen() +
           ";stations=" + std::to_string(stations_.count());
}

}  // namespace foxsdr::simpleview
