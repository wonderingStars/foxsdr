// app_window_patch_radios.cpp - the patch page's own radios and speaker
// outputs (0.99.17). AppWindow members, kept out of app_window.cpp because
// they are one subject: which devices the patch has open, where each
// speaker's sound goes, and handing the receiver's radio over and back.
//
// THE OWNER'S FOUR RULES, each of which is a function below:
//   - "add up to 5 sdrs ... each sdr input and out set in the patch panel":
//     every Radio node names its own device, rate and centre, and runs its
//     own core::patch::PatchRadio (patchReconcile);
//   - "only allow one device to be used in one panel at a time": a device on
//     one Radio is greyed out for every other (drawPatchRadioInspector), and
//     compile() refuses a patch that names one twice (DeviceTwice);
//   - "put all sound to mp3 or wav unless set to speakers or another device":
//     every speaker has an output, a WAV file by default (patchPublishSets);
//   - "when the patch panel is running unpopulate the sdr from the main sdr
//     software so it show signal generator": START on the page switches the
//     receiver to the generator and remembers its radio; STOP, ALL OFF or
//     closing the page opens it again (patchReconcile / patchStopAll).
// And since 0.99.18 each radio has its own ON/OFF switch (Node::on), which
// closes that radio alone while the rest of the patch keeps running.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gui/app_window.hpp"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <thread>

#include <imgui.h>

#include "core/diag_log.hpp"
#include "core/i18n.hpp"
#include "core/utf8_text.hpp"
#include "core/mp3_support.hpp"
#include "core/patch_audio_rate.hpp"
#include "core/patch_devices.hpp"
#include "core/rate_follow_status.hpp"
#include "gui/scope_face.hpp"
#include "core/soundcard_panel.hpp"
#include "gui/theme.hpp"
#include "gui/ui_census.hpp"
#include "source/siggen_source.hpp"
#include "source/soapy_source.hpp"

namespace pc = cascade::core::patch;

namespace cascade::gui {
using cascade::i18n::tr;
using cascade::i18n::trId;

namespace {

// The rates offered for a patch radio. Every one either divides to a channel
// rate the plan accepts or is a rate a common radio runs at natively; a radio
// that refuses one keeps its own and says so on its face.
constexpr double kPatchRatesHz[] = {1.0e6,  1.024e6, 2.0e6, 2.048e6, 2.4e6,
                                    2.5e6,  3.0e6,   4.0e6, 6.0e6,   8.0e6, 10.0e6};

// THE CONVERTER'S NAME as the Source section and the engine's fact.converter.name letter it: a pure composition of the
// setting (the engine's Engine::converterName says the same words; the window has the setting from the table).
std::string converterNameText(const cascade::core::ConverterSetting& s) {
    const std::string lo = cascade::core::converterHzText(s.loHz);
    std::string out;
    if (s.mode == cascade::core::ConverterMode::Down) {
        cascade::core::formatUtf8(out, s.inverted ? tr("%s down-converter, spectrum inverted") : tr("%s down-converter"),
                                  lo.c_str());
    } else {
        cascade::core::formatUtf8(out, s.inverted ? tr("%s up-converter, spectrum inverted") : tr("%s up-converter"),
                                  lo.c_str());
    }
    return out;
}

}  // namespace

bool AppWindow::setPatchRadioCentre(pc::Node& n, double airHz) {
    // THE RADIO decides, not the sign of the air figure: a node's centre is an
    // AIR frequency and may be carried in below 0 Hz through an up-converter,
    // so refusing everything <= 0 here made such a centre impossible to type
    // back in. What must hold is that the radio behind the node's converter
    // is told something above 0 Hz.
    //
    // THE CONVERTER IN FORCE for the node's device is the table's (fact.patch.conv.<node>, a pass old). It speaks for the
    // device the ENGINE has the node on: a device chosen a moment ago and not yet applied has none published, and is
    // judged as a radio with no converter until the pass has caught up (a centre that would only be refused through an
    // up-converter is accepted into the draft and the radio is the judge).
    cascade::core::ConverterSetting conv;
    {
        const PatchListCache& lists = patchLists();
        const auto known = lists.conv.find(n.id);
        const pc::Node* published = patchLook().graph.find(n.id);
        if (known != lists.conv.end() && published != nullptr && pc::sameDevice(published->device, n.device)) {
            conv = known->second;
        }
    }
    if (!cascade::core::radioCentreTakeable(conv, airHz)) {
        std::string msg;
        if (cascade::core::converterActive(conv)) {
            cascade::core::formatUtf8(
                msg, tr("%s is out of reach through the %s: the radio would have to tune to 0 Hz or below."),
                cascade::core::converterHzText(airHz).c_str(), converterNameText(conv).c_str());
        } else {
            cascade::core::formatUtf8(msg, tr("A radio cannot tune to %s - type a centre above 0 Hz."),
                                      cascade::core::converterHzText(airHz).c_str());
        }
        patchCentreNote_[n.id] = msg;
        return false;
    }
    n.freqHz = airHz;
    n.centreChosen = true;   // 0 Hz on the air is a centre too
    patchCentreNote_.erase(n.id);
    patchUi_.dirty = true;
    return true;
}

void AppWindow::drawPatchCentreNote(const pc::Node& n) {
    const auto it = patchCentreNote_.find(n.id);
    if (it == patchCentreNote_.end()) { return; }
    ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::warning());
    ImGui::TextWrapped("%s", it->second.c_str());
    ImGui::PopStyleColor();
}

