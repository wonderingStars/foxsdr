// THE PLUGIN STATUS STRIP (lane E36; src/slint/strip_logic.hpp): the one function that says, for a plugin, whether it is being fed and why not, and the table of reasons behind it. No Slint, no engine.
//   1  the list of reasons is PINNED (names, order, where each is computed today and where it was shown before the strip)
//   2  each reason, from the inputs that make it
//   3  the order when two apply: the one the person can act on comes first
//   4  the keys: what each one does, that a key which retunes or starts a radio says so, and that none is offered when the program cannot take the action
//   5  fed: how long, the plugin's own line, "Nothing has been decoded"; a private-data plugin shows state and never content
//   6  EVERY page kind that exists has a row in the page-kind table (a kind added to kit_publish.cpp's pageModel without a row fails here)
//   7  the engine's reason number and wanted rate reach the strip through the DECODERS list
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "strip_logic.hpp"

#include "test_check.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace foxsdr::slintkit;
namespace fs = std::filesystem;

namespace {

PluginRow decoderRow() {
    PluginRow r;
    r.name = "Fixture Decoder";
    r.file = "fixture-decoder-1.0.0-abi3-win-x64.dll";
    r.runId = "fixture-decoder";
    r.caps = CASCADE_CAP_DECODER | CASCADE_CAP_PRESET;
    r.loaded = true;
    r.decoder = true;
    r.fed = true;
    r.radio = 1;
    return r;
}

StripInput runningInput(const PluginRow& row) {
    StripInput in;
    in.row = &row;
    in.receiverRunning = true;
    in.deviceOpen = true;
    in.openRadioMask = 1u;
    in.sampleRateHz = 2000000.0;
    in.deviceRatesHz = {250000.0, 1024000.0, 2000000.0, 2400000.0};
    return in;
}

const char* names[] = {"refused", "stopped", "switched-off", "on-other-radio", "rate-mismatch", "receiver-stopped", "asleep", "radio-opening", "no-radio",
                       "runner-sentence", "no-signal", "not-fed-unrecorded", "permission-tune", "permission-settings", "fed-silent", "fed-decoding"};

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_slint_host_strip\n");

    // ---- 1 the list is pinned ----
    {
        const auto& t = stripReasonTable();
        CHECK(t.size() == sizeof(names) / sizeof(names[0]));
        for (std::size_t i = 0; i < t.size() && i < sizeof(names) / sizeof(names[0]); ++i) {
            CHECK(std::string(t[i].name) == names[i]);
            CHECK(t[i].computedAt != nullptr && (std::string(t[i].computedAt).find(".cpp") != std::string::npos || std::string(t[i].computedAt).find(".h") != std::string::npos));   // the file the fact is computed in today
            CHECK(t[i].shownBefore != nullptr && std::string(t[i].shownBefore).size() > 8);                         // where the person met it before the strip (or "nowhere")
            CHECK(t[i].applies != nullptr && t[i].fill != nullptr);
        }
        std::set<int> ids;
        for (const StripReasonRow& r : t) { ids.insert(static_cast<int>(r.id)); }
        CHECK(ids.size() == t.size());   // one row a reason
        // THE ORDER: among the reasons for "not fed", the rows that offer a key come before the ones that offer none (Refused is first as nothing else is true of a file that did not load)
        bool seenNoKey = false;
        bool keyAfterNoKey = false;
        for (std::size_t i = 1; i < t.size() && t[i].id != StripReason::PermissionTune; ++i) {
            if (!t[i].hasKey) { seenNoKey = true; }
            else if (seenNoKey) { keyAfterNoKey = true; }
        }
        CHECK(!keyAfterNoKey);
        CHECK(!t.empty() && t.front().id == StripReason::Refused);
    }

