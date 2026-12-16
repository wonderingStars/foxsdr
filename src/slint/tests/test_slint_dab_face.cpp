// The LCD radio of the Simple view (0.99.122, lane LR1), drawn headlessly from ui/specimens/dab_face_specimen.slint: the whole Simple view with face 6, fed the way dab_face_publish.cpp feeds it
// (the same rules of ../dab_face_logic.cpp), at 1600 x 900 and 1024 x 700. It holds that nothing on the glass or in the channel row is cut or pushed off the window, that a click on a station key
// says that key, that the playing key is lit, that the keyboard reaches the keys, and that the small ink on the glass is readable. A picture of each state goes to $FOXSDR_SLINT_SHOTS.
// No pointer is taken and no window is shown.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "dab_face_specimen.h"
#include "core/i18n.hpp"
#include "../dab_face_logic.hpp"

#define SLINT_FEATURE_EXPERIMENTAL 1
#include <slint-testing.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
using namespace foxsdr::simpleview::dabface;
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

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }
template <class T>
std::shared_ptr<slint::VectorModel<T>> modelOf(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

struct Box {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float cx() const { return (x0 + x1) / 2; }
    float cy() const { return (y0 + y1) / 2; }
    float h() const { return y1 - y0; }
    float w() const { return x1 - x0; }
};

DabKey key(const std::string& label, bool on = false, const std::string& full = "") {
    DabKey k{};
    k.label = ss(label);
    k.full = ss(full.empty() ? label : full);
    k.on = on;
    return k;
}

double luminance(const slint::Color& c) {
    const auto lin = [](double v) { v /= 255.0; return v <= 0.03928 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
    return 0.2126 * lin(c.red()) + 0.7152 * lin(c.green()) + 0.0722 * lin(c.blue());
}
double contrast(const slint::Color& a, const slint::Color& b) {
    const double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

}  // namespace

int main() {
    installHeadlessPlatform();
    const auto ui = DabFaceSpecimen::create();
    auto& win = ui->window();
    auto& G = ui->global<SimpleView>();
    auto& D = ui->global<DabFace>();
    G.set_active(true);
    G.set_face(6);
    G.set_title(ss("DAB / DAB+ Radio"));
    G.set_face_running(true);
    G.set_volume_steps(6);
    G.set_volume_label(ss("Volume 6 of 10"));
    SimpleRailRow r1{}, r2{};
    r1.id = ss("radio"); r1.label = ss("Radio"); r1.full = ss("Radio");
    r2.id = ss("plugin:dab"); r2.label = ss("DAB / DAB+ Radio"); r2.full = r2.label; r2.selected = true; r2.running = true;
    G.set_rail(modelOf(std::vector<SimpleRailRow>{r1, r2}));

    int picked = -1, channel = -1, moreChannel = -1, prev = 0, next = 0, toggled = 0, louder = 0;
    D.on_station_picked([&](int i) { picked = i; });
    D.on_channel_picked([&](int i) { channel = i; });
    D.on_more_channel_picked([&](int i) { moreChannel = i; });
    D.on_previous_station([&] { ++prev; });
    D.on_next_station([&] { ++next; });
    G.on_face_toggled([&] { ++toggled; });
    G.on_louder([&] { ++louder; });

    float W = 1600.f, H = 900.f;
    const auto show = [&](float w, float h) {
        W = w;
        H = h;
        ui->set_view_w(w);
        ui->set_view_h(h);
        const auto rw = static_cast<std::uint32_t>(w), rh = static_cast<std::uint32_t>(h);
        render(ui, rw, rh);
        settle(milliseconds(30));
        return render(ui, rw, rh);
    };
    using Eh = slint::testing::ElementHandle;
    const auto boxOf = [](const Eh& e) {
        const auto p = e.absolute_position();
        const auto s = e.size();
        return Box{p.x, p.y, p.x + s.width, p.y + s.height};
    };
    const auto button = [&](const std::string& label) -> std::optional<Box> {
        std::vector<Box> out;
        for (const auto& e : Eh::find_by_accessible_label(ui, label)) {
            if (e.accessible_role() == slint::language::AccessibleRole::Button) { out.push_back(boxOf(e)); }
        }
        if (out.size() != 1) { return std::nullopt; }
        return out[0];
    };
    const auto clickOn = [&](const std::optional<Box>& b, const char* what) {
        CHECKV(b.has_value(), "no one key '%s'", what);
        if (b) { click(win, b->cx(), b->cy()); settle(milliseconds(30)); }
    };

    // THE GLASS, filled from the rules
    const auto glassOf = [&](const Screen& s) {
        D.set_ensemble(ss(s.ensemble)); D.set_mode(ss(s.mode)); D.set_bars(s.bars); D.set_station(ss(s.station));
        D.set_main(ss(s.main)); D.set_artist(ss(s.artist)); D.set_text(ss(s.text)); D.set_spoken(ss(s.spoken));
    };
    // every line of the glass lies inside the glass, and the glass inside the window: nothing is cut
    const auto glassHolds = [&](const char* what) {
        const auto glass = Eh::find_by_element_id(ui, "DabLcd::glass");
        CHECKV(glass.size() == 1, "%s: %zu glasses", what, glass.size());
        if (glass.size() != 1) { return; }
        const Box g = boxOf(glass[0]);
        CHECKV(g.x0 >= 0 && g.x1 <= W && g.y1 <= H, "%s: the glass is %.0f..%.0f x ..%.0f in %.0f x %.0f", what, g.x0, g.x1, g.y1, W, H);
        int lines = 0;
        for (const char* id : {"DabLcd::ensemble-line", "DabLcd::station-line", "DabLcd::main-line", "DabLcd::artist-line", "DabLcd::text-line"}) {
            for (const auto& e : Eh::find_by_element_id(ui, id)) {
                const Box b = boxOf(e);
                ++lines;
                CHECKV(b.x0 >= g.x0 && b.x1 <= g.x1 + 0.5f && b.y0 >= g.y0 && b.y1 <= g.y1 + 0.5f, "%s: %s is %.0f..%.0f x %.0f..%.0f, the glass %.0f..%.0f x %.0f..%.0f", what, id, b.x0, b.x1, b.y0, b.y1, g.x0, g.x1, g.y0, g.y1);
            }
        }
        CHECKV(lines >= 2, "%s: %d lines on the glass", what, lines);
    };

    std::vector<DabKey> stations;
    for (const char* n : {"BBC Radio 1", "BBC Radio 2", "BBC Radio 3", "BBC Radio 4", "BBC R5 Live", "BBC 6 Music", "BBC Radio 4 Ex", "BBC 1Xtra", "BBC Asian Net.", "BBC World Serv.", "BBC R5LiveSpX"}) {
        stations.push_back(key(n, std::string(n) == "BBC 6 Music"));
    }
    D.set_stations(modelOf(stations));
    D.set_channels(modelOf(std::vector<DabKey>{key("BBC National DAB", true, "DAB 12B - BBC National DAB"), key("Digital One", false, "DAB 11D - Digital One"), key("SDL National", false, "DAB 11A - SDL National")}));
    std::vector<DabKey> others;
    for (const char* n : {"DAB 5A", "DAB 5B", "DAB 5C", "DAB 5D", "DAB 6A", "DAB 7A", "DAB 8A", "DAB 9A", "DAB 10A", "DAB 10B", "DAB 10C", "DAB 12A", "DAB 12C"}) { others.push_back(key(n)); }
    D.set_more_channels(modelOf(others));

    foxsdr::simpleview::dabface::In in;
    in.running = in.receiverOn = in.locked = true;
    in.levelDbfs = -35.0;
    in.mode = "DAB+";
    in.ensemble = "BBC National DAB";
    in.station = "BBC 6 Music";
    in.song = "Blue Monday";
    in.artist = "New Order";
    in.label = "Now playing on BBC 6 Music: New Order with Blue Monday";
    glassOf(screenOf(in));

    const auto heightOf = [&](const char* id) {
        const auto v = Eh::find_by_element_id(ui, id);
        return v.size() == 1 ? v[0].size().height : 0.f;
    };
    float stationH[2] = {0.f, 0.f}, songH[2] = {0.f, 0.f}, artistH[2] = {0.f, 0.f};
    int size = 0;
    for (const auto [w, h] : {std::pair<float, float>{1600.f, 900.f}, std::pair<float, float>{1024.f, 700.f}}) {
        const Frame f = show(w, h);
        f.savePng(shotDir() + "dab-song-" + std::to_string(static_cast<int>(w)) + ".png");
        glassHolds("playing a song");
        stationH[size] = heightOf("DabLcd::station-line");
        songH[size] = heightOf("DabLcd::main-line");
        artistH[size] = heightOf("DabLcd::artist-line");
        ++size;
        // Every station can be had above the channels. Wide: all of them without scrolling. Narrow: the volume and gain take a line of their own, so at least two whole
        // rows are in sight and the rest come with the station area's own scrolling.
        const auto above = [&](const DabKey& k) {
            const auto b = button(std::string(k.full));
            const auto ch = button("DAB 11A - SDL National");
            return b && ch && b->y1 <= ch->y0;
        };
        for (std::size_t i = 0; i < (w > 1200.f ? stations.size() : std::size_t{6}); ++i) {
            CHECKV(above(stations[i]), "%.0f: '%s' is not in sight", w, std::string(stations[i].full).c_str());
        }
        if (w <= 1200.f) {
            const auto first = button(std::string(stations[0].full));
            if (first) {
                const float x = first->cx(), y = first->cy();
                for (int i = 0; i < 20; ++i) { scroll(win, x, y, 0.f, -120.f); settle(milliseconds(10)); }
                show(w, h);
                CHECKV(above(stations.back()), "%.0f: the last station cannot be scrolled to", w);
                for (int i = 0; i < 20; ++i) { scroll(win, x, y, 0.f, 120.f); settle(milliseconds(10)); }
                moveTo(win, 2.f, 2.f);
                show(w, h);
                CHECKV(above(stations[0]), "%.0f: the first station does not come back", w);
            }
        }
        // no tip of its own comes up over a key whose name fits
        for (const char* name : {"BBC Radio 1", "DAB 11D - Digital One"}) {
            const auto b = button(name);
            if (!b) { continue; }
            const std::size_t before = Eh::find_by_accessible_label(ui, name).size();
            moveTo(win, b->cx(), b->cy());
            settle(milliseconds(1500));
            show(w, h);
            CHECKV(Eh::find_by_accessible_label(ui, name).size() == before, "%.0f: a tip came up over '%s'", w, name);
            moveTo(win, 2.f, 2.f);
            settle(milliseconds(300));
        }
        // one click on each kind of key says that key
        picked = channel = -1;
        clickOn(button("BBC Radio 4"), "BBC Radio 4");
        CHECKV(picked == 3, "%.0f: station-picked %d, wanted 3", w, picked);
        clickOn(button("DAB 11D - Digital One"), "Digital One");
        CHECKV(channel == 1, "%.0f: channel-picked %d", w, channel);
        clickOn(button("Previous station"), "Previous station");
        clickOn(button("Next station"), "Next station");
        clickOn(button("Stop"), "Stop");
        clickOn(button("Louder"), "Louder");
        const auto last = button("DAB 11A - SDL National");
        CHECKV(last && last->y1 <= H && last->x1 <= W, "%.0f: the channel row leaves the window", w);
        // columns: four to five at 1600, three at 1024
        const auto a = button("BBC Radio 1");
        int cols = 0;
        for (const DabKey& k : stations) {
            const auto b = button(std::string(k.full));
            if (a && b && std::abs(b->y0 - a->y0) < 1.f) { ++cols; }
        }
        CHECKV(w > 1200.f ? (cols == 4 || cols == 5) : cols == 3, "%.0f: %d station keys in a row", w, cols);
        // the playing station is lit in the accent colour, another is not
        const auto lit = button("BBC 6 Music");
        const auto unlit = button("BBC Radio 1");
        if (lit && unlit) {
            const Frame g = render(ui, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
            const auto at = [&](const Box& b) { return g.at(static_cast<int>(b.x0) + 8, static_cast<int>(b.cy())); };
            const Rgb l = at(*lit), u = at(*unlit);
            CHECKV(!nearColour(l, u, 24), "%.0f: the playing key looks like the others (%s / %s)", w, hex(l).c_str(), hex(u).c_str());
        }
    }
    CHECKV(stationH[0] >= 1.5f * stationH[1] && songH[0] >= 1.5f * songH[1] && artistH[0] >= 1.5f * artistH[1], "the letters do not grow with the window: %.0f/%.0f, %.0f/%.0f, %.0f/%.0f", stationH[0], stationH[1], songH[0], songH[1], artistH[0], artistH[1]);
    CHECKV(prev == 2 && next == 2 && toggled == 2 && louder == 2, "prev %d next %d stop %d louder %d", prev, next, toggled, louder);

    // "More": the rest behind one key
    CHECK(!button("DAB 5A").has_value());
    clickOn(button("More"), "More");
    show(1024.f, 700.f).savePng(shotDir() + "dab-more-1024.png");
    moreChannel = -1;
    clickOn(button("DAB 5B"), "DAB 5B");
    CHECKV(moreChannel == 1, "more-channel-picked %d", moreChannel);
    glassHolds("More open");
    CHECK(button("BBC Radio 1").has_value());
    D.set_more_open(false);
    show(1024.f, 700.f);

    // THE KEYBOARD: Tab to a station key and press Return
    picked = -1;
    for (int i = 0; i < 60 && picked < 0; ++i) {
        keyTap(win, u8"\t");
        settle(milliseconds(10));
        const int before = toggled + prev + next + louder + channel;
        keyTap(win, u8"\n");
        settle(milliseconds(10));
        (void)before;
    }
    CHECKV(picked >= 0, "no station key was reached by Tab and Return");

    // A LIST THAT CHANGED: the keys are the new ones, and a click says the new place
    D.set_stations(modelOf(std::vector<DabKey>{key("Classic FM"), key("talkSPORT", true)}));
    show(1600.f, 900.f);
    CHECK(!button("BBC Radio 1").has_value());
    picked = -1;
    clickOn(button("talkSPORT"), "talkSPORT");
    CHECKV(picked == 1, "after the change station-picked %d", picked);

    // MANY STATIONS: only their own area scrolls; the glass and the channels stay
    std::vector<DabKey> many;
    for (int i = 0; i < 64; ++i) { many.push_back(key("Station " + std::to_string(100 + i))); }
    D.set_stations(modelOf(many));
    show(1024.f, 700.f);
    glassHolds("64 stations");
    const auto first = button("Station 100");
    CHECK(first.has_value());
    const auto sdl = button("DAB 11A - SDL National");
    CHECKV(sdl && sdl->y1 <= 700.f, "64 stations pushed the channels off the window");
    if (first && sdl) {
        for (int i = 0; i < 80; ++i) { scroll(win, first->cx(), first->cy(), 0.f, -120.f); settle(milliseconds(10)); }
        show(1024.f, 700.f);
        const auto end = button("Station 163");
        CHECKV(end && end->y1 <= sdl->y0, "the last station cannot be scrolled to");
        picked = -1;
        clickOn(end, "Station 163");
        CHECKV(picked == 63, "picked %d, wanted 63", picked);
        for (int i = 0; i < 80; ++i) { scroll(win, 600.f, sdl->y0 - 40.f, 0.f, 120.f); settle(milliseconds(10)); }
        moveTo(win, 2.f, 2.f);
        settle(milliseconds(300));
    }

    // LONG TEXTS: a smaller size or a second line, never cut
    D.set_stations(modelOf(stations));
    foxsdr::simpleview::dabface::In longIn = in;
    longIn.ensemble = "A very long ensemble name that goes on and on and on";
    longIn.station = "Extraordinarily Long Station Name Of The North";
    longIn.song = "The longest song title that a station could possibly send us";
    longIn.artist = "An orchestra with a chorus, soloists and a very long name too";
    longIn.label = "On air now a programme whose description is as long as a label may be, sixty four more bytes of it are here to the end.";
    glassOf(screenOf(longIn));
    for (const float w : {1600.f, 1024.f}) {
        show(w, w > 1200.f ? 900.f : 700.f).savePng(shotDir() + "dab-long-" + std::to_string(static_cast<int>(w)) + ".png");
        glassHolds("long texts");
        const auto c = button("DAB 11A - SDL National");
        CHECKV(c && c->y1 <= H, "%.0f, long texts: the channels left the window", w);
        CHECKV(button("BBC Radio 1").has_value(), "%.0f, long texts: no station key left", w);
    }
    // a word with no place to break
    longIn.song = std::string(63, 'W');
    longIn.artist = std::string(63, 'M');
    glassOf(screenOf(longIn));
    show(1024.f, 700.f);
    glassHolds("one long word");

    // NO SONG, SEARCHING, WAITING, STOPPED
    foxsdr::simpleview::dabface::In other = in;
    other.song.clear();
    other.artist.clear();
    glassOf(screenOf(other));
    show(1600.f, 900.f).savePng(shotDir() + "dab-nosong-1600.png");
    glassHolds("no song");
    other.locked = false;
    glassOf(screenOf(other));
    D.set_stations(modelOf(std::vector<DabKey>{}));
    show(1600.f, 900.f).savePng(shotDir() + "dab-searching-1600.png");
    other.locked = true;
    other.station.clear();
    glassOf(screenOf(other));
    show(1600.f, 900.f).savePng(shotDir() + "dab-waiting-1600.png");
    cascade::i18n::setLanguage("de");
    other.running = false;
    glassOf(screenOf(other));
    CHECKV(std::string(D.get_main()) == "Gestoppt", "stopped in German says '%s'", std::string(D.get_main()).c_str());
    G.set_face_running(false);
    show(1024.f, 700.f).savePng(shotDir() + "dab-stopped-de-1024.png");
    cascade::i18n::setLanguage("en");

    // "Set up what it needs" and the permission stand only while the host says so
    CHECK(!button("Set up what it needs").has_value());
    D.set_setup_label(ss("Set up what it needs"));
    int setups = 0;
    D.on_setup([&] { ++setups; });
    show(1024.f, 700.f);
    clickOn(button("Set up what it needs"), "Set up what it needs");
    CHECK(setups == 1);
    const auto setupKey = button("Set up what it needs");
    CHECK(setupKey && setupKey->y1 <= 700.f);

    // PLAIN TEXT: what a station sends is shown as it is, and said as it is
    foxsdr::simpleview::dabface::In markup = in;
    markup.song = "<b>[x](http://a.example)</b> **y**";
    glassOf(screenOf(markup));
    CHECK(std::string(D.get_main()) == markup.song);
    show(1024.f, 700.f);
    CHECK(!Eh::find_by_accessible_label(ui, std::string(D.get_spoken())).empty());

    // the ink on the glass can be read
    auto& T = ui->global<Theme>();
    CHECKV(contrast(T.get_dab_ink_soft(), T.get_dab_glass()) >= 4.5, "small ink %.2f:1", contrast(T.get_dab_ink_soft(), T.get_dab_glass()));
    CHECK(contrast(T.get_dab_ink(), T.get_dab_glass()) >= 7.0);

    return testSummary("test_slint_dab_face");
}