std::string AppWindow::patchDefaultDeviceKey() {
    const auto taken = [this](const std::string& key) {
        for (const pc::Node& n : patchDraft_.nodes()) {
            if (n.kind == pc::NodeKind::Radio && pc::sameDevice(n.device, key)) { return true; }
        }
        return false;
    };
    // The receiver's own radio first (the one lent to the patch, else the one it has open: fact.patch.receiverRadio),
    // then the engine's list of devices in its order (PATCH_DEVICES).
    const PatchListCache& lists = patchLists();
    std::vector<std::string> candidates;
    if (!lists.receiverRadio.empty()) { candidates.push_back(lists.receiverRadio); }
    for (const PatchListCache::Device& c : lists.devices) {
        // Radios only: a new Radio is never started on a recording nobody
        // chose - the generator is the stand-in when no radio is free.
        if (!pc::isGeneratorKey(c.key) && !pc::isIqFileKey(c.key)) { candidates.push_back(c.key); }
    }
    for (const std::string& k : candidates) {
        if (!taken(k)) { return k; }
    }
    return pc::kGeneratorKey;
}

pc::NodeId AppWindow::patchAddRadioPart(const std::string& label, pc::PortType feed, float x,
                                        float y) {
    // A new radio starts on a device nothing else is using - the receiver's
    // own radio first - so it runs the moment it lands. The native list is
    // read for it (0.99.40): showing the view no longer reads it, and adding
    // a radio is asking for one.
    //
    // TWO PASSES, NOT ONE (window port group 13). The scan used to be APPLIED
    // AT ONCE through applyCommand because patchDefaultDeviceKey() reads the
    // native list on the very next line, and a queued scan has not run yet -
    // the node would save the generator instead of the radio it is meant to
    // start on (engine/stage3b-pre B1, 2026-09-28; f7d1cfc, pre-extraction
    // master, called scanNative() inline for the same reason). A scan through
    // the session cannot be applied at once, so the dependency is kept the
    // other way round: the node is created NOW with no device, so the press
    // shows, the scan is asked for, and the device is chosen when the scan's
    // answer arrives (finishPatchRadioParts, from syncPatchDraft) - by which
    // time the list exists. Two Radio presses before the answer take two
    // different devices: each choice is made in turn on a draft that holds the
    // one before.
    syncPatchDraft();
    const pc::NodeId made = patchDraft_.addNode(pc::NodeKind::Radio, label, feed, x, y);
    if (made != pc::kNoNode) {
        const std::uint64_t scan = uiSubmitTicket(cascade::core::cmd::QueuedCommand{
            cascade::core::cmd::make(FOXAPP_OP_SCAN_NATIVE_ONLY), {}});
        if (scan != 0u) {
            patchRadioWaits_.push_back({made, scan});
        } else if (pc::Node* n = patchDraft_.mutableNode(made)) {
            // The session would not take the scan: the list as it is.
            n->device = patchDefaultDeviceKey();
        }
    }
    commitPatchDraft();
    return made;
}

