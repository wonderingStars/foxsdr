// simple_view_publish.cpp - see simple_view_publish.hpp. THE SIMPLE VIEW'S PUBLISHER (0.99.121, lane SV1).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "simple_view_publish.hpp"
#include "simple_view_choice.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>

#include "core/i18n.hpp"
#include "core/plugin_ui_data.hpp"
#include "core/utf8_text.hpp"
#include "gui/tuning_reads.hpp"
#include "safe_text.hpp"
#include "view3d_prefs.hpp"

namespace foxsdr::simpleview {

namespace {

slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }
template <class T> std::shared_ptr<slint::Model<T>> model(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

static_assert(kDemodWfm == FOXAPI_DEMOD_WFM, "the logic's WFM number is the engine's");

// THE LOCATION SENTENCE (a DRAFT for the owner's reading; one constant, so changing it is one edit and the translators see one key). It says what the position is for and that it stays here.
constexpr const char* kPlaceTitleDraft = FOX_TR_NOOP("Tell FoxSDR roughly where you are to see this");
constexpr const char* kPlaceBodyDraft = FOX_TR_NOOP("FoxSDR uses it to work out how far away each aircraft is. It is kept on this PC and is never sent anywhere.");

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
    return in;
}

void SimpleViewPublisher::setSimple(bool simple) {
    const bool was = session_.simple();
    (void)session_.setSimple(simple);   // no acts: the engine is not touched
    ui_.global<::SimpleView>().set_active(simple);
    if (was == simple) { return; }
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
    if (leaving) { shownFile_.clear(); }
}

void SimpleViewPublisher::wire() {
    if (wired_) { return; }
    wired_ = true;
    namespace v3 = foxsdr::slintview3d;
    const std::string saved = hooks_.loadText ? v3::ViewPrefs::parse(hooks_.loadText()).raw(v3::kRawSimpleView) : std::string();
    session_ = Session(saved);
    auto& g = ui_.global<::SimpleView>();
    g.set_active(session_.simple());
    g.on_show_all([this] { setSimple(false); });
    g.on_pick([this](slint::SharedString id) { session_.choose(std::string(id)); });
    g.on_play_toggled([this] { if (hooks_.act) { hooks_.act(actsForPlay((state_.flags & FOXAPI_RX_RUNNING) != 0u)); } });
    g.on_previous_station([this] {
        if (hooks_.act) { hooks_.act(actsForStation(radioIn(state_), stations_.band(), neighbourStation(stations_.listed(), stations_.band(), state_.tunedHz, -1))); }
    });
    g.on_next_station([this] {
        if (hooks_.act) { hooks_.act(actsForStation(radioIn(state_), stations_.band(), neighbourStation(stations_.listed(), stations_.band(), state_.tunedHz, 1))); }
    });
    g.on_station_picked([this](int i) {
        const std::vector<Station> listed = stations_.listed();
        if (i < 0 || i >= static_cast<int>(listed.size()) || !hooks_.act) { return; }
        hooks_.act(actsForStation(radioIn(state_), stations_.band(), listed[static_cast<std::size_t>(i)].hz));
    });
    g.on_quieter([this] { if (hooks_.act) { hooks_.act(actsForVolume(radioIn(state_), -1)); } });
    g.on_louder([this] { if (hooks_.act) { hooks_.act(actsForVolume(radioIn(state_), 1)); } });
    g.on_look_again([this] {
        stations_.clear();
        if (hooks_.lookAgain) { hooks_.lookAgain(); }
    });
    g.on_face_toggled([this] {
        if (shownFile_.empty()) { return; }
        const foxsdr::slintkit::PluginRow* row = foxsdr::slintkit::rowByFile(plugins_.lists().rows, shownFile_);
        if (row == nullptr) { return; }
        const foxsdr::slintkit::SimpleKey key = foxsdr::slintkit::simpleKey(*row);
        if (key == foxsdr::slintkit::SimpleKey::None) { return; }
        plugins_.startStop(shownFile_, key == foxsdr::slintkit::SimpleKey::Stop);   // the same call the Standard view's Start / Stop key makes
    });
    g.on_zoom([this](int d) {
        const int index = ui_.global<::SimpleView>().get_page_index();
        if (index >= 0) { ui_.global<::KitEvents>().invoke_page_map_zoom_key(index, d); }   // the map page's own zoom keys' handler
    });
    g.on_place_open([this] { if (hooks_.placeOpen) { hooks_.placeOpen(); } });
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
        x.selected = r.id == session_.chosen();
        x.running = r.running;
        rows.push_back(x);
    }
    ui_.global<::SimpleView>().set_rail(model(std::move(rows)));
}

