// setup_win_run.cpp - see setup_win_run.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "setup_win_run.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/i18n.hpp"
#include "core/own_plugins.hpp"
#include "core/package_identity.hpp"
#include "core/plugin_host.hpp"
#include "core/plugin_repo.hpp"
#include "core/radio_setup.hpp"
#include "core/setup_fit.hpp"
#include "core/config_halves.hpp"
#include "core/setup_look.hpp"
#include "core/setup_radio_check.hpp"
#include "core/sys_device_watch.hpp"
#include "core/thread_beats.hpp"
#include "core/winusb_install.hpp"
#include "host_tick.hpp"
#include "user_wait.hpp"
#include "setup_win_hooks.hpp"
#include "setup_win_publish.hpp"
#include "simple_view_choice.hpp"
#include "core/window_handover.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace foxsdr::setupwin {

namespace {

namespace cs = cascade::core::setup;
namespace sc = cascade::core::setupcheck;
namespace fs = std::filesystem;

// The maker's page in the person's own browser. https only (RK1 hands over nothing else); a hermetic run (FOXSDR_CI_NULL_AUDIO=1) opens nothing.
bool openUrlInBrowser(const std::string& url) {
    if (url.rfind("https://", 0) != 0) { return false; }
    if (const char* b = std::getenv("FOXSDR_CI_NULL_AUDIO"); b != nullptr && b[0] == '1') { return false; }
#ifdef _WIN32
    const std::wstring w(url.begin(), url.end());
    return foxsdr::slintwait::openWithShell(w);   // the one shared "open" helper: a SmartScreen question in front of the page never counts as a freeze of this window
#else
    return false;
#endif
}

std::int64_t steadyMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// An EngineIo over ONE session (a FoxSession may not be used from two threads at once: the worker has its own, the window thread uses the program's).
EngineIo ioOver(const FoxEngineApi* api, FoxSession* s) {
    EngineIo io;
    io.readList = [api, s](std::uint32_t list, std::uint32_t index, FoxListItem* out) {
        if (out != nullptr) { out->structSize = sizeof(*out); }
        return api->read_list(s, list, index, out);
    };
    io.fact = [api, s](const std::string& key, std::string& out) {
        out.clear();
        char buf[512];
        std::int32_t n = api->get_setting(s, key.c_str(), buf, sizeof(buf));
        if (n >= static_cast<std::int32_t>(sizeof(buf))) {
            out.resize(static_cast<std::size_t>(n) + 1u);
            n = api->get_setting(s, key.c_str(), out.data(), out.size());
            out.resize(n >= 0 ? std::min(static_cast<std::size_t>(n), out.size() - 1u) : 0u);
        } else if (n >= 0) {
            out.assign(buf, static_cast<std::size_t>(n));
        }
        return n >= 0;
    };
    io.submit = [api, s](const FoxCommand& c) {
        FoxCommand cc = c;
        cc.structSize = sizeof(cc);
        FoxSubmitResult r{};
        r.structSize = sizeof(r);
        (void)api->submit(s, &cc, 1, &r);
        FoxCommandResult drain[8];
        for (auto& x : drain) { x.structSize = sizeof(x); }
        (void)api->poll_results(s, drain, 8);   // answers are read and dropped: nothing builds up
    };
    io.state = [api, s](FoxReceiverState& st) {
        st.structSize = sizeof(st);
        return api->read_state(s, &st) >= 0;
    };
    io.spectrum = [api, s](std::uint64_t since, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) { return api->read_spectrum(s, since, &info, bins, cap); };
    io.nowMs = steadyMs;
    return io;
}

// The real plugin port: the plugin store's own install (the same call the store's button makes), then the record that makes the plugin managed.
class RepoInstallPort : public cs::PluginInstallPort {
public:
    explicit RepoInstallPort(std::shared_ptr<cascade::core::PluginRepo> repo) : repo_(std::move(repo)) {}
    cs::InstallResult install(const cascade::core::PluginCatalogEntry& e, const std::string& dir) override {
        cs::InstallResult r;
        std::string path, err;
        if (!repo_->install(e, dir, path, err)) {
            r.error = err;
            return r;
        }
        std::string recErr;
        (void)cascade::core::PluginRepo::recordInstall(dir, e, recErr);
        r.ok = true;
        return r;
    }
private:
    std::shared_ptr<cascade::core::PluginRepo> repo_;
};

// "<family>:<vid>:<pid>:<n>" is setup's name for a radio it tested: select that one's row.
void selectRadioById(EngineIo& io, const std::string& radioId) {
    const std::string row = rowForRadioId(io, radioId);
    if (row.empty()) { return; }
    FoxCommand c{};
    c.structSize = sizeof(c);
    c.op = FOXAPI_OP_SELECT_SOURCE;
    std::snprintf(c.text, sizeof(c.text), "%s", row.c_str());
    io.submit(c);
}

// The receiver position through the running engine's own command (the setup's Location step at its end, and the place entry on its own).
bool setPositionLive(const FoxEngineApi* api, FoxSession* session, double latDeg, double lonDeg) {
    EngineIo io = ioOver(api, session);
    FoxCommand c{};
    c.structSize = sizeof(c);
    c.op = FOXAPI_OP_SET_POSITION;
    c.num[0] = latDeg;
    c.num[1] = lonDeg;
    io.submit(c);
    return true;
}

// Store 1 of the look (AppConfig::uiLook) in the RUNNING program: the engine holds the interface's half and the program's window reads it back from there (fact.config.interface) when it starts, so the
// half is read from the engine, the one key changed, and the whole half handed back (it replaces the half held: lane's duties do the same). False when the engine served no half or refused the new one.
bool saveUiLookLive(const FoxEngineApi* api, FoxSession* session, cs::Look look) {
    if (api == nullptr || session == nullptr || !FOXAPI_HAS(api, submit_text)) { return false; }
    EngineIo io = ioOver(api, session);
    std::string document;
    if (!io.fact || !io.fact("fact.config.interface", document) || document.empty()) { return false; }
    cascade::core::AppConfig half;
    std::string err;
    if (!cascade::core::parseInterfaceHalf(document, half, err)) { return false; }
    half.uiLook = cs::lookWord(look);
    const cascade::core::cmd::QueuedCommand q = cascade::core::cmd::makeText(FOXAPP_OP_INTERFACE_CONFIG, cascade::core::serializeInterfaceHalf(half));
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    const std::int32_t n = api->submit_text(session, &q.c, q.longText.data(), static_cast<std::uint32_t>(q.longText.size()), &sr);
    return !(n < 0 || (sr.status != FOXAPI_OK && sr.status != FOXAPI_NO_CHANGE));
}

// What the end does to the RUNNING engine: its own commands (the engine already holds the settings, and a file written beside it would be overwritten by its next save).
bool applyToEngine(const FoxEngineApi* api, FoxSession* session, const cs::SetupOutcome& o) {
    EngineIo io = ioOver(api, session);
    auto send = [&](FoxCommand c) { io.submit(c); };
    if (o.location.positionSet) { (void)setPositionLive(api, session, o.location.latDeg, o.location.lonDeg); }
    if (o.applyUsageReports) {   // false: an existing person who did not change it - nothing is sent to the engine, so their choice cannot move
        FoxCommand c{};
        c.structSize = sizeof(c);
        c.op = FOXAPP_OP_TELEMETRY_CONSENT;
        c.ival[0] = o.usageReports ? 1 : 0;
        send(c);
    }
    if (o.applyRadio && (o.radio == cs::RadioOutcome::Working || o.radio == cs::RadioOutcome::WorkingNoSignal) && !o.radioId.empty()) { selectRadioById(io, o.radioId); }
    // the sound output the person heard the tune on (the Windows default is no choice: the engine keeps its own): through the engine's own AUDIO_DEVICE command (the join, hand change e)
    if (o.soundHeard && !o.soundOutput.empty()) { (void)selectOutputByName(io, o.soundOutput); }
    return true;
}

}  // namespace