void AppWindow::drawPatchTransport() {
    // THE SAME TRANSPORT AS THE MAIN PANEL (owner, 0.99.18: "a start button
    // like we have on the main panel so the user doesnt have to go between the
    // panels"). The dome is the receiver's own drawBenchStopButton, lettered
    // from the same bool it acts on, so it cannot say START while running.
    constexpr float kR = 24.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 centre(at.x + kR * 1.1f, at.y + kR * 1.1f);
    // RUNNING is the state's flag (FOXAPI_RX_PATCH_RUNNING); START and STOP are commands through the session, the pass
    // applies them. A second press inside one pass sends the same command twice, and the second changes nothing.
    const bool running = (uiState_.flags & FOXAPI_RX_PATCH_RUNNING) != 0u;
    if (drawBenchStopButton(dl, centre, kR, running)) {
        uiSubmit(cascade::core::cmd::QueuedCommand{cascade::core::cmd::makeInt(FOXAPI_OP_PATCH_RUN, running ? 0 : 1), {}});
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "%s", running
                      ? tr("Stop the patch: every patch radio closes, recordings are\n"
                           "finished, and the receiver gets its radio back.")
                      : tr("Start the patch: every radio switched on opens. The receiver\n"
                           "hands its radio over and runs on the signal generator."));
    }

    // ALL OFF: larger, red, and always there. Every radio's switch goes off
    // and the patch stops.
    ImGui::SetCursorScreenPos(ImVec2(at.x + kR * 2.5f, at.y + kR * 0.25f));
    // A STOP control, so the stop button's roles (foxsdr-ui/1 stopBg and
    // stopText): today's rust and ivory exactly, and never Night Watch's
    // near-white "bad" as the face of a key that size.
    namespace th = cascade::gui::theme;
    ImGui::PushStyleColor(ImGuiCol_Button, th::toneHex(0xB8552F, 255, th::ink::StopBgBot));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, th::toneHex(0xE07A4E, 255, th::ink::StopBgTop));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, th::toneHex(0xE07A4E, 255, th::ink::StopBgTop));
    ImGui::PushStyleColor(ImGuiCol_Text, th::toneHex(0xEFE7D2, 255, th::ink::StopText));
    if (ImGui::Button(trId("ALL OFF###patchalloff"), ImVec2(150.0f, kR * 1.7f))) {
        uiSubmit(cascade::core::cmd::QueuedCommand{cascade::core::cmd::make(FOXAPI_OP_PATCH_ALL_OFF), {}});
    }
    cascade::gui::census::rect("patch:alloff", ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y);
    ImGui::PopStyleColor(4);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tr("Switch every radio off and stop the patch. START switches\n"
                                   "them all on again."));
    }

    // PRESETS (stub campaign B17): beside ALL OFF, the same height, an ordinary key rather than a red one - it stops nothing by being
    // pressed. Lit while its panel is open (drawPatchPresetsPage, app_window_patch_presets.cpp), the way a radio's switch is lit while it
    // runs.
    ImGui::SameLine();
    const bool presetsLit = patchPresetsOpen_;
    if (presetsLit) {
        ImGui::PushStyleColor(ImGuiCol_Button,
                              cascade::gui::theme::withAlpha(cascade::gui::theme::kPhosphor, 0.35f));
    }
    if (ImGui::Button(trId("PRESETS###patchpresets"), ImVec2(0.0f, kR * 1.7f))) {
        patchPresetsOpen_ = !patchPresetsOpen_;
    }
    // Where the key is, for a scripted press.
    cascade::gui::census::rect("patchpresets", ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x,
                               ImGui::GetItemRectMax().y);
    if (presetsLit) { ImGui::PopStyleColor(); }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tr("Save the patch on the canvas under a name, or load one you saved.\n"
                                   "Loading stops a running patch; the one loaded waits for START."));
    }

    // What is running, in words.
    std::size_t radios = 0, on = 0;
    for (const pc::Node& n : patchDraft_.nodes()) {
        if (n.kind != pc::NodeKind::Radio) { continue; }
        ++radios;
        if (n.on) { ++on; }
    }
    ImGui::SameLine();
    const float lineX = ImGui::GetCursorScreenPos().x + 8.0f;
    const float lineRoom = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x - lineX;
    // WHERE THE ROW ENDS, for the information pane beside the band (app_window.cpp): the wider of the two lines, so the pane does not
    // move when START is pressed.
    {
        std::string stopped, open;
        cascade::core::formatUtf8(stopped, radios == 1 ? tr("STOPPED - %zu of %zu radio switched on")
                                                       : tr("STOPPED - %zu of %zu radios switched on"), radios, radios);
        cascade::core::formatUtf8(open, radios == 1 ? tr("RUNNING - %zu of %zu radio open") : tr("RUNNING - %zu of %zu radios open"),
                                  radios, radios);
        patchTransportRight_ = lineX + std::max(ImGui::CalcTextSize(stopped.c_str()).x, ImGui::CalcTextSize(open.c_str()).x);
        patchTransportBottom_ = at.y + kR * 2.3f;
    }
    std::string line;
    if (running) {
        // Singular and plural as whole keys: an English "s" handed in by %s
        // is a word no catalogue can translate.
        cascade::core::formatUtf8(line,
                      radios == 1 ? tr("RUNNING - %zu of %zu radio open")
                                  : tr("RUNNING - %zu of %zu radios open"),
                      patchLists().radiosOpen, radios);
        ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::vec(cascade::gui::theme::kPhosphor));
    } else {
        cascade::core::formatUtf8(line,
                      radios == 1 ? tr("STOPPED - %zu of %zu radio switched on")
                                  : tr("STOPPED - %zu of %zu radios switched on"),
                      on, radios);
        ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::vec(cascade::gui::theme::kInkMuted));
    }
    // WHOLE, on a narrow page too: a line longer than the room beside the keys goes onto a second one.
    const float lineH = ImGui::CalcTextSize(line.c_str(), nullptr, false, lineRoom).y;
    ImGui::SetCursorScreenPos(ImVec2(lineX, at.y + kR * 1.1f - lineH * 0.5f));
    ImGui::PushTextWrapPos(lineX + lineRoom - ImGui::GetWindowPos().x);
    ImGui::TextUnformatted(line.c_str());
    ImGui::PopTextWrapPos();
    cascade::gui::census::rect("patch:status", ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y);
    ImGui::PopStyleColor();

    // Below the dome, for whatever comes next on the page.
    ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + kR * 2.3f));
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
}

