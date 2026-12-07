// THE RADIO PANES' 3D SURFACE (src/slint/panewf3d_logic.hpp, 0.99.118 fix: "in side by side and 2 x 2 there is no switch and no 3D"): each pane that shows a waterfall can show it as the 3D SURFACE,
// one pane on 3D while another stays 2D, each surface drawn from ITS OWN radio. Held here against synthetic sources, no Slint, no engine, no window:
//   - the choices are per slot and survive the text the interface half keeps them in;
//   - two panes fed two different spectra paint two different surfaces, and each equals the surface a pane alone with that source paints (and differs from the other's);
//   - a pane that is not on screen holds nothing (its history is freed), a pane that comes back starts empty (no stale surface of another radio), a push to a slot that is not live is dropped;
//   - the memory of a pane is bounded (rows, bytes), and the frame time and memory of 1, 2 and 4 panes on 3D are printed for the record.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "test_check.hpp"
#include "panewf3d_logic.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace foxsdr::slintview3d;
namespace s3 = foxsdr::scene3d;

namespace {

double nowMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// a synthetic radio: a floor with one carrier at `where` (a fraction of the window) and a second, weaker one at `where2`
std::vector<float> spectrum(std::size_t n, double where, double where2, float peakDb) {
    std::vector<float> v(n, -105.0f);
    for (std::size_t i = 0; i < n; ++i) {
        const double x = static_cast<double>(i) / static_cast<double>(n);
        v[i] = std::max(v[i], static_cast<float>(peakDb - 4000.0 * (x - where) * (x - where)));
        v[i] = std::max(v[i], static_cast<float>(peakDb - 25.0 - 4000.0 * (x - where2) * (x - where2)));
    }
    return v;
}

constexpr std::uint64_t kKey = 77;
constexpr std::int64_t kStart = 100000;

void feed(PaneWf3dBank& b, int slot, const std::vector<float>& s, int frames, std::int64_t t0 = kStart) {
    for (int i = 0; i < frames; ++i) { b.push(slot, t0 + i * 40, s.data(), s.size(), kKey); }   // 25 frames a second
}

PaneFrame frameAt(std::int64_t nowMsV) {
    PaneFrame f;
    f.running = true;
    f.dbMin = -110.0;
    f.dbMax = 0.0;
    f.centreHz = 145.5e6;
    f.spanHz = 2.4e6;
    f.tunedHz = 145.5e6;
    f.nowMs = nowMsV;
    return f;
}

struct Pic {
    std::vector<s3::Rgba> px;
    int w = 0, h = 0;
    bool painted = false;
    bool hasData = false;
};

Pic paint(PaneWf3dBank& b, int slot, const PaneFrame& f) {
    Pic p;
    const auto r = b.paintIfChanged(slot, f, [&](int w, int h) { p.w = w; p.h = h; p.px.assign(static_cast<std::size_t>(w * h), s3::Rgba{0, 0, 0, 0}); return p.px.data(); });
    p.painted = r.has_value();
    p.hasData = r && r->hasData;
    return p;
}

std::size_t differing(const Pic& a, const Pic& b) {
    if (a.px.size() != b.px.size()) { return a.px.size() + b.px.size(); }
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.px.size(); ++i) { n += std::memcmp(&a.px[i], &b.px[i], sizeof(s3::Rgba)) != 0 ? 1u : 0u; }
    return n;
}

std::array<bool, kPaneSlots> slots(std::initializer_list<int> on) {
    std::array<bool, kPaneSlots> a{};
    for (int i : on) { a[static_cast<std::size_t>(i)] = true; }
    return a;
}

