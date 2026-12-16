// setup_win_hooks.cpp - see setup_win_hooks.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "setup_win_hooks.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#include "core/app_commands.hpp"
#include "core/device_scan_plan.hpp"
#include "core/engine_vocab.hpp"
#include "core/radio_setup.hpp"
#include "core/setup_host.hpp"
#include "core/winusb_install.hpp"
#include "gui/radio_setup_inventory.hpp"
#include "source/airspy_source.hpp"
#include "source/airspyhf_source.hpp"
#include "source/aor_source.hpp"
#include "source/hackrf_source.hpp"
#include "source/hydrasdr_source.hpp"
#include "source/mirisdr_source.hpp"
#include "source/msi2500.hpp"
#include "source/rtlsdr_source.hpp"
#include "usb/usb_device.hpp"

#include "core/signal_judge.hpp"   // lane NS1's any-signal judge (SignalLook), final in the merged tree

namespace foxsdr::setupwin {

namespace sc = cascade::core::setupcheck;
using cascade::core::kNativeRowBase;
using cascade::core::setup::driverWordForFamily;

namespace {

void sleepFor(EngineIo& io, int ms) {
    if (io.sleepMs) { io.sleepMs(ms); } else { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}
std::int64_t nowOf(EngineIo& io) {
    if (io.nowMs) { return io.nowMs(); }
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Row {
    std::string driver;
    std::string id;     // the SELECT_SOURCE text
};

std::vector<Row> nativeRows(EngineIo& io) {
    std::vector<Row> out;
    if (!io.readList) { return out; }
    for (std::uint32_t i = static_cast<std::uint32_t>(kNativeRowBase);; ++i) {
        FoxListItem item{};
        item.structSize = sizeof(item);
        if (io.readList(FOXAPI_LIST_DEVICES, i, &item) <= static_cast<std::int32_t>(i)) { break; }
        const char* colon = std::strchr(item.detail, ':');
        if (colon == nullptr) { continue; }
        Row r;
        r.driver.assign(item.detail, static_cast<std::size_t>(colon - item.detail));
        std::string id;
        if (!io.fact || !io.fact("fact.source.id." + std::to_string(item.id), id) || id.empty()) { continue; }
        r.id = id;
        out.push_back(std::move(r));
    }
    return out;
}

void send(EngineIo& io, const FoxCommand& c) { if (io.submit) { io.submit(c); } }
FoxCommand cmd(std::uint32_t op) {
    FoxCommand c{};
    c.structSize = sizeof(c);
    c.op = op;
    return c;
}

bool deviceOpen(EngineIo& io) {
    FoxReceiverState st{};
    st.structSize = sizeof(st);
    return io.state && io.state(st) && (st.flags & FOXAPI_RX_DEVICE_OPEN) != 0u;
}
bool deviceOpening(EngineIo& io) {
    FoxReceiverState st{};
    st.structSize = sizeof(st);
    return io.state && io.state(st) && (st.flags & FOXAPI_RX_DEVICE_OPENING) != 0u;
}

// Let go of the device the engine's own way: the signal generator is row 0 of the source list.
void selectGenerator(EngineIo& io) {
    FoxListItem item{};
    item.structSize = sizeof(item);
    std::string id;
    if (io.readList && io.readList(FOXAPI_LIST_DEVICES, 0, &item) > 0 && io.fact && io.fact("fact.source.id." + std::to_string(item.id), id) && !id.empty()) {
        FoxCommand sel = cmd(FOXAPI_OP_SELECT_SOURCE);
        std::snprintf(sel.text, sizeof(sel.text), "%s", id.c_str());
        send(io, sel);
    }
}

}  // namespace

SavedSource savedSourceFrom(const cascade::core::AppConfig& cfg, EngineIo& io) {
    SavedSource s;
    const std::string& kind = cfg.sourceKind;
    if (kind == "soundcard") { s.id = "soundcard:open"; }
    else if (kind == "file") { if (!cfg.iqFilePath.empty()) { s.id = "file:" + cfg.iqFilePath; } }
    else if (kind == "soapy") { if (!cfg.soapyArgs.empty()) { s.id = "soapy:" + cfg.soapyArgs; } }
    else if (kind != "siggen" && !cfg.nativeArgs.empty()) { s.id = kind + ":" + cfg.nativeArgs; }
    s.sampleRateHz = cfg.sampleRateHz;
    FoxReceiverState st{};
    st.structSize = sizeof(st);
    if (io.state && io.state(st)) {
        s.centreHz = st.centreHz;
        s.running = (st.flags & FOXAPI_RX_RUNNING) != 0u;
    }
    return s;
}

void waitForTheRadio(EngineIo& io, int limitMs) {
    const std::int64_t t0 = nowOf(io);
    while (!deviceOpen(io) && nowOf(io) - t0 < limitMs) {
        sleepFor(io, 100);
        if (nowOf(io) - t0 >= 600 && !deviceOpening(io)) { break; }
    }
}

void askForStreetMaps(EngineIo& io) { send(io, cmd(FOXAPP_OP_STREET_MAPS)); }

void restoreSavedSource(EngineIo& io, const SavedSource& saved, int openWaitMs) {
    // an open the check still has going finishes first: nothing may be picked while one is pending
    for (const std::int64_t t0 = nowOf(io); deviceOpening(io) && nowOf(io) - t0 < openWaitMs;) { sleepFor(io, 100); }
    selectGenerator(io);
    if (saved.centreHz > 0.0) {   // before the radio opens: it is told the frequency the generator is carrying
        FoxCommand c = cmd(FOXAPI_OP_SET_CENTRE);
        c.num[0] = saved.centreHz;
        send(io, c);
    }
    if (!saved.id.empty()) {
        const bool picked = saved.id.rfind("file:", 0) == 0 || saved.id.rfind("soundcard:", 0) == 0;
        if (picked) {
            FoxCommand sel = cmd(FOXAPI_OP_SELECT_SOURCE);
            std::snprintf(sel.text, sizeof(sel.text), "%s", saved.id.c_str());
            send(io, sel);
        }
        FoxCommand keep = cmd(FOXAPP_OP_KEEP_SAVED_RADIO);   // refused when the pick above already put the source back
        std::snprintf(keep.text, sizeof(keep.text), "%s", saved.id.c_str());
        keep.num[0] = saved.sampleRateHz;
        send(io, keep);
        if (!picked) {
            const std::int64_t t0 = nowOf(io);
            while (!deviceOpen(io) && nowOf(io) - t0 < openWaitMs) {
                sleepFor(io, 100);
                if (nowOf(io) - t0 >= 600 && !deviceOpening(io)) { break; }   // the open has answered and there is no radio
            }
        }
    }
    FoxCommand run = cmd(FOXAPI_OP_RUN);
    run.ival[0] = saved.running ? 1 : 0;
    send(io, run);
}

std::string rowFor(EngineIo& io, const std::string& family, int nth) {
    const std::string word = driverWordForFamily(family);
    int seen = 0;
    for (const Row& r : nativeRows(io)) {
        if (r.driver != word && !(word == "soapy" && r.driver == "soapy")) { continue; }
        if (seen++ == nth) { return r.id; }
    }
    return std::string();
}

bool selectOutputByName(EngineIo& io, const std::string& name) {
    if (name.empty() || !io.readList || !io.submit) { return false; }
    for (std::uint32_t i = 0;; ++i) {
        FoxListItem item{};
        item.structSize = sizeof(item);
        if (io.readList(FOXAPI_LIST_AUDIO_DEVICES, i, &item) <= static_cast<std::int32_t>(i)) { break; }
        if (name != item.name) { continue; }
        FoxCommand c = cmd(FOXAPI_OP_AUDIO_DEVICE);
        c.ival[0] = static_cast<long long>(item.value[0]);
        send(io, c);
        return true;
    }
    return false;
}

// ---- the listen: THE ONE FUNCTION lane NS1's judge joins at -----------------------------------------------------------------------------------------------------------------------
// One LOOK = the radio tuned to kSteps centres a little under one window apart (so a station sits at a different offset in every frame, which is how the judge takes the radio's own
// artefacts out), a few settled frames averaged at each, all handed to cascade::core::signal::SignalLook. The second look starts half a step along, so a signal between two centres of
// the first is seen. THREE answers: heard (level Weak or Strong); not heard after the whole look (level None: the check then says "nothing heard" after its second look); and
// UNDECIDED (the look could not visit enough centres in time to know the radio's background, so "no signal" would be a guess): never called "no signal".
sc::ListenResult listenWith(EngineIo& io, int look) {
    constexpr int kSteps = static_cast<int>(cascade::core::signal::SignalLook::kMinStepsForBackground);
    constexpr int kFramesPerStep = 3;
    constexpr int kSettleMs = 200;           // after the radio reaches a centre
    constexpr int kStepWaitMs = 1500;        // a step that gives no frame is left out
    constexpr int kLookBudgetMs = 14000;
    constexpr double kToleranceHz = 2000.0;
    constexpr double kStepFraction = 0.8;    // of the window: neighbouring frames overlap
    sc::ListenResult res;
    std::vector<float> bins(4096);
    std::vector<double> sum;
    std::uint64_t seq = 0;
    cascade::core::signal::SignalLook judge;
    const std::int64_t t0 = nowOf(io);
    double base = 0.0;
    double span = 0.0;
    for (int step = 0; step < kSteps && nowOf(io) - t0 < kLookBudgetMs; ++step) {
        const std::int64_t stepStart = nowOf(io);
        double target = 0.0;
        bool commanded = false;
        std::int64_t reachedAt = -1;
        int frames = 0;
        double frameCentre = 0.0;
        double frameSpan = 0.0;
        std::size_t n = 0;
        sum.clear();
        while (frames < kFramesPerStep && nowOf(io) - stepStart < kStepWaitMs && nowOf(io) - t0 < kLookBudgetMs) {
            FoxSpectrumInfo info{};
            info.structSize = sizeof(info);
            const bool got = io.spectrum && io.spectrum(seq, info, bins.data(), static_cast<std::uint32_t>(bins.size())) == FOXAPI_OK && info.copied > 1;
            if (!got) {
                sleepFor(io, 40);
                continue;
            }
            seq = info.seq;
            res.gotSamples = true;
            if (span <= 0.0) {   // the first frame ever: where the radio is now, and how wide it looks
                base = info.centreHz;
                span = info.spanHz;
            }
            if (!commanded) {
                // look 1 starts half a step along; the steps run from two below the radio's own centre to three above it
                target = base + (static_cast<double>(step) - 2.0 + (look == 1 ? 0.5 : 0.0)) * kStepFraction * span;
                FoxCommand c = cmd(FOXAPI_OP_SET_CENTRE);
                c.num[0] = target;
                send(io, c);
                commanded = true;
                continue;   // a frame from before the command says nothing about the new centre
            }
            if (reachedAt < 0 && std::fabs(info.centreHz - target) <= kToleranceHz) { reachedAt = nowOf(io); }
            if (reachedAt < 0 || nowOf(io) - reachedAt < kSettleMs) { continue; }
            if (std::fabs(info.centreHz - target) > kToleranceHz) { continue; }
            if (sum.size() != info.copied) { sum.assign(info.copied, 0.0); frames = 0; }
            for (std::uint32_t i = 0; i < info.copied; ++i) { sum[i] += std::pow(10.0, std::isfinite(bins[i]) ? bins[i] / 10.0 : -30.0); }
            ++frames;
            n = info.copied;
            frameCentre = info.centreHz;
            frameSpan = info.spanHz;
        }
        if (frames > 0 && n > 1) {
            std::vector<float> mean(n);
            for (std::size_t i = 0; i < n; ++i) { mean[i] = static_cast<float>(10.0 * std::log10(sum[i] / frames + 1e-30)); }
            judge.addStep(mean.data(), n, frameCentre, frameSpan);
        }
    }
    const cascade::core::signal::Finding f = judge.finding();
    if (f.heard) {
        res.level = f.aboveFloorDb >= 15.0 ? sc::Level::Strong : sc::Level::Weak;
    } else if (res.gotSamples && !f.backgroundKnown) {
        res.undecided = true;   // too few centres were judged in the time: a guess either way, so neither "heard" nor "no signal"
    }
    res.detail = std::to_string(f.steps) + " of " + std::to_string(kSteps) + " steps judged";   // for the log only; the screen never shows it
    return res;
}

// ---- the hooks -------------------------------------------------------------------------------------------------------------------------------------------------------------------
std::optional<std::vector<StickRow>> stickRowsFromBus(const std::string& family) {
    namespace src = cascade::source;
    namespace rs = cascade::core::radiosetup;
    std::vector<cascade::usb::UsbId> ids;
    std::vector<src::NativeDeviceInfo> (*rowsFrom)(const std::vector<cascade::usb::UsbDeviceInfo>&) = nullptr;
    if (family == rs::kFamilyRtl) { ids = src::rtlSdrUsbIds(); rowsFrom = &src::rtlSdrDevicesFrom; }
    else if (family == rs::kFamilyAirspy) { ids = src::airspyUsbIds(); rowsFrom = &src::airspyDevicesFrom; }
    else if (family == rs::kFamilyAirspyHf) { ids = src::airspyHfUsbIds(); rowsFrom = &src::airspyHfDevicesFrom; }
    else if (family == rs::kFamilyHackRf) { ids = src::hackRfUsbIds(); rowsFrom = &src::hackRfDevicesFrom; }
    else if (family == rs::kFamilyHydra) { ids = src::hydraSdrUsbIds(); rowsFrom = &src::hydraSdrDevicesFrom; }
    else if (family == rs::kFamilyMirics) { ids = src::msi2500::usbIds(); rowsFrom = &src::miriSdrDevicesFrom; }
    else if (family == rs::kFamilyAor) { ids = src::aorUsbIds(); rowsFrom = &src::aorDevicesFrom; }
    else { return std::nullopt; }
    const std::vector<cascade::usb::UsbDeviceInfo> found = cascade::usb::enumerateWinUsb(ids);
    const std::vector<src::NativeDeviceInfo> rows = rowsFrom(found);
    if (rows.size() != found.size()) { return std::nullopt; }
    std::vector<StickRow> out;
    for (std::size_t i = 0; i < found.size(); ++i) {
        if (found[i].deviceId.empty()) { return std::nullopt; }   // a system that does not say which device is which
        out.push_back({found[i].deviceId, rows[i].driver + ":" + rows[i].args});
    }
    return out;
}

namespace {

bool sameInstanceId(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) { return std::toupper(x) == std::toupper(y); });
}

// THE ROW OF THIS CANDIDATE ("" = none). Where the bus can say which row its device is, that row and no other; a device that has gone has none. Where it cannot, its
// place among the radios of its family that can be opened, counted from the family's first row.
std::string rowOfStick(EngineIo& io, const sc::Candidate& c, const std::function<std::optional<std::vector<StickRow>>(const std::string&)>& stickRows) {
    std::optional<std::vector<StickRow>> sticks;
    if (!c.unit.empty() && stickRows) { sticks = stickRows(c.family); }
    std::string wanted;
    if (sticks) {
        for (const StickRow& s : *sticks) {
            if (sameInstanceId(s.unit, c.unit)) { wanted = s.rowId; }
        }
        if (wanted.empty()) { return std::string(); }
    }
    const auto find = [&]() -> std::string {
        if (!sticks) { return rowFor(io, c.family, c.place); }
        for (const Row& r : nativeRows(io)) {
            if (r.id == wanted) { return r.id; }
        }
        return std::string();
    };
    std::string id = find();
    if (id.empty() && sticks) {   // plugged in since the list was made: look again
        send(io, cmd(FOXAPP_OP_SCAN_NATIVE_ONLY));
        sleepFor(io, 400);
        id = find();
    }
    for (int waited = 0; id.empty() && waited < 3000; waited += 200) {   // the list fills a moment after the walk
        sleepFor(io, 200);
        id = find();
    }
    return id;
}

}  // namespace

namespace {

// WHAT EACH RADIO ID OF THIS RUN'S SETUP WAS OPENED AS. The pick at the end of setup is made through another EngineIo, so it is kept here. In memory only.
struct Tested {
    sc::Candidate radio;
    std::function<std::optional<std::vector<StickRow>>(const std::string&)> stickRows;
};
std::mutex g_testedMutex;
std::map<std::string, Tested> g_tested;

std::string radioIdOf(const sc::Candidate& c) {   // the form of core::setup::radioIdsFor
    char id[96];
    std::snprintf(id, sizeof(id), "%s:%04x:%04x:%d", c.family.c_str(), static_cast<unsigned>(c.vid), static_cast<unsigned>(c.pid), c.twin);
    return id;
}

}  // namespace

std::string rowForRadioId(EngineIo& io, const std::string& radioId) {
    Tested tested;
    {
        const std::lock_guard<std::mutex> lock(g_testedMutex);
        const auto it = g_tested.find(radioId);
        if (it != g_tested.end()) { tested = it->second; }
    }
    if (!tested.radio.family.empty()) { return rowOfStick(io, tested.radio, tested.stickRows); }
    const std::size_t first = radioId.find(':');
    const std::size_t last = radioId.rfind(':');
    if (first == std::string::npos || last == first) { return std::string(); }
    return rowFor(io, radioId.substr(0, first), std::atoi(radioId.c_str() + last + 1));
}

sc::Hooks makeEngineHooks(std::shared_ptr<EngineIo> io, EngineHookOptions opt) {
    sc::Hooks h;
    h.platform = sc::Platform::Windows;
    h.canInstallDriver = !opt.packaged;
    h.nowMs = opt.nowMs ? opt.nowMs : std::function<std::int64_t()>([io] { return nowOf(*io); });
    h.persistNotReady = opt.persistNotReady;
    h.installDriver = opt.installDriver ? opt.installDriver : std::function<cascade::core::winusb::Result(const std::string&)>([](const std::string& id) { return cascade::core::winusb::installWithPrompt(id); });

    h.inventory = [io] {
        namespace rs = cascade::core::radiosetup;
        rs::Inventory inv = rs::collectInventory();
        if (!inv.probed || !inv.usbListed) { return inv; }
        cascade::gui::RadioSetupLists lists;
        const std::int32_t n = io->readList ? std::max<std::int32_t>(0, io->readList(FOXAPI_LIST_DEVICES, 0, nullptr)) : 0;
        for (std::int32_t i = 0; i < n; ++i) {
            FoxListItem it{};
            it.structSize = sizeof(it);
            if (io->readList(FOXAPI_LIST_DEVICES, static_cast<std::uint32_t>(i), &it) <= i) { break; }
            if (i < kNativeRowBase) { continue; }
            const bool soapy = std::strncmp(it.detail, "soapy:", 6) == 0;
            const bool pluto = std::strncmp(it.detail, "pluto:", 6) == 0;
            const bool rtltcp = std::strncmp(it.detail, "rtltcp:", 7) == 0;
            std::string driver;
            if (soapy) {
                driver = cascade::gui::detail::driverOf(std::string(it.detail + 6));
            } else {
                const char* colon = std::strchr(it.detail, ':');
                driver.assign(it.detail, colon != nullptr ? static_cast<std::size_t>(colon - it.detail) : std::strlen(it.detail));
            }
            lists.rows.push_back({driver, pluto || rtltcp});
        }
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        if (io->state && io->state(st)) {
            lists.deviceOpen = (st.flags & FOXAPI_RX_DEVICE_OPEN) != 0u;
            lists.soapyScanned = (st.sourceFlags & FOXAPI_SRC_SCANNED) != 0u;
            lists.soapyScanPartial = (st.sourceFlags & FOXAPI_SRC_SCAN_PARTIAL) != 0u;
            lists.soapyScanPending = (st.sourceFlags & FOXAPI_SRC_SCAN_PENDING) != 0u;
        }
        std::string no;
        lists.uhdNoImages = io->fact && io->fact("fact.source.uhdNoImages", no) && no == "1";
        return cascade::gui::radioSetupInventoryFrom(std::move(inv), lists);
    };

    const std::function<std::optional<std::vector<StickRow>>(const std::string&)> stickRows =
        opt.stickRows ? opt.stickRows : std::function<std::optional<std::vector<StickRow>>(const std::string&)>(&stickRowsFromBus);
    auto scanned = std::make_shared<bool>(false);
    {
        const std::lock_guard<std::mutex> lock(g_testedMutex);
        g_tested.clear();
    }

    h.open = [io, stickRows, scanned, opt](const sc::Candidate& c) {
        sc::OpenResult r;
        if (!*scanned) {
            *scanned = true;
            send(*io, cmd(FOXAPP_OP_SCAN_NATIVE_ONLY));   // the native walk only: it opens nothing and never starts the vendor search
            sleepFor(*io, 400);
        }
        {
            const std::lock_guard<std::mutex> lock(g_testedMutex);
            g_tested[radioIdOf(c)] = Tested{c, stickRows};
        }
        const std::string id = rowOfStick(*io, c, stickRows);
        if (id.empty()) {
            r.status = sc::OpenStatus::Failed;
            r.detail = "FoxSDR's own list does not hold this radio yet";
            return r;
        }
        FoxCommand sel = cmd(FOXAPI_OP_SELECT_SOURCE);
        std::snprintf(sel.text, sizeof(sel.text), "%s", id.c_str());
        send(*io, sel);
        const std::int64_t t0 = nowOf(*io);
        bool open = false;
        while (nowOf(*io) - t0 < opt.openWaitMs) {
            if (deviceOpen(*io)) { open = true; break; }
            sleepFor(*io, 100);
        }
        if (!open) {
            std::string holder;
            if (io->fact && io->fact("fact.source.vmwareHold", holder) && !holder.empty() && holder != "0") {
                r.status = sc::OpenStatus::Busy;
                r.holder = "VMware";
            } else {
                r.status = sc::OpenStatus::Failed;
            }
            return r;
        }
        // a safe rate: the highest the radio lists that is not above 2.4 million samples a second
        double best = 0.0;
        for (std::uint32_t i = 0;; ++i) {
            FoxListItem item{};
            item.structSize = sizeof(item);
            if (io->readList(FOXAPI_LIST_SAMPLE_RATES, i, &item) <= static_cast<std::int32_t>(i)) { break; }
            if (item.value[0] <= 2.4e6 + 1.0 && item.value[0] > best) { best = item.value[0]; }
        }
        if (best > 0.0) {
            FoxCommand rate = cmd(FOXAPI_OP_SET_SAMPLE_RATE);
            rate.num[0] = best;
            send(*io, rate);
        }
        FoxCommand run = cmd(FOXAPI_OP_RUN);
        run.ival[0] = 1;
        send(*io, run);
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        r.status = sc::OpenStatus::Opened;
        r.sampleRateHz = best > 0.0 ? best : (io->state && io->state(st) ? st.sampleRateHz : 0.0);
        return r;
    };

    h.listen = [io](const sc::Candidate&, int look) { return listenWith(*io, look); };

    h.release = [io](const sc::Candidate&) { selectGenerator(*io); };
    (void)deviceOpening;
    return h;
}

}  // namespace foxsdr::setupwin
