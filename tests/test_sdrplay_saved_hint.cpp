// test_sdrplay_saved_hint.cpp - "NO SDRPLAY DEVICE MATCHES THE SAVED ONE" SAYS WHICH RADIO IT WAS AND WHICH ARE THERE (0.99.121, lane SQ1, to-fix row 45).
//
// THE FIELD: 38 radio-journal rows, five installs ("SDRplay open failed - no SDRplay device matches"). The service listed at least one RSP but none with the saved
// serial number; the sentence quoted the saved arguments back and said nothing of what was there. This holds the sentence (pure, tests the wording and the cases
// where it says nothing), and the two facts it depends on in the driver, against the stand-in service: (1) the driver's own reason is UNCHANGED (it is what the
// reports carry; nothing new is sent), and (2) a radio the service lists with its `valid` flag at 0 ("not ready", SDRplay API Specification 3.15, section 2.1.4,
// DeviceT::valid) is not the saved one either, and the driver writes one log line saying how many radios were listed and how many were ready, so a report
// tells "listed but not ready" from "not listed" next time (no new field: the report carries the log a person already sends).
//
// NO SDRplay API, service or radio is touched.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "sdrplay_fake_api.hpp"
#include "source/sdrplay_saved_hint.hpp"
#include "source/sdrplay_source.hpp"
#include "test_check.hpp"

namespace src = cascade::source;
namespace abi = cascade::source::sdrplay_abi;
using fakesdrplay::FakeSdrPlayApi;
using src::SdrPlaySource;

namespace {

bool ringHas(const std::string& needle) {
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (l.find(needle) != std::string::npos) { return true; }
    }
    return false;
}

void pureSentence() {
    CHECK(src::sdrPlaySerialOf("serial=1717000001") == "1717000001");
    CHECK(src::sdrPlaySerialOf("serial=1717000001,tuner=2") == "1717000001");
    CHECK(src::sdrPlaySerialOf("index=0").empty());
    CHECK(src::sdrPlaySerialTail("1717000001") == "0001");
    CHECK(src::sdrPlaySerialTail("12") == "12");

    // The saved radio is not listed; two others are.
    const std::vector<src::SdrPlayListedRadio> two = {{"SDRplay RSP1A", "serial=1717000002"}, {"SDRplay RSPduo", "serial=1717000003"}};
    const std::string s = src::sdrPlaySavedRadioAdvice("serial=1717000001", two);
    std::printf("  sentence: %s\n", s.c_str());
    CHECK(s.find("0001") != std::string::npos);                 // the saved radio, by the end of its serial
    CHECK(s.find("SDRplay RSP1A") != std::string::npos);        // what is there
    CHECK(s.find("0002") != std::string::npos);
    CHECK(s.find("SDRplay RSPduo") != std::string::npos);
    CHECK(s.find("0003") != std::string::npos);
    CHECK(s.find("Source section") != std::string::npos);       // where to pick
    CHECK(s.find("1717000001") == std::string::npos);           // never the whole serial number

    // Nothing to add: no serial in the saved arguments, or nothing listed ("not connected" already says that).
    CHECK(src::sdrPlaySavedRadioAdvice("index=0", two).empty());
    CHECK(src::sdrPlaySavedRadioAdvice("serial=1717000001", {}).empty());
    CHECK(src::sdrPlaySavedRadioAdvice("", two).empty());
}

}  // namespace

int main() {
    std::printf("test_sdrplay_saved_hint\n");
    pureSentence();

    // The driver, against the stand-in: one RSP listed, ready, with another serial.
    {
        FakeSdrPlayApi fake;
        fake.addDevice("1717000002", abi::kRsp1A);
        auto s = std::make_unique<SdrPlaySource>();
        s->setApiForTest(&fake.table);
        CHECK(!s->open("serial=1717000001"));
        const std::string err = s->lastError();
        std::printf("  reason: %s\n", err.c_str());
        CHECK(err == "no SDRplay device matches 'serial=1717000001'");   // the reason the reports carry is not changed
        // The engine adds the sentence only for this class (engine.cpp, saved-radio restore): the reason must still file as "absent".
        CHECK(cascade::core::health::classifyRadioOpen("sdrplay", err) == cascade::core::health::RadioReason::Absent);
        CHECK(ringHas("SDRplay lists 1 radio(s), 1 ready"));
        s.reset();
        fake.stopService();
    }

    // One listed with valid = 0: counted as listed, not as ready, and still not opened.
    {
        FakeSdrPlayApi fake;
        fake.addDevice("1717000001", abi::kRsp1A);
        fake.markLastDeviceNotReady();
        auto s = std::make_unique<SdrPlaySource>();
        s->setApiForTest(&fake.table);
        CHECK(!s->open("serial=1717000001"));
        std::printf("  reason: %s\n", s->lastError());
        CHECK(ringHas("SDRplay lists 1 radio(s), 0 ready"));
        CHECK(ringHas("not ready"));
        s.reset();
        fake.stopService();
    }

    // Nothing listed: the old sentence, and no listing line claiming radios.
    {
        FakeSdrPlayApi fake;
        auto s = std::make_unique<SdrPlaySource>();
        s->setApiForTest(&fake.table);
        CHECK(!s->open("serial=1717000001"));
        CHECK(std::string(s->lastError()) == "no SDRplay device is connected");
        s.reset();
        fake.stopService();
    }

    return testSummary("test_sdrplay_saved_hint");
}