    // ---- 2 each reason ----
    {
        PluginRow r = decoderRow();
        StripInput in = runningInput(r);
        in.decoded = true;
        StripModel m = stripFor(in);
        CHECK(m.shown && m.reason == StripReason::FedDecoding && m.fed && m.tone == StripTone::Good);

        in.decoded = false;
        in.fedSeconds = 192.0;
        m = stripFor(in);
        CHECK(m.reason == StripReason::FedSilent);
        CHECK(m.text.find("3 min 12 s") != std::string::npos);
        CHECK(m.text.find("Nothing has been decoded") != std::string::npos);
        CHECK(m.keyLabel.empty());

        PluginRow gone;   // no row at all: the strip is not shown
        StripInput none;
        CHECK(!stripFor(none).shown);

        PluginRow bad = decoderRow();
        bad.loaded = false; bad.fed = false; bad.error = "ABI 2 is not this build's 3";
        StripInput bi = runningInput(bad);
        m = stripFor(bi);
        CHECK(m.reason == StripReason::Refused && m.text.find("ABI 2 is not this build's 3") != std::string::npos && m.keyLabel.empty());
        bad.error.clear();
        CHECK(!stripFor(bi).text.empty());   // a refusal with no recorded reason still says something

        PluginRow stopped = decoderRow();
        stopped.stopped = true; stopped.fed = false;
        m = stripFor(runningInput(stopped));
        CHECK(m.reason == StripReason::Stopped && m.keyLabel == "START" && m.action == StripAction::StartPlugin && m.tone == StripTone::Warn);

        PluginRow off = decoderRow();
        off.switchedOff = true; off.fed = false; off.fault = "faulted 3 times";
        m = stripFor(runningInput(off));
        CHECK(m.reason == StripReason::SwitchedOff && m.action == StripAction::Reenable && m.text.find("faulted 3 times") != std::string::npos);

        PluginRow rate = decoderRow();
        rate.fed = false; rate.idleKind = 1; rate.wantRateHz = 2400000.0;
        rate.idle = "\"Fixture Decoder\" needs 2400000 Hz I/Q and the receiver is producing 2000000 Hz, so it is not being fed.";
        m = stripFor(runningInput(rate));
        CHECK(m.reason == StripReason::RateMismatch && m.text == rate.idle);
        CHECK(m.action == StripAction::SetRate && m.rateHz == 2400000.0);
        CHECK(m.keyLabel == "Set the radio to 2.4 MS/s");   // the key says it changes the radio, in its own words
        // a rate the radio does not offer: no key, the sentence stays
        StripInput noRate = runningInput(rate);
        noRate.deviceRatesHz = {250000.0, 1024000.0, 2000000.0};
        m = stripFor(noRate);
        CHECK(m.reason == StripReason::RateMismatch && m.action == StripAction::None && m.keyLabel.empty() && m.text == rate.idle);
        // a receiver that is not running has no "producing" rate: the receiver's own state is what is said
        StripInput stoppedRx = runningInput(rate);
        stoppedRx.receiverRunning = false;
        CHECK(stripFor(stoppedRx).reason == StripReason::ReceiverStopped);

        PluginRow plain = decoderRow();
        plain.fed = false;
        StripInput rs = runningInput(plain);
        rs.receiverRunning = false;
        m = stripFor(rs);
        CHECK(m.reason == StripReason::ReceiverStopped && m.action == StripAction::StartReceiver);
        CHECK(m.keyLabel == "Start the receiver");   // says that it starts the radio
        CHECK(m.text.find("stopped") != std::string::npos);

        StripInput opening = rs;
        opening.deviceOpen = false; opening.deviceOpening = true;
        m = stripFor(opening);
        CHECK(m.reason == StripReason::RadioOpening && m.keyLabel.empty());

        StripInput noRadio = rs;
        noRadio.deviceOpen = false;
        m = stripFor(noRadio);
        CHECK(m.reason == StripReason::NoRadio && m.keyLabel.empty() && m.text.find("No radio is open") != std::string::npos);

        PluginRow asleep = decoderRow();
        asleep.fed = false; asleep.asleep = true;
        m = stripFor(runningInput(asleep));
        CHECK(m.reason == StripReason::Asleep && m.action == StripAction::StartPlugin && m.keyLabel == "START");
        CHECK(m.text.find("nothing is using") != std::string::npos);

        PluginRow other = decoderRow();
        other.fed = false; other.radio = 2;
        m = stripFor(runningInput(other));   // radio 2 is not open (mask 1), and the page is radio 1's
        CHECK(m.reason == StripReason::OnOtherRadio && m.text.find("radio 2 is not open") != std::string::npos);
        CHECK(m.action == StripAction::RunHere && m.radio == 1 && m.keyLabel == "Run it on radio 1");
        StripInput two = runningInput(other);
        two.openRadioMask = 3u;   // radio 2 is open: it is fed there, and this page cannot say so
        m = stripFor(two);
        CHECK(m.reason == StripReason::OnOtherRadio && m.text.find("Radio 2 feeds it") != std::string::npos && m.tone == StripTone::Neutral);
        two.selectedRadio = 2;    // the page is radio 2's: the plugin is on this radio, nothing about another radio applies
        CHECK(stripFor(two).reason != StripReason::OnOtherRadio);

        PluginRow sentence = decoderRow();
        sentence.fed = false; sentence.idleKind = 2; sentence.idle = "\"Fixture Decoder\" failed to start (its create() returned nothing).";
        m = stripFor(runningInput(sentence));
        CHECK(m.reason == StripReason::RunnerSentence && m.text == sentence.idle);

        PluginRow plainPanel;   // a panel plugin that declares no decoder
        plainPanel.name = "Panel Only"; plainPanel.file = "panel-only-1.0.0-abi3-win-x64.dll"; plainPanel.caps = CASCADE_CAP_PANEL; plainPanel.loaded = true;
        m = stripFor(runningInput(plainPanel));
        CHECK(m.reason == StripReason::NoSignal && m.keyLabel.empty() && m.text.find("takes no signal") != std::string::npos);
        StripInput stoppedPanel = runningInput(plainPanel);
        stoppedPanel.receiverRunning = false;
        CHECK(stripFor(stoppedPanel).reason == StripReason::NoSignal);   // a plugin that takes no signal is not waiting for the receiver

        PluginRow unrecorded = decoderRow();
        unrecorded.fed = false;
        m = stripFor(runningInput(unrecorded));
        CHECK(m.reason == StripReason::NotFedUnrecorded && m.text.find("no reason") != std::string::npos);
    }