void AppWindow::drawPatchRadioSwitch(pc::Node& n) {
    // LIT while this radio is actually open, amber while it is switched on and
    // waiting (the patch stopped, or the device still opening), dark when off.
    const PatchListCache::Radio* lit = patchRadio(n.id);
    const bool live = lit != nullptr && lit->open;
    const ImU32 face = !n.on ? cascade::gui::theme::kEnamel
                       : live ? cascade::gui::theme::withAlpha(cascade::gui::theme::kPhosphor, 0.45f)
                              : cascade::gui::theme::withAlpha(cascade::gui::theme::kAmber, 0.35f);
    ImGui::PushStyleColor(ImGuiCol_Button, face);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          cascade::gui::theme::withAlpha(cascade::gui::theme::kIvory, 0.25f));
    if (ImGui::SmallButton(n.on ? trId("ON###radioOn") : trId("OFF###radioOn"))) {
        n.on = !n.on;
        patchUi_.dirty = true;
        cascade::core::diagLogf("patch: radio node %u switched %s", static_cast<unsigned>(n.id),
                                n.on ? "on" : "off");
    }
    ImGui::PopStyleColor(2);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "%s",
            n.on ? tr("This radio is switched on. Press to close it alone - the rest\n"
                      "of the patch keeps running.")
                 : tr("This radio is switched off. Press to switch it on; it opens\n"
                      "while the patch is running."));
    }
}

