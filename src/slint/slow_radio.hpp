// slow_radio.hpp - the slow-radio banner's host half (CF3): what the engine says is slow (fact radio.N.slow and radio.N.slowName), the command that answers it,
// and which radios are to be opened again once a service restart the banner asked for is over. No window and no Slint: the window's publisher and the end-to-end
// test read through the same code.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "core/app_commands.hpp"

namespace foxsdr::slintslow {

struct Row {
    int radio = 0;               // 1-based
    std::uint64_t serial = 0;    // names the banner an answer is for
    bool sdrplay = false;        // the restart key is drawn only for these
    bool open = false;           // it is the open that is slow, not a setting
    std::string name;
    bool operator==(const Row&) const = default;
};

// `fact` is the table's: false (or an empty string) when the fact is absent.
inline std::vector<Row> readRows(const std::function<bool(const std::string&, std::string&)>& fact, int radios = 8) {
    std::vector<Row> rows;
    for (int n = 1; n <= radios; ++n) {
        const std::string pre = "fact.radio." + std::to_string(n) + ".";
        std::string v;
        if (!fact(pre + "slow", v) || v.empty()) { continue; }
        // "<serial>;<sdrplay 0|1>;<open 0|1>"
        const std::size_t a = v.find(';');
        const std::size_t b = a == std::string::npos ? std::string::npos : v.find(';', a + 1);
        if (b == std::string::npos) { continue; }
        Row r;
        r.radio = n;
        r.serial = std::strtoull(v.c_str(), nullptr, 10);
        r.sdrplay = v.compare(a + 1, b - a - 1, "1") == 0;
        r.open = v.compare(b + 1, std::string::npos, "1") == 0;
        std::string name;
        if (fact(pre + "slowName", name)) { r.name = name; }
        if (r.serial != 0) { rows.push_back(r); }
    }
    return rows;
}

// TEST ONLY (a bounded run's FOXSDR_SLINT_TEST_SLOW=<n>, signal_publish.cpp): the facts of n made-up slow radios, in the table's own form, so the rows are read
// by readRows as real ones are. Radio 1 is an SDRplay radio (it has the restart key), the others are not. An answer to one finds no banner in the engine and does nothing.
inline bool madeUpFact(int n, const std::string& key, std::string& out) {
    for (int r = 1; r <= n; ++r) {
        const std::string pre = "fact.radio." + std::to_string(r) + ".";
        if (key == pre + "slow") { out = std::to_string(r) + (r == 1 ? ";1;0" : ";0;0"); return true; }
        if (key == pre + "slowName") { out = r == 1 ? std::string("SDRplay RSPduo") : "Radio " + std::to_string(r); return true; }
    }
    return false;
}

// choice: FOXAPP_RADIO_SLOW_*.
inline cascade::core::cmd::QueuedCommand answer(int radio, int choice, std::uint64_t serial) {
    cascade::core::cmd::QueuedCommand q;
    q.c = cascade::core::cmd::makeInt(FOXAPP_OP_RADIO_SLOW, choice, static_cast<std::int64_t>(serial));
    q.c.num[0] = static_cast<double>(radio);
    return q;
}

// THE RESTART THE BANNER ASKED FOR. The restart itself is the window's existing one (source::SdrPlayServiceRestart); when it is over, the radios that asked are
// opened again if the service came back and this process can still use it - and forgotten otherwise.
class RestartFollowUp {
public:
    void asked(int radio) { radios_.insert(radio); }
    bool waiting(int radio) const { return radios_.count(radio) != 0; }
    std::vector<cascade::core::cmd::QueuedCommand> over(bool usableAgain) {
        std::vector<cascade::core::cmd::QueuedCommand> out;
        if (usableAgain) {
            for (const int r : radios_) { out.push_back(answer(r, FOXAPP_RADIO_SLOW_SERVICE_RESTARTED, 0)); }
        }
        radios_.clear();
        return out;
    }

private:
    std::set<int> radios_;
};

}  // namespace foxsdr::slintslow
