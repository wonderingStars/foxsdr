// test_publish_drivers.cpp - can a USB call that does not come back stop the engine's publish pass, through any radio driver (lane E28)?
//
// Every USB driver with a fake in the tree is run the same way: the real driver over its fake, installed in the real engine as the receiver's radio; then one
// control transfer is held (a tune, from another thread, so the driver holds whatever lock it holds across a transfer, and any other transfer of its own is
// held too) while the control pass publishes: a settled pass, and one that rebuilds the lists. Publish reads what the driver mirrors; it must not wait for the
// transfer. The pass is run twice for each: with the radio already published once (a running session), and as the FIRST publish after the open (where the engine
// still asks the radio for its range).
//
// Fakes only. No window, no sound, no radio.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "airspy_fake_usb.hpp"
#include "airspyhf_fake_usb.hpp"
#include "engine/engine.hpp"
#include "engine_api_test_env.hpp"
#include "hackrf_fake_usb.hpp"
#include "hydrasdr_fake_usb.hpp"
#include "mirisdr_fake_usb.hpp"
#include "rx888_fake_usb.hpp"
#include "source/airspy_source.hpp"
#include "source/airspyhf_source.hpp"
#include "source/hackrf_source.hpp"
#include "source/hydrasdr_protocol.hpp"
#include "source/hydrasdr_source.hpp"
#include "source/mirisdr_source.hpp"
#include "source/rtlsdr_source.hpp"
#include "source/rx888_source.hpp"
#include "test_check.hpp"
#include "usb/usb_fake.hpp"

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void publish(Engine& e) { (void)e.publishReceiverState(); }
    static void countScan(Engine& e) { ++e.pluginScans_; }
    // An open radio installed as the receiver's, as an open installs one.
    static void installRadio(Engine& e, std::unique_ptr<cascade::source::DeviceSource> dev, const std::string& kind) {
        cascade::source::DeviceSource* const raw = dev.get();
        e.adoptDeviceMirrors(*raw, kind, "serial=fake", raw->sampleRateHz(), false);
        e.pipeline_.setSource(std::move(dev));
        e.receivers_[0]->device_ = raw;
        e.receivers_[0]->sourceKind_ = kind;
        e.receivers_[0]->deviceArgs_ = "serial=fake";
        e.receivers_[0]->rangeKnown_ = false;
    }
    static void removeRadio(Engine& e) {
        e.receivers_[0]->device_ = nullptr;
        e.receivers_[0]->sourceKind_ = "siggen";
        e.receivers_[0]->deviceArgs_.clear();
        e.pipeline_.setSource(nullptr);
    }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

std::atomic<bool> g_stuck{false};
std::atomic<int> g_inside{0};

