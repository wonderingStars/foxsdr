// The SIMPLE VIEW's WATERFALL on the screen (0.99.122, lane WF1): ui/simple_waterfall.slint fed by the real publisher (simple_waterfall_publish.hpp) and driven the way a person drives it -
// a click on the picture, a drag, the wheel, the arrow keys, the two band keys, the screen reader's own increase and decrease - with a stand-in radio that does what it is told.
//
// No pointer is taken and no window is shown: the harness's headless platform draws into a buffer and the input is delivered to the window as events. The pictures are written to
// $FOXSDR_SLINT_SHOTS.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "simple_waterfall_specimen.h"
#include "simple_waterfall_publish.hpp"

#define SLINT_FEATURE_EXPERIMENTAL 1
#include <slint-testing.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
using namespace foxsdr::swf;
using std::chrono::milliseconds;

namespace {

#define CHECKV(cond, ...)                         \
    do {                                          \
        const bool ok_ = static_cast<bool>(cond); \
        CHECK(ok_);                               \
        if (!ok_) {                               \
            std::printf("      ");                \
            std::printf(__VA_ARGS__);             \
            std::printf("\n");                    \
        }                                         \
    } while (0)

constexpr double kRate = 2048000.0;

// The radio behind the page: what the engine would hold, what it would publish, and what is on the air.
struct StandIn {
    FoxReceiverState state{};
    std::map<std::string, std::string> facts;
    std::vector<std::pair<double, float>> air;
    std::vector<std::pair<double, double>> stationList;   // (frequency, strength)
    std::vector<Known> bookmarks;
    std::vector<Act> acts;
    std::string memory;
    double now = 0.0;
    bool shown = true;
    int radio = 1;
    std::uint64_t seq = 0;
    int spectrumReads = 0, factReads = 0;