void SimpleViewPublisher::feedStations(const FoxReceiverState& state) {
    if (!hooks_.spectrum) { return; }
    FoxSpectrumInfo info{};
    info.structSize = sizeof(info);
    if (hooks_.spectrum(spectrumSeq_, info, bins_.data(), static_cast<std::uint32_t>(bins_.size())) != FOXAPI_OK) { return; }
    spectrumSeq_ = info.seq;
    if ((state.flags & FOXAPI_RX_RUNNING) == 0u) { return; }
    stations_.addFrame(bins_.data(), info.copied, info.centreHz, info.spanHz);
}

void SimpleViewPublisher::publishRadio(const FoxReceiverState& state) {
    auto& g = ui_.global<::SimpleView>();
    feedStations(state);
    const bool playing = (state.flags & FOXAPI_RX_RUNNING) != 0u;
    const FrequencyText f = frequencyText(state.tunedHz);
    const int bars = signalBars(state.sMeter, playing);
    const int vol = volumeStepsOf(state.volume);
    const std::vector<Station> listed = stations_.listed();
    const int on = stationOn(listed, state.tunedHz);
    const bool looking = hooks_.looking ? hooks_.looking() : false;
    const std::string note = cascade::gui::pluginMuteDown(state) ? cascade::core::formatText(cascade::i18n::tr("%s has the sound, so the radio is silent."), state.audioMutedBy) : std::string();
    std::string sig = std::string(playing ? "p" : "s") + "|" + f.value + f.unit + "|" + std::to_string(bars) + "|" + std::to_string(vol) + "|" + std::to_string(on) + "|" + (looking ? "l" : "") + "|" + note;
    for (const Station& s : listed) { sig += "|" + stationLabel(s.hz); }
    if (!changed("radio", sig)) { return; }
    g.set_face(0);
    g.set_title(ss(cascade::i18n::tr("Radio")));
    g.set_playing(playing);
    g.set_radio_line(ss(playing ? cascade::i18n::tr("Playing") : cascade::i18n::tr("Stopped")));
    g.set_radio_note(ss(note));
    g.set_freq_value(ss(f.value));
    g.set_freq_unit(ss(f.unit));
    g.set_signal_bars(bars);
    g.set_signal_bar_count(kSignalBars);
    g.set_signal_label(ss(cascade::core::formatText(cascade::i18n::tr("Signal %d of %d"), bars, kSignalBars)));
    g.set_volume_steps(vol);
    g.set_volume_step_count(kVolumeSteps);
    g.set_volume_label(ss(cascade::core::formatText(cascade::i18n::tr("Volume %d of %d"), vol, kVolumeSteps)));
    g.set_stations_title(ss(cascade::i18n::tr("Stations found near you")));
    std::vector<SimpleChip> chips;
    for (std::size_t i = 0; i < listed.size(); ++i) {
        SimpleChip c{};
        const std::string label = stationLabel(listed[i].hz);
        c.label = ss(label);
        c.accessible = ss(cascade::core::formatText(cascade::i18n::tr("Tune %s MHz"), label.c_str()));
        c.on = static_cast<int>(i) == on;
        chips.push_back(c);
    }
    g.set_stations(model(std::move(chips)));
    g.set_stations_note(ss(looking ? cascade::i18n::tr("Looking for stations...") : cascade::i18n::tr("No stations found so far. Press Play, then choose Look for stations again.")));
    g.set_looking(looking);
}

