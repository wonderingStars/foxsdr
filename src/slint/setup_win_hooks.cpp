// setup_win_hooks.cpp - see setup_win_hooks.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "setup_win_hooks.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>

#include "core/app_commands.hpp"
#include "core/device_scan_plan.hpp"
#include "core/engine_vocab.hpp"
#include "core/radio_setup.hpp"
#include "core/setup_host.hpp"
#include "core/winusb_install.hpp"
#include "gui/radio_setup_inventory.hpp"

// Lane NS1's any-signal judge (src/core/signal_judge.hpp). Until its branch is merged the header is not in this tree: __has_include keeps ONE source for both states.
#if defined(__has_include)
#if __has_include("core/signal_judge.hpp")
#include "core/signal_judge.hpp"
#define SETUP_HAVE_SIGNAL_JUDGE 1
#endif
#endif
#ifndef SETUP_HAVE_SIGNAL_JUDGE
#define SETUP_HAVE_SIGNAL_JUDGE 0
#endif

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

}  // namespace

bool signalJudgeLinked() { return SETUP_HAVE_SIGNAL_JUDGE != 0; }

std::string rowFor(EngineIo& io, const std::string& family, int nth) {
    const std::string word = driverWordForFamily(family);
    int seen = 0;
    for (const Row& r : nativeRows(io)) {
        if (r.driver != word && !(word == "soapy" && r.driver == "soapy")) { continue; }
        if (seen++ == nth) { return r.id; }
    }
    return std::string();
}

// ---- the listen: THE ONE FUNCTION lane NS1's judge joins at -----------------------------------------------------------------------------------------------------------------------
sc::ListenResult listenWith(EngineIo& io, int look) {
    sc::ListenResult res;
    constexpr int kFrames = 8;
    constexpr int kBudgetMs = 3500;
    std::vector<float> bins(4096);
    std::uint64_t seq = 0;
    int frames = 0;
    const std::int64_t t0 = nowOf(io);
#if SETUP_HAVE_SIGNAL_JUDGE
    cascade::core::signal::SignalLook judge;
    double centreNow = 0.0;
    double spanNow = 0.0;
#endif
    while (frames < kFrames && nowOf(io) - t0 < kBudgetMs) {
        FoxSpectrumInfo info{};
        info.structSize = sizeof(info);
        if (io.spectrum && io.spectrum(seq, info, bins.data(), static_cast<std::uint32_t>(bins.size())) == FOXAPI_OK && info.copied > 1) {
            seq = info.seq;
            ++frames;
            res.gotSamples = true;
#if SETUP_HAVE_SIGNAL_JUDGE
            centreNow = info.centreHz;
            spanNow = info.spanHz;
            judge.addStep(bins.data(), info.copied, info.centreHz, info.spanHz);
            // the second look moves the centre between the frames, so a carrier at the window's edge, or only a lone spike, is told apart from the radio's own artefacts
            if (look == 1 && frames % 4 == 0 && spanNow > 0.0) {
                FoxCommand c = cmd(FOXAPI_OP_SET_CENTRE);
                c.num[0] = centreNow + 0.8 * spanNow;
                send(io, c);
            }
#endif
        } else {
            sleepFor(io, 40);
        }
    }
    (void)look;
#if SETUP_HAVE_SIGNAL_JUDGE
    const cascade::core::signal::Finding f = judge.finding();
    if (f.heard) {
        res.level = f.aboveFloorDb >= 15.0 ? sc::Level::Strong : sc::Level::Weak;
    }
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%zu frames judged", f.steps);
    res.detail = buf;
#else
    res.level = sc::Level::None;   // no judge in this tree: NEVER a claim that a signal was heard
    res.detail = "no signal judge in this build";
#endif
    return res;
}

// ---- the hooks -------------------------------------------------------------------------------------------------------------------------------------------------------------------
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

    // the n-th radio of a family: the candidates come in the order found, so the n-th of a family is the distance from the first one of it this run saw
    auto base = std::make_shared<std::map<std::string, int>>();
    auto scanned = std::make_shared<bool>(false);

    h.open = [io, base, scanned, opt](const sc::Candidate& c) {
        sc::OpenResult r;
        if (!*scanned) {
            *scanned = true;
            send(*io, cmd(FOXAPP_OP_SCAN_NATIVE_ONLY));   // the native walk only: it opens nothing and never starts the vendor search
            sleepFor(*io, 400);
        }
        if (!base->count(c.family)) { (*base)[c.family] = c.index; }
        const int nth = std::max(0, c.index - (*base)[c.family]);
        std::string id = rowFor(*io, c.family, nth);
        for (int waited = 0; id.empty() && waited < 3000; waited += 200) {   // the list fills a moment after the walk
            sleepFor(*io, 200);
            id = rowFor(*io, c.family, nth);
        }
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

    h.release = [io](const sc::Candidate&) {
        // let go of the device the engine's own way: the signal generator is row 0 of the source list
        FoxListItem item{};
        item.structSize = sizeof(item);
        std::string id;
        if (io->readList && io->readList(FOXAPI_LIST_DEVICES, 0, &item) > 0 && io->fact && io->fact("fact.source.id." + std::to_string(item.id), id) && !id.empty()) {
            FoxCommand sel = cmd(FOXAPI_OP_SELECT_SOURCE);
            std::snprintf(sel.text, sizeof(sel.text), "%s", id.c_str());
            send(*io, sel);
        }
    };
    (void)deviceOpening;
    return h;
}

}  // namespace foxsdr::setupwin
