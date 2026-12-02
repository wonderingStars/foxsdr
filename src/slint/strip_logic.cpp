// strip_logic.cpp - the plugin status strip's table of reasons and the one function over it (strip_logic.hpp, lane E36). SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "strip_logic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace foxsdr::slintkit {

namespace {

constexpr std::uint32_t kSignalCaps = CASCADE_CAP_DECODER | CASCADE_CAP_IQ_DECODER | CASCADE_CAP_IMAGE_DECODER;

bool takesSignal(const PluginRow& r) { return (r.caps & kSignalCaps) != 0u; }
bool isFed(const StripInput& in) { return in.row != nullptr && in.row->loaded && !in.row->stopped && in.row->fed && in.receiverRunning; }
bool isPrivate(const PluginRow& r) { return (r.caps & CASCADE_FLAG_PRIVATE_DATA) != 0u; }
// "not fed for a reason of the plugin's own": the plugin is there, awake and takes a signal, and nobody feeds it.
bool wantsFeed(const StripInput& in) { return in.row != nullptr && in.row->loaded && !in.row->stopped && !in.row->switchedOff && takesSignal(*in.row) && !isFed(in); }

std::string say(const char* text) { return std::string(text); }

// ---- the rows' tests (applies) and words (fill) ----
bool aRefused(const StripInput& in) { return in.row != nullptr && !in.row->loaded; }
void fRefused(const StripInput& in, StripModel& m) {
    m.text = in.row->error.empty() ? say(cascade::i18n::tr("The program refused this file and recorded no reason, so the plugin is not loaded.")) : in.row->error;
    m.tone = StripTone::Warn;
}

bool aStopped(const StripInput& in) { return in.row != nullptr && in.row->loaded && in.row->stopped; }
void fStopped(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("Stopped: you stopped this plugin, so it is given nothing until you start it again."));
    m.keyLabel = cascade::i18n::tr("START");
    m.action = StripAction::StartPlugin;
    m.tone = StripTone::Warn;
}

bool aSwitchedOff(const StripInput& in) { return in.row != nullptr && in.row->loaded && in.row->switchedOff; }
void fSwitchedOff(const StripInput& in, StripModel& m) {
    m.text = in.row->fault.empty() ? say(cascade::i18n::tr("Switched off: the program switched this plugin off after it failed, so it is given nothing."))
                                   : cascade::core::formatText(cascade::i18n::tr("Switched off after a fault, so it is given nothing: %s"), in.row->fault.c_str());
    m.keyLabel = cascade::i18n::tr("Re-enable");
    m.action = StripAction::Reenable;
    m.tone = StripTone::Warn;
}

// the runner's reason number 1 (core::DecoderIdleReason::RateMismatch) while the receiver runs: the sentence is the runner's own (plugin_runner.cpp rateSentence)
bool aRateMismatch(const StripInput& in) { return wantsFeed(in) && in.receiverRunning && in.row->idleKind == 1; }
void fRateMismatch(const StripInput& in, StripModel& m) {
    m.text = in.row->idle.empty()
                 ? cascade::core::formatText(cascade::i18n::tr("\"%s\" needs a different sample rate from the one the receiver is producing, so it is not being fed."), in.row->name.c_str())
                 : in.row->idle;
    m.tone = StripTone::Warn;
    if (in.row->wantRateHz > 0.0 && stripRateOffered(in.deviceRatesHz, in.row->wantRateHz)) {
        m.action = StripAction::SetRate;
        m.rateHz = in.row->wantRateHz;
        // the key says what it does: it changes the radio, which every other plugin on that radio also feels
        m.keyLabel = cascade::core::formatText(cascade::i18n::tr("Set the radio to %s"), stripRateLabel(in.row->wantRateHz).c_str());
    }
}

