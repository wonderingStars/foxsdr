// test_engine_api_radio_list.cpp - THE SOURCE LIST (lane RF2, 0.99.120; the 3 December list's row 14.8: "radio shown twice", "source re-scan").
//
// ONE RADIO, ONE ROW. A SoapySDR install carries modules for radios FoxSDR drives itself, so one dongle was offered twice (source/one_radio_rows.hpp):
//   A  a native radio and its SoapySDR twin are one row, the native one; a radio only SoapySDR has, and a second dongle with another serial, keep theirs;
//   B  a native row that fails to open gives its SoapySDR twin back (the module may drive what we cannot);
//   C  a SoapySDR radio that is OPEN keeps its row beside the native one;
//   D  a radio that has been unplugged is not offered again as its SoapySDR twin when no new SoapySDR search could run.
// THE LIST IS SEARCHED AGAIN.
//   E  a radio plugged in after start appears, and one pulled out goes, with no restart and no key (the device-change notice).
//
// No real radio and no SoapySDR module: the two searches are the test's own lists, the radios are engine_api_fake_radio.hpp's.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <string>
#include <vector>

#include "engine_api_fake_radio.hpp"
#include "wire1_rig.hpp"

namespace {

std::vector<cascade::source::NativeDeviceInfo> g_native;
std::vector<cascade::source::SoapyDeviceInfo> g_soapy;
std::vector<cascade::source::NativeDeviceInfo> scriptedNative() { return g_native; }
std::vector<cascade::source::SoapyDeviceInfo> scriptedSoapy() { return g_soapy; }

const std::string kHotplugPath = R"(\\?\USB#VID_0BDA&PID_2838#X1#{a5dcbf10-6530-11d2-901f-00c04fb951ed})";

struct Row {
    std::string name;
    std::string id;
};
std::vector<Row> rows(Rig& r) {
    std::vector<Row> out;
    const std::int32_t n = api()->read_list(r.s->raw(), FOXAPI_LIST_DEVICES, 0, nullptr);
    for (std::int32_t i = 3; i < n; ++i) {   // 0..2 are the generator, the I/Q file and the sound card
        FoxListItem it{};
        it.structSize = sizeof(it);
        if (api()->read_list(r.s->raw(), FOXAPI_LIST_DEVICES, static_cast<std::uint32_t>(i), &it) <= i) { break; }
        out.push_back({it.name, it.detail});
    }
    return out;
}
int count(Rig& r, const std::string& name) {
    int c = 0;
    for (const Row& row : rows(r)) { c += row.name == name ? 1 : 0; }
    return c;
}
std::string idOf(Rig& r, const std::string& name) {
    for (const Row& row : rows(r)) {
        if (row.name == name) { return row.id; }
    }
    return std::string();
}
std::string names(Rig& r) {
    std::string out;
    for (const Row& row : rows(r)) { out += "[" + row.name + "]"; }
    return out;
}
void look(Rig& r) {
    (void)r.send(testing::cmd(FOXAPI_OP_SCAN_DEVICES));
    r.pump(10);
    r.until([] { return false; }, 150);   // the SoapySDR search lands from its worker
    r.pump(3);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_radio_list\n");
    engine_api_test::hermetic("radiolist");
    Access::installHooks();
    Access::setNativeScan(&scriptedNative);
    Access::setSoapyScan(&scriptedSoapy);
    Access::setMakeDevice(&engine_api_test::makeFakeRadio);

    std::printf("A: one radio, one row\n");
    {
        g_native = {{"rtlsdr", "RTL one", "serial=00000001"}, {"airspy", "Airspy one", "serial=AIRSPY SN:0A64DC28793593"}};
        g_soapy = {{"RTL one by SoapySDR", "driver=rtlsdr, label=Generic RTL2832U :: 00000001, serial=00000001"},
                   {"Airspy one by SoapySDR", "driver=airspy, serial=a64dc28793593"},
                   {"A second RTL", "driver=rtlsdr, serial=00000777"},
                   {"A USRP", "driver=uhd, serial=31B"}};
        Rig r;
        look(r);
        std::printf("  rows: %s\n", names(r).c_str());
        CHECK_EQ(count(r, "RTL one"), 1);
        CHECK_EQ(count(r, "RTL one by SoapySDR"), 0);
        CHECK_EQ(count(r, "Airspy one"), 1);
        CHECK_EQ(count(r, "Airspy one by SoapySDR"), 0);
        CHECK_EQ(count(r, "A second RTL"), 1);
        CHECK_EQ(count(r, "A USRP"), 1);
        CHECK_EQ(rows(r).size(), static_cast<std::size_t>(4));
    }

    std::printf("B: a native row that fails gives the SoapySDR row back\n");
    {
        g_native = {{"rtlsdr", "RTL that fails", "serial=MISSING1"}};
        g_soapy = {{"The same RTL by SoapySDR", "driver=rtlsdr, serial=MISSING1"}};
        Rig r;
        look(r);
        CHECK_EQ(count(r, "The same RTL by SoapySDR"), 0);
        FoxCommand pick = testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, idOf(r, "RTL that fails").c_str());
        (void)r.send(pick);
        CHECK(r.until([&] { return r.fact("status.sourceError").find("did not open") != std::string::npos; }, 8000));
        r.pump(5);
        std::printf("  rows: %s\n", names(r).c_str());
        CHECK_EQ(count(r, "The same RTL by SoapySDR"), 1);
        CHECK_EQ(count(r, "RTL that fails"), 1);
    }

