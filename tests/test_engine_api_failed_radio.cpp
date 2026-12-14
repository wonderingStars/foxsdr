// test_engine_api_failed_radio.cpp - THE BUILT-IN GENERATOR IS NEVER TAKEN FOR THE USER'S RADIO (lane RF2, 0.99.120).
//
//   A  an added radio whose device does not open is saved as the radio that was ASKED for, and the next start tries it again and says so;
//   B  ...also when the program is closed before the open has answered, and when the asked source is a recording that is not there;
//   C  a saved entry with the generator and no tone (what earlier builds wrote after such a failure) comes back with no carrier;
//   D  a test radio the user added comes back as a test radio, with its carrier, and sounds as it did: it is for checking that sound works (owner, 8 December), so this
//      pins what it is today (VFO at 0, a level on its sound output), before and after a restart;
//   E  ...and a VFO the user moved is the VFO that comes back.
//
// No real radio: engine_api_fake_radio.hpp's (arguments with "MISSING" do not open).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "engine_api_fake_radio.hpp"
#include "wire1_rig.hpp"

namespace {

constexpr const char* kMissingId = "hackrf:serial=MISSING";

std::vector<cascade::source::NativeDeviceInfo> radios() {
    std::vector<cascade::source::NativeDeviceInfo> v = engine_api_test::fakeNativeScan();
    v.push_back({"hackrf", "Mock HackRF (serial MISSING)", "serial=MISSING"});
    return v;
}

const cascade::core::SavedRadio* radio2(const AppConfig& c) {
    for (const cascade::core::SavedRadio& r : c.radios) {
        if (r.number == 2) { return &r; }
    }
    return nullptr;
}

std::string kindArgs(const AppConfig& c) {
    const cascade::core::SavedRadio* r = radio2(c);
    return r == nullptr ? std::string("<no radio 2>") : r->sourceKind + "|" + r->args;
}

// Runs radio 2 until it has made about a fifth of a second of sound, and says what that sound is.
struct Heard {
    std::size_t samples = 0;
    double mean = 0.0;
    double rms = 0.0;
};
Heard listen(Rig& r) {
    (void)r.send(r.aimed(FOXAPI_OP_RUN, 2, 0.0, 1));
    const auto from = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - from < std::chrono::milliseconds(900)) { r.pump(5); }
    std::vector<float> a(4096, 0.0f);
    Heard h;
    h.samples = Access::pipeline(r.eng, 1).audioTap(a.data(), a.size());
    for (std::size_t i = 0; i < h.samples; ++i) {
        h.mean += static_cast<double>(a[i]);
        h.rms += static_cast<double>(a[i]) * static_cast<double>(a[i]);
    }
    if (h.samples > 0) {
        h.mean /= static_cast<double>(h.samples);
        h.rms = std::sqrt(h.rms / static_cast<double>(h.samples));
    }
    std::printf("    radio 2 sound: %zu samples, mean %.4f, rms %.4f\n", h.samples, h.mean, h.rms);
    return h;
}

// How far radio 2's strongest bin stands over its floor: a carrier is tens of dB, an empty generator is not.
float carrier(Rig& r, std::size_t* bin = nullptr) {
    (void)r.send(r.aimed(FOXAPI_OP_RUN, 2, 0.0, 1));
    Rig::Spectrum sp;
    CHECK(r.until([&] {
        sp = r.spectrum(2);
        return sp.status == FOXAPI_OK && !sp.bins.empty();
    }));
    r.pump(40);
    sp = r.spectrum(2);
    if (sp.status != FOXAPI_OK || sp.bins.empty()) { return 0.0f; }
    if (bin != nullptr) { *bin = peakBin(sp) == binFor(sp, 50000.0) ? 1u : 0u; }
    const float s = standout(sp);
    std::printf("    radio 2 strongest bin stands %.1f dB over the middle one\n", static_cast<double>(s));
    return s;
}

