// test_rtlsdr_tuner_id.cpp - AN RTL-SDR WHOSE TUNER IS NOT AN R82xx SAYS WHICH CHIP IT HAS, or that it cannot tell; the log says so, the failure report carries it,
// and the person is told the way to use the dongle today (lane E25, 2026-12-01: 26 reports from 7 installs of 0.99.117 said only "no R820T or R828D tuner
// answered").
//
//   A  an Elonics E4000 dongle (identity register from the maker's datasheet) that has a SoapySDR route is left to it and named in the error, the log and
//      the report (with no such route the driver drives it: test_rtlsdr_e4000);
//   B  a dongle on which nothing the driver asks answers says it cannot tell, and names what it asked;
//   C  an R820T and an R828D dongle open exactly as before, and the new question is never put to their bus;
//   D  the order of the questions: R820T, R828D, then the E4000;
//   E  the failure report's one new fact `tuner`: "E4000" / "unidentified", absent on every other failure, and nothing at all while Usage reporting is off;
//   F  the sentence reaches the person whole (not rewritten as developer text), fits the report, files the class it filed before, and still takes the
//      SoapySDR fallback;
//   G  in a translated window too: the fallback, the class and the report's tuner word.
//
// Fakes only: no radio is opened.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/i18n.hpp"
#include "core/plain_error.hpp"
#include "core/source_fallback.hpp"
#include "core/tune_control.hpp"
#include "radio_report_rig.hpp"
#include "rtlsdr_fake_tuners.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"

using cascade::source::RtlSdrSource;
using cascade::usb::FakeUsbDevice;

namespace {

bool has(const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; }

// `otherRoute`: the engine has a SoapySDR route to this radio (DeviceSource::setHasFallbackRoute), as for a SoapySDR row or saved SoapySDR settings.
std::string openError(std::unique_ptr<FakeUsbDevice> fake, bool otherRoute = false) {
    RtlSdrSource src;
    src.setHasFallbackRoute(otherRoute);
    const bool opened = src.openWithTransport(std::move(fake), "fake dongle");
    CHECK(!opened);
    const std::string err = src.lastError();
    std::printf("   error: %s\n", err.c_str());
    return err;
}

std::string logText() {
    std::string all;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshotFor(cascade::core::DiagLog::ReportFamily::Usage)) { all += line + "\n"; }
    return all;
}

}  // namespace