    // ---- 3 two reasons at once: the one the person can act on comes first ----
    {
        PluginRow r = decoderRow();
        r.fed = false; r.stopped = true; r.asleep = true; r.idleKind = 1; r.wantRateHz = 2400000.0; r.idle = "needs a rate";
        StripInput in = runningInput(r);
        in.receiverRunning = false;
        StripModel m = stripFor(in);
        CHECK(m.reason == StripReason::Stopped);   // stopped, asleep, rate mismatch and receiver stopped all apply: the plugin must be started before any other fix means anything

        r.stopped = false;
        m = stripFor(in);
        CHECK(m.reason == StripReason::ReceiverStopped);   // the receiver first (key), then the sleep

        // a plugin on another radio: this radio's rate sentence says nothing about it, so the radio comes first
        PluginRow two = decoderRow();
        two.fed = false; two.radio = 2; two.idleKind = 1; two.wantRateHz = 2400000.0; two.idle = "needs 2.4";
        CHECK(stripFor(runningInput(two)).reason == StripReason::OnOtherRadio);
        // no radio (no key) loses to asleep (key)
        PluginRow sl = decoderRow();
        sl.fed = false; sl.asleep = true;
        StripInput nr = runningInput(sl);
        nr.receiverRunning = false; nr.deviceOpen = false;
        CHECK(stripFor(nr).reason == StripReason::Asleep);
    }