void testChoicesAndText() {
    PaneWf3dBank b;
    CHECK(!b.choice(0).on && b.choice(0).depth == 1);   // the 2D waterfall and 60 s are the default, as in the single view
    b.setChoice(1, {true, 2});
    b.setChoice(3, {true, 0});
    CHECK(!b.choice(0).on && b.choice(1).on && b.choice(1).depth == 2 && !b.choice(2).on && b.choice(3).on && b.choice(3).depth == 0);   // per slot: one pane 3D, another 2D, at the same time
    b.setChoice(-1, {true, 1});
    b.setChoice(99, {true, 1});
    CHECK(b.choice(-1) == PaneChoice{} && b.choice(99) == PaneChoice{});
    b.setChoice(2, {false, 9});
    CHECK(b.choice(2).depth == 2);   // clamped
    // the text the interface half keeps
    b.setChoice(2, {false, 1});
    const std::string t = encodePaneChoices(b.choices());
    CHECK(t == "15131111");
    const auto back = decodePaneChoices(t);
    CHECK(back[1].on && back[1].depth == 2 && back[3].on && back[3].depth == 0 && !back[0].on && back[0].depth == 1);
    CHECK(encodePaneChoices(PaneWf3dBank().choices()).empty());      // nothing to keep when every pane is the default
    const auto lenient = decodePaneChoices("4x9");
    CHECK(lenient[0].on && lenient[0].depth == 1 && !lenient[1].on && lenient[1].depth == 1 && !lenient[2].on && lenient[2].depth == 1);   // a bad character is the default
    CHECK(decodePaneChoices("").size() == static_cast<std::size_t>(kPaneSlots));
    CHECK(decodePaneChoices("4444444444444444")[7].on);     // longer than eight is cut, not an overrun
    // a camera is per pane too
    s3::Camera c = b.camera(1);
    c.azimuthDeg = 40.0f;
    b.setCamera(1, c);
    CHECK(b.camera(1).azimuthDeg == 40.0f && b.camera(0).azimuthDeg == waterfall3dDefaultCamera().azimuthDeg);
    b.resetCamera(1);
    CHECK(b.camera(1).azimuthDeg == waterfall3dDefaultCamera().azimuthDeg);
}

void testTwoSourcesTwoSurfaces() {
    const std::vector<float> A = spectrum(4096, 0.25, 0.80, -30.0f);
    const std::vector<float> B = spectrum(4096, 0.70, 0.15, -45.0f);
    PaneWf3dBank both;
    both.onScreen(slots({0, 1}));
    both.setChoice(0, {true, 1});
    both.setChoice(1, {true, 1});
    both.setWellSize(0, 420, 200);
    both.setWellSize(1, 420, 200);
    feed(both, 0, A, 400);   // 16 s of radio 1's frames ...
    feed(both, 1, B, 400);   // ... and of radio 2's, a different spectrum
    CHECK(both.historyRows(0) == 400u && both.historyRows(1) == 400u);
    const std::int64_t now = kStart + 400 * 40;
    const PaneFrame f = frameAt(now);
    const Pic pa = paint(both, 0, f);
    const Pic pb = paint(both, 1, f);
    CHECK(pa.painted && pb.painted && pa.hasData && pb.hasData);
    CHECK(pa.w == 420 && pa.h == 200);
    // the two surfaces differ, a lot
    CHECK(differing(pa, pb) > 2000u);
    // each is the surface of its own source: a pane ALONE fed with only that source, same choices and camera, paints the same picture, pixel for pixel; the other source's does not
    PaneWf3dBank refA, refB;
    for (PaneWf3dBank* r : {&refA, &refB}) { r->onScreen(slots({0})); r->setChoice(0, {true, 1}); r->setWellSize(0, 420, 200); }
    feed(refA, 0, A, 400);
    feed(refB, 0, B, 400);
    const Pic ra = paint(refA, 0, f), rb = paint(refB, 0, f);
    CHECK(differing(pa, ra) == 0u);
    CHECK(differing(pb, rb) == 0u);
    CHECK(differing(pa, rb) > 2000u);
    CHECK(differing(pb, ra) > 2000u);
    // each pane's own colour range and window are its own: a different dB range on pane 1 changes pane 1's picture only
    PaneFrame f2 = f;
    f2.dbMin = -90.0;
    const Pic pa2 = paint(both, 0, f);       // unchanged: not repainted
    const Pic pb2 = paint(both, 1, f2);
    CHECK(!pa2.painted);
    CHECK(pb2.painted && differing(pb2, pb) > 200u);
    // one pane on 2D while the other is on 3D: the 2D one paints nothing
    both.setChoice(0, {false, 1});
    CHECK(!paint(both, 0, frameAt(now + 1000)).painted);
    CHECK(paint(both, 1, frameAt(now + 1000)).painted);
    // the camera of one pane moves that pane's picture only
    both.setChoice(0, {true, 1});
    const PaneFrame f3 = frameAt(now + 2000);
    const Pic before0 = paint(both, 0, f3);
    const Pic before1 = paint(both, 1, f3);
    s3::Camera c = both.camera(1);
    c.azimuthDeg = 35.0f;
    c.elevationDeg = 60.0f;
    both.setCamera(1, c);
    const Pic after0 = paint(both, 0, f3);
    const Pic after1 = paint(both, 1, f3);
    CHECK(!after0.painted);
    CHECK(after1.painted && differing(after1, before1) > 1000u);
    CHECK(before0.painted);
}

