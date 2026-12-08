// A SOUND DEVICE'S NAME NEVER LEAVES THE COMPUTER (lane SN1, 2026-12-08).
//
// A sound device's name is the operating system's, and it is often a person's ("Anna's AirPods"). PRIVACY.md says a radio failure report holds the reason
// "with serial numbers, account names, computer names, addresses and frequencies taken out", and that the log names "the driver model, the layout and the
// rate, never the name of your sound device". The sound card source's own failure sentences quote the name, for the person at the screen. Here the REAL
// engine opens a stand-in sound card with such a name, fails in each way it can, and every byte that could be sent is searched for it:
//
//   the radio reports   the queue files and the bodies the sender posts (radio_fail, radio_close and their reason and logLines)
//   the log             DiagLog's ring (what the file, a crash report, a freeze report, an issue report and the problem report's attachment are made from)
//   an issue report     renderIssueReport, and the upload scrub of the ring
//   the usage report    Engine::telemetrySnapshot().toJson()
//
// and the line on screen is checked to still name the card.
//
// HERMETIC: the cards are fakes (nothing lists or opens this desk's audio inputs), the report transport is a vector, the per-user folders are scratch,
// telemetry points at a closed local port and no sound output is opened (FOXSDR_CI_NULL_AUDIO=1).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/issue_report.hpp"
#include "core/patch_graph.hpp"
#include "core/telemetry.hpp"
#include "gui/app_window.hpp"
#include "pass_seam.hpp"
#include "radio_report_rig.hpp"
#include "source/soundcard_source.hpp"
#include "test_check.hpp"
#include "test_host.hpp"

using cascade::source::SoundCardBackend;
using cascade::source::SoundCardDevice;
using cascade::source::SoundCardFormat;
using cascade::source::SoundCardSettings;
namespace pc = cascade::core::patch;
namespace fs = std::filesystem;