bool aReceiverStopped(const StripInput& in) { return wantsFeed(in) && !in.receiverRunning && in.deviceOpen; }
void fReceiverStopped(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("The receiver is stopped, so nothing is being fed to this plugin."));
    m.keyLabel = cascade::i18n::tr("Start the receiver");   // it starts the radio: the key says so
    m.action = StripAction::StartReceiver;
    m.tone = StripTone::Warn;
}

bool aAsleep(const StripInput& in) { return in.row != nullptr && in.row->loaded && !in.row->stopped && !in.row->switchedOff && in.row->asleep && !isFed(in); }
void fAsleep(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("Asleep: nothing is using this plugin, so it is not running. It starts by itself when its page is open."));
    m.keyLabel = cascade::i18n::tr("START");
    m.action = StripAction::StartPlugin;
    m.tone = StripTone::Neutral;
}

bool aRadioOpening(const StripInput& in) { return wantsFeed(in) && !in.receiverRunning && in.deviceOpening; }
void fRadioOpening(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("The radio is still opening. Nothing is fed to this plugin until it has opened."));
    m.tone = StripTone::Neutral;
}

// THE PLUGIN IS PLACED ON ANOTHER RADIO than the one this page is read from (the lists and the fed flag are the selected radio's): this page cannot say it is fed, and the person can move it here.
bool aOnOtherRadio(const StripInput& in) { return wantsFeed(in) && in.row->decoder && in.row->radio >= 1 && in.row->radio <= 8 && in.row->radio != in.selectedRadio; }
void fOnOtherRadio(const StripInput& in, StripModel& m) {
    const bool open = ((in.openRadioMask >> (in.row->radio - 1)) & 1u) != 0u;
    m.text = open ? cascade::core::formatText(cascade::i18n::tr("This plugin runs on radio %d, not on radio %d, which is the one you are looking at. Radio %d feeds it."), in.row->radio, in.selectedRadio, in.row->radio)
                  : cascade::core::formatText(cascade::i18n::tr("This plugin runs on radio %d, and radio %d is not open, so nothing is fed to it."), in.row->radio, in.row->radio);
    m.keyLabel = cascade::core::formatText(cascade::i18n::tr("Run it on radio %d"), in.selectedRadio);
    m.action = StripAction::RunHere;
    m.radio = in.selectedRadio;
    m.tone = open ? StripTone::Neutral : StripTone::Warn;
}

bool aNoRadio(const StripInput& in) { return wantsFeed(in) && !in.receiverRunning && !in.deviceOpen; }
void fNoRadio(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("No radio is open and the receiver is stopped, so nothing is being fed to this plugin. Open a radio first."));
    m.tone = StripTone::Warn;
}

// the runner's own recorded sentence (create failed, no capability, poll failed, still starting) or any other sentence it left for a plugin that is not fed
bool aRunnerSentence(const StripInput& in) { return wantsFeed(in) && in.receiverRunning && !in.row->idle.empty(); }
void fRunnerSentence(const StripInput& in, StripModel& m) {
    m.text = in.row->idle;
    m.tone = StripTone::Warn;
}

bool aNoSignal(const StripInput& in) { return in.row != nullptr && in.row->loaded && !in.row->stopped && !in.row->switchedOff && !takesSignal(*in.row); }
void fNoSignal(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("This plugin takes no signal from the radio: nothing is routed to it, and nothing should be. It works through what it declares."));
    m.tone = StripTone::Neutral;
}

bool aNotFedUnrecorded(const StripInput& in) { return wantsFeed(in); }
void fNotFedUnrecorded(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("Not being fed, and the program recorded no reason."));
    m.tone = StripTone::Warn;
}

// the two permission rows apply only to a plugin that IS fed and has put nothing on its page: the refusal is the likely reason for the silence
bool aPermissionTune(const StripInput& in) {
    return isFed(in) && !in.decoded && (in.row->caps & CASCADE_CAP_HOST_CLIENT) != 0u && !in.row->tuneAllowed && !in.lastDenied.empty() && in.lastDenied == in.row->file;
}
void fPermissionTune(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("This plugin asked to move the receiver and was refused, so it cannot go to its channel. It is being fed what the receiver is tuned to."));
    m.keyLabel = cascade::i18n::tr("Allow it to move the receiver");
    m.action = StripAction::AllowTune;
    m.tone = StripTone::Warn;
}