void testLifetime() {
    const std::vector<float> A = spectrum(2048, 0.3, 0.6, -30.0f), B = spectrum(2048, 0.8, 0.2, -40.0f);
    PaneWf3dBank b;
    // a push to a slot that is not on screen is dropped, and nothing is held for it
    feed(b, 2, A, 50);
    CHECK(!b.live(2) && b.historyRows(2) == 0u && b.bytesHeld(2) == 0u && b.liveCount() == 0u);
    b.setChoice(2, {true, 1});
    CHECK(!paint(b, 2, frameAt(kStart + 5000)).painted);   // a pane with no radio paints nothing
    // on screen: live, holds a history
    b.onScreen(slots({0, 2}));
    CHECK(b.live(0) && b.live(2) && !b.live(1) && b.liveCount() == 2u);
    feed(b, 2, A, 100);
    CHECK(b.historyRows(2) == 100u && b.bytesHeld(2) > 0u);
    const Pic first = paint(b, 2, frameAt(kStart + 4000));
    CHECK(first.painted && first.hasData);
    // the pane is closed (its radio removed) or the layout goes back to One: everything it held is freed
    b.onScreen(slots({0}));
    CHECK(!b.live(2) && b.historyRows(2) == 0u && b.bytesHeld(2) == 0u && b.liveCount() == 1u);
    CHECK(!paint(b, 2, frameAt(kStart + 4000)).painted);
    // the slot comes back, now another radio's: it starts EMPTY, so no surface of the old radio is drawn (and the choice is kept)
    b.onScreen(slots({0, 2}));
    CHECK(b.choice(2).on && b.historyRows(2) == 0u);
    const Pic fresh = paint(b, 2, frameAt(kStart + 4000));
    CHECK(fresh.painted && !fresh.hasData);
    feed(b, 2, B, 100, kStart + 10000);
    PaneWf3dBank refB;
    refB.onScreen(slots({2}));
    refB.setChoice(2, {true, 1});
    feed(refB, 2, B, 100, kStart + 10000);
    const Pic nowB = paint(b, 2, frameAt(kStart + 14000)), refPicB = paint(refB, 2, frameAt(kStart + 14000));
    CHECK(nowB.hasData && differing(nowB, refPicB) == 0u);
    CHECK(differing(nowB, first) > 500u);
    // a radio that stops: its last row ages out, the picture is refreshed once a second and says there is no data once the rows are older than the depth
    const Pic stopped = paint(b, 2, [&] { PaneFrame f = frameAt(kStart + 10000 + 100 * 40 + 200000); f.running = false; return f; }());
    CHECK(stopped.painted && !stopped.hasData);
    // all panes gone: nothing is held at all
    b.onScreen(slots({}));
    CHECK(b.liveCount() == 0u && b.historyRows(0) == 0u);
}