namespace {

}  // namespace

void AppWindow::patchCollectMapTargets(pc::NodeId map) {
    patchMapTracks_.clear();
    patchMapPaths_.clear();
    // Targets are tagged with their module's display name by the plugin UI,
    // which already applies the host's staleness rule - the same list the map
    // pages draw, so a patch map and a map page never disagree about what is
    // there.
    const std::vector<std::string> sources = pc::mapSources(patchDraft_, map, patchLists().parts);
    if (sources.empty()) { return; }
    const auto wanted = [&sources](const std::string& plugin) {
        return std::find(sources.begin(), sources.end(), plugin) != sources.end();
    };
    for (const cascade::core::HostTrack& t : hostTracks()) {
        if (wanted(t.plugin)) { patchMapTracks_.push_back(t); }
    }
    for (const cascade::core::HostPath& p : hostPaths()) {
        if (wanted(p.plugin)) { patchMapPaths_.push_back(p); }
    }
}

void AppWindow::drawPatchMapInspector(pc::Node& n) {
    const auto muted = cascade::gui::theme::vec(cascade::gui::theme::kInkMuted);
    const auto amber = cascade::gui::theme::vec(cascade::gui::theme::kAmber);
    ImGui::Spacing();
    std::size_t wired = 0;
    for (const pc::Wire& w : patchDraft_.wires()) {
        if (w.to == n.id) { ++wired; }
    }
    ImGui::Text(tr("%zu of %zu inputs wired"), wired, pc::kMapInputs);
    patchCollectMapTargets(n.id);
    for (const std::string& src : pc::mapSources(patchDraft_, n.id, patchLists().parts)) {
        std::size_t count = 0;
        for (const cascade::core::HostTrack& t : patchMapTracks_) {
            if (t.plugin == src) { ++count; }
        }
        ImGui::PushStyleColor(ImGuiCol_Text, amber);
        ImGui::Text("%zu", count);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::TextWrapped("%s", src.c_str());
    }
    const auto view = patchMapViews_.find(n.id);
    if (view != patchMapViews_.end() && view->second) {
        if (ImGui::Button(trId("Fit to targets"), ImVec2(-FLT_MIN, 0.0f))) {
            view->second->requestFitToTracks();
        }
        if (ImGui::Button(trId("Whole world"), ImVec2(-FLT_MIN, 0.0f))) {
            view->second->requestWholeWorld();
        }
    }
    ImGui::PushStyleColor(ImGuiCol_Text, muted);
    ImGui::TextWrapped(
        tr("Wire the map output of up to %zu decoders here - aircraft from one radio, ships "
           "from another - and they share this map. Drag it to pan; zoom with the + and - "
           "keys in its corner, or the mouse wheel."),
        pc::kMapInputs);
    ImGui::PopStyleColor();
}