bool aPermissionSettings(const StripInput& in) { return isFed(in) && !in.decoded && in.row->askedSettings && !in.row->settingsAllowed; }
void fPermissionSettings(const StripInput&, StripModel& m) {
    m.text = say(cascade::i18n::tr("This plugin asked to change the radio's settings (mode, bandwidth, sample rate) and has not been allowed to."));
    m.keyLabel = cascade::i18n::tr("Allow it to change the radio's settings");
    m.action = StripAction::AllowSettings;
    m.tone = StripTone::Warn;
}

bool aFedSilent(const StripInput& in) { return isFed(in) && !in.decoded; }
void fFedSilent(const StripInput& in, StripModel& m) {
    m.text = cascade::core::formatText(cascade::i18n::tr("Fed for %s. Nothing has been decoded."), stripDuration(in.fedSeconds).c_str());
    m.tone = StripTone::Neutral;
}

bool aFedDecoding(const StripInput& in) { return isFed(in) && in.decoded; }
void fFedDecoding(const StripInput& in, StripModel& m) {
    m.text = cascade::core::formatText(cascade::i18n::tr("Fed for %s."), stripDuration(in.fedSeconds).c_str());
    m.tone = StripTone::Good;
}

}  // namespace

// THE TABLE. ORDER IS PRIORITY: the first row that applies is the strip. Refused first (nothing else is true of a file that did not load); then the reasons the person can ACT ON (a key),
// then those that only explain; then the two permission rows and the fed rows, which describe a plugin that is being fed. A new reason is one new row here.
const std::vector<StripReasonRow>& stripReasonTable() {
    static const std::vector<StripReasonRow> t = {
        {StripReason::Refused, "refused", aRefused, fRefused, false,
         "src/core/plugin_host.cpp load (LoadedPlugin::error) -> src/slint/kit_logic.cpp fittedState()",
         "Fitted modules row and the module's own page only"},
        {StripReason::Stopped, "stopped", aStopped, fStopped, true,
         "src/core/plugin_api.cpp isStopped() -> PLUGINS flag FOXAPI_ITEM_STOPPED (src/engine/fox_engine_api.cpp)",
         "Fitted modules (STOPPED chip, START key), the module page and the rail; never on the plugin's own page"},
        {StripReason::SwitchedOff, "switched-off", aSwitchedOff, fSwitchedOff, true,
         "fault containment (src/core/plugin_fault.cpp) -> PLUGINS value[3] bit 8 (src/engine/fox_engine_api.cpp) and fact.plugin.<file>.fault (src/engine/engine_api_lists.cpp)",
         "the module page's fault line and the start-up notice; never on the plugin's own page"},
        {StripReason::OnOtherRadio, "on-other-radio", aOnOtherRadio, fOnOtherRadio, true,
         "src/slint/kit_logic.cpp PluginRow::radio (fact.plugin.<file>.radio, src/engine/engine_api_lists.cpp) against the selected radio (src/slint/plugin_kit.cpp LiveTable::listRadio) and the open radios (src/slint/kit_publish.hpp setRadios)",
         "nowhere (the Runs-on picker shows radio numbers only)"},
        {StripReason::RateMismatch, "rate-mismatch", aRateMismatch, fRateMismatch, true,
         "src/core/plugin_runner.cpp rateSentence() (about lines 38-43) and the Idle reason RateMismatch -> DECODERS detail (src/engine/engine_api_lists.cpp buildApiLists03)",
         "Fitted modules and the rail's decoder list (src/slint/kit_logic.cpp fittedStateSentence); never on the plugin's own page"},
        {StripReason::ReceiverStopped, "receiver-stopped", aReceiverStopped, fReceiverStopped, true,
         "FoxReceiverState::flags FOXAPI_RX_RUNNING / FOXAPI_RX_DEVICE_OPEN -> src/slint/kit_logic.cpp fittedStateSentence()",
         "Fitted modules ('fed nothing because the receiver is stopped') and the DECODE bank's note"},
        {StripReason::Asleep, "asleep", aAsleep, fAsleep, true,
         "PLUGINS value[3] bit 4 (src/engine/fox_engine_api.cpp runWord) -> src/slint/kit_logic.cpp PluginRow::asleep",
         "an empty panel page ('Idle: nothing is using this plugin.', src/slint/kit_publish.cpp fillPanel), the IDLE chip and Fitted modules"},
        {StripReason::RadioOpening, "radio-opening", aRadioOpening, fRadioOpening, false,
         "FoxReceiverState::flags FOXAPI_RX_DEVICE_OPENING (third_party/foxsdr_api/foxsdr_api.h)",
         "the radio bar only"},
        {StripReason::NoRadio, "no-radio", aNoRadio, fNoRadio, false,
         "FoxReceiverState::flags FOXAPI_RX_DEVICE_OPEN and FOXAPI_RX_RUNNING (third_party/foxsdr_api/foxsdr_api.h)",
         "the receiver view's POWER lamp and Fitted modules' verdict line (src/slint/kit_logic.cpp fittedVerdictLine)"},
        {StripReason::RunnerSentence, "runner-sentence", aRunnerSentence, fRunnerSentence, false,
         "src/core/plugin_runner.cpp DecoderStatus::detail (create failed, no capability, poll failed, starting) -> DECODERS detail",
         "Fitted modules and the rail's decoder list"},
        {StripReason::NoSignal, "no-signal", aNoSignal, fNoSignal, false,
         "src/slint/kit_logic.cpp fittedState() (kSignalCaps: a plugin that declares no decoder)",
         "the module page's TAKES NO SIGNAL chip"},
        {StripReason::NotFedUnrecorded, "not-fed-unrecorded", aNotFedUnrecorded, fNotFedUnrecorded, false,
         "src/slint/kit_logic.cpp fittedStateSentence() (the last line: no reason recorded)",
         "Fitted modules ('No reason was recorded for it')"},
        {StripReason::PermissionTune, "permission-tune", aPermissionTune, fPermissionTune, true,
         "src/core/plugin_api.cpp noteTuneDenied() -> fact.plugin.lastDenied (src/engine/engine_api_lists.cpp) against FOXAPI_ITEM_TUNE_ALLOWED",
         "the Receiver control card's refusal line (src/slint/kit_publish.cpp publishDecodeBank) and the tune tick box on the module page"},
        {StripReason::PermissionSettings, "permission-settings", aPermissionSettings, fPermissionSettings, true,
         "FOXAPI_ITEM_ASKED_SETTINGS and FOXAPI_ITEM_SETTINGS_ALLOWED (src/engine/fox_engine_api.cpp PLUGINS)",
         "the radio-settings tick box on the module page"},
        {StripReason::FedSilent, "fed-silent", aFedSilent, fFedSilent, false,
         "FOXAPI_ITEM_FED (src/engine/engine_api_lists.cpp feedingKeysForLists) and the page's own content (src/slint/kit_publish.cpp fill*)",
         "the FED chip on the fitted row; on the page only 'Nothing to show.' or 'Waiting for the first image...'"},
        {StripReason::FedDecoding, "fed-decoding", aFedDecoding, fFedDecoding, false,
         "FOXAPI_ITEM_FED (src/engine/engine_api_lists.cpp feedingKeysForLists) and the page's own content (src/slint/kit_publish.cpp fill*)",
         "the FED chip on the fitted row"},
    };
    return t;
}