namespace {

// THE NAME UNDER TEST, and the one word of it that must appear in nothing sent.
const char* const kName = "Anna Example's Headset (USB Audio)";
const char* const kPerson = "Anna";
const char* const kApi = "Windows WASAPI";
const char* const kAlsa = "ALSA";
const char* const kAlsaOne = "Anna Example's Headset: USB Audio (hw:1,0)";
const char* const kAlsaTwo = "Anna Example's Headset: USB Audio (hw:2,0)";
const char* const kAlsaSaved = "Anna Example's Headset: USB Audio (hw:3,0)";

struct CardWorld {
    std::mutex m;
    std::vector<SoundCardDevice> devices;
    std::atomic<bool> refuse{false};   // open() refuses
    std::atomic<bool> dead{false};     // every open card: quiet, and not alive
};
CardWorld g_cards;

class FakeCard final : public SoundCardBackend {
public:
    ~FakeCard() override { close(); }
    std::vector<SoundCardDevice> listDevices() override {
        std::lock_guard<std::mutex> lk(g_cards.m);
        return g_cards.devices;
    }
    bool open(const SoundCardDevice&, int channels, double, bool, PushFn push, void* user, std::string& error) override {
        if (g_cards.refuse.load()) {
            error = "Invalid device";
            return false;
        }
        close();
        feeding_ = true;
        open_ = true;
        feeder_ = std::thread([this, push, user, channels] {
            std::vector<float> block(static_cast<std::size_t>(480 * channels), 0.0f);
            while (feeding_.load()) {
                if (!g_cards.dead.load()) { push(user, block.data(), 480); }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
        return true;
    }
    void close() override {
        feeding_ = false;
        if (feeder_.joinable()) { feeder_.join(); }
        open_ = false;
    }
    bool alive() override { return open_.load() && !g_cards.dead.load(); }

private:
    std::atomic<bool> open_{false};
    std::atomic<bool> feeding_{false};
    std::thread feeder_;
};

std::shared_ptr<SoundCardBackend> makeCard() { return std::make_shared<FakeCard>(); }

std::unique_ptr<cascade::source::DeviceSource> makeDevice(const std::string& kind) {
    if (kind != "soundcard") { return nullptr; }
    return std::make_unique<cascade::source::SoundCardSource>(&makeCard);
}

std::vector<cascade::source::NativeDeviceInfo> noRadios() { return {}; }

SoundCardDevice device(int index, const char* name, const char* api = kApi) {
    SoundCardDevice d;
    d.index = index;
    d.name = name;
    d.hostApi = api;
    d.maxInputChannels = 2;
    d.defaultRateHz = 48000.0;
    d.isDefault = index == 0;
    d.rates = {{48000.0, false}, {96000.0, false}};
    return d;
}

void setCards(std::vector<SoundCardDevice> v) {
    std::lock_guard<std::mutex> lk(g_cards.m);
    g_cards.devices = std::move(v);
}

SoundCardSettings card(const char* name, const char* api = kApi) {
    SoundCardSettings s;
    s.device = name;
    s.hostApi = api;
    s.cardRateHz = 48000.0;
    s.format = SoundCardFormat::RealMono;
    s.pickedFromList = true;
    return s;
}

void resetWorld() {
    setCards({device(0, kName)});
    g_cards.refuse = false;
    g_cards.dead = false;
    cascade::core::DiagLog::instance().resetForTest();
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

fs::path g_scratch;

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    g_scratch = fs::temp_directory_path() / ("foxsdr_sound_name_" + std::to_string(pid));
    fs::create_directories(g_scratch);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, s); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");
    setEnv("CASCADE_CONFIG_TEST", "1");
    setEnv("FOXSDR_INSTANCE_SCOPE", "sn1name" + std::to_string(pid));
}

}  // namespace

namespace cascade::gui {

// The friend AppWindow names for its tests (see AppWindow::testHooks_).
struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.soundCardBackend = &makeCard;
        cascade::engine::Engine::testHooks_.makeDevice = &makeDevice;
        cascade::engine::Engine::testHooks_.nativeScan = &noRadios;
    }
    static bool settle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).soundCardOpenPending_ || th::engine(a).soundCardScanPending_; })) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSoundCard(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
    static bool open(AppWindow& a, const SoundCardSettings& s) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).sourceSel_ = AppWindow::kSoundCardRow;
            th::engine(a).soundCard_ = s;
            th::engine(a).launchSoundCardOpen(false, s);
        });
        return settle(a);
    }
    static void restore(AppWindow& a, const cascade::core::AppConfig& cfg) {
        passseam::on(th::engine(a), [&] { th::applyConfig(a, cfg); });
    }
    // WHAT THE PERSON SEES: the source's error line and the "not connected" line.
    static std::string screen(AppWindow& a) {
        return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).sourceError_ + "\n" + th::engine(a).soundCardMissing_; });
    }
    static std::string kind(AppWindow& a) {
        return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).sourceKind_; });
    }
    static std::string usageJson(AppWindow& a) {
        return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).telemetrySnapshot().toJson(); });
    }
    static void reportsPass(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).radioReportsPass(); }); }
    static void startReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { (void)th::engine(a).pipeline_.start(); }); }
    static bool faulted(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).pipeline_.faulted(); }); }
    static std::string faultText(AppWindow& a) {
        return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).pipeline_.faultMessage(); });
    }
    static void selectGenerator(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(0); }); }

    static pc::NodeId addPatchCard(AppWindow& a, const std::string& deviceKey) {
        a.patchSeeded_ = true;
        return passseam::read<pc::NodeId>(th::engine(a), [&] {
            const pc::NodeId n = th::engine(a).patchGraph_.addNode(pc::NodeKind::Radio, "Radio");
            if (pc::Node* node = th::engine(a).patchGraph_.mutableNode(n)) {
                node->device = deviceKey;
                node->rateHz = 48000.0;
                node->on = true;
            }
            th::engine(a).patchRunning_ = true;
            th::engine(a).patchWasOpen_ = true;
            return n;
        });
    }
    static void patchStep(AppWindow& a) { passseam::custom(th::engine(a), [&] { th::engine(a).patchReconcile(); }); }
    static std::string patchError(AppWindow& a, pc::NodeId id) {
        return passseam::read<std::string>(th::engine(a), [&] {
            const auto it = th::engine(a).patchRadioError_.find(id);
            return it == th::engine(a).patchRadioError_.end() ? std::string() : it->second;
        });
    }
    static bool patchHasRadio(AppWindow& a, pc::NodeId id) {
        return passseam::read<bool>(th::engine(a), [&] {
            return th::engine(a).patchRadios_.count(id) != 0 && th::engine(a).patchRadioPending_.count(id) == 0;
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

bool has(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

std::string ringText() {
    std::string all;
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) { all += l + "\n"; }
    return all;
}

// EVERY BYTE THAT COULD LEAVE, gathered and searched. `sent` is filled with what the sender posted.
void expectNameNowhere(cascade::gui::AppWindow& app, rrrig::Rig& rig, std::vector<rrrig::json>* sent = nullptr) {
    (void)cascade::core::radioreport::global().waitDiskIdleForTest(5000);   // (a report waits for no file: let the writer finish first)
    std::string queue;
    for (const std::string& f : cascade::core::radioreport::readQueueFiles((rig.dir / "radio-reports").string())) { queue += f; }
    const std::vector<rrrig::json> posted = rig.flush();
    if (sent != nullptr) { *sent = posted; }
    std::string bodies;
    {
        std::lock_guard<std::mutex> lk(rig.server.mu);
        for (const std::string& b : rig.server.bodies) { bodies += b + "\n"; }
    }
    std::string uploaded;
    for (const std::string& l : cascade::core::scrubUploadLog(cascade::core::DiagLog::instance().ringSnapshot())) { uploaded += l + "\n"; }
    const std::string issue = cascade::core::issue::renderIssueReport(cascade::core::health::Recovered::CloseLeak);
    struct Place {
        const char* name;
        const std::string* text;
    };
    const std::string usage = Access::usageJson(app);
    const std::string log = ringText();
    for (const Place& p : {Place{"the radio report queue", &queue}, Place{"the radio report bodies sent", &bodies}, Place{"the log ring", &log},
                           Place{"the log as a report uploads it", &uploaded}, Place{"an issue report", &issue}, Place{"the usage report", &usage}}) {
        const std::size_t at = p.text->find(kPerson);
        if (at != std::string::npos) {
            const std::size_t from = at > 90 ? at - 90 : 0;
            std::printf("    NAME IN %s: ...%s...\n", p.name, p.text->substr(from, 200).c_str());
        }
        CHECK(at == std::string::npos);
    }
}

// The one failure report among `sent`, and its reason.
std::string reasonOf(const std::vector<rrrig::json>& sent, const char* kind) {
    std::string out;
    int n = 0;
    for (const rrrig::json& m : sent) {
        if (m.is_object() && m.value("kind", std::string()) == kind) {
            ++n;
            out = m["body"].value("reason", std::string());
        }
    }
    if (n != 1) { std::printf("    %d message(s) of kind %s\n", n, kind); }
    CHECK(n == 1);
    return out;
}

// --- The receiver's sound card that does not open -------------------------------------------

void receiverCardThatDoesNotOpen(const char* title, const std::vector<SoundCardDevice>& cards, const SoundCardSettings& want, bool refuse, bool atStartup,
                                 const char* sentencePart) {
    std::printf("  %s\n", title);
    resetWorld();
    setCards(cards);
    g_cards.refuse = refuse;
    th::TestWindow app;
    rrrig::Rig rig;
    if (atStartup) {
        cascade::core::AppConfig cfg;
        cfg.sourceKind = "soundcard";
        cfg.soundCard.device = want.device;
        cfg.soundCard.hostApi = want.hostApi;
        cfg.soundCard.rateHz = want.cardRateHz;
        cfg.soundCard.format = "real";
        cfg.volume = 0.0f;
        Access::restore(app, cfg);
        CHECK(Access::settle(app));
    } else {
        CHECK(Access::open(app, want));
    }
    // ON SCREEN THE NAME STAYS: the person has to know which card.
    const std::string screen = Access::screen(app);
    std::printf("    screen: %s\n", screen.c_str());
    CHECK(has(screen, kPerson));
    std::vector<rrrig::json> sent;
    expectNameNowhere(app, rig, &sent);
    // ...and what is sent still says what went wrong
    const std::string reason = reasonOf(sent, "radio_fail");
    std::printf("    sent reason: %s\n", reason.c_str());
    CHECK(has(reason, sentencePart));
}

// --- The receiver's sound card that stops -----------------------------------------------------

void receiverCardThatStops() {
    // The engine keeps no device pointer for the receiver's sound card, so its journal does not follow it and no row is made today. Held here so that
    // the day it is followed, the fault's sentence (which quotes the card) still leaves without the name.
    std::printf("  the receiver's running sound card stops\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    CHECK(Access::open(app, card(kName)));
    CHECK(Access::kind(app) == "soundcard");
    Access::reportsPass(app);   // the journal takes the open radio up
    Access::startReceiver(app);
    g_cards.dead = true;
    const auto t0 = std::chrono::steady_clock::now();
    while (!Access::faulted(app) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(Access::faulted(app));
    CHECK(has(Access::faultText(app), kPerson));   // on screen the name stays
    Access::reportsPass(app);                      // the fault is latched
    Access::selectGenerator(app);
    Access::reportsPass(app);                      // ...and the radio's ending said
    expectNameNowhere(app, rig);
}

// --- The Patch page's sound card -----------------------------------------------------------------

std::string patchKey() { return pc::makeDeviceKey("soundcard", cascade::source::soundCardDeviceArgs(kName, kApi)); }

void patchCardThatDoesNotOpen() {
    std::printf("  a Patch page sound card that does not open: the log line and the report's log lines\n");
    resetWorld();
    g_cards.refuse = true;
    th::TestWindow app;
    rrrig::Rig rig;
    const pc::NodeId id = Access::addPatchCard(app, patchKey());
    const auto t0 = std::chrono::steady_clock::now();
    while (Access::patchError(app, id).empty() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
        Access::patchStep(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(has(Access::patchError(app, id), kPerson));   // on the node's face the name stays
    CHECK(has(ringText(), "would not open"));
    // A SECOND failure, so that its report's log lines hold the first one's log line.
    CHECK(Access::open(app, card(kName)));
    std::vector<rrrig::json> sent;
    expectNameNowhere(app, rig, &sent);
    bool linesCarried = false;
    for (const rrrig::json& m : sent) {
        if (m.value("kind", std::string()) != "radio_fail") { continue; }
        for (const rrrig::json& l : m["body"]["logLines"]) { linesCarried = linesCarried || has(l.get<std::string>(), "would not open"); }
    }
    CHECK(linesCarried);
}

void patchCardThatStops() {
    std::printf("  a Patch page sound card that stops: the log line\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    const pc::NodeId id = Access::addPatchCard(app, patchKey());
    auto stepUntil = [&](const std::function<bool()>& done) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!done() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
            Access::patchStep(app);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return done();
    };
    CHECK(stepUntil([&] { return Access::patchHasRadio(app, id); }));
    g_cards.dead = true;
    CHECK(stepUntil([&] { return has(ringText(), "patch: radio stopped"); }));
    CHECK(has(Access::patchError(app, id), kPerson));   // on the node's face the name stays
    expectNameNowhere(app, rig);
}

// --- The rule itself: what the log writer and the upload scrub do with a name ---------------------

void theRule() {
    std::printf("  the masking rule: any sentence, quoted or not, and a line too long to keep whole\n");
    using cascade::core::kSoundDeviceMask;
    using cascade::core::maskSoundDeviceNames;
    cascade::core::DiagLog::instance().resetForTest();
    cascade::core::noteSoundDeviceName(kName);
    cascade::core::noteSoundDeviceName("Anna");      // a second card, whose name is inside the first one's
    cascade::core::noteSoundDeviceName("default");   // ALSA's own plugin
    cascade::core::noteSoundDeviceName("Zq");        // too short to look for in a sentence
    cascade::core::noteSoundDeviceName("device");    // a name that is a word of the mask itself
    cascade::core::noteSoundDeviceName("");
    const std::string mask = kSoundDeviceMask;

    // a sentence nobody has written yet: the name without quotes, in the middle
    CHECK(maskSoundDeviceNames(std::string("could not start ") + kName + " again") == "could not start " + mask + " again");
    CHECK(maskSoundDeviceNames(std::string("\"") + kName + "\" and \"Anna\"") == "\"" + mask + "\" and \"" + mask + "\"");
    // a short or system name: masked where it is quoted as a device's, left alone as a word
    CHECK(maskSoundDeviceNames("the default rate; \"default\" refused it") == "the default rate; \"" + mask + "\" refused it");
    CHECK(maskSoundDeviceNames("Zq is not \"Zq\"") == "Zq is not \"" + mask + "\"");
    // part of a longer word is not the device
    CHECK(maskSoundDeviceNames("Annapolis") == "Annapolis");

    // THE UPLOAD SCRUB, which a report's reason and every uploaded line go through
    const std::string up = cascade::core::scrubUploadLine(std::string("patch: could not start ") + kName + " again");
    CHECK(!has(up, kPerson) && !has(up, "Headset") && has(up, mask));

    // THE LOG WRITER: a line whose cut would fall inside the name keeps no half of it. EVERY place the cut can fall is tried, through each of the three
    // formatting entry points. The name here is LONG, as a Bluetooth headset's is: a line is cut again behind its time stamp, so only a name longer than
    // the stamp could be left half by the first cut.
    const char* const longName = "Clara Example's Wireless Headset Hands-Free AG Audio (Bluetooth)";
    cascade::core::noteSoundDeviceName(longName);
    for (int writer = 0; writer < 3; ++writer) {
        cascade::core::DiagLog::instance().resetForTest();
        for (std::size_t n = 100; n <= 190; ++n) {
            const std::string filler(n, 'x');
            if (writer == 0) { cascade::core::diagLogf("patch: %s %s", filler.c_str(), longName); }
            if (writer == 1) { cascade::core::diagWarnf("patch: %s %s", filler.c_str(), longName); }
            if (writer == 2) { cascade::core::DiagLog::instance().writef("info", "patch: %s %s", filler.c_str(), longName); }
        }
        const std::string cut = ringText();
        CHECK(!has(cut, "Clara"));
        CHECK(has(cut, mask));
    }
    cascade::core::DiagLog::instance().write("info", (std::string("patch: \"") + kName + "\" stopped").c_str());
    const std::string log = ringText();
    CHECK(!has(log, "Ann") && !has(log, "Headset"));
    CHECK(has(log, mask));

    // ...and a card the settings text names but cannot be read as: the sentence quotes the text itself
    cascade::source::SoundCardSource unread(&makeCard);
    CHECK(!unread.open("device=Berta%20Example%20Mic,api=ALSA,format=nonsense"));
    CHECK(has(unread.lastError(), "Berta"));
    cascade::core::diagWarnf("patch: radio node 1 would not open: %s", unread.lastError());
    CHECK(!has(ringText(), "Berta"));
}

// --- The sound OUTPUT: no line of the program's sink code is given the device's name -------------------

void theOutputLinesNameNoDevice() {
    std::printf("  the sound output's log lines never take a device's name\n");
    const fs::path sink = fs::path(__FILE__).parent_path().parent_path() / "src" / "sink";
    int calls = 0;
    int files = 0;
    for (const fs::directory_entry& e : fs::directory_iterator(sink)) {
        if (e.path().extension() != ".cpp") { continue; }
        ++files;
        std::ifstream in(e.path(), std::ios::binary);
        const std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        for (std::size_t at = 0; at < src.size(); ++at) {
            if (src.compare(at, 9, "diagLogf(") != 0 && src.compare(at, 10, "diagWarnf(") != 0) { continue; }
            const std::size_t end = src.find(");", at);
            if (end == std::string::npos) { break; }
            const std::string call = src.substr(at, end - at);
            ++calls;
            for (const char* nameOf : {"openedName_", "->name", ".name", "deviceName", "lastGood", "lastName"}) {
                if (has(call, nameOf)) {
                    std::printf("    %s: a log call is given %s: %s\n", e.path().filename().string().c_str(), nameOf, call.c_str());
                    CHECK(!has(call, nameOf));
                }
            }
        }
    }
    CHECK(files > 0 && calls >= 5);   // the pin read the real sources
}

}  // namespace

int main() {
    std::printf("test_soundcard_name_not_sent\n");
    isolate();
    Access::installHooks();

    std::vector<SoundCardDevice> plain{device(0, kName)};
    receiverCardThatDoesNotOpen("the saved card refuses to open at start-up", plain, card(kName), true, true, "Invalid device");

    std::vector<SoundCardDevice> noRate{device(0, kName)};
    noRate[0].rates.clear();
    receiverCardThatDoesNotOpen("a card that offers no usable rate", noRate, card(kName), false, false, "offers no sample rate");

    std::vector<SoundCardDevice> refusing = noRate;
    refusing[0].probeRefusal = " (Windows error 0x80070005): Invalid device";
    receiverCardThatDoesNotOpen("a card that refused every rate it was asked", refusing, card(kName), false, false, "the card refused to open");

    std::vector<SoundCardDevice> mono{device(0, kName)};
    mono[0].maxInputChannels = 1;
    SoundCardSettings iq = card(kName);
    iq.format = SoundCardFormat::IqStereo;
    receiverCardThatDoesNotOpen("a one-channel card asked for I/Q", mono, iq, false, false, "has one input channel");

    SoundCardSettings twin = card(kAlsaSaved, kAlsa);
    receiverCardThatDoesNotOpen("two identical ALSA cards and a saved name that fits both", {device(0, kAlsaOne, kAlsa), device(1, kAlsaTwo, kAlsa)}, twin, false,
                                true, "could be any of");

    // A CARD THAT IS NOT CONNECTED already sends a fixed sentence (engine_soundcard.cpp): held here so it stays so.
    receiverCardThatDoesNotOpen("a saved card that is not connected", {device(0, "Line In (Other)")}, card(kName), false, true, "the card is not connected");

    receiverCardThatStops();
    patchCardThatDoesNotOpen();
    patchCardThatStops();
    theRule();
    theOutputLinesNameNoDevice();

    const int rc = testSummary("test_soundcard_name_not_sent");
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return rc;
}
