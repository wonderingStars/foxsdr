// The object faces (lane OB1, 0.99.121) on their specimen sheet: the six Simple-mode faces (belt pager, teleprinter, bench counter, hi-fi tuner, Morse sounder, strip-chart
// recorder) at 320, 472 and 900 px, in all six skins, live and with no reading, plus the Expert switch (the same six kinds as the readout faces they were), a long
// station name in a script of its own, and the faces fed by the host's real logic (object_faces_slint.hpp over object_faces_logic.cpp) and not by hand-made models.
// What is pinned: where each part is and what material it is drawn in (probed in the skin's OWN token colours, so every skin is held to the same layout), that
// nothing is lit without a reason (no reading = no lit tube, no bar, no lamp), the layout never overflows the face or its own device, and the switch.
// FOXSDR_OB1_PICTURES=<dir> also writes every sheet as a PNG there (the pictures of the report).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "object_faces_specimen.h"
#include "object_faces_slint.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#define CHECK_EQ(a, b) CHECK((a) == (b))

using namespace foxsdr::slinttest;
using namespace foxsdr::slintkit;

namespace {

struct SkinSpec { const char* name; };
constexpr std::array<const char*, 6> kSkins = {"workbench", "nightwatch", "glasscockpit", "daylightlab", "fieldradio", "highcontrast"};

Skin skinNamed(ObjectFacesSpecimen& ui, int i) {
    switch (i) {
        case 0: return ui.global<Workbench>().get_value();
        case 1: return ui.global<NightWatch>().get_value();
        case 2: return ui.global<GlassCockpit>().get_value();
        case 3: return ui.global<DaylightLab>().get_value();
        case 4: return ui.global<FieldRadio>().get_value();
        default: return ui.global<HighContrast>().get_value();
    }
}

template <class T>
std::shared_ptr<slint::Model<T>> modelOf(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

std::int64_t g_now = 0;

// A reading as the plugin leaves it, turned into the face's state exactly as the host does (publisher: fillInstrument -> fillObjectFace)
InstrumentState stateOf(const FaceInput& in, StripHistory* strip, bool unread = false, bool alert = false, int seq = 7) {
    InstrumentState s{};
    s.have = in.have;
    s.lock = in.have && in.lock;
    s.alert = alert;
    s.unread = unread;
    s.seq = seq;
    std::vector<float> v;
    std::vector<slint::SharedString> t;
    for (std::size_t i = 0; i < 8; ++i) { v.push_back(static_cast<float>(in.values[i])); t.push_back(slint::SharedString(in.texts[i])); }
    s.values = modelOf(std::move(v));
    s.texts = modelOf(std::move(t));
    fillFigures(s, in.values.data(), [](const std::string& x) { return slint::SharedString(x); });
    fillObjectFace<InstrumentState, TapeMark, TapeLetter, StripPen>(s, in, strip, g_now, [](const std::string& x) { return slint::SharedString(x); });
    return s;
}

FaceInput pager() { FaceInput f; f.kind = 1; f.have = true; f.lock = true; f.texts = {"FOXSDR FIXTURE PAGE TEST MESSAGE 1 OF 3 RECEIVED FROM A RECORDING", "1234567", "14:07", "ALPHA"}; f.values[0] = 3; return f; }
FaceInput teleprinter() {
    FaceInput f; f.kind = 2; f.have = true; f.lock = true;
    f.texts = {"G-EUUU", "BA0123", "H1", "45.45 Bd \xC2\xB7 170 Hz \xC2\xB7 ITA2", "7"};
    f.values[0] = 7;
    return f;
}
FaceInput counter() { FaceInput f; f.kind = 9; f.have = true; f.lock = true; f.values = {145500012.0, 0.4, 0.6, 38.0, -42.0, 0.1, 5.0, 1.0}; return f; }
FaceInput radio() {
    FaceInput f; f.kind = 10; f.have = true; f.lock = true;
    f.texts = {"FOXSDR TEST 1", "Now playing: a station text that is far too long for the window and scrolls", "DAB+", "12B", "FOXSDR Ensemble"};
    f.values = {96.0, 22.0, 1.0, -31.0};   // bit rate, SNR, sound, and the received LEVEL in dBFS (the signal meter)
    return f;
}
FaceInput morse() { FaceInput f; f.kind = 11; f.have = true; f.lock = true; f.texts = {"CQ CQ DE FOXSDR K", "FOXSDR"}; f.values = {18.0, 14.0}; return f; }
FaceInput strip() {
    FaceInput f; f.kind = 12; f.have = true;
    f.texts = {"Carrier 1 \xC2\xB7 19.6 kHz", "Carrier 2 \xC2\xB7 22.1 kHz", "Carrier 3 \xC2\xB7 23.4 kHz", ""};
    f.values = {-37.0, -45.0, -52.0, 0.0, 24.0, 17.0, 11.0, 0.0};
    return f;
}
FaceInput none(int kind) { FaceInput f; f.kind = kind; return f; }

// an hour of trace for the strip chart, on the injected clock: carrier 1 jumps 4 dB in its last four minutes
void fillHistory(StripHistory& h) {
    const std::array<std::string, 4> names = {"Carrier 1 \xC2\xB7 19.6 kHz", "Carrier 2 \xC2\xB7 22.1 kHz", "Carrier 3 \xC2\xB7 23.4 kHz", ""};
    for (std::int64_t t = 0; t <= 3600 * 1000; t += 5000) {
        const double ph = static_cast<double>(t) / 60000.0;
        const double c1 = -42.0 + 0.8 * std::sin(ph * 0.7) + (t > 3600 * 1000 - 240000 ? 6.0 : 0.0);
        h.sample(t, names, {c1, -45.0 + 0.5 * std::sin(ph * 0.4), -52.0 + 0.6 * std::cos(ph * 0.3), 0.0});
    }
    g_now = 3600 * 1000;
}

struct Sheet {
    slint::ComponentHandle<ObjectFacesSpecimen> ui = ObjectFacesSpecimen::create();
    Frame frame;
    int width = 0;
    std::array<int, 7> y{}, h{};
};

Rgb rgbOf(const slint::Color& c) { return Rgb{c.red(), c.green(), c.blue()}; }

struct Options {
    int skin = 0;
    int width = 472;
    bool live = true;
    bool simple = true;
    bool step = true;                 // false: the strip's STEP flags are cleared (to see what the chip draws)
    int probeKind = 99;
    int probeLike = 2;                // which of the six the probe copies (index into the inputs)
    bool probeNoReading = false;      // the probe is given the counter's digits but have = false: the face itself must keep its tubes dark
    const char* lang = nullptr;       // a bundled translation to select ("de"): the faces then read in that language
    const char* station = nullptr;    // replaces the tuner's station name (a long, non-Latin one)
    bool searching = false;           // the tuner has not locked: its level is measured, its SNR is not (the DAB plugin's state while it searches)
    bool noFigures = false;           // the probe is given no text figures (a state from before 0.99.121): the generic readout then falls back to its own arithmetic
    bool noLevel = false;             // the plugin has not measured a level (slot 3 = 0)
};

Sheet draw(const Options& o, const std::array<FaceInput, 6>& in, StripHistory& hist) {
    Sheet s;
    s.width = o.width;
#ifdef FOXSDR_OB1_TRANSLATIONS
    if (o.lang != nullptr) { CHECK(slint::select_bundled_translation(o.lang)); }
#endif
    s.ui->global<Theme>().set_skin(skinNamed(*s.ui, o.skin));
    s.ui->set_simple(o.simple);
    s.ui->set_face_w(static_cast<float>(o.width));
    std::vector<InstrumentState> st;
    StripHistory empty;
    for (int i = 0; i < 6; ++i) {
        FaceInput f = in[static_cast<std::size_t>(i)];
        if (i == 3 && o.station != nullptr) { f.texts[0] = o.station; }
        if (i == 3 && o.searching) { f.lock = false; f.values[1] = 0.0; f.texts[2] = ""; f.texts[3] = ""; f.values[0] = 0.0; }
        if (i == 3 && o.noLevel) { f.values[3] = 0.0; }
        st.push_back(stateOf(o.live ? f : none(f.kind), o.live ? (i == 5 ? &hist : nullptr) : (i == 5 ? &empty : nullptr), o.live && i < 2, false));
    }
    if (!o.step) {
        auto pens = st[5].pens;
        for (std::size_t i = 0; i < pens->row_count(); ++i) { StripPen p = *pens->row_data(i); p.step = false; pens->set_row_data(i, p); }
    }
    static const char* kTitles[6] = {"POCSAG Pager Decoder", "RTTY Teleprinter Decoder", "Frequency Counter", "DAB / DAB+ Radio", "Morse (CW) Decoder", "SID Monitor"};
    s.ui->set_probe_kind(o.probeKind);
    s.ui->set_probe_title(slint::SharedString(kTitles[o.probeLike]));
    InstrumentState probe = st[static_cast<std::size_t>(o.probeLike)];
    if (o.probeNoReading) { probe.have = false; probe.lock = false; }
    if (o.noFigures) { probe.figures = modelOf(std::vector<slint::SharedString>()); }
    s.ui->set_probe_state(probe);
    s.ui->set_states(modelOf(std::move(st)));
    s.ui->set_newest("THE QUICK BROWN FOX JUMPS OVER THE LAZY DOG 0123456789");
    s.ui->set_previous("CQ CQ CQ DE FOXSDR FOXSDR THIS IS A TEST");
    s.ui->window().set_size(slint::PhysicalSize({static_cast<std::uint32_t>(o.width), 3000u}));
    const int total = static_cast<int>(s.ui->get_total());
    s.y = {static_cast<int>(s.ui->get_y0()), static_cast<int>(s.ui->get_y1()), static_cast<int>(s.ui->get_y2()), static_cast<int>(s.ui->get_y3()), static_cast<int>(s.ui->get_y4()), static_cast<int>(s.ui->get_y5()), static_cast<int>(s.ui->get_y6())};
    s.h = {static_cast<int>(s.ui->get_h0()), static_cast<int>(s.ui->get_h1()), static_cast<int>(s.ui->get_h2()), static_cast<int>(s.ui->get_h3()), static_cast<int>(s.ui->get_h4()), static_cast<int>(s.ui->get_h5()), static_cast<int>(s.ui->get_h6())};
    s.ui->window().set_size(slint::PhysicalSize({static_cast<std::uint32_t>(o.width), static_cast<std::uint32_t>(total)}));
    s.frame = render(s.ui->window(), static_cast<std::uint32_t>(o.width), static_cast<std::uint32_t>(total));
    return s;
}

// the skin's own colours
struct Tok {
    Rgb chip_warn_bg, bg, paper, paper_ink, plastic, lcd, lcd_ink, tube_lit, tube_unlit, display_ink, display_dim, lamp_green, lamp_amber, lamp_red, pen1;
};
Tok tokens(const Skin& k) {
    return Tok{rgbOf(k.chip_warn_bg), rgbOf(k.bg), rgbOf(k.paper), rgbOf(k.paper_ink), rgbOf(k.plastic), rgbOf(k.lcd), rgbOf(k.lcd_ink), rgbOf(k.tube_lit), rgbOf(k.tube_unlit),
               rgbOf(k.display_ink), rgbOf(k.display_dim), rgbOf(k.lamp_green), rgbOf(k.lamp_amber), rgbOf(k.lamp_red), rgbOf(k.pen_1)};
}

// the face i's rectangle of the sheet, counted for one colour
int inFace(const Sheet& s, int i, Rgb c, int tol = 6, int dy0 = 0, int dy1 = -1) {
    const int y0 = s.y[static_cast<std::size_t>(i)] + dy0;
    const int y1 = dy1 < 0 ? s.y[static_cast<std::size_t>(i)] + s.h[static_cast<std::size_t>(i)] : s.y[static_cast<std::size_t>(i)] + dy1;
    return s.frame.countNear(0, y0, s.width, y1, c, tol);
}

// how many pixels of face i differ between two sheets (the faces are at the same place when the heights agree)
int differ(const Sheet& a, const Sheet& b, int ia, int ib) {
    const int h = std::min(a.h[static_cast<std::size_t>(ia)], b.h[static_cast<std::size_t>(ib)]);
    int n = 0;
    for (int dy = 0; dy < h; ++dy) {
        for (int x = 0; x < a.width; ++x) {
            const Rgb p = a.frame.at(x, a.y[static_cast<std::size_t>(ia)] + dy), q = b.frame.at(x, b.y[static_cast<std::size_t>(ib)] + dy);
            if (std::abs(p.r - q.r) + std::abs(p.g - q.g) + std::abs(p.b - q.b) > 12) { ++n; }
        }
    }
    return n;
}

// pixels of face ia (sheet a) that differ from face ib (sheet b), only in the rows dy0..dy1 of the face and the columns x0..x1
int differIn(const Sheet& a, const Sheet& b, int ia, int ib, int dy0, int dy1, int x0, int x1) {
    int n = 0;
    for (int dy = dy0; dy < dy1; ++dy) {
        for (int x = x0; x < x1; ++x) {
            const Rgb p = a.frame.at(x, a.y[static_cast<std::size_t>(ia)] + dy), q = b.frame.at(x, b.y[static_cast<std::size_t>(ib)] + dy);
            if (std::abs(p.r - q.r) + std::abs(p.g - q.g) + std::abs(p.b - q.b) > 12) { ++n; }
        }
    }
    return n;
}

// a colour counted in a band of rows and columns of face i
int inBand(const Sheet& s, int i, Rgb c, int dy0, int dy1, int x0, int x1, int tol = 6) {
    return s.frame.countNear(x0, s.y[static_cast<std::size_t>(i)] + dy0, x1, s.y[static_cast<std::size_t>(i)] + dy1, c, tol);
}

bool g_print = false;
#define SEE(label, v) do { if (g_print) { std::printf("  %-34s %d\n", label, static_cast<int>(v)); } } while (0)

}  // namespace

int main() {
    installHeadlessPlatform();
    g_print = std::getenv("FOXSDR_OB1_PRINT") != nullptr;
    StripHistory hist;
    fillHistory(hist);
    const std::array<FaceInput, 6> in = {pager(), teleprinter(), counter(), radio(), morse(), strip()};
    const char* picDir = std::getenv("FOXSDR_OB1_PICTURES");
    const char* kFace[6] = {"pager", "teleprinter", "counter", "radio", "morse", "strip"};

    // THE EXPERT METER'S DRUM (0.99.122): the state the host builds - fillFigures, the call KitPublisher::fillInstrument makes - carries the register to its last figure.
    {
        InstrumentState s{};
        const double v[8] = {16777217.0, 4.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0};   // a count a 32-bit float does not have
        fillFigures(s, v, [](const std::string& x) { return slint::SharedString(x); });
        CHECK(std::string(s.meter_text) == "16777217");
        CHECK(s.meter_cells == 8 && !s.meter_over);
    }

    for (int skin = 0; skin < 6; ++skin) {
        for (const int width : {320, 472, 900}) {
            Options o;
            o.skin = skin;
            o.width = width;
            o.live = true;
            const Sheet live = draw(o, in, hist);
            o.live = false;
            const Sheet empty = draw(o, in, hist);
            o.live = true;
            o.simple = false;
            const Sheet expert = draw(o, in, hist);
            const Tok t = tokens(skinNamed(*const_cast<Sheet&>(live).ui, skin));
            if (g_print) { std::printf("%s %d: heights", kSkins[static_cast<std::size_t>(skin)], width); for (int i = 0; i < 7; ++i) { std::printf(" %d", live.h[static_cast<std::size_t>(i)]); } std::printf("\n"); }
            if (picDir != nullptr) {
                live.frame.savePng(std::string(picDir) + "/" + kSkins[static_cast<std::size_t>(skin)] + "-" + std::to_string(width) + "-live.png");
                empty.frame.savePng(std::string(picDir) + "/" + kSkins[static_cast<std::size_t>(skin)] + "-" + std::to_string(width) + "-empty.png");
                expert.frame.savePng(std::string(picDir) + "/" + kSkins[static_cast<std::size_t>(skin)] + "-" + std::to_string(width) + "-expert.png");
            }
            const std::string where = std::string(kSkins[static_cast<std::size_t>(skin)]) + "/" + std::to_string(width);

            // ---- each face has its own natural height and keeps inside it: a clean 8 px gap above every face and none of the face's ink beyond its sides ----
            for (int i = 0; i < 6; ++i) {
                const std::size_t k = static_cast<std::size_t>(i);
                for (const Sheet* sh : {&live, &empty}) {
                    CHECK(sh->h[k] >= 100 && sh->h[k] <= 520);
                    const int gapY0 = sh->y[k] + sh->h[k], gapY1 = sh->y[k + 1];
                    CHECK(gapY1 - gapY0 >= 8);
                    CHECK(sh->frame.countInk(0, gapY0, sh->width, gapY0 + 6, t.bg, 10) == 0);   // nothing of this face spills into the gap below it
                    CHECK(sh->frame.countInk(0, sh->y[k], 3, sh->y[k] + sh->h[k], t.bg, 10) == 0);              // nor out of the left side
                    CHECK(sh->frame.countInk(sh->width - 3, sh->y[k], sh->width, sh->y[k] + sh->h[k], t.bg, 10) == 0);   // nor the right
                }
            }
            CHECK_EQ(live.h[0], 332);                                // the belt pager: 8 + 316 + 8
            CHECK(live.h[1] == 312 || live.h[1] == 280);   // the teleprinter: stacked windows below 420 px of machine, side by side above
            CHECK_EQ(empty.h[2], live.h[2]);                         // no reading does not change a face's height: the page does not jump when a plugin starts
            CHECK_EQ(empty.h[3], live.h[3]);
            CHECK_EQ(empty.h[4], live.h[4]);

            const int mid = width / 2;
            SEE((where + " pager lcd_ink live").c_str(), inBand(live, 0, t.lcd_ink, 64, 160, mid - 100, mid + 100));
            SEE((where + " pager lcd_ink empty").c_str(), inBand(empty, 0, t.lcd_ink, 64, 160, mid - 100, mid + 100));
            SEE((where + " tele paper_ink empty").c_str(), inBand(empty, 1, t.paper_ink, 8, 130, mid - 120, mid + 120, 8));
            // ---- PAGER ----
            {
                CHECK(inFace(live, 0, t.lcd) > 4000 && inFace(empty, 0, t.lcd) > 4000);    // the 4 x 20 glass is there with or without a page
                // inside the glass (rows 56..160, columns mid +- 100: clear of the bezel): a page's text is drawn, and with no page only the dimmed legend is
                CHECK(differIn(live, empty, 0, 0, 64, 160, mid - 100, mid + 100) > 300);
                CHECK(inBand(live, 0, t.lcd_ink, 64, 160, mid - 100, mid + 100) > 150);
                CHECK(inBand(empty, 0, t.lcd_ink, 64, 160, mid - 100, mid + 100) < inBand(live, 0, t.lcd_ink, 64, 160, mid - 100, mid + 100) / 3);
                CHECK(differIn(live, empty, 0, 0, 195, 250, mid - 110, mid + 110) > 250);   // the capcode on seven drums, blank and dark with no page
                CHECK(inFace(live, 0, t.lamp_amber, 8) > 12);                               // NEW: an unread page
                CHECK(inFace(empty, 0, t.lamp_amber, 8) == 0);
                CHECK(inFace(live, 0, t.lamp_green, 8) > 12);                               // SYNC: the plugin's LOCK
                CHECK(inFace(empty, 0, t.lamp_green, 8) == 0);
                CHECK(inFace(live, 0, t.lamp_red, 8) == 0);                                 // ALERT: nothing alerted
            }
            // ---- TELEPRINTER: the paper is the top 122 px + 8 ----
            {
                CHECK(inBand(live, 1, t.paper, 8, 130, mid - 120, mid + 120) > 4000 && inBand(empty, 1, t.paper, 8, 130, mid - 120, mid + 120) > 4000);   // the paper is there either way
                CHECK(inBand(live, 1, t.paper_ink, 8, 130, mid - 120, mid + 120, 8) > 60);              // the newest line in paper ink
                CHECK(inBand(empty, 1, t.paper_ink, 8, 130, mid - 120, mid + 120, 8) == 0);             // nothing printed: only the soft legend
                CHECK(differIn(live, empty, 1, 1, 130, live.h[1], 0, width) > 300);          // the machine: MODE and LINES glow only with a reading
                CHECK(inFace(live, 1, t.lamp_amber, 8) > 12 && inFace(empty, 1, t.lamp_amber, 8) == 0);
            }
            // ---- COUNTER ----
            {
                SEE((where + " counter tube-lit live").c_str(), inFace(live, 2, t.tube_lit, 8));
                CHECK(inFace(live, 2, t.tube_lit, 8) > 150);                                  // nine tubes (leading ones lit here: 145.500.012) and the unit
                CHECK(inFace(empty, 2, t.tube_lit, 8) == 0);                                  // NO READING: no tube is lit
                CHECK(inFace(empty, 2, t.tube_unlit, 8) > 100);                               // the nine are drawn as dark 8s, so the face keeps its shape
                CHECK(inFace(live, 2, t.lamp_green, 8) > 12 && inFace(empty, 2, t.lamp_green, 8) == 0);   // LOCK
            }
            // ---- RADIO ----
            {
                CHECK(inFace(live, 3, t.display_ink, 8) > 300);
                CHECK(inFace(empty, 3, t.display_ink, 8) == 0);                               // no reading: only the dimmed words and bars
                CHECK(inFace(live, 3, t.lamp_green, 8) > 24);                                 // SOUND and LOCK
                CHECK(inFace(empty, 3, t.lamp_green, 8) == 0);
                // THE SIGNAL METER (OB3, 0.99.121): the row is the face's last two display rows; its figure is the biggest ink on the display after the station
                {
                    const int h = live.h[3];
                    const int m0 = h - 82, m1 = h - 54;           // the meter row: 28 px, 4 px above the block / mode / bit-rate line
                    const int l0 = h - 50, l1 = h - 34;           // the block / mode / bit-rate line and the SNR note
                    const int bw = std::min(700, width - 24), bx = (width - bw) / 2, figW = bw < 420 ? 100 : 124;   // the figure's own box: right-aligned at the display's right edge less 12
                    const int figX0 = bx + bw - 14 - 12 - figW + 2, figX1 = bx + bw - 14 - 12 - 2;
                    const auto rows = [&](const Sheet& s, int x0, int x1) {   // rows of the meter band that hold any display ink
                        int n = 0;
                        for (int dy = m0; dy < m1; ++dy) { if (inBand(s, 3, t.display_ink, dy, dy + 1, x0, x1) > 0) { ++n; } }
                        return n;
                    };
                    Options so = o; so.live = true; so.simple = true; so.searching = true;
                    const Sheet searching = draw(so, in, hist);
                    Options no = o; no.live = true; no.simple = true; no.noLevel = true;
                    const Sheet nolevel = draw(no, in, hist);
                    const int meterLive = inBand(live, 3, t.display_ink, m0, m1, 0, width);
                    SEE((where + " radio meter ink locked").c_str(), meterLive);
                    SEE((where + " radio meter ink searching").c_str(), inBand(searching, 3, t.display_ink, m0, m1, 0, width));
                    CHECK(meterLive > 200);                                                          // the lit segments and the figure
                    CHECK(inBand(empty, 3, t.display_ink, m0, m1, 0, width) == 0);                   // no reading: no lit segment, the figure is "--" in the dim ink
                    CHECK(inBand(searching, 3, t.display_ink, m0, m1, 0, width) > 200);             // SEARCHING (no lock, no SNR): the level still shows
                    CHECK(inBand(searching, 3, t.display_ink, m0, m1, 0, width) * 10 > meterLive * 8);   // the same level, the same meter, lock or not
                    CHECK(inBand(nolevel, 3, t.display_ink, m0, m1, 0, width) == 0);               // not measured: dark, never a made-up figure
                    CHECK(rows(live, figX0, figX1) >= 11);                                           // the figure is big (a 12 px line of text is at most ~9 rows of ink)
                    CHECK(differIn(live, searching, 3, 3, l0, l1, width / 2, width) > 20);           // the SNR note exists only once locked
                    CHECK(differIn(searching, nolevel, 3, 3, m0, m1, 0, width) > 150);              // and "no level" differs from "searching" by the meter itself
                }
            }
            // ---- MORSE ----
            {
                CHECK(inFace(live, 4, t.paper, 6) > 3000 && inFace(empty, 4, t.paper, 6) > 3000);
                CHECK(differ(live, empty, 4, 4) > 1500);
                CHECK(inFace(live, 4, t.lamp_green, 8) > 12 && inFace(empty, 4, t.lamp_green, 8) == 0);   // LOCK
            }
            // ---- STRIP CHART ----
            {
                CHECK(inFace(live, 5, t.paper, 6) > 5000 && inFace(empty, 5, t.paper, 6) > 5000);
                CHECK(differ(live, empty, 5, 5) > 3000);
            }

            // ---- the same six kinds in EXPERT mode: the pager and teleprinter as they were, the four new kinds the generic readout ----
            CHECK_EQ(expert.h[0] == live.h[0] ? 1 : 0, 0);                                    // the old pager is not the new one's height
            for (int i = 0; i < 6; ++i) {
                CHECK(differ(live, expert, i, i) > 800);                                      // the switch changes the look of every face
            }
        }
    }

    // ---- an older program's view of the four new kinds: the generic readout. Expert draws kinds 9..12 through the same unknown-kind path as a kind from the future ----
    for (int like = 2; like <= 5; ++like) {
        Options o;
        o.simple = false;
        o.width = 472;
        o.probeKind = 99;
        o.probeLike = like;
        const Sheet s = draw(o, in, hist);
        CHECK_EQ(s.h[static_cast<std::size_t>(like)], s.h[6]);
        CHECK_EQ(differ(s, s, like, 6), 0);   // kind 9..12 in Expert is pixel for pixel what kind 99 is
        o.simple = true;
        const Sheet simple = draw(o, in, hist);
        CHECK(differ(simple, simple, like, 6) > 2000);   // in Simple it is not
    }

    // ---- THE WRONG FIGURE (OB3, 0.99.121): a counter fed 145500012.0 printed 145499993.089 in the generic readout, because the window did float arithmetic on a float copy.
    // The state now carries the text of each slot made from the 64-bit value, and the generic readout draws that text ----
    {
        const InstrumentState cs = stateOf(counter(), nullptr);
        CHECK_EQ(std::string(cs.figures->row_data(0)->data()), std::string("145500012"));
        CHECK_EQ(std::string(cs.figures->row_data(1)->data()), std::string("0.4"));
        CHECK_EQ(static_cast<int>(cs.figures->row_count()), 8);
        Options o;
        o.simple = false;
        o.width = 472;
        o.probeKind = 99;      // the generic readout (the unknown-kind path: what Expert uses for the four new kinds)
        o.probeLike = 2;
        const Sheet withFigures = draw(o, in, hist);
        o.noFigures = true;
        const Sheet old = draw(o, in, hist);
        SEE("generic readout figures vs float fallback (pixels)", differ(withFigures, old, 6, 6));
        CHECK(differ(withFigures, old, 6, 6) > 20);   // the text is drawn from the exact figure: the float fallback draws different digits
        CHECK_EQ(differ(withFigures, withFigures, 2, 6), 0);   // and Expert's counter is that same readout
    }

    // ---- the strip chart's STEP chip: the chip is what the card shows when the host says a step happened ----
    {
        Options o;
        o.width = 900;
        const Sheet with = draw(o, in, hist);
        o.step = false;
        const Sheet without = draw(o, in, hist);
        const int d = differ(with, without, 5, 5);
        SEE("step chip pixels", d);
        CHECK(d > 150 && d < 3000);
        const Tok tk = tokens(skinNamed(*const_cast<Sheet&>(with).ui, 0));
        CHECK(inFace(with, 5, tk.chip_warn_bg, 4) > 100);    // the chip's own pill is on the first card...
        CHECK(inFace(without, 5, tk.chip_warn_bg, 4) == 0);  // ...and only there when the host says a step happened

        // the counter face keeps its tubes dark by itself when it is told there is no reading, whatever digits it was handed
        Options q;
        q.width = 472;
        q.probeKind = 9;
        q.probeLike = 2;
        q.probeNoReading = true;
        const Sheet dark = draw(q, in, hist);
        CHECK(inFace(dark, 2, tk.tube_lit, 8) > 150);          // the real counter above, with its reading, is lit
        CHECK(inFace(dark, 6, tk.tube_lit, 8) == 0);           // the probe, same digits and no reading, is not
    }
#ifdef FOXSDR_OB1_TRANSLATIONS
    // ---- GERMAN-FIT: the whole sheet in German (the product's own bundled catalogue), live and with no reading, at 320 and 472 px in every skin ----
    // (the selected language is the process's, so every English sheet is drawn BEFORE the first German one)
    std::vector<Sheet> englishSheets;
    for (int skin = 0; skin < 6; ++skin) {
        for (const int width : {320, 472}) {
            Options o;
            o.skin = skin;
            o.width = width;
            englishSheets.push_back(draw(o, in, hist));
        }
    }
    for (int skin = 0; skin < 6; ++skin) {
        for (const int width : {320, 472}) {
            Options o;
            o.skin = skin;
            o.width = width;
            const Sheet& english = englishSheets[static_cast<std::size_t>(skin * 2 + (width == 320 ? 0 : 1))];
            o.lang = "de";
            const Sheet german = draw(o, in, hist);
            o.live = false;
            const Sheet germanEmpty = draw(o, in, hist);
            const Tok t = tokens(skinNamed(*const_cast<Sheet&>(german).ui, skin));
            if (picDir != nullptr) {
                german.frame.savePng(std::string(picDir) + "/" + kSkins[static_cast<std::size_t>(skin)] + "-" + std::to_string(width) + "-german.png");
                germanEmpty.frame.savePng(std::string(picDir) + "/" + kSkins[static_cast<std::size_t>(skin)] + "-" + std::to_string(width) + "-german-empty.png");
            }
            for (int i = 0; i < 6; ++i) {
                const std::size_t k = static_cast<std::size_t>(i);
                CHECK(differ(english, german, i, i) > 60);                   // the words really are German (every face carries words of its own)
                for (const Sheet* sh : {&german, &germanEmpty}) {
                    const int gapY0 = sh->y[k] + sh->h[k];
                    CHECK(sh->frame.countInk(0, gapY0, sh->width, gapY0 + 6, t.bg, 10) == 0);   // a longer word is elided in its own box: nothing spills below the face
                    CHECK(sh->frame.countInk(0, sh->y[k], 3, sh->y[k] + sh->h[k], t.bg, 10) == 0);
                    CHECK(sh->frame.countInk(sh->width - 3, sh->y[k], sh->width, sh->y[k] + sh->h[k], t.bg, 10) == 0);
                }
            }
            CHECK(german.h[0] == english.h[0] && german.h[1] == english.h[1] && german.h[3] == english.h[3] && german.h[4] == english.h[4]);   // German changes no height but the strip's notes may wrap
        }
    }
#endif

    // ---- a long station name in other scripts: elided inside the display, nothing beyond its glass ----
    for (const int width : {320, 472}) {
        Options o;
        o.skin = 0;
        o.width = width;
        o.station = "\xD0\xA0\xD0\xB0\xD0\xB4\xD0\xB8\xD0\xBE \xD0\xA4\xD0\xBE\xD0\xBA\xD1\x81 \xC2\xB7 \xCE\x95\xCE\x9B\xCE\x9B\xCE\x97\xCE\x9D\xCE\x99\xCE\x9A\xCE\x9F \xCE\xA1\xCE\x91\xCE\x94\xCE\x99\xCE\x9F\xCE\xA6\xCE\xA9\xCE\x9D\xCE\x9F \xC2\xB7 \xD0\x94\xD0\xBB\xD0\xB8\xD0\xBD\xD0\xBD\xD0\xBE\xD0\xB5 \xD0\xBD\xD0\xB0\xD0\xB7\xD0\xB2\xD0\xB0\xD0\xBD\xD0\xB8\xD0\xB5 \xD1\x81\xD1\x82\xD0\xB0\xD0\xBD\xD1\x86\xD0\xB8\xD0\xB8";   // Cyrillic and Greek, as UTF-8 bytes
        const Sheet s = draw(o, in, hist);
        const Tok t = tokens(skinNamed(*const_cast<Sheet&>(s).ui, 0));
        if (picDir != nullptr) { s.frame.savePng(std::string(picDir) + "/workbench-" + std::to_string(width) + "-longname.png"); }
        CHECK(inBand(s, 3, t.display_ink, 70, 104, 90, width - 30, 8) > 100);                  // the name is drawn (Cyrillic and Greek)
        CHECK(s.frame.countNear(width - 24, s.y[3], width, s.y[3] + s.h[3], t.display_ink, 8) == 0);   // ...and stops inside the glass: nothing in the last 24 px of the face
        CHECK(s.h[3] == 218 || s.h[3] == 232);                                                // a long name does not change the face's height
    }
    return testSummary("test_slint_object_faces");
}