void testBounded() {
    const std::vector<float> A = spectrum(4096, 0.5, 0.2, -30.0f);
    PaneWf3dBank b;
    b.onScreen(slots({0, 1, 2, 3}));
    for (int s = 0; s < 4; ++s) { b.setChoice(s, {true, 2}); b.setWellSize(s, 5000, 5000); }
    int w = 0, h = 0;
    b.renderSize(0, w, h);
    CHECK(w == kPaneMaxW && h == kPaneMaxH);   // a huge well is painted at the limit
    b.setWellSize(0, 10, 10);
    b.renderSize(0, w, h);
    CHECK(w == kPaneDefaultW && h == kPaneDefaultH);   // "not reported yet"
    // 1 kHz of frames for 200 s: the history holds its cap, not 200 000 rows
    for (int s = 0; s < 4; ++s) { for (int i = 0; i < 200000; i += 7) { b.push(s, kStart + i, A.data(), A.size(), kKey); } }
    std::size_t total = 0;
    for (int s = 0; s < 4; ++s) {
        CHECK(b.historyRows(s) <= kWf3dMaxRows);
        total += b.bytesHeld(s);
    }
    const std::size_t perHistory = kWf3dMaxRows * (sizeof(float) * kWf3dStoreCols + sizeof(std::int64_t));
    std::printf("      bound: one history <= %zu rows = %.2f MB; four panes hold %.2f MB (histories + grids + depth buffers)\n", kWf3dMaxRows, perHistory / 1048576.0, total / 1048576.0);
    CHECK(total < 4 * (perHistory + 8u * 1024u * 1024u));
}

// THE COST, printed and never asserted (a loaded PC would make a speed check a flake): the frame time of 1, 2 and 4 panes all on 3D, each at the size of its well in a 1440 x 900 window
// (2 x 2: 556 x 134 under the strip; side by side: 704 x 360), best of several rounds, and the memory they hold.
void testCost() {
    struct Layout { const char* name; int panes; int w, h; };
    const Layout layouts[] = {{"one pane  (side by side, well 704 x 360)", 1, 704, 360}, {"two panes (side by side, well 704 x 360)", 2, 704, 360}, {"four panes (2 x 2, well 556 x 134)", 4, 556, 134}, {"four panes (2 x 2, well 556 x 220)", 4, 556, 220}, {"four panes (2 x 2 in a 4K window, well 1280 x 500)", 4, 1280, 500}};
    for (const Layout& L : layouts) {
        PaneWf3dBank b;
        std::array<bool, kPaneSlots> on{};
        for (int s = 0; s < L.panes; ++s) { on[static_cast<std::size_t>(s)] = true; b.setChoice(s, {true, 1}); b.setWellSize(s, L.w, L.h); }
        b.onScreen(on);
        std::vector<std::vector<float>> src;
        for (int s = 0; s < L.panes; ++s) { src.push_back(spectrum(4096, 0.2 + 0.2 * s, 0.9 - 0.1 * s, -30.0f - 4.0f * s)); }
        std::int64_t t = kStart;
        for (int i = 0; i < 1500; ++i) { for (int s = 0; s < L.panes; ++s) { b.push(s, t, src[static_cast<std::size_t>(s)].data(), 4096, kKey); } t += 40; }   // 60 s at 25 frames a second
        std::vector<std::vector<s3::Rgba>> bufs(static_cast<std::size_t>(L.panes));
        double bestRound = 1e9, worstRound = 0.0;
        for (int round = 0; round < 12; ++round) {
            t += 40;
            for (int s = 0; s < L.panes; ++s) { b.push(s, t, src[static_cast<std::size_t>(s)].data(), 4096, kKey); }   // a new row: every pane repaints
            const double t0 = nowMs();
            for (int s = 0; s < L.panes; ++s) {
                const auto r = b.paintIfChanged(s, frameAt(t), [&](int w, int h) { auto& v = bufs[static_cast<std::size_t>(s)]; v.assign(static_cast<std::size_t>(w * h), s3::Rgba{0, 0, 0, 0}); return v.data(); });
                CHECK(r.has_value() && r->hasData);
            }
            const double ms = nowMs() - t0;
            bestRound = std::min(bestRound, ms);
            worstRound = std::max(worstRound, ms);
        }
        std::size_t bytes = 0, rows = 0;
        for (int s = 0; s < L.panes; ++s) { bytes += b.bytesHeld(s); rows += b.historyRows(s); }
        std::printf("      3D panes frame time: %s: all panes repainted in best %.2f ms (worst %.2f ms); history %zu rows, memory held %.2f MB\n", L.name, bestRound, worstRound, rows, bytes / 1048576.0);
    }
}

}  // namespace

int main() {
    testChoicesAndText();
    testTwoSourcesTwoSurfaces();
    testLifetime();
    testBounded();
    testCost();
    return testSummary("test_slint_host_panewf3d");
}