cs::LookPorts liveLookPorts(const FoxEngineApi* api, FoxSession* session, const std::string& configPath, std::function<bool(cs::Look)> saveViewChoice) {
    cs::LookPorts p;
    p.configPath = configPath;
    p.saveUiLook = [api, session](cs::Look l) { return saveUiLookLive(api, session, l); };
    p.saveViewChoice = std::move(saveViewChoice);
    return p;
}

bool fixSheetDueNow(const std::string& configPath, const std::string& savedSourceKind) {
    namespace rs = cascade::core::radiosetup;
    const fs::path dir = fs::path(configPath).parent_path();
    if (cs::setupNeed(dir) != cs::SetupNeed::NotNeeded) { return false; }
    const std::int64_t today = sc::dayNumber(static_cast<std::int64_t>(std::time(nullptr)));
    if (sc::lastFixAskedDay(dir) >= 0 && sc::lastFixAskedDay(dir) >= today) { return false; }   // cheap: asked already today
    rs::Inventory inv = rs::collectInventory();
    const rs::Findings f = rs::assess(inv);
    const std::string family = savedSourceKind.empty() ? std::string() : rs::familyForDriver(savedSourceKind);
    const sc::FixOfferInputs in = sc::fixOfferInputsFrom(f, family, sc::radioNotReady(dir), sc::lastFixAskedDay(dir), today);
    return sc::shouldOfferFix(in);
}

