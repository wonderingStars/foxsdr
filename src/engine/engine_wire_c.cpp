// engine_wire_c.cpp - the engine's side of wiring lane C: the op block 0x8A00-0x8AFF, its facts, its once-a-pass pump.
// The settings registry and the state are in wire_c.{hpp,cpp}; each feature of the lane adds its own file next to this one and one `case` here.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "core/app_commands.hpp"
#include "core/cat_scope.hpp"
#include "core/companion_fault.hpp"
#include "core/config.hpp"
#include "core/demod_names.hpp"
#include "engine/s4b_listing.hpp"
#include "engine/s4b_macro_edit.hpp"
#include "core/version.hpp"
#include "core/diag_log.hpp"
#include "engine/engine.hpp"
#include "engine/net_radio_rows.hpp"
#include "core/plugin_repo_helper.hpp"   // wire-c
#include "core/safe_file_io.hpp"
#include "core/store_sort.hpp"
#include "engine/engine_wire_b.hpp"   // screen lane S4b: whether a radio sends network I/Q (the pipeline has one raw-band tap)
#include "engine/wire_c.hpp"
#include "net/net_sock.hpp"
#include "net/web_guard.hpp"
#include "engine/wire_c_open.hpp"
#include "source/rtl_tcp_source.hpp"
#include "source/rtlsdr_source.hpp"

namespace cascade::engine {

namespace wc = cascade::engine::wirec;

wc::State& Engine::wireC() {
    std::lock_guard<std::mutex> lk(wireCMutex_);   // (the first caller may be the control pass or the fact builder: whichever asks first builds it)
    if (!wireC_) {
        const std::filesystem::path folder = wireCFolderForTest_.empty()
            ? std::filesystem::path(cascade::core::ConfigStore::defaultPath()).parent_path()
            : std::filesystem::path(wireCFolderForTest_);
        // the data folder (plugins, logs): the per-user one (%LOCALAPPDATA%\foxsdr, or the XDG data folder), or - in a test - a sibling of the scratch folder; both are named foxsdr
        std::filesystem::path data;
        if (!wireCFolderForTest_.empty()) {
            data = folder.parent_path() / "wcdata" / "foxsdr";
        } else if (const char* local = std::getenv("LOCALAPPDATA"); local != nullptr && *local != '\0') {
            data = std::filesystem::path(local) / "foxsdr";
        } else if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && *xdg != '\0') {
            data = std::filesystem::path(xdg) / "foxsdr";
        } else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
            data = std::filesystem::path(home) / ".local" / "share" / "foxsdr";
        }
        wireC_ = std::make_unique<wc::State>(folder, data);
    }
    return *wireC_;
}