int main() {
    std::printf("test_rtlsdr_tuner_id\n");
    namespace rr = cascade::core::radioreport;

    std::string e4000Error;
    std::string strangerError;

    {
        std::printf("A: an E4000 dongle is named\n");
        auto chip = std::make_shared<faketuners::E4000Chip>();
        e4000Error = openError(faketuners::e4000Dongle(chip), /*otherRoute=*/true);
        CHECK(has(e4000Error, "Elonics E4000"));
        CHECK(has(e4000Error, "your SoapySDR driver is used for it"));
        CHECK(has(e4000Error, "\"(native)\" row"));
        CHECK(chip->writes.empty());   // nothing was written to a chip this driver then left alone
        CHECK(!has(e4000Error, "no R820T or R828D tuner answered"));
        CHECK(has(logText(), "tuner identified: Elonics E4000"));
        CHECK(has(logText(), "usb strings manufacturer"));
    }

    {
        std::printf("B: a dongle nothing answers on says it cannot tell\n");
        strangerError = openError(faketuners::strangerDongle());
        CHECK(openError(faketuners::strangerDongle(), /*otherRoute=*/true) == strangerError);   // the same sentence with or without another route
        CHECK(has(strangerError, "cannot tell which tuner chip"));
        CHECK(has(strangerError, "R820T"));
        CHECK(has(strangerError, "R828D"));
        CHECK(has(strangerError, "E4000"));
        CHECK(has(strangerError, "rtl_tcp server (network)"));
        CHECK(!has(strangerError, "Elonics"));
        CHECK(has(logText(), "no tuner this driver can identify answered"));
        // UB1: what each question got back is in the log, so a bus that refuses everything is told from a tuner that is not there.
        CHECK(has(logText(), "tuner probe - R820T at I2C 0x34: no reading"));
        CHECK(has(logText(), "R828D at I2C 0x74: no reading"));
        CHECK(has(logText(), "tuner probe - E4000 at I2C 0xC8, identity register 0x02: no reading"));
    }

    {
        std::printf("H (UB1): a tuner that answers with the wrong value is told from one that does not answer\n");
        auto fake = faketuners::strangerDongle();
        faketuners::onlyAnswer(*fake, {faketuners::kR820t});
        fake->answerIn(0, faketuners::kR820t, faketuners::kI2cReadIndex, {0x42});
        const std::string err = openError(std::move(fake));
        CHECK(has(err, "cannot tell which tuner chip"));
        CHECK(has(logText(), "R820T at I2C 0x34: read back 0x42"));
        CHECK(has(logText(), "R828D at I2C 0x74: no reading"));
    }

    {
        std::printf("C: the dongles that worked still do, and are never asked about an E4000\n");
        for (int which = 0; which < 2; ++which) {
            std::unique_ptr<FakeUsbDevice> fake = which == 0 ? faketuners::r820tDongle() : faketuners::r828dDongle();
            FakeUsbDevice* raw = fake.get();
            RtlSdrSource src;
            CHECK(src.openWithTransport(std::move(fake), "fake R82xx dongle"));
            CHECK(src.tunerName() == (which == 0 ? "R820T" : "R828D"));
            bool askedE4000 = false;
            for (const auto& c : raw->controls) {
                if ((c.index == faketuners::kI2cWriteIndex || c.index == faketuners::kI2cReadIndex) && c.value == faketuners::kE4000) { askedE4000 = true; }
            }
            CHECK(!askedE4000);
            CHECK(src.setCenterFrequencyHz(433920000.0));
        }
    }

    {
        std::printf("D: the order of the questions\n");
        std::unique_ptr<FakeUsbDevice> fake = faketuners::strangerDongle();
        // The transcript outlives the source only through this copy, taken as the transport is destroyed with it.
        auto order = std::make_shared<std::vector<std::uint16_t>>();
        FakeUsbDevice* raw = fake.get();
        auto journal = std::make_shared<std::vector<std::string>>();
        raw->journal = journal;
        RtlSdrSource src;
        CHECK(!src.openWithTransport(std::move(fake), "fake dongle"));
        std::string last;
        for (const std::string& line : *journal) {
            const std::size_t at = line.find("i=0610");
            if (at == std::string::npos) { continue; }
            const std::string value = line.substr(line.find("v=") + 2, 4);
            if (value == "00A0" || value == last) { continue; }
            last = value;
            order->push_back(static_cast<std::uint16_t>(std::stoul(value, nullptr, 16)));
        }
        // The three questions that decide, in order; then (UB1) the same three once more, asked only to put what each got back into the log.
        const std::vector<std::uint16_t> three = {faketuners::kR820t, faketuners::kR828d, faketuners::kE4000};
        CHECK(order->size() == 6);
        CHECK(order->size() >= 3 && std::vector<std::uint16_t>(order->begin(), order->begin() + 3) == three);
        CHECK(order->size() == 6 && std::vector<std::uint16_t>(order->begin() + 3, order->end()) == three);
    }

    {
        std::printf("E: the failure report says which tuner\n");
        struct Case {
            const char* label;
            std::string reason;
            const char* tuner;   // nullptr: the report must have no such field
        };
        const std::vector<Case> cases = {
            {"e4000", e4000Error, "E4000"},
            {"stranger", strangerError, "unidentified"},
            {"other", "the radio did not answer its first register write", nullptr},
            {"busy", "the radio is in use by another program", nullptr},
        };
        for (const Case& c : cases) {
            rrrig::Rig t;
            rr::FailureInput in;
            in.driverKind = "rtlsdr";
            in.args = "serial=00000001";
            in.nativeLabel = "RTL2838UHIDIR (serial 00000001)";
            in.reason = c.reason;
            in.reasonClass = cascade::core::health::radioReportClassWord("rtlsdr", c.reason);
            in.trigger = rr::Trigger::UserPick;
            rr::global().fileFailure(in, cascade::core::DiagLog::instance().ringSnapshotFor(cascade::core::DiagLog::ReportFamily::Usage));
            const std::vector<rrrig::json> fails = rrrig::ofKind(t.flush(), "radio_fail");
            CHECK(fails.size() == 1);
            if (fails.size() != 1) { continue; }
            const auto& b = fails[0]["body"];
            std::printf("   %s: tuner %s\n", c.label, b.contains("tuner") ? b["tuner"].get<std::string>().c_str() : "(none)");
            if (c.tuner != nullptr) {
                CHECK(b.contains("tuner") && b["tuner"] == c.tuner);
                // the sentence itself arrives with the chip's name in it, not masked by the upload scrub
                CHECK(has(b["reason"].get<std::string>(), "E4000"));
                // ...and the way on: FoxSDR's own row for the E4000, rtl_tcp for a chip nobody could name
                CHECK(has(b["reason"].get<std::string>(), std::string(c.tuner) == "E4000" ? "(native)" : "rtl_tcp server (network)"));
                CHECK(has(b["logLines"].dump(), "E4000"));
            } else {
                CHECK(!b.contains("tuner"));
            }
        }
        {   // Usage reporting off: nothing is built or sent, the new fact included
            rrrig::Rig t;
            rr::Reporter::Options o;
            o.dir = (t.dir / "off").string();
            o.endpoint = "http://127.0.0.1:9/";
            o.nowEpoch = [&t]() { return t.clock.load(); };
            o.transport = t.server.transport();
            o.liveSend = true;
            o.identity.installId = "";
            o.identity.version = "0.99.118";
            o.identity.os = "Windows 10.0.22631";
            o.identity.arch = "x64";
            rr::global().configure(o);
            rr::FailureInput in;
            in.driverKind = "rtlsdr";
            in.args = "serial=00000001";
            in.reason = e4000Error;
            in.trigger = rr::Trigger::UserPick;
            rr::global().fileFailure(in, {});
            CHECK(t.flush().empty());
        }
    }

    {
        std::printf("F: the person reads the sentence whole; the class and the fallback are what they were\n");
        for (const std::string& err : {e4000Error, strangerError}) {
            CHECK(err.size() > 0 && err.size() <= 400);
            CHECK(cascade::core::plainerr::plainSourceLine(err) == err);
            const std::string wrapped = std::string("RTL2838UHIDIR did not open: ") + err + cascade::gui::kStandInTail;
            CHECK(cascade::core::plainerr::plainSourceLine(wrapped) == wrapped);
            CHECK(std::string(cascade::core::health::radioReportClassWord("rtlsdr", err)) == "other");
            CHECK(cascade::gui::nativeOpenShouldFallBack(err));
        }
    }

    {
        std::printf("G: in a translated window the same three things hold\n");
        // A stand-in translation that shares no word with the English sentences and holds a word ("winusb") the keyword classifier files as a driver
        // binding: only the whole-sentence rules can answer correctly for it.
        const auto quoted = [](const std::string& s) {
            std::string out;
            for (const char c : s) {
                if (c == '"' || c == '\\') { out += '\\'; }
                out += c;
            }
            return out;
        };
        const std::string catalogue = std::string("{\"code\":\"xx\",\"name\":\"Xx\",\"englishName\":\"Xx\",\"machine\":true,\"strings\":{\"") + quoted(e4000Error) +
                                      "\":\"ZZ eins E4000 winusb\",\"" + quoted(strangerError) + "\":\"ZZ zwei winusb\"}}";
        std::string why;
        CHECK(cascade::i18n::addCatalogue(catalogue, &why));
        CHECK(cascade::i18n::setLanguage("xx") == "xx");
        auto chip = std::make_shared<faketuners::E4000Chip>();
        const std::string translatedE4000 = openError(faketuners::e4000Dongle(chip), /*otherRoute=*/true);
        const std::string translatedStranger = openError(faketuners::strangerDongle());
        CHECK(translatedE4000 == "ZZ eins E4000 winusb");
        CHECK(translatedStranger == "ZZ zwei winusb");
        for (const std::string& err : {translatedE4000, translatedStranger}) {
            CHECK(cascade::gui::nativeOpenShouldFallBack(err));
            CHECK(std::string(cascade::core::health::radioReportClassWord("rtlsdr", err)) == "other");
        }
        {
            rrrig::Rig t;
            rr::FailureInput in;
            in.driverKind = "rtlsdr";
            in.args = "serial=00000001";
            in.reason = translatedE4000;
            in.trigger = rr::Trigger::UserPick;
            rr::global().fileFailure(in, {});
            const std::vector<rrrig::json> fails = rrrig::ofKind(t.flush(), "radio_fail");
            CHECK(fails.size() == 1 && fails[0]["body"].value("tuner", std::string()) == "E4000");
        }
        CHECK(cascade::i18n::setLanguage("en") == "en");
    }

    return testSummary("test_rtlsdr_tuner_id");
}