// ---- one setup, on its window ----------------------------------------------------------------------------------------------------------------------------------------------
struct SetupSession::Impl {
    RunInputs in;
    std::shared_ptr<EngineIo> io = std::make_shared<EngineIo>();
    std::shared_ptr<cs::SetupHost> host;
    std::optional<slint::ComponentHandle<SetupWindow>> win;   // no default handle exists: made when the window is
    foxsdr::slinthost::HostTick timer;   // house rule 6: the one place that holds a Slint timer
    std::thread worker;
    std::atomic<bool> stop{false};
    std::unique_ptr<cascade::core::sys::DeviceArrivalWatcher> watcher;
    unsigned lastGen = ~0u;
    bool running = false;
    RunOutcome out;
    std::shared_ptr<cs::SetupData> data;
    std::optional<SavedSource> saved;    // an existing person's radio, as it was when setup opened
    std::function<void()> onDone;

    explicit Impl(RunInputs i) : in(std::move(i)) {}

    void finish() {
        if (!running) { return; }
        running = false;
        timer.stop();
        if (win) { (*win)->hide(); }
        stop = true;
        if (watcher) { watcher->stop(); }
        if (worker.joinable()) { worker.join(); }
        out.openedFoxSdr = out.openedFoxSdr || host->openedFoxSdr();
        out.setupFinished = host->result().done;
        out.sheetFixPressed = host->sheetFixPressed();
        out.finish = host->result();
        if (saved && host->radioToRestore()) {   // an existing person's radio check ended without them taking another radio: theirs is put back
            EngineIo io = ioOver(in.api, in.session);
            io.sleepMs = [this](int ms) {
                if (in.ownHeartbeat) { (void)in.api->heartbeat(in.session); }
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            };
            restoreSavedSource(io, *saved, 9000);
        } else if (!out.setupFinished) {   // closed early: the check let go of the radio it tested; the one that works is selected again, so the person is not left on the signal generator
            const std::string id = host->chosenRadioId();   // (empty for an existing person)
            if (!id.empty()) { EngineIo io = ioOver(in.api, in.session); selectRadioById(io, id); out.radioLeftSelected = true; }
        }
        if (!out.setupFinished) { host->noteClosed(); }   // the offer to an existing person is made once: closed counts
        else { EngineIo io = ioOver(in.api, in.session); askForStreetMaps(io); }   // finished in a running program: the street maps are fetched now
        if (onDone) { auto cb = onDone; onDone = nullptr; cb(); }
    }
};

SetupSession::SetupSession(RunInputs in) : impl_(std::make_unique<Impl>(std::move(in))) {}
SetupSession::~SetupSession() { if (impl_) { impl_->finish(); } }
bool SetupSession::active() const { return impl_ && impl_->running; }
const RunOutcome& SetupSession::outcome() const { return impl_->out; }
void SetupSession::onDone(std::function<void()> cb) { impl_->onDone = std::move(cb); }

void askForAircraftPlugin(const RunInputs& in, bool engineWaits) {
    const bool asked = cascade::core::requestOwnPlugin(fs::path(in.configPath).parent_path(), cascade::core::kAircraftPlugin, false);
    if (!asked && !engineWaits) { return; }   // there once already, or asked at an earlier start and looked at by the engine at this one
    EngineIo io = ioOver(in.api, in.session);
    askForStreetMaps(io);   // the engine looks at the notes again
}