std::int32_t Engine::applyWireC(const FoxCommand& c, const std::string& text, FoxCommandResult& res, std::string& why) {
    (void)res;
    switch (c.op) {
        case FOXAPP_OP_WIREC_SETTING: {
            const std::size_t sep = text.find('\x1F');
            if (sep == std::string::npos || sep == 0) {
                why = "the text is \"<key>\\x1F<value>\"";
                return FOXAPI_BAD_ARGUMENT;
            }
            switch (wireC().settings().set(text.substr(0, sep), text.substr(sep + 1), why)) {
                case wc::SetResult::Changed: ++wireCVersion_; return FOXAPI_OK;
                case wc::SetResult::NoChange: return FOXAPI_NO_CHANGE;
                case wc::SetResult::NotFound: return FOXAPI_NOT_FOUND;
                case wc::SetResult::BadValue: return FOXAPI_BAD_ARGUMENT;
                case wc::SetResult::OutOfRange: return FOXAPI_OUT_OF_RANGE;
                case wc::SetResult::SaveFailed: return FOXAPI_FAILED;
            }
            return FOXAPI_FAILED;
        }
        case FOXAPP_OP_ROTATOR: return wireC().servers.rotatorOp(text, why);
        case FOXAPP_OP_MACRO_EDIT: {
            if (macroPlayer_.running()) { why = "a macro is running; stop it first"; return FOXAPI_BUSY; }
            const std::int32_t st = cascade::engine::s4b::macroEdit(macrosFilePath(), text, why);
            if (st == FOXAPI_OK) {
                std::string again;
                (void)applyMacroOp(cascade::core::cmd::make(FOXAPP_OP_MACRO_RELOAD), std::string(), again);   // the engine reads the file it was just given
                ++wireCVersion_;
            }
            return st;
        }
        case FOXAPP_OP_SWL: {
            wc::State& s = wireC();
            namespace s4b = cascade::engine::s4b;
            s4b::RadioFigures rf;
            {
                const int radio = static_cast<int>(s.settings().getInt("srv.control.radio"));
                const std::size_t slot = static_cast<std::size_t>(radio - 1);
                cascade::core::PublishedState ps;
                if (radio >= 1 && slot < receivers_.size() && receivers_[slot] && receivers_[slot]->receiverSnapshot_ != nullptr && receivers_[slot]->receiverSnapshot_->read(ps) && ps.rx.tunedHz > 0.0) {
                    rf.valid = true;
                    rf.hz = ps.rx.tunedHz;
                    rf.mode = ps.rx.demodMode <= 8u ? cascade::core::kDemodNames[ps.rx.demodMode] : "";
                    rf.peakDbfs = ps.rx.signalDb > -199.0 ? ps.rx.signalDb : std::nan("");
                    rf.radio = radio;
                }
            }
            std::string exported;
            s.swlError.clear();
            const std::int32_t st = s4b::swlOp(s.swl(), text, rf, static_cast<std::int64_t>(std::time(nullptr)), s.settings().get("swl.operator"), s.settings().get("swl.grid"), why, exported);
            ++wireCVersion_;
            if (st != FOXAPI_OK) { s.swlError = why; return st; }
            if (!exported.empty()) { s.swlExportLast = exported; }
            return FOXAPI_OK;
        }
        case FOXAPP_OP_SYS_FIRSTRUN: {
            wc::State& s = wireC();
            wc::SysOps& sys = s.sys();
            s.sysError.clear();
            const bool ok = sys.wizardVerb(text, why);
            if (ok && sys.wizardFinished()) {
                const cascade::core::sys::WizardOutcome out = sys.wizardOutcome();
                if (out.applied) {
                    if (!out.bookmarks.empty()) {
                        freqMgr_.addMany(out.bookmarks);
                        saveBookmarks();
                    }
                    if (sys.telemetryChosen()) { (void)applyCommand(cascade::core::cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, out.telemetryEnabled ? 1 : 0)); }
                }
                (void)sys.markDone();
            }
            ++wireCVersion_;
            if (!ok) {
                s.sysError = why;
                return FOXAPI_BAD_ARGUMENT;
            }
            return FOXAPI_OK;
        }
        case FOXAPP_OP_QSO_ADD:
        case FOXAPP_OP_QSO_REMOVE:
        case FOXAPP_OP_QSO_CLEAR:
        case FOXAPP_OP_CABRILLO_HEADER:
        case FOXAPP_OP_CABRILLO_EXPORT:
        case FOXAPP_OP_ADIF_EXPORT: {
            wc::State& s = wireC();
            wc::QsoBook& book = s.qsos();
            s.hamError.clear();
            bool ok = false;
            std::int32_t bad = FOXAPI_BAD_ARGUMENT;
            switch (c.op) {
                case FOXAPP_OP_QSO_ADD:
                    ok = book.add(text, static_cast<std::int64_t>(std::time(nullptr)), why);
                    if (!ok && why == "the log is full") { bad = FOXAPI_LIMIT; }
                    break;
                case FOXAPP_OP_QSO_REMOVE:
                    ok = book.remove(c.ival[0] > 0 ? static_cast<std::size_t>(c.ival[0]) : 0u, why);
                    bad = FOXAPI_NOT_FOUND;
                    break;
                case FOXAPP_OP_QSO_CLEAR:
                    ok = book.clear();
                    if (!ok) { why = "the log is empty"; }
                    bad = FOXAPI_NO_CHANGE;
                    break;
                case FOXAPP_OP_CABRILLO_HEADER:
                    ok = book.setHeader(text, why);
                    break;
                case FOXAPP_OP_CABRILLO_EXPORT: {
                    int lines = 0, skipped = 0;
                    ok = book.exportCabrillo(text, s.hamCabrilloProblems, lines, skipped, why);
                    if (ok) { s.hamExportLast = "Cabrillo: " + std::to_string(lines) + " QSO line(s) written, " + std::to_string(skipped) + " skipped"; }
                    break;
                }
                default: {   // ADIF_EXPORT
                    int written = 0, skipped = 0;
                    ok = book.exportAdif(text, written, skipped, why);
                    if (ok) { s.hamExportLast = "ADIF: " + std::to_string(written) + " record(s) written, " + std::to_string(skipped) + " skipped"; }
                    break;
                }
            }
            ++wireCVersion_;
            if (!ok) {
                s.hamError = why;
                return bad;
            }
            return FOXAPI_OK;
        }
        case FOXAPP_OP_PLUGIN_OPEN_CONFIRM: {
            if (commandFromRemote_) {
                why = "a plugin's page or folder is opened from this computer only";
                return FOXAPI_DENIED;
            }
            const std::size_t us = text.find('\x1F');
            if (us == std::string::npos) { why = "give the module file and url or folder"; return FOXAPI_BAD_ARGUMENT; }
            const std::string kind = text.substr(us + 1u);
            if (kind != "url" && kind != "folder") { why = "the second part is url or folder"; return FOXAPI_BAD_ARGUMENT; }
            const bool folder = kind == "folder";
            wc::State& pend = wireC();
            if (pend.openPending) {   // the system has not answered the last request: this one stays listed, to be pressed again
                why = "the system is still answering the last request; try again in a moment";
                return FOXAPI_FAILED;
            }
            cascade::core::PluginApiCore::OpenRequest req;
            if (!pluginApi_->takeOpenRequest(text.substr(0, us), folder, req)) {
                why = "that plugin has no such request";
                return FOXAPI_NOT_FOUND;
            }
            wc::State& s = wireC();
            std::string target = req.url;
            if (folder) {
                const std::filesystem::path dir = wc::libraryFolderFor(s.settings().path().parent_path(), req.name);
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                target = dir.string();
            }
            // THE CALL IS MADE ON A THREAD OF ITS OWN (wire_c_open.hpp openBounded), never on this one: the system's shell can stand for as long as a SmartScreen or elevation question stays
            // unanswered (0.99.120 field report: the control thread 36 s inside ShellExecute). Answered within s.openWait: as before. Later: the pass that finds it done writes the outcome.
            const wc::OpenCall call = s.openTarget ? s.openTarget : wc::OpenCall(&wc::openWithSystem);
            const wc::OpenResult res = wc::openBounded(call, target, folder, s.openWait, s.openPending);
            const bool ok = res.ok;
            if (!ok) { why = res.why; }
            s.openLast = res.late ? "asked the system to open it; it has not answered yet" : (ok ? (folder ? "opened the library folder" : "opened the page") : why);
            ++wireCVersion_;
            return ok ? FOXAPI_OK : FOXAPI_FAILED;
        }
        case FOXAPP_OP_PLUGIN_OPEN_DISMISS: {
            if (commandFromRemote_) {
                why = "a plugin's request is answered from this computer only";
                return FOXAPI_DENIED;
            }
            const std::size_t us = text.find('\x1F');
            if (us == std::string::npos) { why = "give the module file and url, folder or refused"; return FOXAPI_BAD_ARGUMENT; }
            const std::string kind = text.substr(us + 1u);
            if (kind != "url" && kind != "folder" && kind != "refused") { why = "the second part is url, folder or refused"; return FOXAPI_BAD_ARGUMENT; }
            const std::string key = text.substr(0, us);
            cascade::core::PluginApiCore::OpenRequest req;
            const bool had = kind == "refused" ? pluginApi_->takeOpenRefusal(key) : pluginApi_->takeOpenRequest(key, kind == "folder", req);
            if (!had) {
                why = "that plugin has no such request";
                return FOXAPI_NOT_FOUND;
            }
            ++wireCVersion_;
            return FOXAPI_OK;
        }
        case FOXAPP_OP_STORE_HELPER_CONSENT: {
            if (commandFromRemote_) {
                why = "the plugin store's helper programs are fitted from this computer only";
                return FOXAPI_DENIED;
            }
            for (const cascade::core::PluginCatalogEntry& ce : catalog_) {
                if (cascade::core::PluginRepo::catalogueKey(ce.source, ce.id) != text) { continue; }
                if (!ce.helper.present) {
                    why = "that plugin does not run a separate program";
                    return FOXAPI_NOT_FOUND;
                }
                const bool had = wireCHelperConsent_.count(text) != 0;
                if (c.ival[0] != 0) { wireCHelperConsent_.insert(text); } else { wireCHelperConsent_.erase(text); }
                if ((c.ival[0] != 0) == had) {
                    why = "already so";
                    return FOXAPI_NO_CHANGE;
                }
                ++wireCVersion_;
                return FOXAPI_OK;
            }
            why = "no catalogue entry with that key";
            return FOXAPI_NOT_FOUND;
        }
        default:
            break;
    }
    why = "not an operation of this block";
    return FOXAPI_UNSUPPORTED;
}

void Engine::setDesktopNotifier(std::shared_ptr<cascade::core::alerts::NotificationSink> sink) { wireC().outputs.setNotifier(std::move(sink)); }

void Engine::setPluginOpener(std::function<bool(const std::string&, bool, std::string&)> opener) { wireC().openTarget = std::move(opener); }

