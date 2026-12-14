// one_radio_rows.hpp - ONE RADIO, ONE ROW between the native drivers and SoapySDR (rsp_rows.hpp holds the same rule for the SDRplay API and its native twin).
//
// A SoapySDR install (radioconda, PothosSDR) carries modules for the very radios FoxSDR drives itself, and both searches run, so an RTL-SDR, an Airspy, a HackRF
// or an RSP was offered twice: its native row, and further down a SoapySDR row under another name. The native row is the one kept - it is the driver FoxSDR is
// tested with, and it is first in the list. The SoapySDR row is left out only while there is a native row for the same radio that has not failed:
//
//   - the SERIAL NUMBERS say whether two rows are one radio, spelled as each side spells them (soapySerialKey);
//   - a row with no serial on either side is paired by count: one native row stands in for at most one SoapySDR row;
//   - two different serials are two radios, and both rows stay;
//   - a SoapySDR row the person is USING (open, or the saved radio) stays: the list never loses the radio that is playing;
//   - a native row that FAILED TO OPEN this session no longer hides its twin: the SoapySDR module may drive what we cannot (an RTL-SDR with a tuner we have no
//     driver for), and one row of a radio that does not open is no way to it.
//
// PURE, so tests/test_engine_api_radio_list.cpp drives it with no radio and no SoapySDR.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_SOURCE_ONE_RADIO_ROWS_HPP
#define CASCADE_SOURCE_ONE_RADIO_ROWS_HPP

#include <cstddef>
#include <string>
#include <vector>

#include "source/device_source.hpp"
#include "source/soapy_source.hpp"

namespace cascade::source {

// The value of `key` in "a=1, b=2" (SoapySDR's KwargsToString writes ", "; the native args write ","). Empty when absent.
inline std::string argsValue(const std::string& args, const std::string& key) {
    std::size_t pos = 0;
    while (pos < args.size()) {
        std::size_t end = args.find(',', pos);
        if (end == std::string::npos) { end = args.size(); }
        const std::size_t eq = args.find('=', pos);
        if (eq != std::string::npos && eq < end) {
            std::size_t a = pos, b = eq;
            while (a < b && args[a] == ' ') { ++a; }
            while (b > a && args[b - 1] == ' ') { --b; }
            if (args.compare(a, b - a, key) == 0 && key.size() == b - a) {
                std::size_t v = eq + 1, w = end;
                while (v < w && args[v] == ' ') { ++v; }
                while (w > v && args[w - 1] == ' ') { --w; }
                return args.substr(v, w - v);
            }
        }
        pos = end + 1;
    }
    return std::string();
}

// A serial as it compares across the two sides: lower case; an Airspy's USB string says "AIRSPY SN:26A464DC28793593" where SoapyAirspy prints the number in hex
// (so what follows "sn:" counts), and leading zeros are not part of a number (SoapyAirspy and SoapyAirspyHF drop them).
inline std::string soapySerialKey(const std::string& serial) {
    std::string s;
    for (const char c : serial) { s.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c); }
    const std::size_t sn = s.rfind("sn:");
    if (sn != std::string::npos) { s.erase(0, sn + 3); }
    std::size_t at = 0;
    while (at + 1 < s.size() && (s[at] == '0' || s[at] == ' ')) { ++at; }
    return s.substr(at);
}

// The native driver that drives what this SoapySDR module drives, "" for a module with no native twin (UHD, a network "remote", a Pluto - whose native row is a
// typed address and not a found radio).
inline std::string nativeTwinDriver(const std::string& soapyDriver) {
    if (soapyDriver == "rtlsdr" || soapyDriver == "hackrf" || soapyDriver == "airspy" || soapyDriver == "airspyhf" || soapyDriver == "hydrasdr" ||
        soapyDriver == "sdrplay") {
        return soapyDriver;
    }
    if (soapyDriver == "miri" || soapyDriver == "mirisdr") { return "mirisdr"; }
    if (soapyDriver == "sddc" || soapyDriver == "SDDC") { return "rx888"; }
    return std::string();
}

// Two SoapySDR args strings naming one radio: the same text, or the same driver and the same serial. The label in the args changes with the USB address (UHD).
inline bool sameSoapyRadio(const std::string& a, const std::string& b) {
    if (a == b) { return true; }
    const std::string driver = argsValue(a, "driver");
    const std::string serial = argsValue(a, "serial");
    return !driver.empty() && !serial.empty() && driver == argsValue(b, "driver") && serial == argsValue(b, "serial");
}

// For each SoapySDR row, the index in `native` of the row that is the same radio, or -1. One native row answers for at most one SoapySDR row. Serial matches are
// taken first, so a row without a serial cannot take the partner a numbered one belongs to.
inline std::vector<int> nativeTwinsOfSoapyRows(const std::vector<NativeDeviceInfo>& native, const std::vector<SoapyDeviceInfo>& soapy) {
    std::vector<int> twin(soapy.size(), -1);
    std::vector<bool> used(native.size(), false);
    for (int pass = 0; pass < 2; ++pass) {
        for (std::size_t s = 0; s < soapy.size(); ++s) {
            if (twin[s] >= 0) { continue; }
            const std::string family = nativeTwinDriver(argsValue(soapy[s].args, "driver"));
            if (family.empty()) { continue; }
            const std::string want = soapySerialKey(argsValue(soapy[s].args, "serial"));
            for (std::size_t n = 0; n < native.size(); ++n) {
                if (used[n] || native[n].driver != family) { continue; }
                const std::string have = soapySerialKey(argsValue(native[n].args, "serial"));
                const bool match = pass == 0 ? (!want.empty() && want == have) : (want.empty() || have.empty());
                if (!match) { continue; }
                twin[s] = static_cast<int>(n);
                used[n] = true;
                break;
            }
        }
    }
    return twin;
}

}  // namespace cascade::source

#endif  // CASCADE_SOURCE_ONE_RADIO_ROWS_HPP