void AppWindow::drawPatchSquelch(pc::Node& n, float width) {
    bool on = n.squelch;
    if (ImGui::Checkbox(trId("Squelch##sq"), &on)) {
        n.squelch = on;
        patchUi_.dirty = true;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "%s",
            tr("Silences this demodulator's sound while the channel is quieter\n"
               "than the threshold - so a speaker or a recording hears signals,\n"
               "not the noise between them. Decoders are still given every sample."));
    }
    if (n.squelch) {
        float db = n.squelchDb;
        ImGui::SetNextItemWidth(width);
        // ALWAYS CLAMPED: -120..0 dB is not just the slider's travel, it is
        // every squelch the graph can hold (the loader and the engine's
        // FOXAPP_OP_PATCH_SET_GRAPH refuse anything else), and ImGui leaves
        // a value typed after Ctrl+click unclamped unless told otherwise.
        if (ImGui::SliderFloat("##sqdb", &db, pc::kSquelchMinDb, pc::kSquelchMaxDb, "%.0f dB",
                               ImGuiSliderFlags_AlwaysClamp)) {
            n.squelchDb = db;
            patchUi_.dirty = true;
        }
    }
    // WHERE TO SET IT: the level the gate is judging, and whether it is open.
    // (The gate is the pass's reading of the demodulator's own channel, served under the demodulator's node: PATCH_LIVE.)
    if (const PatchLiveRow* gate = patchLiveRow(1, n.id)) {
        const bool open = gate->open;
        ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::vec(cascade::gui::theme::kAmber));
        ImGui::Text("%.0f dB", gate->v0);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (!n.squelch || open) {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  cascade::gui::theme::vec(cascade::gui::theme::kPhosphor));
            ImGui::TextUnformatted(n.squelch ? tr("open") : tr("no squelch"));
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  cascade::gui::theme::vec(cascade::gui::theme::kInkMuted));
            ImGui::TextUnformatted(tr("closed"));
        }
        ImGui::PopStyleColor();
    }
}