void Engine::wireCFacts(const std::function<void(const std::string&, const std::string&)>& fact) {
    wc::State& s = wireC();
    s.settings().each([&fact](const std::string& key, const std::string& value) { fact("wirec." + key, value); });
    fact("wirec.version", std::to_string(wireCVersion()));
    fact("wirec.error", s.settings().error());
    fact("net.radios", networkRadiosFactText(netRadios_));   // lane F2: what the setup screen for a radio found on the local network shows (engine/net_radio_rows.hpp)
    // POWER AND RESOURCES (wire_c_power.hpp). "" is "not available" - a reading that could not be made is never shown as 0.
    // WHAT PLUGINS ASKED THE USER TO OPEN (plugin_abi.h request_open_url / request_open_library_folder): "<module file> US <plugin name> US url|folder US <address, or the library folder's path>".
    // The screen draws one button per row, showing the address; the press is PLUGIN_OPEN_CONFIRM. Nothing opens before it.
    {
        const std::vector<cascade::core::PluginApiCore::OpenRequest> reqs = pluginApi_->openRequests();
        fact("plugin.open.count", std::to_string(reqs.size()));
        for (std::size_t i = 0; i < reqs.size(); ++i) {
            const auto& r = reqs[i];
            const std::string where = r.folder ? wc::libraryFolderFor(s.settings().path().parent_path(), r.name).string() : r.url;
            fact("plugin.open." + std::to_string(i + 1u), r.key + '\x1F' + r.name + '\x1F' + (r.folder ? "folder" : "url") + '\x1F' + where);
        }
        fact("plugin.open.last", s.openLast);
        const std::vector<cascade::core::PluginApiCore::OpenRequest> refused = pluginApi_->openRefusals();
        fact("plugin.open.refused.count", std::to_string(refused.size()));
        for (std::size_t i = 0; i < refused.size(); ++i) {
            fact("plugin.open.refused." + std::to_string(i + 1u), refused[i].key + '\x1F' + refused[i].name);
        }
    }
    // CAT EMULATION (row L7)
    fact("rds.log.lines", std::to_string(s.rdsLog.written()));       // counts and a sentence only: never a name, a text or a frequency
    fact("rds.log.dropped", std::to_string(s.rdsLog.dropped()));
    fact("rds.log.error", s.rdsLog.error());
    s.servers.facts(fact);   // screen lane S4b: the servers other programs connect to (counts and sentences only)
    fact("swl.count", std::to_string(s.swl().size()));      // the listening log: a COUNT and sentences only, never an entry
    fact("swl.error", s.swlError.empty() ? s.swl().error() : s.swlError);
    fact("swl.export.last", s.swlExportLast);
    // the public receiver listing: the exact document the web page serves at /status.json (the person's own words, public by their choice), its problem, and whether the page is up to serve it
    fact("listing.preview", s.listingPreview);
    fact("listing.problem", s.listingProblem);
    fact("listing.live", (!s.listingPreview.empty() && servers_.webServer().running()) ? "1" : "0");
    // THE DECODED-TEXT OUTPUTS AND ALERTS (screen lane S4): counts and one sentence each - never a decoded line, a user name, a password or an address. The last alerts are the program's own
    // read-out for the operator (LOCAL only, like every fact of this lane): the matched keyword and the text, cut.
    {
        const cascade::engine::s4::Stats o = s.outputs.stats();
        fact("out.seen", std::to_string(o.seen));
        fact("out.held_private", std::to_string(o.heldPrivate));
        fact("out.mqtt.state", o.mqttState);
        fact("out.mqtt.offered", std::to_string(o.mqttOffered));
        fact("out.mqtt.problem", o.mqttProblem);
        fact("out.mqtt.scope", s.settings().getBool("out.mqtt.enabled") ? cascade::engine::s4::mqttScope(s.settings().get("out.mqtt.host"), !s.settings().get("out.mqtt.password").empty()) : std::string());
        fact("out.webhook.queued", std::to_string(o.hookQueued));
        fact("out.webhook.ok", std::to_string(o.hookOk));
        fact("out.webhook.failed", std::to_string(o.hookFailed));
        fact("out.webhook.dropped", std::to_string(o.hookDropped));
        fact("out.webhook.problem", o.hookProblem);
        fact("out.webhook.scope", s.settings().getBool("out.webhook.enabled") ? cascade::engine::s4::hookScope(s.settings().get("out.webhook.url")) : std::string());
        fact("out.influx.ok", std::to_string(o.influxOk));
        fact("out.influx.failed", std::to_string(o.influxFailed));
        fact("out.influx.problem", o.influxProblem);
        fact("out.influx.scope", s.settings().getBool("out.influx.enabled") ? cascade::engine::s4::mqttScope(s.settings().get("out.influx.host"), !s.settings().get("out.influx.token").empty()) : std::string());
        fact("alerts.raised", std::to_string(o.alertsRaised));
        fact("alerts.notified", std::to_string(o.notified));
        fact("alerts.notify_failed", std::to_string(o.notifyFailed));
        fact("alerts.problem", o.alertProblem);
        fact("alerts.notify_problem", o.notifyProblem);
        std::string recent;
        for (const std::string& r : s.outputs.recentAlerts()) { recent += (recent.empty() ? "" : "\n") + r; }
        fact("alerts.recent", recent);
    }
    fact("cat.emulation.running", s.catEmu.running() ? "1" : "0");
    fact("cat.emulation.port", s.catEmu.running() ? std::to_string(s.catEmu.boundPort()) : std::string());
    fact("cat.emulation.clients", std::to_string(s.catEmu.clients()));
    fact("cat.emulation.commands", std::to_string(s.catEmu.commands()));
    fact("cat.emulation.error", s.catEmu.error());
    fact("cat.emulation.notice", s.catEmuNotice ? "1" : "");
    // THE CAT LINK (screen lane S5b; engine/cat_link.hpp): what FoxSDR is following, what the rig said last and what was done about it
    {
        const wc::CatLinkStatus cl = s.catLink.status();
        fact("cat.link.state", cl.state);
        fact("cat.link.kind", cl.kind);
        fact("cat.link.error", cl.error);
        fact("cat.link.rigHz", cl.rigKnown ? std::to_string(static_cast<long long>(cl.rigHz + 0.5)) : std::string());
        fact("cat.link.rigMode", cl.rigMode);
        fact("cat.link.polls", std::to_string(cl.polls));
        fact("cat.link.answers", std::to_string(cl.answers));
        fact("cat.link.rigErrors", std::to_string(cl.rigErrors));
        fact("cat.link.applied", std::to_string(cl.applied));
        fact("cat.link.refused", std::to_string(cl.refused));
        fact("cat.link.blocked", std::to_string(cl.blocked));
        fact("cat.link.served", std::to_string(cl.served));
        fact("cat.link.omnirig.needed", wc::CatLink::omniRigNeededSentence());
    }
    // THE LOGGER'S RADIO INFORMATION (row H6): what the program we follow says its radios are doing; LOCAL only like every fact of this lane
    fact("ham.radioinfo.running", s.radioInfo.running() ? "1" : "0");
    fact("ham.radioinfo.port", s.radioInfo.running() ? std::to_string(s.radioInfo.boundPort()) : std::string());
    fact("ham.radioinfo.error", s.radioInfo.error());
    for (int n = 1; n <= 4; ++n) {
        for (const char* what : {"freq_hz", "tx_hz", "mode", "split", "transmitting", "app"}) { fact("ham.radioinfo." + std::to_string(n) + "." + what, s.radioInfo.value(n, what)); }
    }
    // THE QSO LOG (wire_c_ham.hpp): counts and sentences only - never a call sign, a frequency or an exchange
    fact("ham.qso.count", std::to_string(s.qsos().size()));
    fact("ham.error", s.hamError);
    fact("ham.log.error", s.qsos().error());
    fact("ham.export.last", s.hamExportLast);
    fact("ham.cabrillo.problems", s.hamCabrilloProblems);
    {
        std::string ids;
        for (const cascade::core::ham::ContestDef& d : cascade::core::ham::cabrilloContests()) { ids += (ids.empty() ? "" : "\n") + d.id; }
        fact("ham.cabrillo.contests", ids);
    }
    // THE SYSTEM OPERATIONS (wire_c_sys.hpp): what they last said, and the first-run wizard's state
    fact("sys.error", s.sysError);
    fact("sys.firstrun.needed", s.sys().firstRunNeeded() ? "1" : "0");
    fact("sys.firstrun.step", s.sys().wizardStepName());
    fact("sys.firstrun.done", s.sys().wizardFinished() ? "1" : "0");
    fact("sys.firstrun.radios", s.sys().radioLines());
    fact("sys.firstrun.presets", s.sys().presetLines());
    // (always published, so a client can read them before the first pass has made the power object; the perf.* facts are read at the call: wireCLiveFact)
    fact("sys.keepawake", s.hasPower() && s.power().keepAwakeHeld() && s.power().keepAwakeActive() ? "1" : "0");
    fact("sys.resume.count", std::to_string(s.resumeActions));
}

