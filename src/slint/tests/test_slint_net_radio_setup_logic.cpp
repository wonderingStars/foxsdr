// test_slint_net_radio_setup_logic.cpp - THE SETUP SCREEN OF A RADIO FOUND ON THE LOCAL NETWORK, pure rules (lane F2 of 0.99.118; ../net_radio_setup_logic.cpp):
// what the screen says from the radio's own reply, what it lets the person choose, and the id Open sends. No window, no engine.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>
#include <vector>

#include "net_radio_setup_logic.hpp"
#include "test_check.hpp"

using namespace foxsdr::slintnetradio;
using foxsdr::slintlanek::kChoice;

namespace {

// the engine's fact "net.radios" for two radios: a Hermes Lite 2 and a radio of another board, in use
const char* kFact =
    "[{\"name\":\"Hermes Lite 2 (at 192.168.1.20)\",\"ip\":\"192.168.1.20\",\"port\":1024,\"mac\":\"00:1c:c0:a2:13:77\",\"board\":6,\"family\":\"Hermes Lite 2\",\"fw\":\"73.2\",\"hl2\":true,\"inUse\":false},"
    "{\"name\":\"Hermes (at 192.168.1.31)\",\"ip\":\"192.168.1.31\",\"port\":1024,\"mac\":\"00:1c:c0:00:00:09\",\"board\":1,\"family\":\"Hermes\",\"fw\":\"32\",\"hl2\":false,\"inUse\":true}]";
const char* kRowHl2 = "hpsdr1:hpsdr1=192.168.1.20,mac=00:1c:c0:a2:13:77,profile=hl2";
const char* kRowHermes = "hpsdr1:hpsdr1=192.168.1.31,mac=00:1c:c0:00:00:09";

std::string allText(const std::vector<Row>& rows) {
    std::string out;
    for (const auto& r : rows) { out += r.label + " = " + r.value + " | " + r.note + "\n"; }
    return out;
}
bool says(const std::vector<Row>& rows, const std::string& part) { return allText(rows).find(part) != std::string::npos; }
const Row* rowById(const std::vector<Row>& rows, const std::string& id) {
    for (const auto& r : rows) { if (r.id == id) { return &r; } }
    return nullptr;
}

void testRecognise() {
    std::printf("N-S1: a network row id is recognised, and no other\n");
    CHECK(isNetworkRowId(kRowHl2) && isNetworkRowId(kRowHermes));
    CHECK(!isNetworkRowId("rtlsdr:") && !isNetworkRowId("row:iqfile") && !isNetworkRowId("open-hpsdr1:192.168.1.20") && !isNetworkRowId(""));
    std::string ip, mac;
    int port = 0;
    CHECK(rowIdParts("hpsdr1:hpsdr1=10.0.0.5:1025,mac=aa:bb:cc:dd:ee:ff", ip, port, mac) && ip == "10.0.0.5" && port == 1025 && mac == "aa:bb:cc:dd:ee:ff");
    CHECK(rowIdParts(kRowHl2, ip, port, mac) && ip == "192.168.1.20" && port == 1024 && mac == "00:1c:c0:a2:13:77");
    CHECK(!rowIdParts("rtlsdr:", ip, port, mac));
}

void testParseAndFind() {
    std::printf("N-S2: the fact is read; the radio of a row id is found by its hardware address, then its address\n");
    const std::vector<RadioInfo> radios = parseRadios(kFact);
    CHECK(radios.size() == 2);
    CHECK(radios[0].family == "Hermes Lite 2" && radios[0].board == 6 && radios[0].fw == "73.2" && radios[0].hl2 && !radios[0].inUse);
    CHECK(radios[1].family == "Hermes" && radios[1].board == 1 && radios[1].inUse && !radios[1].hl2);
    CHECK(findRadio(radios, kRowHl2) == &radios[0]);
    CHECK(findRadio(radios, kRowHermes) == &radios[1]);
    CHECK(findRadio(radios, "hpsdr1:hpsdr1=192.168.1.31") == &radios[1]);          // no hardware address: by address
    CHECK(findRadio(radios, "hpsdr1:hpsdr1=192.168.1.99,mac=00:00:00:00:00:01") == nullptr);   // it left
    CHECK(parseRadios("").empty() && parseRadios("not json").empty() && parseRadios("{}").empty());
    CHECK(parseRadios("[{\"name\":\"x\"}]").empty());   // no address: not a radio
}

void testRowsSayWhatTheRadioSaid() {
    std::printf("N-S3: the screen shows the name, address, board, firmware version and the in-use words from the reply\n");
    const std::vector<RadioInfo> radios = parseRadios(kFact);
    const State s = openState(kRowHl2, Mode::Source, 0, radios);
    CHECK(s.listed && s.shown);
    const std::vector<Row> rows = buildRows(s);
    CHECK(titleOf(s) == "Set up Hermes Lite 2");
    CHECK(says(rows, "Name = Hermes Lite 2"));
    CHECK(says(rows, "Address = 192.168.1.20 |"));
    CHECK(says(rows, "Board = Hermes Lite 2 (board id 6)"));
    CHECK(says(rows, "Firmware version = 73.2"));
    CHECK(says(rows, "Status = Free: no program is using it right now."));
    CHECK(says(rows, "Receive only: FoxSDR does not transmit with this radio."));
    CHECK(says(rows, "Not tried by us on a real Hermes Lite 2: please send a report if it does not work."));
    const Row* rate = rowById(rows, "n.rate");
    CHECK(rate != nullptr && rate->kind == kChoice && rate->options.size() == 5 && rate->options[0] == "Automatic" && rate->options[2] == "96 kHz" && rate->pick == 0);
    const Row* prof = rowById(rows, "n.profile");
    CHECK(prof != nullptr && prof->kind == kChoice && prof->options.size() == 3 && prof->options[1] == "Hermes Lite 2");
    // another radio, in use: its own words
    const State s2 = openState(kRowHermes, Mode::Add, 3, radios);
    const std::vector<Row> rows2 = buildRows(s2);
    CHECK(titleOf(s2) == "Set up Hermes");
    CHECK(says(rows2, "Board = Hermes (board id 1)") && says(rows2, "Firmware version = 32"));
    CHECK(says(rows2, "In use: it is already sending to a program."));
    CHECK(s2.mode == Mode::Add && s2.slot == 3);
    // a board nobody named: the family already says its id, once
    const std::vector<RadioInfo> odd = parseRadios("[{\"name\":\"n\",\"ip\":\"10.0.0.9\",\"mac\":\"00:00:00:00:00:0a\",\"board\":10,\"family\":\"openHPSDR radio (board id 10)\",\"fw\":\"5\"}]");
    const std::vector<Row> rows3 = buildRows(openState("hpsdr1:hpsdr1=10.0.0.9,mac=00:00:00:00:00:0a", Mode::Source, 0, odd));
    CHECK(says(rows3, "Board = openHPSDR radio (board id 10) |"));
}

void testOpenIdAndChoices() {
    std::printf("N-S4: the id Open sends carries the rate and the profile chosen; the Hermes Lite 2 profile can be chosen by hand\n");
    const std::vector<RadioInfo> radios = parseRadios(kFact);
    State s = openState(kRowHl2, Mode::Source, 0, radios);
    CHECK(openId(s) == "open-hpsdr1:hpsdr1=192.168.1.20,mac=00:1c:c0:a2:13:77,profile=hl2");   // automatic: a Hermes Lite 2 is talked to as one
    CHECK(applyChoice(s, "n.rate", "2") && openId(s) == "open-hpsdr1:hpsdr1=192.168.1.20,mac=00:1c:c0:a2:13:77,profile=hl2,rate=96000");
    CHECK(applyChoice(s, "n.rate", "4") && openId(s).find(",rate=384000") != std::string::npos);
    CHECK(applyChoice(s, "n.rate", "0") && openId(s).find("rate=") == std::string::npos);
    CHECK(applyChoice(s, "n.profile", "2") && openId(s).find("profile=hl2") == std::string::npos);   // "other openHPSDR radio": the generic profile
    CHECK(!applyChoice(s, "n.rate", "9") && !applyChoice(s, "n.profile", "-1") && !applyChoice(s, "n.nope", "1"));
    // a radio that did not say it is a Hermes Lite 2: automatic is generic, and the person can still choose the profile by hand
    State h = openState(kRowHermes, Mode::Source, 0, radios);
    CHECK(openId(h) == "open-hpsdr1:hpsdr1=192.168.1.31,mac=00:1c:c0:00:00:09");
    CHECK(!says(buildRows(h), "did not say it is a Hermes Lite 2"));
    CHECK(applyChoice(h, "n.profile", "1") && openId(h) == "open-hpsdr1:hpsdr1=192.168.1.31,mac=00:1c:c0:00:00:09,profile=hl2");
    CHECK(says(buildRows(h), "This radio did not say it is a Hermes Lite 2."));   // said plainly, beside the choice
    // a port other than 1024 is kept
    const State p = openState("hpsdr1:hpsdr1=10.0.0.5:1025,mac=aa:bb:cc:dd:ee:ff", Mode::Source, 0, {});
    CHECK(openId(p) == "open-hpsdr1:hpsdr1=10.0.0.5:1025,mac=aa:bb:cc:dd:ee:ff");
    // a row id that already carries a rate starts the choice there
    const State r = openState("hpsdr1:hpsdr1=192.168.1.20,mac=00:1c:c0:a2:13:77,profile=hl2,rate=192000", Mode::Source, 0, radios);
    CHECK(r.rate == 3);
}

void testNotListed() {
    std::printf("N-S5: a radio that did not answer the last search is said so, plainly, and can still be tried\n");
    const State s = openState("hpsdr1:hpsdr1=192.168.1.99,mac=00:00:00:00:00:01,profile=hl2", Mode::Source, 0, parseRadios(kFact));
    CHECK(!s.listed);
    const std::vector<Row> rows = buildRows(s);
    CHECK(says(rows, "did not answer the last search"));
    CHECK(!says(rows, "Firmware version"));
    CHECK(rowById(rows, "n.rate") != nullptr);   // Open is still possible: the choices stay
    CHECK(openId(s) == "open-hpsdr1:hpsdr1=192.168.1.99,mac=00:00:00:00:00:01,profile=hl2");
    // the engine's refusal is shown in its own words
    State e = s;
    e.error = "That radio is already open as radio 2.";
    CHECK(says(buildRows(e), "That radio is already open as radio 2."));
    // a choice clears an old refusal
    CHECK(applyChoice(e, "n.rate", "1") && e.error.empty());
}

void testFoundOnTheAddressPage() {
    std::printf("N-S6 (lane HF1): where an address is typed, each found radio has a line and a key that opens ITS setup screen\n");
    const std::vector<RadioInfo> radios = parseRadios(kFact);
    CHECK(addressOf(radios[0]) == "192.168.1.20");
    CHECK(rowIdFor(radios[0]) == kRowHl2);       // the Source list's own id
    CHECK(rowIdFor(radios[1]) == kRowHermes);
    CHECK(foundLine(radios[0]) == "Found on your network: Hermes Lite 2 at 192.168.1.20");
    CHECK(foundKeyLabel(radios[0]) == "Use the radio at 192.168.1.20");
    RadioInfo other = radios[1];
    other.port = 1025;
    CHECK(addressOf(other) == "192.168.1.31:1025");
    CHECK(rowIdFor(other) == "hpsdr1:hpsdr1=192.168.1.31:1025,mac=00:1c:c0:00:00:09");
    CHECK(isNetworkRowId(rowIdFor(other)) && findRadio(radios, rowIdFor(radios[1])) == &radios[1]);
}

void testWhatIsAddedUnderTheKey() {
    std::printf("N-S7 (lane HF1): a typed address that nothing answered: the found radio is named, and a public address is said to be one\n");
    const std::vector<RadioInfo> radios = parseRadios(kFact);
    const std::string offNet = "That address is not on this computer's own network. Home network addresses usually begin 192.168: check the address.";
    const std::string both = "A radio was found on your network: Hermes Lite 2 (192.168.1.20), Hermes (192.168.1.31). Press its key above to use it.";
    CHECK(noAnswerAddition("192.168.1.99", radios, false) == both);
    CHECK(noAnswerAddition("203.0.113.7", radios, true) == offNet + " " + both);
    CHECK(noAnswerAddition("203.0.113.7", {}, true) == offNet);          // nothing found: only what is wrong with the address
    CHECK(noAnswerAddition("192.168.1.99", {}, false).empty());          // nothing found, an ordinary address: nothing added
    // the typed address IS a found radio's: "it was found" would contradict the sentence above it, so only the others are named
    CHECK(noAnswerAddition("192.168.1.20", radios, false) == "A radio was found on your network: Hermes (192.168.1.31). Press its key above to use it.");
    CHECK(noAnswerAddition("192.168.1.20", parseRadios("[{\"ip\":\"192.168.1.20\",\"family\":\"Hermes Lite 2\"}]"), false).empty());
}

}  // namespace

int main() {
    testRecognise();
    testParseAndFind();
    testRowsSayWhatTheRadioSaid();
    testOpenIdAndChoices();
    testNotListed();
    testFoundOnTheAddressPage();
    testWhatIsAddedUnderTheKey();
    return testSummary("test_slint_net_radio_setup_logic");
}