void SimpleViewPublisher::publishAircraft(const foxsdr::slintkit::PluginRow& row, const FoxReceiverState& state) {
    auto& g = ui_.global<::SimpleView>();
    const cascade::core::access::UnitSystem units = kit_.faceUnits(row.file);
    Home home;
    home.known = (state.flags & FOXAPI_RX_POSITION_SET) != 0u;
    home.latDeg = state.rxLatDeg;
    home.lonDeg = state.rxLonDeg;
    const std::string selected = kit_.faceSelectedId(row.file);
    std::vector<AircraftIn> in;
    for (const cascade::core::HostTrack& tr : plugins_.tracks()) {
        if (tr.plugin != row.name || !cascade::core::trackPresentation(tr.t).visible) { continue; }
        AircraftIn a;
        a.id = tr.t.id;
        a.label = tr.t.label;
        a.hasPosition = cascade::core::trackHasPosition(tr.t);
        a.latDeg = tr.t.latDeg;
        a.lonDeg = tr.t.lonDeg;
        a.altM = tr.t.altM;
        a.speedMps = tr.t.speedMps;
        a.courseDeg = tr.t.courseDeg;
        if (a.id == selected && plugins_.trackInfo().active()) {   // the type of the one chosen aircraft, as the Standard view's details card asks for it
            const cascade::gui::TrackInfoCache::Info* info = plugins_.trackInfo().get(a.id, tr.t.kind);
            if (info != nullptr && info->known) { a.typeName = !info->typeName.empty() ? info->typeName : info->typeCode; }
        }
        in.push_back(std::move(a));
    }
    const std::vector<AircraftRow> rows = aircraftListOf(in, home, units);
    std::size_t placed = 0;
    for (const AircraftRow& r : rows) { if (r.placed) { ++placed; } }
    const AircraftRow* chosen = nullptr;
    for (const AircraftRow& r : rows) { if (!selected.empty() && r.id == selected) { chosen = &r; } }
    std::string sig = std::to_string(placed) + "|" + farthestText(rows, units);
    if (chosen != nullptr) { sig += "|" + chosen->flight + chosen->type + chosen->height + chosen->speed + chosen->distance + chosen->direction; }
    if (!changed("aircraft", sig)) { return; }
    g.set_count_text(ss(aircraftCountText(placed)));
    g.set_farthest_text(ss(farthestText(rows, units)));
    g.set_have_selected(chosen != nullptr);
    if (chosen != nullptr) {
        g.set_sel_flight(ss(chosen->flight));
        g.set_sel_type(ss(chosen->type));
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
        g.set_sel_facts(model(std::move(facts)));
    }
    g.set_hint_text(ss(chosen != nullptr ? std::string() : std::string(cascade::i18n::tr("Choose an aircraft in the list to see its details."))));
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
        }
        return;
    }
    const foxsdr::slintkit::PluginRow row = *found;   // (the kit's list may move under the calls below)
    const foxsdr::slintkit::Section section = faceSectionOf(row);
    const FaceKind kind = faceKindOf(row);
    const foxsdr::slintkit::SimpleKey key = foxsdr::slintkit::simpleKey(row);
    const bool running = key == foxsdr::slintkit::SimpleKey::Stop;
    shownFile_ = row.file;
    // A4: a face that needs the receiver's position and has none shows one plain card, never an empty map.
    const bool haveHome = (state.flags & FOXAPI_RX_POSITION_SET) != 0u;
    if (faceNeedsPlace(kind, section) && !haveHome) {
        release(false);
        if (changed("face", "place|" + row.file)) {
            g.set_face(3);
            g.set_title(ss(row.name));
            g.set_page_index(-1);
            g.set_place_title(ss(cascade::i18n::tr(kPlaceTitleDraft)));
            g.set_place_body(ss(cascade::i18n::tr(kPlaceBodyDraft)));
            g.set_place_key(ss(cascade::i18n::tr("Tell FoxSDR where you are")));
        }
        return;
    }
    int index = kit_.faceIndex(row.file, section);
    if (index < 0) { index = kit_.faceOpen(row.file, section, kind == FaceKind::Aircraft); }
    std::string sig = "plugin|" + row.file + "|" + std::to_string(index) + "|" + (running ? "r" : "s") + (key == foxsdr::slintkit::SimpleKey::None ? "n" : "");
    if (changed("face", sig)) {
        g.set_face(kind == FaceKind::Aircraft ? 1 : 2);
        g.set_title(ss(row.name));
        g.set_page_index(index);
        g.set_face_running(running);
        g.set_face_can_run(key != foxsdr::slintkit::SimpleKey::None);
        g.set_face_note(ss(index < 0 ? (running ? std::string(cascade::i18n::tr("Waiting for the first results...")) : std::string(cascade::i18n::tr("Press Start to see results here."))) : std::string()));
        sigs_.erase("aircraft");
    }
    if (kind == FaceKind::Aircraft) { publishAircraft(row, state); }
}

void SimpleViewPublisher::tick(const FoxReceiverState& state) {
    state_ = state;
    const bool up = session_.simple();
    auto& g = ui_.global<::SimpleView>();
    if (g.get_active() != up) { g.set_active(up); }
    if (!up) {
        if (wasUp_) {
            release(true);
            wasUp_ = false;
        }
        return;
    }
    if (!wasUp_) { sigs_.clear(); }
    wasUp_ = true;
    rail_ = railOf(plugins_.lists().rows);
    const std::string chosen = railChoiceAfter(rail_, session_.chosen());
    session_.choose(chosen);
    publishRail(rail_);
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
    for (const RailItem& r : rail_) { rail += (rail.empty() ? "" : ",") + r.id; }
    return std::string("view=") + (session_.simple() ? "simple" : "standard") + ";face=" + std::to_string(ui_.global<::SimpleView>().get_face()) + ";rail=" + rail + ";chosen=" + session_.chosen() +
           ";stations=" + std::to_string(stations_.count());
}

}  // namespace foxsdr::simpleview