// The resource read-out and the reduced-effects switches, read at the call from the sampler's last published figures. "" is "not available" (never 0).
bool Engine::wireCLiveFact(const std::string& key, std::string& value) {
    if (key.rfind("perf.", 0) != 0) { return false; }
    wc::State& s = wireC();
    wc::PerfFacts f;
    if (s.hasPower()) { f = s.power().perf(); }
    if (key == "perf.cpu_percent") { value = f.cpuPercent; }
    else if (key == "perf.memory_mb") { value = f.memoryMb; }
    else if (key == "perf.system_memory_percent") { value = f.systemMemoryPercent; }
    else if (key == "perf.gpu_percent") { value = f.gpuPercent; }
    else if (key == "perf.reduced") { value = f.reduced ? "1" : "0"; }
    else if (key == "perf.switch.ui_frame_cap_hz") { value = std::to_string(f.switches.uiFrameCapHz); }
    else if (key == "perf.switch.waterfall_rows_per_second") { value = std::to_string(f.switches.waterfallRowsPerSecond); }
    else if (key == "perf.switch.animations") { value = f.switches.animations ? "1" : "0"; }
    else if (key == "perf.switch.glow_and_shadows") { value = f.switches.glowAndShadows ? "1" : "0"; }
    else if (key == "perf.switch.three_d_views_live") { value = f.switches.threeDViewsLive ? "1" : "0"; }
    else if (key == "perf.switch.background_map_redraw") { value = f.switches.backgroundMapRedraw ? "1" : "0"; }
    else { return false; }
    return true;
}

// The engine's teardown: every listener and session of this lane is let go (called from shutdownQuiesce, before the control thread stops).
void Engine::wireCShutdown() {
    std::lock_guard<std::mutex> lk(wireCMutex_);
    if (wireC_) { wireC_->shutdown(); }
}

std::uint64_t Engine::wireCVersion() {
    return wireCVersion_ + wireC().settings().version();
}

// Anything recording right now: an audio or I/Q take, the IF or multiplex take of any radio, or a scheduled capture that is starting or recording. The state, not the
// start and stop sites, so a take that ends any way at all ends the hold (wire_c_power.hpp).
bool Engine::wireCRecordingBusy() const {
    for (const auto& r : receivers_) {
        if (r && (r->iqRecorder_.recording() || r->audioRecorder_.recording() || r->ifRecorder_.recording() || r->mpxRecorder_.recording())) { return true; }
    }
    for (const auto& [id, rt] : scheduleRt_) {
        (void)id;
        if (rt.state == "recording" || rt.state == "starting") { return true; }
    }
    return false;
}

// What the engine does after the PC wakes: the radios are looked for again (USB ones re-enumerate while it sleeps) and a saved radio that was waiting is tried at
// once, the same two steps the hot-plug notice takes. It does NOT close and reopen a radio that is open and healthy: whether that is wanted is not settled.
void Engine::wireCResumeAction() {
    scanNative();
    startNetworkRadioSearch();   // lane F2: the radios are looked for on the local network too, unless the person switched that off
    scanSoapy();
    if (rx().savedRadioRetryBusy_) {
        rx().savedRadioRetryAttempts_ = 0;
        rx().savedRadioRetryLastFailSec_ = -1.0e9;
    }
}

// A take a plugin asked for: its label first in the file name ("tg-1234_foxsdr_audio_....wav"). Only while a plugin's take is being started.
void Engine::wireCLabelTake(cascade::core::Recorder::OpenRequest& req) {
    if (wireCStartLabel_.empty() || req.path.empty()) { return; }
    const std::filesystem::path p(req.path);
    req.path = (p.parent_path() / (wireCStartLabel_ + "_" + p.filename().string())).string();
}

// THE RECORDER A PLUGIN MAY ASK FOR (row P1). The request was checked against the SETTINGS grant when it was made and is checked again here (a grant taken away, a plugin
// stopped or unloaded in between). The take is the radio's own audio take, started and stopped exactly as the user's Record key does; one take per radio, never one
// the user started (a start while the radio is recording is refused and logged), and a plugin can end only the take it started. A plugin that goes away has its take ended.
void Engine::wireCPluginRecorder() {
    cascade::core::PluginApiCore& api = *pluginApi_;
    std::vector<cascade::core::PluginApiCore::RecorderRequest> reqs;
    std::vector<int> ages;
    for (const WireCDeferredStart& d : wireCDeferred_) {
        reqs.push_back(d.req);
        ages.push_back(d.passes);
    }
    wireCDeferred_.clear();
    api.takeRecorderRequests(reqs);
    ages.resize(reqs.size(), 0);
    for (std::size_t qi = 0; qi < reqs.size(); ++qi) {
        const auto& r = reqs[qi];
        if (!api.recorderRequestStillAllowed(r)) { continue; }
        const std::uint32_t radio = api.clientRadio(r.client);
        if (!receiverLive(radio)) { continue; }
        RadioWork asked(*this, static_cast<std::size_t>(radio) - 1u);
        const std::size_t slot = static_cast<std::size_t>(radio) - 1u;
        if (r.start) {
            if (rx().audioRecorder_.recording() || rx().audioStart_.pending() || wireCPluginTakes_.count(slot) != 0) {
                cascade::core::diagLogf("recorder: a plugin's take was refused, this radio is already recording");
                continue;
            }
            if (takeFinishing(false)) {
                // the previous file is still being closed: the recorder would queue the start and forget the label, so it waits here instead
                if (ages[qi] < 120) { wireCDeferred_.push_back({r, ages[qi] + 1}); }
                else { cascade::core::diagLogf("recorder: a plugin's take was dropped, the previous file was not closed in time"); }
                continue;
            }
            wireCStartLabel_ = r.label;
            const bool started = startAudioRecording();
            wireCStartLabel_.clear();
            if (started) { wireCPluginTakes_[slot] = r.client; }
            else { cascade::core::diagLogf("recorder: a plugin's take could not start"); }
        } else {
            const auto it = wireCPluginTakes_.find(slot);
            if (it != wireCPluginTakes_.end() && it->second == r.client) {
                stopAudioRecording();
                wireCPluginTakes_.erase(it);
            }
        }
    }
    // a take whose plugin has gone (stopped, unloaded, detached), or that the user ended: ended / forgotten
    for (auto it = wireCPluginTakes_.begin(); it != wireCPluginTakes_.end();) {
        const std::size_t slot = it->first;
        const cascade::core::PluginApiCore::RecorderRequest probe{it->second, true, {}};   // (a START is allowed only while the plugin is live, not stopped and holds the grant)
        bool drop = false;
        if (slot >= receivers_.size() || !receivers_[slot]) {
            drop = true;
        } else {
            RadioWork asked(*this, slot);
            if (!api.recorderRequestStillAllowed(probe)) {
                stopAudioRecording();
                drop = true;
            } else if (!rx().audioRecorder_.recording() && !rx().audioStart_.pending()) {
                drop = true;   // the take is over (the user's Stop, or an error)
            }
        }
        it = drop ? wireCPluginTakes_.erase(it) : std::next(it);
    }
}

