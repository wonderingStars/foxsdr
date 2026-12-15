// test_engine_api_radio_refusals.cpp - WHAT THE PERSON IS TOLD WHEN A RADIO SAYS NO (lane RF2, 0.99.120; "refused tuning" and "silent refusals").
//
//   A  the saved frequency a radio refuses at start-up is said, with the range and what was asked (the first radio's restore told nobody);
//   B  a saved frequency the radio takes says nothing;
//   C  an ADDED radio's refusals - a control, and a frequency - are published under that radio's own number, and never in the first radio's lines;
//   D  ...and leave when the next change of the same kind is taken;
//   E  (lane KM2, 0.99.121) a refusal names the frequency the person TYPED (the dial), not the radio's centre: with the program's 0.300 MHz tuning offset a typed 7.1 MHz is
//      6.800 MHz at the radio, and the sentence said 6.800 (20 of 20 on the owner's real RTL-SDR); the range it quotes is the dial's too.
//   F  ...the same for a radio that answers somewhere else ("it answered ...");
//   G  ...and for the saved frequency a radio refuses at start-up.
//
// No real radio: engine_api_fake_radio.hpp's, with an antenna switch that says why it will not.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <memory>
#include <string>

#include "engine_api_fake_radio.hpp"
#include "wire1_rig.hpp"