void AppWindow::drawPatchRadioInspector(pc::Node& n) {
    const auto muted = cascade::gui::theme::vec(cascade::gui::theme::kInkMuted);
    const auto amber = cascade::gui::theme::vec(cascade::gui::theme::kAmber);

    ImGui::Spacing();
    ImGui::TextUnformatted(tr("Device"));
    ImGui::SetNextItemWidth(-FLT_MIN);
    const PatchListCache& lists = patchLists();
    const std::vector<PatchListCache::Device>& choices = lists.devices;
    if (ImGui::BeginCombo("##patchdevice", pc::deviceLabelFor(choices, n.device).c_str())) {
        // The native radios and the recordings are read afresh each time the
        // list opens - a dongle plugged in or a file saved a moment ago is in
        // it - and on no other frame, as the Source section's list is. The
        // rows drawn this frame are the ones read last time; the new list is
        // there on the next frame, which is the one the eye reaches it on.
        //
        // OPENING THE LIST IS ASKING FOR IT (0.99.40), as the Source
        // section's first open is - but the SoapySDR half is a WISH, set
        // ONCE EVER by FOXAPP_OP_PATCH_RADIO_LIST_OPENED (patchListsWanted_
        // guards it), and only run by patchReconcile once the scan plan can
        // vouch for every radio this process has open - never here, since a
        // radio may still be opening under this very call. Sent through the
        // session: the engine's pass applies it, and the list this combo
        // reads is the one after - the rows drawn this frame were read before
        // it opens, as they always were.
        // (engine/stage3b-pre B2: FOXAPP_OP_SCAN_DEVICES_ON_OPEN used to run
        // the probe here immediately and never retried a deferral.)
        if (ImGui::IsWindowAppearing()) {
            uiSubmit(cascade::core::cmd::QueuedCommand{cascade::core::cmd::make(FOXAPP_OP_PATCH_RADIO_LIST_OPENED), {}});
            uiSubmit(cascade::core::cmd::QueuedCommand{cascade::core::cmd::make(FOXAPP_OP_PATCH_LIST_RECORDINGS), {}});
        }
        for (std::size_t i = 0; i < choices.size(); ++i) {
            const PatchListCache::Device& c = choices[i];
            // ONE DEVICE, ONE RADIO: a device another Radio already has is
            // shown, greyed, with who has it - not hidden, so the user can see
            // why it is not offered.
            const pc::Node* holder = nullptr;
            for (const pc::Node& other : patchDraft_.nodes()) {
                if (other.id != n.id && other.kind == pc::NodeKind::Radio &&
                    pc::sameDevice(other.device, c.key)) {
                    holder = &other;
                }
            }
            ImGui::PushID(static_cast<int>(i));
            std::string text = c.label;
            if (holder != nullptr) {
                std::string buf;
                cascade::core::formatUtf8(buf, tr("  (used by %s)"), holder->name.c_str());
                text += buf;
            }
            // IN USE BY THE RECEIVER IS NOT "NOT AVAILABLE" (2026-09-23): the
            // receiver lends its radio to the patch when the patch starts, so
            // the row is offered, and says what will happen to it.
            else if ((uiState_.flags & FOXAPI_RX_DEVICE_OPEN) != 0u && !lists.receiverRadio.empty() &&
                     pc::sameDevice(c.key, lists.receiverRadio)) {
                text += tr("  (the receiver's - lent to the patch when it starts)");
            }
            ImGui::BeginDisabled(holder != nullptr);
            // Not trId(): text is composed at runtime (a device's own label
            // plus an already-translated suffix), not a fixed English key, and
            // this Selectable's id is already made unique by the PushID(i)
            // above rather than by its label text.
            if (ImGui::Selectable(text.c_str(), c.key == n.device)) {
                n.device = c.key;
                // A recording's rate is its own: the node takes it now, so
                // the patch is planned at the rate it will run at.
                if (pc::isIqFileKey(c.key) && c.rateHz > 0.0) { n.rateHz = c.rateHz; }
                patchUi_.dirty = true;
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    // LOOK AGAIN from here, rather than sending the user to the Source panel:
    // a radio plugged in after the page opened, or one a scan beside an open
    // radio had to leave out, is one press away (2026-09-23).
    const bool scanning = (uiState_.sourceFlags & FOXAPI_SRC_SCAN_PENDING) != 0u;
    ImGui::BeginDisabled(scanning);
    if (ImGui::SmallButton(trId("Look for radios"))) {
        // COMMANDS through the session, in this order (the pass applies them in the order sent): the wish for the
        // lists, the scan itself, and the recordings.
        uiSubmit(cascade::core::cmd::QueuedCommand{cascade::core::cmd::make(FOXAPP_OP_PATCH_LOOK_FOR_RADIOS), {}});
        uiSubmit(cascade::core::cmd::QueuedCommand{cascade::core::cmd::make(FOXAPI_OP_SCAN_DEVICES), {}});
        uiSubmit(cascade::core::cmd::QueuedCommand{cascade::core::cmd::make(FOXAPP_OP_PATCH_LIST_RECORDINGS), {}});
    }
    ImGui::EndDisabled();
    if (scanning) {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, muted);
        ImGui::TextUnformatted(tr("looking..."));
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();
    ImGui::TextUnformatted(tr("Centre (MHz)"));
    double mhz = n.freqHz / 1e6;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputDouble("##patchcentre", &mhz, 0.1, 1.0, "%.6f",
                           ImGuiInputTextFlags_EnterReturnsTrue)) {
        setPatchRadioCentre(n, mhz * 1e6);
    }
    drawPatchCentreNote(n);

    ImGui::Spacing();
    ImGui::TextUnformatted(tr("Sample rate"));
    char rateText[32];
    std::snprintf(rateText, sizeof(rateText), "%.3f MS/s", radioRate(n) / 1e6);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (pc::deviceSetsItsOwnRate(n.device)) {
        // A RECORDING'S RATE IS NOT A SETTING: it is the rate it was made at,
        // and IqFileSource refuses any other. Shown, and said, not offered.
        ImGui::PushStyleColor(ImGuiCol_Text, amber);
        ImGui::TextUnformatted(recordingRateText(radioRate(n)).c_str());
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, muted);
        ImGui::TextWrapped("%s", tr("The recording sets the rate."));
        ImGui::PopStyleColor();
    } else if (ImGui::BeginCombo("##patchrate", rateText)) {
        for (const double r : kPatchRatesHz) {
            char t[32];
            std::snprintf(t, sizeof(t), "%.3f MS/s", r / 1e6);
            if (ImGui::Selectable(t, std::fabs(r - radioRate(n)) < 1.0)) {
                n.rateHz = r;
                patchUi_.dirty = true;
            }
        }
        ImGui::EndCombo();
    }

    // What it is actually doing.
    ImGui::Spacing();
    const PatchListCache::Radio* line = patchRadio(n.id);
    if (line != nullptr && line->open) {
        ImGui::PushStyleColor(ImGuiCol_Text, amber);
        ImGui::Text(tr("running %.3f MS/s"), line->rateHz / 1e6);
        ImGui::Text(tr("at %.6f MHz"), line->centreHz / 1e6);
        ImGui::PopStyleColor();
    } else if (line != nullptr && line->pending) {
        ImGui::PushStyleColor(ImGuiCol_Text, muted);
        ImGui::TextUnformatted(tr("opening the device..."));
        ImGui::PopStyleColor();
    }
    if (line != nullptr && !line->note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::bad());
        ImGui::TextWrapped("%s", line->note.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, muted);
    ImGui::TextWrapped(
        tr("Up to %zu radios, each its own device. While this page is open the receiver runs "
           "on the signal generator; closing it gives the radio back."),
        pc::kMaxRadios);
    ImGui::PopStyleColor();
}

void AppWindow::drawPatchSinkInspector(pc::Node& n) {
    const auto muted = cascade::gui::theme::vec(cascade::gui::theme::kInkMuted);
    ImGui::Spacing();
    ImGui::TextUnformatted(tr("Sound goes to"));
    const std::string key = n.device.empty() ? std::string("wav") : n.device;
    std::string current;
    switch (pc::outputKind(key)) {
        case pc::OutputKind::Wav: current = tr("A WAV file"); break;
        case pc::OutputKind::Mp3: current = tr("An MP3 file"); break;
        case pc::OutputKind::Speakers: current = tr("The speakers"); break;
        case pc::OutputKind::Device: current = pc::outputDeviceName(key); break;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##patchoutput", current.c_str())) {
        if (ImGui::Selectable(trId("A WAV file"), pc::outputKind(key) == pc::OutputKind::Wav)) {
            n.device = "wav";
            patchUi_.dirty = true;
        }
        const bool mp3 = cascade::core::kMp3Supported;
        ImGui::BeginDisabled(!mp3);
        if (ImGui::Selectable(mp3 ? trId("An MP3 file") : trId("An MP3 file (needs Windows)"),
                              pc::outputKind(key) == pc::OutputKind::Mp3)) {
            n.device = "mp3";
            patchUi_.dirty = true;
        }
        ImGui::EndDisabled();
        if (ImGui::Selectable(trId("The speakers"),
                              pc::outputKind(key) == pc::OutputKind::Speakers)) {
            n.device = "speakers";
            patchUi_.dirty = true;
        }
        // The output devices are AUDIO_DEVICES (the Sinks section's combo reads the same list).
        const RailListCache& outputs = railLists();
        for (std::size_t i = 0; i < outputs.sinks.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            const std::string k = pc::makeOutputDeviceKey(outputs.sinks[i].name);
            if (ImGui::Selectable(outputs.sinks[i].name.c_str(), key == k)) {
                n.device = k;
                patchUi_.dirty = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (const PatchLiveRow* d = patchLiveRow(2, n.id)) {
        ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::vec(cascade::gui::theme::kAmber));
        ImGui::TextWrapped("%s", d->name.c_str());
        ImGui::Text("%.1f s", d->v1 / pc::kOutRateHz);
        ImGui::PopStyleColor();
        if (!d->detail.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::bad());
            ImGui::TextWrapped("%s", d->detail.c_str());
            ImGui::PopStyleColor();
        }
    }
    if (const PatchLiveRow* err = patchLiveRow(5, n.id)) {
        ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::bad());
        ImGui::TextWrapped("%s", err->detail.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, muted);
    if (pc::outputKind(key) == pc::OutputKind::Wav || pc::outputKind(key) == pc::OutputKind::Mp3) {
        ImGui::TextWrapped(tr("Files go in %s, one per speaker, named after it."),
                           uiFact("fact.recorder.dir").c_str());
    }
    ImGui::PopStyleColor();
}

}  // namespace cascade::gui