    std::printf("C: an open SoapySDR radio keeps its row\n");
    {
        g_native = {};
        g_soapy = {{"RTL by SoapySDR", "driver=rtlsdr, serial=00000001"}};
        Rig r;
        look(r);
        (void)r.send(testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, idOf(r, "RTL by SoapySDR").c_str()));
        CHECK(r.until([&] { return r.fact("radio.1.device").find("driver=rtlsdr") != std::string::npos || Access::kind(r.eng, 0) == "soapy"; }, 8000));
        g_native = {{"rtlsdr", "RTL natively", "serial=00000001"}};
        look(r);
        std::printf("  rows: %s\n", names(r).c_str());
        CHECK_EQ(count(r, "RTL natively"), 1);
        CHECK_EQ(count(r, "RTL by SoapySDR"), 1);
    }

    std::printf("D: an unplugged radio does not come back as its twin\n");
    {
        g_native = {{"rtlsdr", "RTL held", "serial=00000001"}, {"rtlsdr", "RTL pulled", "serial=00000002"}};
        g_soapy = {{"held by SoapySDR", "driver=rtlsdr, serial=00000001"}, {"pulled by SoapySDR", "driver=rtlsdr, serial=00000002"}};
        Rig r;
        look(r);
        CHECK_EQ(rows(r).size(), static_cast<std::size_t>(2));
        (void)r.send(testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, idOf(r, "RTL held").c_str()));
        CHECK(r.until([&] { return Access::kind(r.eng, 0) == "rtlsdr"; }, 8000));
        // one dongle open: the SoapySDR search leaves the rtlsdr module out and keeps the rows it had
        g_native = {{"rtlsdr", "RTL held", "serial=00000001"}};
        g_soapy = {};
        look(r);
        std::printf("  rows: %s\n", names(r).c_str());
        CHECK_EQ(count(r, "pulled by SoapySDR"), 0);
        CHECK_EQ(count(r, "held by SoapySDR"), 0);
        CHECK_EQ(count(r, "RTL pulled"), 0);
        CHECK_EQ(count(r, "RTL held"), 1);
    }

    std::printf("E: plugged in and pulled out, with no key and no restart\n");
    {
        g_native = {};
        g_soapy = {};
        Rig r;
        look(r);
        Access::hotplugStart(r.eng, 200);
        CHECK_EQ(rows(r).size(), static_cast<std::size_t>(0));
        g_native = {{"rtlsdr", "Plugged in late", "serial=00000009"}};
        CHECK(Access::hotplugInject(r.eng, true, kHotplugPath));
        CHECK(r.until([&] { return count(r, "Plugged in late") == 1; }, 8000));
        g_native = {};
        CHECK(Access::hotplugInject(r.eng, false, kHotplugPath));
        CHECK(r.until([&] { return rows(r).empty(); }, 8000));
    }

    return check::finish("test_engine_api_radio_list");
}
