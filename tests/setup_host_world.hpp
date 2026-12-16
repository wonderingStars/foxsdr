// setup_host_world.hpp - the stand-in world the first-run setup tests share (0.99.121, lane SW1): a USB bus with made-up radios, the radio check's hooks over it, a plugin store that installs
// nothing, the setup data and the catalogue fixture. NOTHING REAL: no radio, no driver, no sound, no network.
//
// Used by tests/test_setup_host.cpp and src/slint/tests/test_slint_setup_window.cpp (the pictures of every screen).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/plugin_repo.hpp"
#include "core/radio_setup.hpp"
#include "core/setup_fit.hpp"
#include "core/setup_host.hpp"
#include "core/setup_radio_check.hpp"
#include "core/winusb_install.hpp"

namespace shw {

namespace fs = std::filesystem;
namespace rs = cascade::core::radiosetup;
namespace sc = cascade::core::setupcheck;
namespace wu = cascade::core::winusb;
using cascade::core::PluginCatalogEntry;
using cascade::core::setup::InstallResult;
using cascade::core::setup::PluginInstallPort;
using cascade::core::setup::SetupData;
using namespace cascade::core::setup;

inline fs::path sourceRoot() { return fs::path(CASCADE_SOURCE_ROOT); }
inline std::string slurp(const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); }

// --- the stand-in world (the same shapes lane RK1's tests use) ---------------------------------------------------------------------------------------------------------
inline rs::UsbNode node(std::uint16_t vid, std::uint16_t pid, const char* deviceId, int iface, const char* service, unsigned problem = 0) {
    rs::UsbNode n;
    n.vid = vid;
    n.pid = pid;
    n.deviceId = deviceId;
    n.interfaceNumber = iface;
    n.isDeviceNode = iface < 0;
    n.service = service;
    n.problemCode = problem;
    if (iface == 0) { n.instanceId = std::string(deviceId) + "&MI_00"; }
    return n;
}
inline rs::Inventory bus() {
    rs::Inventory inv;
    inv.probed = true;
    inv.usbListed = true;
    inv.nativeChecked = true;
    return inv;
}
inline void addRtl(rs::Inventory& inv, const char* deviceId, bool winusb) {
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, -1, "usbccgp"));
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, 0, winusb ? "WinUSB" : "RTL2832UUSB"));
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, 1, "", 28));
    if (winusb) {
        inv.visible.push_back("rtlsdr");
        inv.visibleCount += 1;
    }
}
inline void addRsp(rs::Inventory& inv, bool dll, bool serviceInstalled, bool running) {
    inv.usb.push_back(node(0x1df7, 0x3030, "USB\\VID_1DF7&PID_3030\\A", -1, "WinUSB"));
    inv.sdrplay.dllFound = dll;
    inv.sdrplay.servicePresent = serviceInstalled;
    inv.sdrplay.serviceRunning = running;
    if (dll && running) {
        inv.visible.push_back("sdrplay");
        inv.visibleCount += 1;
    }
}

struct World {
    rs::Inventory inv = bus();
    std::int64_t now = 1000;
    sc::OpenResult openResult{sc::OpenStatus::Opened, "", "", 2.4e6};
    sc::ListenResult listenResult{true, sc::Level::Strong, ""};
    int opens = 0, releases = 0, installs = 0;
    std::string installedOn;
    wu::Result installResult{wu::Outcome::Installed, "stand-in", false};
    std::function<void(World&)> onInstall;
    bool persisted = false;
    sc::Hooks hooks() {
        sc::Hooks h;
        h.platform = sc::Platform::Windows;
        h.inventory = [this] { return inv; };
        h.linuxInventory = [] { return sc::LinuxInventory{}; };
        h.open = [this](const sc::Candidate&) { ++opens; return openResult; };
        h.listen = [this](const sc::Candidate&, int) { return listenResult; };
        h.release = [this](const sc::Candidate&) { ++releases; };
        h.installDriver = [this](const std::string& id) {
            ++installs;
            installedOn = id;
            if (onInstall) { onInstall(*this); }
            return installResult;
        };
        h.nowMs = [this] { return now; };
        h.persistNotReady = [this](bool b) { persisted = b; };
        h.canInstallDriver = true;
        return h;
    }
};