bool SetupSession::start() {
    Impl& m = *impl_;
    RunInputs& in = m.in;
    const fs::path dir = fs::path(in.configPath).parent_path();
    const bool packaged = in.storePackage || cascade::core::runningInPackage();

    EngineHookOptions ho;
    ho.packaged = packaged;
    ho.nowMs = steadyMs;
    ho.persistNotReady = [dir](bool b) { (void)sc::setRadioNotReady(dir, b); };

    cs::HostPorts p;
    p.settingsDir = dir;
    p.origin = in.origin;
    p.guard = in.guard;
    p.radioHooks = makeEngineHooks(m.io, ho);
    p.sound = std::shared_ptr<cs::SoundPort>(makeDeviceSoundPort());
    p.today = sc::dayNumber(static_cast<std::int64_t>(std::time(nullptr)));
    p.finish.configPath = in.configPath;
    p.finish.storePackage = packaged;
    p.finish.saveViewChoice = in.saveViewChoice;
    p.finish.saveUiLook = [api = in.api, s = in.session, own = in.saveViewChoice](cs::Look l) {
        const bool ok = saveUiLookLive(api, s, l);
        // Classic reaches no view writer by the look's rule, yet the program's own copy of the settings must carry the word too, or its next save puts the old one back.
        if (l == cs::Look::Classic && own) { (void)own(l); }
        return ok;
    };
    p.finish.setPosition = [api = in.api, s = in.session](double lat, double lon) { return setPositionLive(api, s, lat, lon); };
    p.finish.applyToEngine = [api = in.api, s = in.session](const cs::SetupOutcome& o) { return applyToEngine(api, s, o); };
    // AN EXISTING PERSON (the one offer after an update, or "run the setup again"): the setup starts from what they have, and changes only what they change
    if (in.mode == cs::SetupHost::Mode::Setup && in.origin != cs::Origin::NewProfile) {
        cs::CurrentSettings now;
        const auto simpleOn = [](const std::string& view3d) { return foxsdr::simpleview::withSimpleChoice(view3d, true) == view3d; };
        if (cs::readCurrentSettings(in.configPath, cascade::core::PluginHost::defaultPluginDir(), simpleOn, in.handedFromLegacy, now)) {
            p.current = now;
            cascade::core::AppConfig cfg;
            std::string err;
            EngineIo own = ioOver(in.api, in.session);
            if (cascade::core::ConfigStore::load(in.configPath, cfg, err)) { m.saved = savedSourceFrom(cfg, own); }
        }
    }
    m.data = std::make_shared<cs::SetupData>();
    {
        std::string err;
        if (!m.data->loadDir(cs::SetupData::defaultDir(), err)) { std::fprintf(stderr, "foxsdr-slint: setup data not loaded (%s)\n", err.c_str()); }
        p.data = m.data.get();
    }
    {
        auto repo = std::make_shared<cascade::core::PluginRepo>();
        p.plugins = std::make_shared<RepoInstallPort>(repo);
        p.pluginsDir = cascade::core::PluginHost::defaultPluginDir();
        // the catalogue is read ONLY when the Plugins step is reached (the worker thread): nothing is fetched before the person gets there
        p.loadCatalogue = [repo](std::vector<cascade::core::PluginCatalogEntry>& entries) {
            std::string err;
            if (!repo->fetchIndex(cascade::core::PluginRepo::defaultIndexUrl(), err)) { return false; }
            entries = repo->entries();
            return true;
        };
    }
    p.openUrl = [](const std::string& url) { return openUrlInBrowser(url); };

    m.host = std::make_shared<cs::SetupHost>(std::move(p), in.mode);
    if (!m.host->valid()) { return false; }

    m.win = in.createWindow();
    if (in.prepareWindow) { in.prepareWindow(**m.win); }
    auto host = m.host;
    wireActions(**m.win, [host](const std::string& id, int n, const std::string& text) { (void)host->act(id, n, text); });

    // the worker: a session of its own, the check's step() in a loop (it blocks in a hook: an open, a driver install waiting for the person's prompt)
    Impl* self = impl_.get();
    m.worker = std::thread([self] {
        FoxSessionParams sp{};
        sp.structSize = sizeof(sp);
        sp.flags = FOXAPI_SESSION_LOCAL;
        sp.grants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;
        sp.clientName = "FoxSDR first-run setup";
        FoxSession* ws = nullptr;
        if (self->in.api->open_session(self->in.engine, &sp, &ws) != FOXAPI_OK || ws == nullptr) { return; }
        *self->io = ioOver(self->in.api, ws);
        // THE HEARTBEAT (core/thread_beats.hpp): this loop's step() blocks in a hook - a radio open, a driver install that waits for the person's prompt - so a wedge in
        // either would leave the window drawing and the setup stuck. The install kind is used (budget ten minutes, the longest of the kinds): the longest legitimate block here is the
        // driver installer's wait for the person, and a report that comes late is better than one that comes wrongly.
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadDriverInstall);
        while (!self->stop.load()) {
            beat.beat("setup-heartbeat");
            (void)self->in.api->heartbeat(ws);
            beat.beat("setup-step");
            self->host->step();
            beat.beat("setup-catalogue");
            self->host->runCatalogueLoad();
            beat.beat("setup-idle");
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        self->in.api->close_session(ws);
    });

    // the device-arrival watcher: a radio plugged in while the screen waits is tested by itself (the check's own slow poll is the fallback)
    {
        cascade::core::sys::ArrivalConfig cfg;
        m.watcher = std::make_unique<cascade::core::sys::DeviceArrivalWatcher>(cfg, [host](const cascade::core::sys::ArrivalSummary&) { host->deviceChanged(); });
        if (!m.watcher->start(true)) { m.watcher.reset(); }
    }

    // the window thread: heartbeat the program's session (only when the program has no tick of its own running), poll the host, publish
    m.timer.start(std::chrono::milliseconds(33), [self] {
        if (self->in.ownHeartbeat) { (void)self->in.api->heartbeat(self->in.session); }
        self->host->poll();
        publishView(**self->win, self->host->view(), self->lastGen);
        if (self->host->finished()) { self->finish(); }
    });
    (*m.win)->window().on_close_requested([self] {
        // closing the window is "open FoxSDR anyway": nothing is lost (the answers so far are kept, setup resumes at the next start)
        self->out.openedFoxSdr = true;
        slint::invoke_from_event_loop([self] { self->finish(); });   // an event of the loop, not a timer (house rule 6)
        return slint::CloseRequestResponse::HideWindow;
    });
    publishView(**m.win, m.host->view(), m.lastGen, true);
    (*m.win)->show();
    m.out.shown = true;
    m.running = true;
    return true;
}