void scan(Rig& r) {
    (void)r.send(testing::cmd(FOXAPI_OP_SCAN_DEVICES));
    r.pump(5);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Access::installHooks();
    Access::setNativeScan(&radios);
    Access::setMakeDevice(&engine_api_test::makeFakeRadio);

    // A
    {
        std::printf("A: an added radio that does not open\n");
        AppConfig saved;
        {
            Rig r;
            scan(r);
            CHECK(r.add(2, kMissingId).landed);
            CHECK(r.until([&] { return r.fact("radio.2.refusal") != "<absent>" && !r.fact("radio.2.refusal").empty(); }));
            saved = Access::snapshot(r.eng);
        }
        CHECK_EQ(kindArgs(saved), std::string("hackrf|serial=MISSING"));
        AppConfig again;
        {
            Rig r(&saved);
            CHECK_EQ(Access::kind(r.eng, 1), std::string("siggen"));   // the stand-in
            const std::string said = r.fact("radio.2.refusal");
            std::printf("    said: %s\n", said.c_str());
            CHECK(said.find("running on the signal generator") != std::string::npos);
            CHECK(carrier(r) < 30.0f);
            again = Access::snapshot(r.eng);
        }
        CHECK_EQ(kindArgs(again), std::string("hackrf|serial=MISSING"));
    }

    // B
    {
        std::printf("B: closed before the open answered, and a recording that is not there\n");
        engine_api_test::fakeRadioOpenDelayMs().store(1500);
        AppConfig saved;
        {
            Rig r;
            scan(r);
            CHECK(r.add(2, kMissingId).landed);
            saved = Access::snapshot(r.eng);
        }
        engine_api_test::fakeRadioOpenDelayMs().store(0);
        CHECK_EQ(kindArgs(saved), std::string("hackrf|serial=MISSING"));

        AppConfig fileSaved;
        {
            Rig r;
            CHECK(r.add(2, "file:D:/foxsdr-rf2-no-such-recording.wav").landed);
            CHECK(r.until([&] { return r.fact("radio.2.refusal") != "<absent>" && !r.fact("radio.2.refusal").empty(); }));
            fileSaved = Access::snapshot(r.eng);
        }
        CHECK_EQ(kindArgs(fileSaved), std::string("file|D:/foxsdr-rf2-no-such-recording.wav"));
    }

    // A radio that DID open, then switched to the generator by hand, is the generator.
    {
        std::printf("A2: a radio that opened is forgotten when the generator is picked\n");
        Rig r;
        scan(r);
        CHECK(r.add(2, engine_api_test::kFakeRadioId).landed);
        CHECK(r.until([&] { return Access::kind(r.eng, 1) == engine_api_test::kFakeRadioDriver; }));
        CHECK_EQ(kindArgs(Access::snapshot(r.eng)), std::string("rtlsdr|serial=00000001"));
        (void)r.send(r.aimed(FOXAPI_OP_SELECT_SOURCE, 2, 0.0, 0, "siggen"));
        CHECK(r.until([&] { return Access::kind(r.eng, 1) == "siggen"; }));
        CHECK_EQ(kindArgs(Access::snapshot(r.eng)), std::string("siggen|"));
    }

    // C
    {
        std::printf("C: the generator with no tone, as earlier builds saved a failed radio\n");
        AppConfig c;
        cascade::core::SavedRadio s;
        s.number = 2;
        s.sourceKind = "siggen";
        s.toneHz = 0.0;
        s.mode = "USB";
        s.vfoOffsetHz = 49000.0;
        c.radios.push_back(s);
        Rig r(&c);
        CHECK_EQ(Access::kind(r.eng, 1), std::string("siggen"));
        CHECK(carrier(r) < 30.0f);
        const Heard h = listen(r);
        CHECK(h.samples > 0);
        CHECK(h.rms < 0.05);
    }

    // D
    {
        std::printf("D: a test radio as added, and after a restart (today's behaviour, pinned)\n");
        AppConfig saved;
        {
            Rig r;
            CHECK(r.add(2, "").landed);
            CHECK(std::fabs(r.radio(2).vfoOffsetHz) < 1.0);
            std::size_t onCarrier = 0;
            CHECK(carrier(r, &onCarrier) > 30.0f);
            CHECK(onCarrier == 1);
            const Heard h = listen(r);
            CHECK(h.samples > 0);
            CHECK(h.rms > 0.05);
            saved = Access::snapshot(r.eng);
        }
        CHECK_EQ(kindArgs(saved), std::string("siggen|"));
        const cascade::core::SavedRadio* two = radio2(saved);
        CHECK(two != nullptr && two->toneHz == 50000.0);
        Rig r(&saved);
        r.pump(5);
        CHECK(std::fabs(r.radio(2).vfoOffsetHz) < 1.0);
        CHECK(carrier(r) > 30.0f);
        const Heard h = listen(r);
        CHECK(h.samples > 0);
        CHECK(h.rms > 0.05);
    }

    // E
    {
        std::printf("E: the VFO the user moved comes back\n");
        AppConfig saved;
        {
            Rig r;
            CHECK(r.add(2, "").landed);
            (void)r.send(r.aimed(FOXAPI_OP_SET_VFO_OFFSET, 2, -120000.0));
            CHECK(std::fabs(r.radio(2).vfoOffsetHz + 120000.0) < 1.0);
            saved = Access::snapshot(r.eng);
        }
        Rig r(&saved);
        r.pump(5);
        CHECK(std::fabs(r.radio(2).vfoOffsetHz + 120000.0) < 1.0);
    }

    Access::setMakeDevice(nullptr);
    return check::finish("test_engine_api_failed_radio");
}