namespace {

constexpr const char* kAntennaWhy = "stand-in radio: that antenna port is not fitted";

// A radio whose antenna switch refuses with its own words, as the real drivers do.
class SayingRadio : public engine_api_test::FakeRadio {
public:
    using engine_api_test::FakeRadio::FakeRadio;
    std::vector<std::string> antennas() const override { return {"RX", "RX2"}; }
    bool setAntenna(const std::string& name) override {
        if (name == "RX") {
            why_.clear();
            return true;
        }
        why_ = kAntennaWhy;
        return false;
    }
    const char* lastError() const override { return why_.c_str(); }

private:
    std::string why_;
};

std::unique_ptr<cascade::source::DeviceSource> makeSayingRadio(const std::string& kind) { return std::make_unique<SayingRadio>(kind); }

// Two radios on the bus: the saved one and the one added beside it.
std::vector<cascade::source::NativeDeviceInfo> twoRadios() {
    std::vector<cascade::source::NativeDeviceInfo> v = engine_api_test::fakeNativeScan();
    v.push_back({"hackrf", "Mock HackRF (serial 22222222)", "serial=22222222"});
    return v;
}

bool has(const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; }

AppConfig savedRadioAt(double centreHz) {
    AppConfig c;
    c.sourceKind = engine_api_test::kFakeRadioDriver;
    c.nativeArgs = engine_api_test::kFakeRadioArgs;
    c.centerHz = centreHz;
    return c;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Access::installHooks();
    Access::setNativeScan(&twoRadios);
    Access::setMakeDevice(&makeSayingRadio);

    // A
    {
        engine_api_test::fakeRadioRefuses().store(true);
        const AppConfig c = savedRadioAt(2000.0e6);   // above the stand-in's 24 to 1766 MHz
        Rig r(&c);
        r.pump(5);
        engine_api_test::fakeRadioRefuses().store(false);
        const std::string note = r.fact("status.tuneMismatchNote");
        std::printf("    A note: '%s'\n", note.c_str());
        CHECK(has(note, "cannot tune to"));
        CHECK(has(note, "2.000 GHz"));   // what was asked
        // and the range - the DIAL's (lane KM2): the saved config's tuning offset is the program's default 0.300 MHz, so the range a person can ask for starts 0.300 MHz up
        CHECK(has(note, "24.300 MHz") && has(note, "1.766 GHz"));
    }

    // B
    {
        const AppConfig c = savedRadioAt(433.0e6);
        Rig r(&c);
        r.pump(5);
        CHECK(r.fact("status.tuneMismatchNote").empty() || r.fact("status.tuneMismatchNote") == "<absent>");
    }

    // C and D
    {
        Rig r;
        (void)r.send(testing::cmd(FOXAPI_OP_SCAN_DEVICES));
        r.pump(5);
        const testing::Outcome added = r.add(2, "hackrf:serial=22222222");
        CHECK(added.landed);
        CHECK(r.until([&] { return r.fact("radio.2.state") == "running" && !r.fact("radio.2.device").empty() && r.fact("radio.2.device") != "<absent>"; }));

        (void)r.send(r.aimed(FOXAPI_OP_SET_ANTENNA, 2, 0.0, 0, "RX2"));
        r.pump(5);
        std::printf("    C radio 2 line: '%s'\n", r.fact("radio.2.sourceError").c_str());
        CHECK(has(r.fact("radio.2.sourceError"), "antenna port is not fitted"));
        CHECK(!has(r.fact("status.sourceError"), "antenna port"));
        std::printf("    C radio 2 refusal: '%s' device: '%s'\n", r.fact("radio.2.refusal").c_str(), r.fact("radio.2.device").c_str());
        CHECK(r.fact("radio.2.refusal") == "<absent>");   // the radio is on its device: this is not a refusal of the radio

        engine_api_test::fakeRadioRefuses().store(true);
        (void)r.send(r.aimed(FOXAPI_OP_SET_CENTRE, 2, 2000.0e6));
        r.pump(10);
        engine_api_test::fakeRadioRefuses().store(false);
        std::printf("    C radio 2 tune line: '%s'\n", r.fact("radio.2.tuneNote").c_str());
        CHECK(has(r.fact("radio.2.tuneNote"), "cannot tune to"));
        CHECK(!has(r.fact("status.tuneMismatchNote"), "cannot tune to"));
        // the first radio never carries these two under its own number: it has the status lines
        CHECK(r.fact("radio.1.sourceError") == "<absent>");
        CHECK(r.fact("radio.1.tuneNote") == "<absent>");

        (void)r.send(r.aimed(FOXAPI_OP_SET_CENTRE, 2, 144.0e6));
        r.pump(10);
        CHECK(r.fact("radio.2.tuneNote") == "<absent>");
    }

    // E: a typed 7.1 MHz with the tuning offset at 0.300 MHz is a request for 6.800 MHz at the radio (24 MHz to 1.766 GHz): refused, and said in the dial's terms
    {
        const AppConfig c = savedRadioAt(433.0e6);
        Rig r(&c);
        r.pump(5);
        (void)r.send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 300.0e3));
        r.pump(3);
        engine_api_test::fakeRadioRefuses().store(true);
        (void)r.send(testing::cmd(FOXAPI_OP_SET_FREQUENCY, 7.1e6));
        r.pump(10);
        engine_api_test::fakeRadioRefuses().store(false);
        const std::string note = r.fact("status.tuneMismatchNote");
        std::printf("    E note: '%s'\n", note.c_str());
        CHECK(has(note, "cannot tune to 7.100 MHz"));
        CHECK(!has(note, "6.800"));
        CHECK(has(note, "Its range is 24.300 MHz to 1.766 GHz."));
        CHECK(has(note, "The nearest it can tune is 24.300 MHz."));
        // the dial 24.3 MHz is the nearest it named: asking for it is no refusal (its centre, 24.000 MHz, is the range's own edge)
        (void)r.send(testing::cmd(FOXAPI_OP_SET_FREQUENCY, 24.3e6));
        r.pump(10);
        CHECK(r.fact("status.tuneMismatchNote").empty() || r.fact("status.tuneMismatchNote") == "<absent>");
        // with no offset the sentence is what it always was
        (void)r.send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 0.0));
        r.pump(3);
        engine_api_test::fakeRadioRefuses().store(true);
        (void)r.send(testing::cmd(FOXAPI_OP_SET_FREQUENCY, 7.1e6));
        r.pump(10);
        engine_api_test::fakeRadioRefuses().store(false);
        CHECK(has(r.fact("status.tuneMismatchNote"), "cannot tune to 7.100 MHz - it stayed where it was. Its range is 24.000 MHz to 1.766 GHz."));
    }

    // F: the radio lands at 30.0 MHz when asked for 6.800 MHz (a typed 7.1 MHz with the offset): "it answered" is where the person is now listening, 30.300 MHz
    {
        const AppConfig c = savedRadioAt(433.0e6);
        Rig r(&c);
        r.pump(5);
        (void)r.send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 300.0e3));
        r.pump(3);
        engine_api_test::fakeRadioLandsAt().store(30.0e6);
        (void)r.send(testing::cmd(FOXAPI_OP_SET_FREQUENCY, 7.1e6));
        r.pump(10);
        engine_api_test::fakeRadioLandsAt().store(0.0);
        const std::string note = r.fact("status.tuneMismatchNote");
        std::printf("    F note: '%s'\n", note.c_str());
        CHECK(has(note, "cannot tune to 7.100 MHz - it answered 30.300 MHz."));
        CHECK(!has(note, "6.800"));
        CHECK(!has(note, " 30.000 MHz"));
        CHECK(has(note, "Its range is 24.300 MHz to 1.766 GHz."));
    }

    // G: the saved frequency (the centre, 6.8 MHz) a radio refuses at start-up, with the saved offset: said as the dial
    {
        engine_api_test::fakeRadioRefuses().store(true);
        AppConfig c = savedRadioAt(6.8e6);
        c.vfoOffsetHz = 300.0e3;
        Rig r(&c);
        r.pump(5);
        engine_api_test::fakeRadioRefuses().store(false);
        const std::string note = r.fact("status.tuneMismatchNote");
        std::printf("    G note: '%s'\n", note.c_str());
        CHECK(has(note, "cannot tune to 7.100 MHz"));
        CHECK(!has(note, "6.800"));
    }

    return check::finish("test_engine_api_radio_refusals");
}