// THE ORDER OF THE STORE'S LIST (row W9; core/store_sort.hpp): the catalogue's own order by default (today's), or by name, or newest first. The sort is stable and
// total (ties fall back to name, id, site), so a list never shuffles between two builds of the block. The popularity and rating orders need data from a server that
// does not exist, so they are not offered.
std::vector<std::size_t> Engine::wireCStoreOrder() {
    const std::string key = wireC().settings().get("store.sort");
    if (key == "name") { return cascade::core::sortStoreEntries(catalog_, cascade::core::StoreStatsMap{}, cascade::core::StoreSortKey::Name); }
    if (key == "updated") { return cascade::core::sortStoreEntries(catalog_, cascade::core::StoreStatsMap{}, cascade::core::StoreSortKey::Updated); }
    std::vector<std::size_t> idx(catalog_.size());
    for (std::size_t i = 0; i < idx.size(); ++i) { idx[i] = i; }
    return idx;
}

void Engine::setWebCertFolder(const std::string& folder) { servers_.setCertFolder(folder); }

void Engine::observeRdsForLog(int radio, const cascade::core::RdsSnapshot& rds) {
    wc::State& s = wireC();
    if (s.rdsLogApplied.empty() || s.rdsLogApplied[0] != '1') { return; }   // the user's switch is off (the common case): nothing is read, locked or copied
    const std::int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    s.rdsLog.observe(radio, rds.state, nowMs, currentAbsoluteHz());
}