    // ---- 4 permissions: only for a plugin that is fed and silent, with the key that is the person's press ----
    {
        PluginRow r = decoderRow();
        r.caps |= CASCADE_CAP_HOST_CLIENT;
        r.tuneAllowed = false;
        StripInput in = runningInput(r);
        in.lastDenied = r.file;
        StripModel m = stripFor(in);
        CHECK(m.reason == StripReason::PermissionTune);
        CHECK(m.action == StripAction::AllowTune && m.keyLabel == "Allow it to move the receiver");
        CHECK(m.text.find("refused") != std::string::npos);
        // decoding already: the refusal does not hide the good news
        in.decoded = true;
        CHECK(stripFor(in).reason == StripReason::FedDecoding);
        in.decoded = false;
        // it was granted: no permission strip
        r.tuneAllowed = true;
        CHECK(stripFor(in).reason == StripReason::FedSilent);
        // the refusal was another plugin's
        r.tuneAllowed = false;
        in.lastDenied = "other-plugin-1.0.0-abi3-win-x64.dll";
        CHECK(stripFor(in).reason == StripReason::FedSilent);
        // asked to change the radio's settings and was not allowed
        r.askedSettings = true; r.settingsAllowed = false;
        m = stripFor(in);
        CHECK(m.reason == StripReason::PermissionSettings && m.action == StripAction::AllowSettings && m.keyLabel == "Allow it to change the radio's settings");
    }

    // ---- 5 fed: the plugin's own line; private data shows state, never content ----
    {
        PluginRow r = decoderRow();
        StripInput in = runningInput(r);
        in.fedSeconds = 42.0;
        in.decoded = true;
        in.latestLine = "decoded 3 frames, last 12 s ago";
        StripModel m = stripFor(in);
        CHECK(m.reason == StripReason::FedDecoding);
        CHECK(m.text.find("42 s") != std::string::npos);
        CHECK(m.detail == "decoded 3 frames, last 12 s ago");
        r.caps |= CASCADE_FLAG_PRIVATE_DATA;
        m = stripFor(in);
        CHECK(m.reason == StripReason::FedDecoding && m.detail.empty() && m.text.find("decoded 3 frames") == std::string::npos);
        in.decoded = false;
        m = stripFor(in);
        CHECK(m.reason == StripReason::FedSilent && m.detail.empty());
        // not fed: the strip does not repeat a stale line
        PluginRow st = decoderRow();
        st.stopped = true; st.fed = false;
        StripInput si = runningInput(st);
        si.latestLine = "old news";
        CHECK(stripFor(si).detail.empty());
    }

    // ---- the words ----
    CHECK(stripDuration(0.0) == "0 s");
    CHECK(stripDuration(59.4) == "59 s");
    CHECK(stripDuration(60.0) == "1 min 00 s");
    CHECK(stripDuration(192.0) == "3 min 12 s");
    CHECK(stripDuration(3600.0 + 300.0) == "1 h 05 min");
    CHECK(stripDuration(-5.0) == "0 s");
    CHECK(stripRateLabel(2400000.0) == "2.4 MS/s");
    CHECK(stripRateLabel(2000000.0) == "2 MS/s");
    CHECK(stripRateLabel(250000.0) == "250 kS/s");
    CHECK(stripRateLabel(192000.0) == "192 kS/s");
    CHECK(stripRateLabel(1024000.0) == "1.024 MS/s");
    CHECK(stripRateOffered({250000.0, 2400000.0}, 2400000.0));
    CHECK(stripRateOffered({250000.0, 2400000.5}, 2400000.0));   // the radio's own figure is the nearest it can make
    CHECK(!stripRateOffered({250000.0, 2000000.0}, 2400000.0));
    CHECK(!stripRateOffered({}, 2400000.0));