    StandIn() {
        state.structSize = sizeof(state);
        state.flags = FOXAPI_RX_RUNNING;
        state.centreHz = 94.5e6;
        state.tunedHz = 94.8e6;
        state.sampleRateHz = kRate;
        state.bandwidthHz = 180000.0;
        state.demodMode = kDemodWfm;
        air = {{94.0e6, -28.0f}, {94.8e6, -40.0f}, {95.3e6, -52.0f}};
        stationList = {{94.0e6, 40.0}, {94.8e6, 30.0}};
    }
    void apply(const std::vector<Act>& list) {
        for (const Act& a : list) {
            acts.push_back(a);
            const double offset = state.tunedHz - state.centreHz;
            switch (a.kind) {
                case ActKind::SetMode: state.demodMode = static_cast<std::uint32_t>(a.value); break;
                case ActKind::SetBandwidth: state.bandwidthHz = a.value; break;
                case ActKind::SetCentre: state.centreHz = a.value; state.tunedHz = a.value + offset; break;
                case ActKind::SetOffset: state.tunedHz = state.centreHz + a.value; break;
            }
        }
    }
    Hooks hooks() {
        Hooks h;
        h.shown = [this] { return shown; };
        h.act = [this](const std::vector<Act>& a) { apply(a); };
        h.fact = [this](const std::string& key, std::string& value) {
            ++factReads;
            const auto it = facts.find(key);
            if (it == facts.end()) { return false; }
            value = it->second;
            return true;
        };
        h.spectrum = [this](std::uint64_t since, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) -> std::int32_t {
            ++spectrumReads;
            if ((state.flags & FOXAPI_RX_RUNNING) == 0u) { return FOXAPI_NO_CHANGE; }
            (void)since;
            const std::uint32_t n = std::min<std::uint32_t>(cap, 2048u);
            const double lo = state.centreHz - kRate / 2.0, bin = kRate / n;
            for (std::uint32_t i = 0; i < n; ++i) {
                bins[i] = -90.0f + static_cast<float>((i * 7919u + static_cast<unsigned>(seq) * 104729u) % 9u);
                const double hz = lo + (i + 0.5) * bin;
                for (const auto& s : air) {
                    const double half = s.first < 5.0e6 ? 2000.0 : 80000.0;
                    if (std::fabs(hz - s.first) <= half) { bins[i] = std::max(bins[i], s.second); }
                }
            }
            info.copied = n;
            info.centreHz = state.centreHz;
            info.spanHz = kRate;
            info.seq = ++seq;
            return FOXAPI_OK;
        };
        h.radio = [this] { return radio; };
        h.now = [this] { return now; };
        h.bookmarks = [this] { return bookmarks; };
        h.feedStations = [](const float*, std::size_t, double, double) {};
        h.stations = [this] {
            std::vector<Known> out;
            for (const auto& s : stationList) { out.push_back(Known{s.first, s.second, "", false}); }
            return out;
        };
        h.clearStations = [this] { stationList.clear(); };
        h.loadMemory = [this] { return memory; };
        h.saveMemory = [this](const std::string& text) { memory = text; };
        h.region = regionFor("GB");
        return h;
    }
    std::string sent() const {
        std::string s;
        for (const Act& a : acts) {
            char one[64];
            std::snprintf(one, sizeof(one), "[%d %.0f]", static_cast<int>(a.kind), a.value);
            s += one;
        }
        return s;
    }
};

struct Box {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float w() const { return x1 - x0; }
    float h() const { return y1 - y0; }
    float cx() const { return (x0 + x1) / 2; }
    float cy() const { return (y0 + y1) / 2; }
};

}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = SimpleWaterfallSpecimen::create();
    auto& win = ui->window();
    auto& model = ui->global<SimpleWaterfallModel>();
    StandIn radio;
    Publisher<SimpleWaterfallModel, SwfMark, SwfTick> pub(model, radio.hooks());
    pub.wire();

    const auto show = [&] {
        render(ui, 800, 260);
        settle(milliseconds(20));
        return render(ui, 800, 260);
    };
    const auto pump = [&](double seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 20.0 + 0.5); ++i) {
            radio.now += 0.05;
            pub.tick(radio.state);
        }
    };
    const auto find = [&](const std::string& label) {
        std::vector<slint::testing::ElementHandle> out;
        for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
            if (e.accessible_role() != slint::language::AccessibleRole::Text) { out.push_back(e); }
        }
        return out;
    };
    const auto box = [&](const std::string& label) -> std::optional<Box> {
        const auto v = find(label);
        if (v.size() != 1) { return std::nullopt; }
        const auto p = v[0].absolute_position();
        const auto s = v[0].size();
        return Box{p.x, p.y, p.x + s.width, p.y + s.height};
    };
    const auto value = [&] {
        const auto v = find("Tuning");
        if (v.empty()) { return std::string("(no tuning control)"); }
        const auto s = v[0].accessible_value();
        return s ? std::string(*s) : std::string("(no value)");
    };

    // ------------------------------------------------------------ 1. not shown: nothing is read, drawn or held
    radio.shown = false;
    show();
    pump(1.0);
    CHECKV(radio.spectrumReads == 0 && radio.factReads == 0 && radio.acts.empty(), "reads %d facts %d", radio.spectrumReads, radio.factReads);
    CHECK(!pub.holdsPicture() && pub.framesDrawn() == 0);

    // ------------------------------------------------------------ 2. shown: the picture, the keys, the line, the words
    radio.shown = true;
    pump(0.1);
    show();
    pump(20.0);
    Frame frame = show();
    frame.savePng(shotDir() + "swf-fm.png");
    CHECKV(pub.framesDrawn() > 300 && pub.holdsPicture(), "frames %d", pub.framesDrawn());
    CHECKV(radio.acts.empty(), "looking at the page retuned: %s", radio.sent().c_str());
    const auto fm = box("FM radio");
    const auto am = box("AM radio");
    const auto tuning = box("Tuning");
    CHECKV(fm && am && tuning, "found: fm %d am %d tuning %d", fm ? 1 : 0, am ? 1 : 0, tuning ? 1 : 0);
    if (!(fm && am && tuning)) { return testSummary("test_slint_simple_waterfall"); }
    CHECKV(fm->h() >= 56.f && fm->w() >= 88.f && am->h() >= 56.f, "band keys %.0f x %.0f", fm->w(), fm->h());
    CHECKV(tuning->w() > 500.f && tuning->h() > 180.f, "the picture is %.0f x %.0f", tuning->w(), tuning->h());
    CHECKV(value() == "Tuned to 94.8 megahertz, FM", "%s", value().c_str());
    {   // the stations already found are named on the picture
        std::string names;
        const auto marks = model.get_marks();
        for (std::size_t i = 0; marks && i < marks->row_count(); ++i) {
            const auto m = marks->row_data(i);
            if (m && m->row >= 0) { names += std::string(m->label) + " "; }
        }
        CHECKV(names.find("94.0") != std::string::npos && names.find("94.8") != std::string::npos, "names on the picture: '%s'", names.c_str());
    }

    const auto xOf = [&](double hz) { return tuning->x0 + static_cast<float>(pub.controller().view().window.fracOf(hz)) * tuning->w(); };
    const float midY = tuning->y0 + tuning->h() * 0.6f;
    {   // the white line stands on what is heard, and the strong station shows bright where it is
        const int line = static_cast<int>(xOf(94.8e6));
        int white = 0;
        for (int x = line - 2; x <= line + 2; ++x) {
            if (frame.near(x, static_cast<int>(midY), Rgb{255, 255, 255}, 12)) { ++white; }
        }
        CHECKV(white >= 1, "no white line at x %d", line);
        const Rgb strong = frame.at(static_cast<int>(xOf(94.0e6)) + 12, static_cast<int>(midY));
        const Rgb quiet = frame.at(static_cast<int>(xOf(94.4e6)), static_cast<int>(midY));
        CHECKV(static_cast<int>(strong.r) > static_cast<int>(quiet.r) + 100, "station %s, noise %s", hex(strong).c_str(), hex(quiet).c_str());
    }

    // ------------------------------------------------------------ 3. a click tunes there
    click(win, xOf(95.23e6), midY);
    settle(milliseconds(20));
    CHECKV(std::fabs(radio.state.tunedHz - 95.2e6) < 1.0, "tuned %.0f: %s", radio.state.tunedHz, radio.sent().c_str());
    pump(1.0);
    show();
    CHECKV(value() == "Tuned to 95.2 megahertz, FM", "%s", value().c_str());

    // ------------------------------------------------------------ 4. a drag moves the tuning with the pointer, and is not also a click
    {
        const float from = xOf(95.2e6), to = xOf(94.42e6);
        press(win, from, midY);
        for (int i = 1; i <= 8; ++i) { moveTo(win, from + (xOf(94.6e6) - from) * static_cast<float>(i) / 8.0f, midY); }
        CHECKV(std::fabs(radio.state.tunedHz - 94.6e6) < 1.0, "while dragging: tuned %.0f", radio.state.tunedHz);
        moveTo(win, to, midY);
        release(win, to, midY);
        settle(milliseconds(20));
        CHECKV(std::fabs(radio.state.tunedHz - 94.4e6) < 1.0, "after the drag: tuned %.0f", radio.state.tunedHz);
        pump(1.0);
        show();
    }


    // ------------------------------------------------------------ 5. the wheel: one channel a notch
    {
        const double before = radio.state.tunedHz;
        scroll(win, tuning->cx(), midY, 0.f, 60.f);
        CHECKV(std::fabs(radio.state.tunedHz - (before + 1.0e5)) < 1.0, "wheel up: %.0f from %.0f", radio.state.tunedHz, before);
        scroll(win, tuning->cx(), midY, 0.f, -60.f);
        scroll(win, tuning->cx(), midY, 0.f, -60.f);
        CHECKV(std::fabs(radio.state.tunedHz - (before - 1.0e5)) < 1.0, "wheel down twice: %.0f from %.0f", radio.state.tunedHz, before);
        // a touchpad's small movements add up
        for (int i = 0; i < 3; ++i) { scroll(win, tuning->cx(), midY, 0.f, 12.f); }
        CHECKV(std::fabs(radio.state.tunedHz - before) < 1.0, "three small movements: %.0f from %.0f", radio.state.tunedHz, before);
        pump(1.0);
        show();
    }

    // ------------------------------------------------------------ 6. the keyboard, and the screen reader's own two actions
    {
        click(win, xOf(94.4e6), midY);   // a click gives the picture the keys
        pump(1.0);
        // (owner, 16 Dec: the left and right keys now move as the arrow keys beside the picture do; the up and down keys move one channel)
        const double start = radio.state.tunedHz;
        keyTap(win, slint::platform::key_codes::RightArrow);
        CHECKV(radio.state.tunedHz > start + 3.0e5, "right: %.0f from %.0f", radio.state.tunedHz, start);
        pump(1.0);
        show();
        keyTap(win, slint::platform::key_codes::LeftArrow);
        CHECKV(std::fabs(radio.state.tunedHz - start) < 1.0, "right then left: %.0f from %.0f", radio.state.tunedHz, start);
        pump(1.0);
        show();
        const double before = radio.state.tunedHz;
        keyTap(win, slint::platform::key_codes::UpArrow);
        CHECKV(std::fabs(radio.state.tunedHz - (before + 1.0e5)) < 1.0, "up: %.0f from %.0f", radio.state.tunedHz, before);
        keyTap(win, slint::platform::key_codes::DownArrow);
        keyTap(win, slint::platform::key_codes::DownArrow);
        CHECKV(std::fabs(radio.state.tunedHz - (before - 1.0e5)) < 1.0, "down twice: %.0f from %.0f", radio.state.tunedHz, before);
        pump(1.0);
        show();
        const auto t = find("Tuning");
        if (!t.empty()) {
            t[0].invoke_accessible_increment_action();
            settle(milliseconds(20));
            CHECKV(std::fabs(radio.state.tunedHz - before) < 1.0, "increase: %.0f", radio.state.tunedHz);
            t[0].invoke_accessible_decrement_action();
            settle(milliseconds(20));
            CHECKV(std::fabs(radio.state.tunedHz - (before - 1.0e5)) < 1.0, "decrease: %.0f", radio.state.tunedHz);
        }
        pump(3.0);
        show();
        CHECKV(radio.memory.rfind("f=94", 0) == 0, "remembered '%s'", radio.memory.c_str());
    }

    // ------------------------------------------------------------ 7. the two band keys
    {
        radio.acts.clear();
        click(win, am->cx(), am->cy());
        settle(milliseconds(20));
        CHECKV(radio.state.demodMode == kDemodAm && std::fabs(radio.state.tunedHz - 909000.0) < 1.0, "AM: mode %u tuned %.0f: %s", radio.state.demodMode, radio.state.tunedHz, radio.sent().c_str());
        CHECK(std::fabs(radio.state.bandwidthHz - 9000.0) < 1.0);
        radio.air = {{693000.0, -35.0f}, {909000.0, -30.0f}, {1215000.0, -45.0f}};
        pump(15.0);
        Frame amFrame = show();
        amFrame.savePng(shotDir() + "swf-am.png");
        CHECK(model.get_lit() == 2);
        CHECKV(value() == "Tuned to 909 kilohertz, AM", "%s", value().c_str());
        radio.air = {{94.0e6, -28.0f}, {94.8e6, -40.0f}, {95.3e6, -52.0f}};
        click(win, fm->cx(), fm->cy());
        settle(milliseconds(20));
        CHECKV(radio.state.demodMode == kDemodWfm && radio.state.tunedHz > 87.0e6, "FM: mode %u tuned %.0f", radio.state.demodMode, radio.state.tunedHz);
        CHECK(std::fabs(radio.state.bandwidthHz - 180000.0) < 1.0);
        pump(1.0);
        show();
        CHECK(model.get_lit() == 1);
    }

    // ------------------------------------------------------------ 8. a radio that stops while the page is open
    {
        radio.state.flags = 0;
        pump(1.0);
        Frame stopped = show();
        stopped.savePng(shotDir() + "swf-stopped.png");
        CHECK(model.get_stopped());
        const int drawn = pub.framesDrawn();
        pump(1.0);
        CHECKV(pub.framesDrawn() == drawn, "drew %d more lines of a stopped radio", pub.framesDrawn() - drawn);
        radio.state.flags = FOXAPI_RX_RUNNING;
        pump(1.0);
        show();
        CHECK(!model.get_stopped() && pub.framesDrawn() > drawn);
    }

    // ------------------------------------------------------------ 9. another radio is chosen: a USRP B200, which cannot receive AM
    {
        radio.radio = 2;
        radio.facts["fact.radio.2.range"] = "70000000,6000000000";
        radio.state.tunedHz = 98.5e6;
        radio.state.centreHz = 98.2e6;
        radio.air = {{98.5e6, -35.0f}};
        radio.stationList = {};
        pump(1.0);
        show();
        CHECKV(value() == "Tuned to 98.5 megahertz, FM", "%s", value().c_str());
        CHECK(!model.get_am_ok());
        radio.acts.clear();
        click(win, am->cx(), am->cy());
        settle(milliseconds(20));
        pump(1.0);
        Frame refused = show();
        refused.savePng(shotDir() + "swf-am-refused.png");
        CHECKV(radio.acts.empty(), "a radio without AM was sent %s", radio.sent().c_str());
        const std::string note = std::string(model.get_note());
        CHECKV(note == "This radio cannot receive AM.", "note '%s'", note.c_str());
        CHECK(model.get_lit() == 1);
        click(win, fm->cx(), fm->cy());
        settle(milliseconds(20));
        CHECK(std::string(model.get_note()).empty());
    }

    // ------------------------------------------------------------ 10. leaving the page: the picture is let go and nothing more is read
    {
        radio.shown = false;
        pump(0.1);
        const int reads = radio.spectrumReads, facts = radio.factReads;
        radio.acts.clear();
        pump(1.0);
        CHECK(!pub.holdsPicture());
        CHECKV(radio.spectrumReads == reads && radio.factReads == facts && radio.acts.empty(), "read %d more, facts %d more", radio.spectrumReads - reads, radio.factReads - facts);
    }

    // ------------------------------------------------------------ 11. a dark and a light theme: the band keys and the frequency marks stand out from their ground
    {
        radio.shown = true;
        radio.radio = 1;
        radio.state.tunedHz = 94.8e6;
        radio.state.centreHz = 94.5e6;
        radio.stationList = {{94.0e6, 40.0}, {94.8e6, 30.0}};
        radio.air = {{94.0e6, -28.0f}, {94.8e6, -40.0f}, {95.3e6, -52.0f}};
        radio.bookmarks = {Known{95.3e6, 0.0, "Radio Fox", true}};
        pump(10.0);
        const auto luma = [](Rgb c) { return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b; };
        const struct { const char* name; Skin skin; } themes[] = {{"dark", ui->global<Workbench>().get_value()}, {"light", ui->global<DaylightLab>().get_value()}, {"night", ui->global<NightWatch>().get_value()}};
        for (const auto& theme : themes) {
            ui->global<Theme>().set_skin(theme.skin);
            Frame f = show();
            f.savePng(shotDir() + "swf-theme-" + theme.name + ".png");
            const auto k = box("AM radio");
            const auto t = box("Tuning");
            if (!k || !t) { CHECK(false); continue; }
            // the key's word against the key's own ground
            const Rgb ground = f.at(static_cast<int>(k->x0) + 6, static_cast<int>(k->y0) + 6);
            double most = 0.0;
            for (int y = static_cast<int>(k->y0) + 8; y < static_cast<int>(k->y1) - 8; ++y) {
                for (int x = static_cast<int>(k->x0) + 8; x < static_cast<int>(k->x1) - 8; ++x) { most = std::max(most, std::fabs(luma(f.at(x, y)) - luma(ground))); }
            }
            CHECKV(most >= 90.0, "%s: the AM key's word differs from its ground by %.0f", theme.name, most);
            // the marks under the picture against the panel
            const Rgb panel = f.at(static_cast<int>(t->x0) + 2, static_cast<int>(t->y1) + 14);
            most = 0.0;
            for (int y = static_cast<int>(t->y1) + 2; y < static_cast<int>(t->y1) + 22; ++y) {
                for (int x = static_cast<int>(t->x0); x < static_cast<int>(t->x1); ++x) { most = std::max(most, std::fabs(luma(f.at(x, y)) - luma(panel))); }
            }
            CHECKV(most >= 90.0, "%s: the frequency marks differ from their ground by %.0f", theme.name, most);
        }
    }
    // ------------------------------------------------------------ THE ARROW KEYS beside the picture: a press moves half the picture, holding repeats, they cover nothing
    {
        const auto down = box("Lower frequencies"), up = box("Higher frequencies"), pic = box("Tuning");
        CHECKV(down && up && pic, "arrow keys: lower %d higher %d", down ? 1 : 0, up ? 1 : 0);
        if (down && up && pic) {
            CHECKV(down->w() >= 44.f && down->h() >= 96.f && up->w() >= 44.f && up->h() >= 96.f, "arrow keys %.0f x %.0f and %.0f x %.0f", down->w(), down->h(), up->w(), up->h());
            CHECKV(down->x1 <= pic->x0 && up->x0 >= pic->x1, "an arrow key covers the picture: %.0f, %.0f..%.0f, %.0f", down->x1, pic->x0, pic->x1, up->x0);
            pump(3.0);
            show();
            const double start = radio.state.tunedHz;
            click(win, up->cx(), up->cy());
            const double one = radio.state.tunedHz - start;
            CHECKV(one > 3.0e5 && std::fabs(std::remainder(radio.state.tunedHz, 1.0e5)) < 1.0, "one press: %.0f from %.0f", radio.state.tunedHz, start);
            pump(2.0);
            show();
            const double held = radio.state.tunedHz;
            press(win, down->cx(), down->cy());
            settle(milliseconds(1300));
            release(win, down->cx(), down->cy());
            const double after = radio.state.tunedHz;
            CHECKV(held - after >= 3.0 * one - 1.0, "held for 1.3 s: %.0f to %.0f", held, after);
            settle(milliseconds(600));
            CHECKV(std::fabs(radio.state.tunedHz - after) < 1.0, "it went on after the release: %.0f", radio.state.tunedHz);
            pump(2.0);
            show();
        }
    }

    return testSummary("test_slint_simple_waterfall");
}