void holdWhileStuck() {
    if (!g_stuck.load()) { return; }
    g_inside.fetch_add(1);
    while (g_stuck.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
}

// ANY fake transport, with its control transfers held while g_stuck is set. Everything else goes straight through.
class GateUsb final : public cascade::usb::UsbDevice {
public:
    explicit GateUsb(std::unique_ptr<cascade::usb::UsbDevice> inner) : inner_(std::move(inner)) {}
    int controlOut(std::uint8_t t, std::uint8_t r, std::uint16_t v, std::uint16_t i, const std::uint8_t* d, std::size_t n, unsigned ms) override {
        holdWhileStuck();
        return inner_->controlOut(t, r, v, i, d, n, ms);
    }
    int controlIn(std::uint8_t t, std::uint8_t r, std::uint16_t v, std::uint16_t i, std::uint8_t* d, std::size_t n, unsigned ms) override {
        holdWhileStuck();
        return inner_->controlIn(t, r, v, i, d, n, ms);
    }
    bool beginBulkStream(std::uint8_t ep, std::size_t bytes, std::size_t count) override { return inner_->beginBulkStream(ep, bytes, count); }
    int readBulk(std::uint8_t* d, std::size_t cap, unsigned ms) override { return inner_->readBulk(d, cap, ms); }
    void endBulkStream() override { inner_->endBulkStream(); }
    bool streaming() const override { return inner_->streaming(); }
    std::string endpointLayout() override { return inner_->endpointLayout(); }
    std::string takeStreamNote() override { return inner_->takeStreamNote(); }
    std::string streamAccount() override { return inner_->streamAccount(); }
    bool selectAlternateSetting(std::uint8_t i, std::uint8_t s) override { return inner_->selectAlternateSetting(i, s); }
    bool ensureStreamingSetting(std::uint8_t ep) override { return inner_->ensureStreamingSetting(ep); }
    bool resetPipe(std::uint8_t ep) override { return inner_->resetPipe(ep); }
    int writeBulk(std::uint8_t ep, const std::uint8_t* d, std::size_t n, unsigned ms) override { return inner_->writeBulk(ep, d, n, ms); }
    int readBulkOnce(std::uint8_t ep, std::uint8_t* d, std::size_t cap, unsigned ms) override { return inner_->readBulkOnce(ep, d, cap, ms); }
    bool beginIsoStream(std::uint8_t ep, std::size_t pb, std::size_t ppt, std::size_t tc) override { return inner_->beginIsoStream(ep, pb, ppt, tc); }
    IsoRead readIso(std::uint8_t* d, std::size_t cap, unsigned ms, cascade::usb::IsoTransferStats& s) override { return inner_->readIso(d, cap, ms, s); }
    void endIsoStream() override { inner_->endIsoStream(); }
    bool isoStreaming() const override { return inner_->isoStreaming(); }
    std::size_t isoPacketBytes() const override { return inner_->isoPacketBytes(); }
    std::size_t isoTransferBytes() const override { return inner_->isoTransferBytes(); }
    const std::string& path() const override { return inner_->path(); }
    const std::string& lastError() const override { return inner_->lastError(); }

private:
    std::unique_ptr<cascade::usb::UsbDevice> inner_;
};

std::vector<cascade::usb::UsbDeviceInfo> oneDevice(std::uint16_t vid, std::uint16_t pid, const std::string& serial, const std::string& description) {
    cascade::usb::UsbDeviceInfo d;
    d.vid = vid;
    d.pid = pid;
    d.path = "fake-usb";
    d.serial = serial;
    d.description = description;
    return {d};
}

// A driver opened over a gated copy of its fake. The opener hands the fake out once.
template <class Source, class Fake>
std::unique_ptr<cascade::source::DeviceSource> openOver(const std::vector<cascade::usb::UsbDeviceInfo>& devices) {
    auto holder = std::make_shared<std::unique_ptr<cascade::usb::UsbDevice>>(std::make_unique<GateUsb>(std::make_unique<Fake>()));
    auto src = std::make_unique<Source>();
    src->setTransportForTest(devices, [holder](const std::string&, std::string& error) {
        if (*holder == nullptr) { error = "fake: already handed out"; }
        return std::move(*holder);
    });
    if (!src->open("")) {
        std::printf("     open() said: %s\n", src->lastError());
        return nullptr;
    }
    return src;
}

std::unique_ptr<cascade::source::DeviceSource> openRtl() {
    auto f = std::make_unique<cascade::usb::FakeUsbDevice>();
    f->answerIn(0, 0x0034, 0x0600, {0x69, 0x00, 0x02, 0x00, 0xA4});   // (an R820T answers: tests/test_rtlsdr_open_golden.cpp)
    f->answerIn(0, 0x00a0, 0x0600, {0x00});
    auto src = std::make_unique<cascade::source::RtlSdrSource>();
    if (!src->openWithTransport(std::make_unique<GateUsb>(std::move(f)), "fake R820T dongle")) {
        std::printf("     open() said: %s\n", src->lastError());
        return nullptr;
    }
    return src;
}

cascade::test::FakeRx888Bus& rxBus() {
    static cascade::test::FakeRx888Bus bus;
    return bus;
}

std::unique_ptr<cascade::source::DeviceSource> openRx888() {
    rxBus().addStreamer("SDDC0001");
    auto src = std::make_unique<cascade::source::Rx888Source>();
    src->setTransportForTest([] { return rxBus().list(); },
                             [](const std::string& path, std::string& error) -> std::unique_ptr<cascade::usb::UsbDevice> {
                                 auto inner = rxBus().open(path, error);
                                 if (inner == nullptr) { return nullptr; }
                                 return std::make_unique<GateUsb>(std::move(inner));
                             });
    if (!src->open("")) {
        std::printf("     open() said: %s\n", src->lastError());
        return nullptr;
    }
    return src;
}

class Releaser {
public:
    explicit Releaser(int ms) : t_([this, ms] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (!cancel_.load() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        g_stuck.store(false);
    }) {}
    ~Releaser() {
        cancel_.store(true);
        t_.join();
    }

private:
    std::atomic<bool> cancel_{false};
    std::thread t_;
};

double timedPublishMs(cascade::engine::Engine& e) {
    const auto t0 = std::chrono::steady_clock::now();
    Access::publish(e);
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

constexpr int kHeldMs = 3000;
constexpr double kBoundMs = 500.0;

void drive(cascade::engine::Engine& e, const char* label, const std::string& kind, const std::function<std::unique_ptr<cascade::source::DeviceSource>()>& open,
           bool publishedBefore) {
    std::unique_ptr<cascade::source::DeviceSource> dev = open();
    CHECK(dev != nullptr);
    if (dev == nullptr) { return; }
    cascade::source::DeviceSource* const raw = dev.get();
    Access::installRadio(e, std::move(dev), kind);
    if (publishedBefore) {
        Access::publish(e);
        Access::publish(e);
    }
    g_inside.store(0);
    g_stuck.store(true);
    double firstMs = 0.0;
    double rebuildMs = 0.0;
    std::thread writer([raw] {
        (void)raw->setCenterFrequencyHz(raw->centerFrequencyHz() > 5.0e6 ? raw->centerFrequencyHz() + 100000.0 : 101.0e6);
        // (a tune that is this end's arithmetic sends nothing - the RX888 below its VHF tuner - so the gains are written too, until one is inside a transfer)
        if (g_inside.load() == 0) {
            for (const cascade::source::GainInfo& gain : raw->gains()) {
                if (g_inside.load() == 0) { (void)raw->setGainDb(gain.name, gain.minDb + gain.stepDb); }
            }
        }
    });
    for (int i = 0; i < 1000 && g_inside.load() == 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    const bool held = g_inside.load() > 0;
    {
        Releaser releaser(kHeldMs);
        firstMs = timedPublishMs(e);
        Access::countScan(e);
        rebuildMs = timedPublishMs(e);
    }
    writer.join();
    std::printf("  %-10s %-36s transfer held: %-3s   next publish %8.1f ms   rebuild publish %8.1f ms\n", label,
                publishedBefore ? "(already published)" : "(first publish after the open)", held ? "yes" : "NO", firstMs, rebuildMs);
    CHECK(held);
    // ONE KNOWN WAIT, BOUNDED BY ITS DRIVER AND NOT CHANGED HERE: until the engine has been told the radio's range it asks on every pass, and the RTL-SDR's
    // frequencyRangeHz waits for the driver's lock, up to its own 750 ms (rtlsdr_source.cpp, kControlLockWait), then says it does not know. A slow pass, not
    // a stopped one. Once told, the engine does not ask again.
    const double bound = (kind == "rtlsdr" && !publishedBefore) ? 1500.0 : kBoundMs;
    CHECK(firstMs < bound);
    CHECK(rebuildMs < bound);
    Access::removeRadio(e);
}

}  // namespace

int main() {
    engine_api_test::hermetic("publishdrivers");
    cascade::engine::Engine e;
    e.initialise();

    using cascade::source::AirspyHfSource;
    using cascade::source::AirspySource;
    using cascade::source::HackRfSource;
    using cascade::source::HydraSdrSource;
    using cascade::source::MiriSdrSource;

    struct Row {
        const char* label;
        const char* kind;
        std::function<std::unique_ptr<cascade::source::DeviceSource>()> open;
    };
    const std::vector<Row> rows = {
        {"hackrf", "hackrf", [] { return openOver<HackRfSource, cascade::test::FakeHackRfUsb>(oneDevice(0x1d50, 0x6089, "0000000000000000457863c800000000", "HackRF One")); }},
        {"airspy", "airspy", [] { return openOver<AirspySource, cascade::test::FakeAirspyUsb>(oneDevice(0x1d50, 0x60a1, "644866c83f1a51df", "AIRSPY")); }},
        {"airspyhf", "airspyhf", [] { return openOver<AirspyHfSource, cascade::test::FakeAirspyHfUsb>(oneDevice(0x03eb, 0x800c, "AIRSPYHF SN:123456789ABCDEF0", "Airspy HF+ Discovery")); }},
        {"hydrasdr", "hydrasdr",
         [] {
             return openOver<HydraSdrSource, cascade::test::FakeHydraSdrUsb>(
                 oneDevice(cascade::source::hydrasdr::kUsbVid, cascade::source::hydrasdr::kUsbPid, "HYDRASDR_SN:0123456789ABCDEF", "HydraSDR RFOne"));
         }},
        {"mirisdr", "mirisdr", [] { return openOver<MiriSdrSource, cascade::test::FakeMiriSdrUsb>(oneDevice(0x1df7, 0x2500, "", "MSi2500")); }},
        {"rtlsdr", "rtlsdr", [] { return openRtl(); }},
        {"rx888", "rx888", [] { return openRx888(); }},
    };
    std::printf("one USB control transfer held for %d ms (a tune from another thread), publish timed on the control pass; the bound is %.0f ms\n", kHeldMs, kBoundMs);
    for (const Row& r : rows) {
        drive(e, r.label, r.kind, r.open, true);
        drive(e, r.label, r.kind, r.open, false);
    }
    return testSummary("test_publish_drivers");
}