std::unique_ptr<SetupSession> openPlaceEntry(RunInputs in, std::function<void(bool saved)> onDone) {
    in.mode = cs::SetupHost::Mode::Place;
    in.origin = cs::Origin::Rerun;
    in.guard = cs::RunGuard::Ok;
    auto session = std::make_unique<SetupSession>(std::move(in));
    if (!session->start()) { return nullptr; }
    SetupSession* raw = session.get();
    session->onDone([raw, onDone = std::move(onDone)] {
        const RunOutcome& o = raw->outcome();
        if (onDone) { onDone(o.finish.done && o.finish.configSaved); }
    });
    return session;
}

RunOutcome runSetup(RunInputs in) {
    in.ownHeartbeat = true;
    SetupSession session(std::move(in));
    if (!session.start()) { return session.outcome(); }
    session.onDone([] { slint::quit_event_loop(); });
    slint::run_event_loop();
    return session.outcome();
}

RunOutcome runAtStart(RunInputs in) {
    RunOutcome none;
    const fs::path dir = fs::path(in.configPath).parent_path();
    const cs::RunGuard guard = cs::checkRunIdentity(in.identity != nullptr ? *in.identity : cs::systemIdentityPort());
    const cs::SetupNeed need = cs::setupNeed(dir);
    if (need == cs::SetupNeed::Update) {   // the one offer to a person who updated
        const bool legacy = !in.chosenByPerson && (in.handedFromLegacy || cascade::core::handover::readChoice(in.configPath) == cascade::core::handover::Window::Legacy);
        if (guard != cs::RunGuard::Ok) {   // not now: offered at the next ordinary start, and they keep their window
            none.backToLegacy = legacy;
            return none;
        }
        in.mode = cs::SetupHost::Mode::Setup;
        in.origin = cs::Origin::Update;
        in.guard = guard;
        RunOutcome o = runSetup(std::move(in));
        o.firstTimeSetup = o.shown;   // a setup that could not open was not gone through
        o.backToLegacy = o.setupFinished ? o.finish.look == cs::Look::Classic : legacy;
        return o;
    }
    if (need != cs::SetupNeed::NotNeeded) {
        in.mode = cs::SetupHost::Mode::Setup;
        in.origin = cs::Origin::NewProfile;
        in.guard = guard;
        const auto api = in.api;
        const auto session = in.session;
        const bool beat = in.ownHeartbeat;
        RunOutcome o = runSetup(std::move(in));
        o.firstTimeSetup = o.shown;
        // Classic chosen: that window now. The radio the setup picked is opened first, so that it is the saved one the Classic program opens.
        o.backToLegacy = newPersonGoesToClassic(o.setupFinished, o.finish.look);
        if (o.backToLegacy) { EngineIo io = ioOver(api, session); io.sleepMs = [api, session, beat](int ms) { if (beat) { (void)api->heartbeat(session); } std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }; waitForTheRadio(io, 9000); }
        return o;
    }
    if (guard != cs::RunGuard::Ok) { return none; }   // the sheet installs a driver: only as the ordinary user
    cascade::core::AppConfig cfg;
    std::string err;
    if (!cascade::core::ConfigStore::load(in.configPath, cfg, err)) { return none; }
    if (!fixSheetDueNow(in.configPath, cfg.sourceKind)) { return none; }
    in.mode = cs::SetupHost::Mode::Sheet;
    in.origin = cs::Origin::Rerun;
    in.guard = guard;
    return runSetup(std::move(in));
}

}  // namespace foxsdr::setupwin