void Engine::pumpWireC() {
    wireCPluginRecorder();
    cascade::core::companion::drain(*pluginApi_);   // engine fixes 7: the companion fault reports plugins made since the last pass (held back while the switch is off)
    wc::State& s = wireC();
    if (s.openPending) {   // a confirmed open the system had not answered yet (openBounded): its outcome, once it has
        bool done = false;
        bool ok = false;
        bool folder = false;
        std::string why;
        {
            std::lock_guard<std::mutex> lk(s.openPending->mutex);
            done = s.openPending->done;
            ok = s.openPending->ok;
            folder = s.openPending->folder;
            why = s.openPending->why;
        }
        if (done) {
            s.openLast = ok ? (folder ? "opened the library folder" : "opened the page") : why;
            s.openPending.reset();
            ++wireCVersion_;
        }
    }
    wc::Power& p = s.power();
    if (!s.powerStarted) {
        s.powerStarted = true;
        // NO READING IS MADE HERE (0.99.118, freeze report GpuCounter::read: the first PDH "GPU Engine" counter took 30 s on a PC short of memory, on THIS thread, with
        // the window not yet drawn). The sampler's own first pass (Power::loop) takes the first reading on its thread, a few microseconds after it starts; until it has, the
        // perf.* facts are "" (not available), which every reader already treats as "no reading yet".
        p.startSampler();
        // THE PC GOING TO SLEEP UNKEYS FIRST (lane E14, 2026-11-30). On the operating system's own callback thread, before the notice is answered; the rest
        // (the key rules) is the pass's (ApiHostImpl::txPass). The watcher is part of wireC_, which goes before transmitter_ does.
        p.setPowerNotice([this](cascade::core::sys::PowerEvent e) {
            if (e == cascade::core::sys::PowerEvent::Suspend) {
                transmitter_.cutForSleep();
            } else if (e == cascade::core::sys::PowerEvent::ResumeAutomatic || e == cascade::core::sys::PowerEvent::ResumeSuspend) {
                transmitter_.sleepOver();
            }
        });
        p.startResumeWatch();
    }
    // TRANSMIT: how long one held PTT may last. Read only when the settings have changed (get() builds a string).
    if (const std::uint64_t v = s.settings().version(); v != txSettingsSeen_) {
        txSettingsSeen_ = v;
        api_->setPttTimeoutMs(s.settings().getInt("tx.ptt_timeout_s") * 1000);
    }
    pluginApi_->setSymbolRate(s.settings().getReal("sig.symbol_rate"));   // the user's symbol rate for the plugins that ask (plugin_abi.h symbol_rate)
    const std::string mode = s.settings().get("perf.mode");
    p.setPerfMode(mode == "on" ? cascade::core::sys::EffectsMode::On : mode == "off" ? cascade::core::sys::EffectsMode::Off : cascade::core::sys::EffectsMode::Auto);
    if (p.keepAwakePass(s.settings().getBool("sys.keep_awake") && wireCRecordingBusy())) { ++wireCVersion_; }
    // WEB: the cross-origin allow-list (net/web_wire_c.hpp). The server takes a new list at any time; a list it refuses is logged and the old one stays.
    {
        const std::string origins = s.settings().get("web.cors_origins");
        if (origins != s.corsApplied) {
            std::vector<std::string> lines;
            std::size_t from = 0;
            while (from <= origins.size()) {
                std::size_t to = origins.find('\n', from);
                if (to == std::string::npos) { to = origins.size(); }
                std::string line = origins.substr(from, to - from);
                if (!line.empty() && line.back() == '\r') { line.pop_back(); }
                if (!line.empty()) { lines.push_back(line); }
                from = to + 1;
            }
            std::string err;
            if (servers().webServer().setCors(lines, err)) { s.corsApplied = origins; }
            else { s.corsApplied = origins; cascade::core::diagLogf("web: the cross-origin list was refused (%s)", err.c_str()); }
        }
    }
    // THE RADIO INFORMATION OF A LOGGER (row H6; wire_c_net.hpp): a UDP listener polled here, receive only, off by default; a change of settings reopens it
    {
        const bool on = s.settings().getBool("hamops.radioinfo.enabled");
        const std::string addr = s.settings().get("hamops.radioinfo.address");
        const int port = static_cast<int>(s.settings().getInt("hamops.radioinfo.port"));
        const bool other = s.settings().getBool("hamops.radioinfo.allow_other");
        const std::string sig = std::string(on ? "1" : "0") + "|" + addr + "|" + std::to_string(port) + "|" + (other ? "1" : "0");
        if (sig != s.radioInfoApplied) {
            s.radioInfoApplied = sig;
            s.radioInfo.configure(on, addr, port, other);
            ++wireCVersion_;
        }
        if (s.radioInfo.poll(static_cast<std::int64_t>(std::time(nullptr)))) { ++wireCVersion_; }
    }
    // THE SERVERS OTHER PROGRAMS CONNECT TO (screen lane S4b; engine/s4b_servers.hpp): every one is off by default, on this computer only unless its own key says otherwise.
    {
        namespace s4b = cascade::engine::s4b;
        const bool serversFirstPass = !s.serversHooked;   // the very first pass of this engine says nothing new (see the three places below): what it publishes is built from the same settings, as the outputs block's first configure does
        if (!s.serversHooked) {
            s.serversHooked = true;
            s4b::Hooks h;
            h.audioReader = [this](int radio) { return openUdpAudioReader(*api_, radio, "tcpaudio:" + std::to_string(radio)); };
            h.radioIdentity = [this](int radio) -> std::uintptr_t {
                const std::size_t slot = static_cast<std::size_t>(radio - 1);
                return (radio >= 1 && slot < receivers_.size() && receivers_[slot]) ? reinterpret_cast<std::uintptr_t>(receivers_[slot].get()) : 0;
            };
            h.attachIq = [this](int radio, cascade::core::Pipeline::IqSink* sink) -> std::string {
                const std::size_t slot = static_cast<std::size_t>(radio - 1);
                if (radio < 1 || slot >= receivers_.size() || !receivers_[slot]) { return sink == nullptr ? std::string() : std::string("that radio is not open"); }
                if (sink != nullptr && wireB_ != nullptr && slot < wireB_->iqOut.size() && wireB_->iqOut[slot].out != nullptr) { return "that radio sends network I/Q already: stop that first"; }
                receivers_[slot]->pipeline_.setIqSink(sink);
                return std::string();
            };
            h.tunerInfo = [this](int radio, std::uint32_t& type, std::uint32_t& gains) -> bool {
                // the radio's own tuner where the engine knows it: the native RTL-SDR driver's, or what an rtl_tcp server it listens to told it; anything else is "unknown"
                const std::size_t slot = static_cast<std::size_t>(radio - 1);
                if (radio < 1 || slot >= receivers_.size() || !receivers_[slot]) { return false; }
                cascade::source::DeviceSource* d = receivers_[slot]->device_;
                if (const auto* r = dynamic_cast<const cascade::source::RtlSdrSource*>(d)) { type = r->rtlTcpTunerCode(); gains = r->tunerGainSteps(); return type != 0; }
                if (const auto* t = dynamic_cast<const cascade::source::RtlTcpSource*>(d)) { type = t->tunerType(); gains = t->tunerGainCount(); return type != 0; }
                return false;
            };
            h.setMode = [this](int radio, const std::string& mode) -> std::string {
                std::uint32_t idx = 0;
                for (std::uint32_t i = 1; i <= 8; ++i) { if (mode == cascade::core::kDemodNames[i]) { idx = i; } }
                if (idx == 0) { return "that is not a mode"; }
                FoxCommand cmd = cascade::core::cmd::makeInt(FOXAPI_OP_SET_MODE, static_cast<std::int64_t>(idx));   // the ordinary mode command: its checks apply
                cmd.target = static_cast<std::uint32_t>(radio);
                const FoxCommandResult r = applyCommand(cmd);
                return (r.status == FOXAPI_OK || r.status == FOXAPI_NO_CHANGE) ? std::string() : std::string(r.message);
            };
            h.readStatus = [this](int radio, cascade::net::HubStatus& out) -> bool {
                const std::size_t slot = static_cast<std::size_t>(radio - 1);
                if (radio < 1 || slot >= receivers_.size() || !receivers_[slot] || receivers_[slot]->receiverSnapshot_ == nullptr) { return false; }
                cascade::core::PublishedState ps;
                if (!receivers_[slot]->receiverSnapshot_->read(ps)) { return false; }
                out.running = (ps.rx.flags & FOXAPI_RX_RUNNING) != 0u;
                out.tunedHz = ps.rx.tunedHz;
                out.centreHz = ps.rx.centreHz;
                out.sampleRateHz = ps.rx.sampleRateHz;
                out.bandwidthHz = ps.rx.bandwidthHz;
                out.signalDb = ps.rx.signalDb;
                out.mode = ps.rx.demodMode <= 8u ? cascade::core::kDemodNames[ps.rx.demodMode] : "";
                out.source = std::string(ps.rx.deviceName, strnlen(ps.rx.deviceName, sizeof(ps.rx.deviceName)));
                return true;
            };
            h.readBookmarks = [this]() {
                std::vector<cascade::net::HubBookmark> v;
                for (const cascade::core::Bookmark& b : freqMgr_.list()) {
                    if (v.size() >= cascade::net::kHubMaxBookmarks) { break; }
                    v.push_back({b.name, b.mode, b.group, b.freqHz});
                }
                return v;
            };
            h.readDecodes = [this](std::uint64_t& seq, const std::function<void(double, double, const std::string&, const std::string&)>& sink) {
                if (!sink) { seq = pluginApi_->eventsSeq(); return; }
                for (const CascadeEvent& ev : pluginApi_->hostEvents(seq, 256)) {
                    seq = std::max<std::uint64_t>(seq, ev.seq);
                    if ((ev.flags & CASCADE_EVENT_FLAG_PRIVATE) != 0u || std::string(ev.kind) != "text") { continue; }   // a private plugin's line is never shown
                    sink(static_cast<double>(ev.unixMs) / 1000.0, ev.frequencyHz, ev.plugin, ev.text);
                }
            };
            h.hostNames = [this]() {
                // the web page's own Host rule: the same names, from the same two places (the computer's name and the owner's "Allowed web origins" list)
                std::vector<std::string> lines;
                const std::string origins = wireC().settings().get("web.cors_origins");
                std::size_t from = 0;
                while (from <= origins.size()) {
                    std::size_t to = origins.find(std::string(1, char(10)), from);
                    if (to == std::string::npos) { to = origins.size(); }
                    std::string line = origins.substr(from, to - from);
                    if (!line.empty() && line.back() == char(13)) { line.pop_back(); }
                    if (!line.empty()) { lines.push_back(line); }
                    from = to + 1;
                }
                return cascade::net::guardHostNames(cascade::net::sock::computerName(), lines);
            };
            h.webAccount = [this]() {
                const ServerConfig sc = servers_.config();
                return cascade::engine::s4b::Hooks::WebAccount{sc.web.username, sc.web.passwordRecord};
            };
            h.tune = [this](int radio, double hz) -> std::string {
                FoxCommand cmd = cascade::core::cmd::makeNum(FOXAPI_OP_SET_FREQUENCY, hz);   // the ordinary tuning command: every check the window's own tuning meets applies
                cmd.target = static_cast<std::uint32_t>(radio);
                const FoxCommandResult r = applyCommand(cmd);
                return (r.status == FOXAPI_OK || r.status == FOXAPI_NO_CHANGE) ? std::string() : std::string(r.message);
            };
            // THE AI ASSISTANT AND THE TRANSMITTER (lane E20): whether its changes may be made now, and what it tuned (the TRANSMIT page names it).
            h.assistantRefusal = [this]() { return std::string(assistantChangeRefusal()); };
            h.assistantTuned = [this](int radio, double hz) { noteAssistantTune(radio, hz); };
            // THE WEBSOCKET INTERFACE AND rtl_tcp, the same two (lane E20B).
            h.programRefusal = [this]() { return std::string(outsideChangeRefusal()); };
            h.outsideTuned = [this](int radio, double hz, const char* who) { noteOutsideTune(static_cast<std::uint32_t>(radio), hz, who); };
            s.servers.setHooks(std::move(h));
            s.serversSig = s.servers.signature();   // the signature of the servers before any setting is applied: only a first pass that CHANGES it (a saved switch that starts a server) is news
        }
        if (s.serversSettingsVersion != s.settings().version()) {
            s.serversSettingsVersion = s.settings().version();
            s.servers.configure(s4b::configFrom(s.settings()));
            if (!serversFirstPass) { ++wireCVersion_; }
        }
        s.servers.pass();
        if (s.listingVersion != s.settings().version()) {
            // THE PUBLIC RECEIVER LISTING (G3-30): built from the person's own words; the web page serves it at /status.json only while it is on and valid
            s.listingVersion = s.settings().version();
            s4b::ListingText t;
            t.enabled = s.settings().getBool("listing.enabled");
            t.name = s.settings().get("listing.name");
            t.location = s.settings().get("listing.location");
            t.latitude = s.settings().get("listing.lat");
            t.longitude = s.settings().get("listing.lon");
            t.maxClients = s.settings().get("listing.max_clients");
            t.bands = s.settings().get("listing.bands");
            t.version = cascade::versionString();
            cascade::net::ReceiverListing l;
            std::string problem;
            const bool ok = s4b::buildListing(t, l, problem);
            std::string err;
            if (!ok || !servers_.webServer().setReceiverListing(l, err)) {
                // not valid (or refused by the page): the page serves nothing
                cascade::net::ReceiverListing off;
                (void)servers_.webServer().setReceiverListing(off, err);
                s.listingPreview.clear();
                s.listingProblem = ok ? err : problem;
            } else {
                s.listingPreview = cascade::net::listingJson(l);
                s.listingProblem.clear();
            }
            if (!serversFirstPass || !s.listingPreview.empty() || !s.listingProblem.empty()) { ++wireCVersion_; }   // a first pass with the listing off builds nothing: not a change
        }
        {
            const bool live = !s.listingPreview.empty() && servers_.webServer().running();
            if (live != s.listingLive) { s.listingLive = live; ++wireCVersion_; }
        }
        const std::string sig = s.servers.signature();
        if (sig != s.serversSig) {
            s.serversSig = sig;
            ++wireCVersion_;
        }
    }
    // THE DECODED-TEXT OUTPUTS AND KEYWORD ALERTS (screen lane S4; engine/s4_outputs.hpp): every switch is off by default. Nothing is read from the ring, no socket or thread exists, while all are off.
    {
        namespace s4 = cascade::engine::s4;
        if (s.outputsSettingsVersion != s.settings().version()) {
            s.outputsSettingsVersion = s.settings().version();
            s4::Config c;
            c.mqtt = s.settings().getBool("out.mqtt.enabled");
            c.mqttHost = s.settings().get("out.mqtt.host");
            c.mqttPort = static_cast<int>(s.settings().getInt("out.mqtt.port"));
            c.mqttTopic = s.settings().get("out.mqtt.topic");
            c.mqttUser = s.settings().get("out.mqtt.user");
            c.mqttPassword = s.settings().get("out.mqtt.password");
            c.mqttAlerts = s.settings().get("out.mqtt.send") == "alerts";
            c.hook = s.settings().getBool("out.webhook.enabled");
            c.hookUrl = s.settings().get("out.webhook.url");
            c.hookAlerts = s.settings().get("out.webhook.send") == "alerts";
            c.influx = s.settings().getBool("out.influx.enabled");
            c.influxHost = s.settings().get("out.influx.host");
            c.influxPort = static_cast<int>(s.settings().getInt("out.influx.port"));
            c.influxHttp = s.settings().get("out.influx.mode") != "udp";
            c.influxOrg = s.settings().get("out.influx.org");
            c.influxBucket = s.settings().get("out.influx.bucket");
            c.influxToken = s.settings().get("out.influx.token");
            c.influxEveryS = static_cast<int>(s.settings().getInt("out.influx.every_s"));
            c.alerts = s.settings().getBool("alerts.enabled");
            c.keywords = s.settings().get("alerts.keywords");
            c.alertGapS = static_cast<int>(s.settings().getInt("alerts.gap_s"));
            c.alertNotify = s.settings().getBool("alerts.notify");
            const bool firstConfigure = (s.outputsStatSig.empty());   // the very first configure of this engine says nothing new: what it publishes is built from the same settings
            s.outputs.configure(c);
            if (!firstConfigure) { ++wireCVersion_; }
        }
        if (s.outputs.active()) {
            if (!s.outputsLive) {
                s.outputsLive = true;
                s.outputsSeq = pluginApi_->eventsSeq();   // from now on only: what was decoded before the switch was turned on is not sent
            }
            std::vector<s4::Event> batch;
            for (const CascadeEvent& ev : pluginApi_->hostEvents(s.outputsSeq, 256)) {
                s.outputsSeq = std::max<std::uint64_t>(s.outputsSeq, ev.seq);
                s4::Event e;
                e.seq = ev.seq;
                e.unixMs = ev.unixMs;
                e.frequencyHz = ev.frequencyHz;
                e.plugin = ev.plugin;
                e.kind = ev.kind;
                e.text = ev.text;
                e.priv = (ev.flags & CASCADE_EVENT_FLAG_PRIVATE) != 0u;
                batch.push_back(std::move(e));
            }
            s.outputs.ingest(batch);
        } else {
            s.outputsLive = false;
        }
        {
            // the level output: the selected radio's channel power, read only when one is due
            const std::int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (s.outputs.levelsDue(nowMs)) {
                cascade::core::powerlog::Record rec;
                rec.unixNs = static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
                rec.radio = static_cast<int>(tlsScopeEngine_ == this ? tlsScopeSlot_ : 0u) + 1;
                rec.frequencyHz = currentAbsoluteHz();
                const double level = static_cast<double>(rx().pipeline_.signalPowerDb());
                if (std::isfinite(level) && level > -199.0) { rec.signalDbfs = level; }
                s.outputs.offerLevel(rec, nowMs);
            }
        }
        {
            // the facts above move with counts: a changed figure moves the fingerprint (as the RDS log's does)
            const s4::Stats o = s.outputs.stats();
            const std::string sig = std::to_string(o.seen) + "|" + std::to_string(o.mqttOffered) + "|" + o.mqttState + "|" + o.mqttProblem + "|" + std::to_string(o.hookOk) + "|" +
                                    std::to_string(o.hookFailed) + "|" + std::to_string(o.hookDropped) + "|" + o.hookProblem + "|" + std::to_string(o.alertsRaised) + "|" +
                                    std::to_string(o.notified) + "|" + std::to_string(o.notifyFailed) + "|" + o.alertProblem + "|" + o.notifyProblem + "|" + std::to_string(o.influxOk) + "|" + std::to_string(o.influxFailed) + "|" + o.influxProblem;
            if (sig != s.outputsStatSig) {
                const bool firstSignature = s.outputsStatSig.empty();   // the first reading is not a change
                s.outputsStatSig = sig;
                if (!firstSignature) { ++wireCVersion_; }
            }
        }
    }
    // THE RDS LOG (engine lane E1; core/rds_log.hpp): off by default; a change of the three settings reconfigures it, a refusal is said in fact rds.log.error
    {
        const bool on = s.settings().getBool("rds.log");
        const std::string folder = s.settings().get("rds.log.folder");
        const std::string name = s.settings().get("rds.log.name");
        const std::string sig = std::string(on ? "1" : "0") + "|" + folder + "|" + name;
        if (sig != s.rdsLogApplied) {
            s.rdsLogApplied = sig;
            cascade::core::rdslog::Options o;
            o.enabled = on;
            o.folder = folder;
            o.nameTemplate = name;
            std::string why;
            (void)s.rdsLog.configure(o, why);   // a refusal is kept by the logger and published as fact rds.log.error
            ++wireCVersion_;
        }
    }
    // what the RDS log has done since the last pass (lines written or dropped, an error said or cleared) is published: the facts are re-made only when the lane's version moves
    {
        const std::uint64_t seen = s.rdsLog.written() * 1000003u + s.rdsLog.dropped() * 31u + static_cast<std::uint64_t>(s.rdsLog.error().size());
        if (seen != s.rdsLogSeen) {
            s.rdsLogSeen = seen;
            ++wireCVersion_;
        }
    }
    // CAT EMULATION (row L7; wire_c_cat.hpp): a TCP port that answers like a rig, receive only, off by default; a change of settings reopens it
    {
        const bool on = s.settings().getBool("cat.emulation.enabled");
        const std::string dialect = s.settings().get("cat.emulation.dialect");
        const int port = static_cast<int>(s.settings().getInt("cat.emulation.port"));
        // R4-01: the emulation has no password and no list of allowed computers, so it answers on THIS COMPUTER ONLY (owner decision 19, core/cat_scope.hpp). A "listen on every address"
        // value saved by an older version is read as that, the page says so in one sentence (fact cat.emulation.notice), and the saved value is cleared so it is said once, not at every start.
        const bool savedAll = s.settings().getBool("cat.emulation.bind_all");
        if (savedAll) {
            s.catEmuNotice = true;
            std::string why;
            (void)s.settings().set("cat.emulation.bind_all", "0", why);
            ++wireCVersion_;
        }
        const bool all = cascade::core::catEmulationReachesOtherComputers(savedAll);
        const std::string sig = std::string(on ? "1" : "0") + "|" + dialect + "|" + std::to_string(port) + "|" + (all ? "1" : "0");
        if (sig != s.catEmuApplied) {
            s.catEmuApplied = sig;
            wc::CatEmulation::Opener opener;
            opener.table = cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
            opener.open = [this]() -> FoxSession* {
                std::int32_t st = FOXAPI_OK;
                return api().openInternalSession(InternalKind::Cat, "CAT emulation", &st);
            };
            // TRANSMIT (lane E20B): asked on the client's thread before a set is taken, so the logging program is told "E;" / "?;" and not left believing it.
            opener.changeRefusal = [this](FoxSession* session) { return api().outsideRefusal(session); };
            s.catEmu.configure(on, dialect, port, all, opener);
            ++wireCVersion_;
        }
        if (s.catEmu.running()) {
            const std::uint64_t seen = static_cast<std::uint64_t>(s.catEmu.clients()) + (s.catEmu.commands() << 8);
            if (seen != s.catEmuSeen) {
                s.catEmuSeen = seen;
                ++wireCVersion_;
            }
        }
    }
    // THE CAT LINK (screen lane S5b; engine/cat_link.hpp): follows a rig over a serial port or OmniRig, or answers a logging program on a virtual COM port; receive side only, off by default; a change of settings restarts it
    {
        wc::CatLinkConfig cfg;
        cfg.mode = s.settings().get("cat.link.mode");
        cfg.port = s.settings().get("cat.link.port");
        cfg.dialect = s.settings().get("cat.link.dialect");
        cfg.baud = static_cast<int>(s.settings().getInt("cat.link.baud"));
        cfg.stopBits = static_cast<int>(s.settings().getInt("cat.link.stopbits"));
        cfg.rig = static_cast<int>(s.settings().getInt("cat.link.rig"));
        cfg.followFrequency = s.settings().getBool("cat.link.follow_frequency");
        cfg.followMode = s.settings().getBool("cat.link.follow_mode");
        const std::string sig = cfg.mode + "|" + cfg.port + "|" + cfg.dialect + "|" + std::to_string(cfg.baud) + "|" + std::to_string(cfg.stopBits) + "|" + std::to_string(cfg.rig) + "|" +
                                (cfg.followFrequency ? "1" : "0") + "|" + (cfg.followMode ? "1" : "0");
        if (sig != s.catLinkApplied) {
            s.catLinkApplied = sig;
            wc::CatLinkSeams seams = s.catLinkSeams;
            seams.table = cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
            seams.openSession = [this]() -> FoxSession* {
                std::int32_t st = FOXAPI_OK;
                return api().openInternalSession(InternalKind::Cat, "CAT link", &st);
            };
            seams.changeRefusal = [this](FoxSession* session) { return api().outsideRefusal(session); };   // (TRANSMIT, lane E20B: as the emulation above)
            s.catLink.configure(cfg, seams);
            ++wireCVersion_;
        }
        const wc::CatLinkStatus cl = s.catLink.status();
        const std::uint64_t seen = (cl.state == "off" && cl.error.empty()) ? 0u : cl.polls + (cl.applied << 20) + (cl.served << 40) + std::hash<std::string>{}(cl.state + cl.error + cl.rigMode);   // (an idle link counts as nothing: the first pass moves no version)
        if (seen != s.catLinkSeen) {
            s.catLinkSeen = seen;
            ++wireCVersion_;
        }
    }
    // THE METRICS PAGE (row L3): switched with web.metrics; while on, about once a second a snapshot of counts and levels goes to the page (never a decoded text, a callsign, a
    // position or an address: the decode tally counts events per plugin NAME).
    {
        const bool metricsOn = s.settings().getBool("web.metrics");
        if (metricsOn != s.metricsApplied) {
            servers().webServer().setMetricsEnabled(metricsOn);
            s.metricsApplied = metricsOn;
            s.metricsLastMs = 0;
        }
        if (metricsOn) {
            const std::int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (nowMs - s.metricsLastMs >= 1000) {
                s.metricsLastMs = nowMs;
                for (const CascadeEvent& ev : pluginApi_->hostEvents(s.eventsTallied)) {
                    s.eventsTallied = std::max<std::uint64_t>(s.eventsTallied, ev.seq);
                    ++s.decodeTally[ev.plugin];
                }
                cascade::net::metrics::EngineSnapshot snap;
                snap.decodesByDecoder = s.decodeTally;
                snap.droppedSamples = rx().pipeline_.ringDroppedSamples();
                const double level = static_cast<double>(rx().pipeline_.signalPowerDb());
                if (std::isfinite(level) && level > -199.0) { snap.signalLevelDbfs = level; }
                servers().webServer().publishMetrics(snap);
            }
        }
    }
    if (p.takeResume()) {
        if (s.settings().getBool("sys.resume_reopen")) {
            cascade::core::diagLogf("power: the PC woke from sleep; looking for the radios again");
            wireCResumeAction();
            ++s.resumeActions;
        }
        ++wireCVersion_;
    }
}

}  // namespace cascade::engine