StripModel stripFor(const StripInput& in) {
    StripModel m;
    if (in.row == nullptr) { return m; }
    for (const StripReasonRow& r : stripReasonTable()) {
        if (!r.applies(in)) { continue; }
        m.shown = true;
        m.reason = r.id;
        m.name = r.name;
        r.fill(in, m);
        break;
    }
    m.fed = m.shown && (m.reason == StripReason::FedSilent || m.reason == StripReason::FedDecoding || m.reason == StripReason::PermissionTune || m.reason == StripReason::PermissionSettings);
    // THE PLUGIN'S OWN LATEST LINE rides a fed plugin's strip - and never a private-data plugin's: the strip shows state, not content.
    if (m.fed && !in.latestLine.empty() && !isPrivate(*in.row)) { m.detail = in.latestLine; }
    return m;
}

// ---- the page kinds (PageTab.kind, src/slint/ui/pages.slint) ----
const std::vector<StripPageKind>& stripPageKinds() {
    static const std::vector<StripPageKind> t = {
        {1, "Decoder output", StripPolicy::NoPlugin, "shows every plugin's lines together: there is no one plugin to describe (a page filtered to one plugin, lane E35, takes a Strip row here)"},
        {2, "picture", StripPolicy::Strip, "one plugin's picture page"},
        {3, "panel", StripPolicy::Strip, "one plugin's table page"},
        {4, "instrument", StripPolicy::Strip, "one plugin's instrument face"},
        {5, "map", StripPolicy::Strip, "one plugin's map page"},
        {6, "Fitted modules", StripPolicy::NoPlugin, "the list of every module, each row with its own state chip"},
        {7, "module page", StripPolicy::Strip, "one module's own page"},
        {8, "Target details", StripPolicy::NoPlugin, "one map target, not a plugin"},
        {9, "Plugin store", StripPolicy::NoPlugin, "the catalogue, not a running plugin"},
        {10, "Patch presets", StripPolicy::NoPlugin, "the patch page's preset list"},
        {11, "Transmit", StripPolicy::NoPlugin, "the transmit page"},
        {12, "Sky", StripPolicy::NoPlugin, "the sky page (screen lane J)"},
        {13, "Antenna", StripPolicy::NoPlugin, "the antenna page (screen lane J)"},
    };
    return t;
}