    // ---- 6 every page kind has a row ----
    {
        const auto& kinds = stripPageKinds();
        std::set<int> have;
        for (const StripPageKind& k : kinds) { have.insert(k.kind); CHECK(k.why != nullptr && std::string(k.why).size() > 4); }
        for (int kind : {2, 3, 4, 5, 7}) { CHECK(pageKindHasStrip(kind)); }   // picture, panel, instrument, map and a module's page: one plugin's
        for (int kind : {1, 6, 8, 9, 10, 11, 12, 13}) { CHECK(!pageKindHasStrip(kind)); }
        CHECK(have.size() == kinds.size());
        // the kinds the publisher builds: every `case N:` of KitPublisher::pageModel's switch has a row. A kind added there without a row (and a decision: strip or not, and why) fails here.
        fs::path ui = argc > 1 ? fs::path(argv[1]) : fs::path();
        fs::path src = ui.empty() ? fs::path() : ui.parent_path() / "kit_publish.cpp";
        CHECK(!src.empty() && fs::exists(src));
        if (fs::exists(src)) {
            std::ifstream f(src, std::ios::binary);
            std::stringstream ss; ss << f.rdbuf();
            const std::string text = ss.str();
            const std::size_t at = text.find("PageTab KitPublisher::pageModel(");
            CHECK(at != std::string::npos);
            const std::size_t sw = text.find("switch (p.kind) {", at);
            const std::size_t end = text.find("default: break;", sw);
            CHECK(sw != std::string::npos && end != std::string::npos);
            const std::string body = text.substr(sw, end - sw);
            std::set<int> built;
            const std::regex caseRe("case ([0-9]+):");
            for (std::sregex_iterator it(body.begin(), body.end(), caseRe), e; it != e; ++it) { built.insert(std::stoi((*it)[1])); }
            CHECK(built.size() >= 13);
            for (int k : built) { CHECK(have.count(k) == 1); if (have.count(k) == 0) { std::printf("  page kind %d has no row in stripPageKinds()\n", k); } }
            for (int k : have) { CHECK(built.count(k) == 1); }   // and a row for a kind nothing builds is a stale row
        }
    }

    // ---- 7 the DECODERS list carries the engine's reason number and the wanted rate to the row ----
    {
        class Stub : public TableReader {
        public:
            std::vector<FoxListItem> plugins, decoders, rates;
            std::int32_t readList(std::uint32_t list, std::uint32_t index, FoxListItem* out) override {
                const std::vector<FoxListItem>* v = list == FOXAPI_LIST_PLUGINS ? &plugins : list == FOXAPI_LIST_DECODERS ? &decoders : list == FOXAPI_LIST_SAMPLE_RATES ? &rates : nullptr;
                if (v == nullptr) { return 0; }
                if (out != nullptr && index < v->size()) { *out = (*v)[index]; }
                return static_cast<std::int32_t>(v->size());
            }
            bool fact(const std::string&, std::string& out) override { out.clear(); return false; }
        } t;
        FoxListItem p{};
        p.structSize = sizeof(p);
        std::snprintf(p.name, sizeof p.name, "Fixture Decoder");
        std::snprintf(p.detail, sizeof p.detail, "fixture-decoder-1.0.0-abi3-win-x64.dll");
        p.flags = FOXAPI_ITEM_ACTIVE;
        p.value[0] = CASCADE_CAP_IQ_DECODER;
        t.plugins.push_back(p);
        FoxListItem d{};
        d.structSize = sizeof(d);
        std::snprintf(d.name, sizeof d.name, "Fixture Decoder");
        std::snprintf(d.detail, sizeof d.detail, "needs 2400000 Hz");
        d.value[0] = 1; d.value[1] = 2400000.0; d.value[2] = 1;
        t.decoders.push_back(d);
        FoxListItem rt{};
        rt.structSize = sizeof(rt);
        rt.value[0] = 2000000.0;
        t.rates.push_back(rt);
        rt.value[0] = 2400000.0;
        t.rates.push_back(rt);
        KitLists lists;
        readKitLists(t, lists, ReadOptions{});
        CHECK(lists.rows.size() == 1 && lists.rows[0].decoder);
        if (!lists.rows.empty()) {
            CHECK(lists.rows[0].idleKind == 1);
            CHECK(lists.rows[0].wantRateHz == 2400000.0);
        }
        CHECK(lists.sampleRatesHz.size() == 2 && lists.sampleRatesHz[1] == 2400000.0);
    }

    return testSummary("test_slint_host_strip");
}