class FakeStore : public PluginInstallPort {
public:
    bool offline = false;
    std::atomic<bool> hold{false};      // true: an install waits (a picture of the installing screen)
    std::vector<std::pair<std::string, std::string>> calls;
    InstallResult install(const PluginCatalogEntry& e, const std::string& dir) override {
        calls.emplace_back(e.id, dir);
        while (hold.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        InstallResult r;
        if (offline) { r.offline = true; return r; }
        r.ok = true;
        return r;
    }
};

inline SetupData& data() {
    static SetupData d;
    static bool loaded = false;
    if (!loaded) { std::string err; (void)(d.loadDir((sourceRoot() / "resources" / "setup").string(), err)); loaded = true; }
    return d;
}
inline std::vector<PluginCatalogEntry> catalogue() {
    std::vector<PluginCatalogEntry> out;
    const nlohmann::json j = nlohmann::json::parse(slurp(sourceRoot() / "tests" / "fixtures" / "setup_catalogue_20261208.json"));
    for (const nlohmann::json& pj : j["plugins"]) {
        PluginCatalogEntry e;
        e.id = pj["id"].get<std::string>();
        e.name = pj["name"].get<std::string>();
        e.summary = pj["summary"].get<std::string>();
        e.category = pj["category"].get<std::string>();
        e.experimental = pj["experimental"].get<bool>();
        if (pj.contains("legalNotice")) { e.legalNotice = pj["legalNotice"].get<std::string>(); }
        // (the captured list has no platform rows; the plugins that come by themselves need one for this machine, as the published list has: core/setup_flow.cpp ownPluginIncluded)
        if (e.id == "openmaptiles-basemap" || e.id == "adsb-decoder") {
            cascade::core::PluginPlatform p;
            p.os = cascade::core::PluginRepo::hostOs();
            p.arch = cascade::core::PluginRepo::hostArch();
            p.file = e.id + ".dll";
            e.platforms.push_back(p);
        }
        out.push_back(e);
    }
    return out;
}


inline fs::path& baseDir() { static fs::path p; return p; }
inline fs::path freshDir(const char* name) { const fs::path p = baseDir() / name / "foxsdr"; fs::remove_all(baseDir() / name); return p; }

// One host over a scratch profile and the stand-ins.
struct Rig {
    World w;
    std::shared_ptr<SilentSoundPort> sound = std::make_shared<SilentSoundPort>(std::vector<std::string>{"Speakers", "Headphones", "Monitor"}, 0);
    std::shared_ptr<FakeStore> store = std::make_shared<FakeStore>();
    fs::path dir;
    std::unique_ptr<SetupHost> host;
    std::vector<std::string> openedUrls;
    std::vector<Look> viewChoices;
    int engineApplied = 0;
    std::vector<SetupOutcome> applied;   // what the finish handed the running engine (a rig built with `engine`)

    Rig(const char* name, Origin origin = Origin::NewProfile, RunGuard guard = RunGuard::Ok, SetupHost::Mode mode = SetupHost::Mode::Setup, std::int64_t today = 20000, bool engine = false) : dir(freshDir(name)) {
        fs::create_directories(dir);
        HostPorts p;
        p.settingsDir = dir;
        p.origin = origin;
        p.guard = guard;
        p.radioHooks = w.hooks();
        p.sound = sound;
        p.plugins = store;
        p.pluginsDir = (dir / "plugins").string();
        p.data = &data();
        p.catalogue = catalogue();
        p.finish.configPath = (dir / "config.json").string();
        p.finish.saveViewChoice = [this](Look l) { viewChoices.push_back(l); return true; };
        if (engine) { p.finish.applyToEngine = [this](const SetupOutcome& o) { applied.push_back(o); return true; }; }
        p.openUrl = [this](const std::string& u) { openedUrls.push_back(u); return true; };
        p.today = today;
        host = std::make_unique<SetupHost>(std::move(p), mode);
    }
    // The worker and the window thread, taken in turns.
    void pump(int n = 4, std::int64_t dt = 100) {
        for (int i = 0; i < n; ++i) {
            w.now += dt;
            host->step();
            host->poll();
        }
    }
    bool press(sc::Button b) { return host->act("radio:" + std::to_string(static_cast<int>(b))); }
    bool offers(sc::Button b) {
        for (const ViewButton& v : host->view().buttons) {
            if (v.id == "radio:" + std::to_string(static_cast<int>(b))) { return true; }
        }
        return false;
    }
    Screen screen() { return host->view().screen; }
    bool hasButton(const char* id) {
        for (const ViewButton& v : host->view().buttons) { if (v.id == id) { return true; } }
        return false;
    }
};

}  // namespace shw