bool pageKindHasStrip(int kind) {
    for (const StripPageKind& k : stripPageKinds()) { if (k.kind == kind) { return k.policy == StripPolicy::Strip; } }
    return false;
}

// ---- the words ----
std::string stripDuration(double seconds) {
    const long long s = seconds > 0.0 ? static_cast<long long>(std::floor(seconds + 1e-9)) : 0ll;
    if (s < 60) { return cascade::core::formatText(cascade::i18n::tr("%d s"), static_cast<int>(s)); }
    if (s < 3600) { return cascade::core::formatText(cascade::i18n::tr("%d min %02d s"), static_cast<int>(s / 60), static_cast<int>(s % 60)); }
    return cascade::core::formatText(cascade::i18n::tr("%d h %02d min"), static_cast<int>(s / 3600), static_cast<int>((s % 3600) / 60));
}

std::string stripRateLabel(double hz) {
    char buf[48];
    if (hz >= 1.0e6) {
        std::snprintf(buf, sizeof buf, "%.4f", hz / 1.0e6);
        std::string s(buf);
        while (!s.empty() && s.back() == '0') { s.pop_back(); }
        if (!s.empty() && s.back() == '.') { s.pop_back(); }
        return s + " MS/s";
    }
    std::snprintf(buf, sizeof buf, "%.0f kS/s", hz / 1.0e3);
    return std::string(buf);
}

bool stripRateOffered(const std::vector<double>& offered, double wantHz) {
    if (wantHz <= 0.0) { return false; }
    for (double r : offered) { if (std::fabs(r - wantHz) <= 1.0) { return true; } }
    return false;
}

}  // namespace foxsdr::slintkit
