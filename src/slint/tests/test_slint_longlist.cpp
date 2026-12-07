// The window's scripted input can pick a row far down a long dropdown (0.99.119). THE FAULT: the Rate list of a USRP B200 has 256 rows in a popup that shows twelve;
// the reader the driver finds controls with lists only what is not clipped away, so `choose "Rate" "4.000 MS/s"` (about row 250) answered `no control labelled
// "4.000 MS/s"` and a sample-rate change on the real radio went untested. A second trap sits beside it: the closed key shows the chosen rate as a plain Text, so
// choosing the rate already shown "picked" that text, said ok and asked the radio for nothing.
//
// The real driver (input_script.cpp), the real target (input_target.hpp) and the product's own Source body, headless: no radio and no engine call.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "longlist_specimen.h"

#include "input_target.hpp"

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
using std::chrono::milliseconds;

namespace {

#define CHECKV(cond, ...)                         \
    do {                                          \
        const bool ok_ = static_cast<bool>(cond); \
        CHECK(ok_);                               \
        if (!ok_) { std::printf("      "); std::printf(__VA_ARGS__); std::printf("\n"); } \
    } while (0)

// A B200's rates: the 32 MHz clock over the dividers its driver offers (1 to 128, then every second one to 256, then every fourth to 512), slowest first.
std::vector<std::string> b200Rates() {
    std::vector<int> dividers;
    for (int d = 1; d <= 128; ++d) { dividers.push_back(d); }
    for (int d = 130; d <= 256; d += 2) { dividers.push_back(d); }
    for (int d = 260; d <= 512; d += 4) { dividers.push_back(d); }
    std::vector<std::string> out;
    for (auto it = dividers.rbegin(); it != dividers.rend(); ++it) {
        char text[32];
        std::snprintf(text, sizeof(text), "%.3f MS/s", 32.0 / *it);
        out.push_back(text);
    }
    return out;
}

int rowOf(const std::vector<std::string>& rates, const std::string& label) {
    for (std::size_t i = 0; i < rates.size(); ++i) {
        if (rates[i] == label) { return static_cast<int>(i); }
    }
    return -1;
}

struct Run {
    int picks = 0;
    int lastRate = -1;
    bool allRun = false;
    std::string log;
};

// One script against a fresh window: a tick, a frame, a little time, until every step has run (or 1500 ticks, far past what the longest list takes).
Run run(const std::vector<std::string>& rates, const std::string& script) {
    auto ui = LonglistSpecimen::create();
    std::vector<SelectItem> items;
    for (const std::string& r : rates) {
        SelectItem i{};
        i.label = slint::SharedString(r);
        i.id = slint::SharedString(r);
        i.enabled = true;
        items.push_back(i);
    }
    SourceModel m{};
    m.variant = 0;
    m.rate_text = slint::SharedString("2.000 MS/s");   // what the closed key shows; this host never changes it
    m.rates = std::make_shared<slint::VectorModel<SelectItem>>(items);
    ui->set_model(m);
    render(ui, 280, 720);

    foxsdr::slintdrive::Script parsed = foxsdr::slintdrive::parseInputScript(script);
    CHECKV(parsed.errors.empty(), "the script does not parse: %s", parsed.errors.empty() ? "" : parsed.errors.front().c_str());
    const std::size_t steps = parsed.steps.size();
    foxsdr::slintdrive::SlintDriveTarget<LonglistSpecimen> target(ui, {}, {});
    foxsdr::slintdrive::Driver driver(std::move(parsed), target);
    Run out;
    for (long tick = 1; tick <= 1500 && static_cast<std::size_t>(driver.report().ran) < steps; ++tick) {
        driver.tick(tick, [&](const std::string& line) { out.log += line + "\n"; });
        render(ui, 280, 720);
        settle(milliseconds(5));
    }
    out.picks = ui->get_picks();
    out.lastRate = ui->get_last_rate();
    out.allRun = driver.allRun();
    return out;
}

}  // namespace

int main() {
    installHeadlessPlatform();
    const std::vector<std::string> rates = b200Rates();
    CHECK(rates.size() == 256);
    CHECK(rowOf(rates, "2.000 MS/s") == 240);
    CHECK(rowOf(rates, "4.000 MS/s") == 248);
    CHECK(rowOf(rates, "8.000 MS/s") == 252);

    // A. each of the three rates of the radio test is asked for, by its own row
    for (const char* label : {"4.000 MS/s", "8.000 MS/s", "2.000 MS/s"}) {
        const Run r = run(rates, std::string("2 choose \"Rate\" \"") + label + "\"\n");
        CHECKV(r.allRun, "%s", r.log.c_str());
        CHECKV(r.picks == 1 && r.lastRate == rowOf(rates, label), "%s: picks %d, row %d, wanted %d\n%s", label, r.picks, r.lastRate, rowOf(rates, label), r.log.c_str());
    }

    // B. a row near the top is picked as before, and two chooses in one script both land (the second list opens at its top again)
    {
        const Run r = run(rates, "2 choose \"Rate\" \"0.064 MS/s\"\n+2 choose \"Rate\" \"8.000 MS/s\"\n");
        CHECKV(r.allRun, "%s", r.log.c_str());
        CHECKV(r.picks == 2 && r.lastRate == rowOf(rates, "8.000 MS/s"), "picks %d, row %d\n%s", r.picks, r.lastRate, r.log.c_str());
    }

    // C. a rate the radio does not offer fails, after the whole list has been looked through, and asks for nothing
    {
        const Run r = run(rates, "2 choose \"Rate\" \"3.000 MS/s\"\n");
        CHECK(!r.allRun);
        CHECKV(r.log.find("after opening \"Rate\": no control labelled \"3.000 MS/s\"") != std::string::npos, "%s", r.log.c_str());
        CHECK(r.picks == 0);
    }

    // D. the rate the closed key shows is not a row: with no such row in the list, the key's own text must not count as a pick
    {
        std::vector<std::string> without = rates;
        without.erase(without.begin() + rowOf(rates, "2.000 MS/s"));
        const Run r = run(without, "2 choose \"Rate\" \"2.000 MS/s\"\n");
        CHECKV(!r.allRun, "the key's own text was taken for a row\n%s", r.log.c_str());
        CHECK(r.picks == 0);
    }

    return testSummary("test_slint_longlist");
}
