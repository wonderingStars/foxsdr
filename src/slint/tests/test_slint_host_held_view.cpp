// WHAT IS HELD BELONGS TO A FREQUENCY (0.99.122, lane WF1, job held-peaks). Found by lane PI1, in the released 0.99.121 too: with two test signals, three zoom-ins and Full span left eight peaks
// on the screen, because the held traces were kept by screen column and never heard that the view had moved. Here: two signals, then zoom, pan, retune and back, and the peaks are counted.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "../host_logic.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace foxsdr::slinthost;

static int checks = 0, failures = 0;
#define CHECKV(cond, ...) do { ++checks; if (!(cond)) { ++failures; std::printf("FAIL %s:%d  %s\n      ", __FILE__, __LINE__, #cond); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

namespace {

constexpr std::uint32_t W = 1000, H = 200;
constexpr double kMin = -100, kMax = 0, kBinHz = 1000.0, kA = 99.6e6, kB = 100.5e6;
const Rgba kLive{0x7a, 0xd7, 0xff, 255}, kHeld{0xff, 0x9f, 0x43, 255}, kAvg{0xf1, 0xea, 0xd6, 255};

struct View { double lo, hi; };

// the bins a radio would hand over for this view: a floor, and each signal 5 kHz wide where it really is
std::vector<float> air(View v, bool a = true, bool b = true) {
    std::vector<float> bins(static_cast<std::size_t>(std::llround((v.hi - v.lo) / kBinHz)), -90.0f);
    for (std::size_t i = 0; i < bins.size(); ++i) {
        const double hz = v.lo + (static_cast<double>(i) + 0.5) * kBinHz;
        if ((a && std::fabs(hz - kA) < 2500.0) || (b && std::fabs(hz - kB) < 2500.0)) { bins[i] = -20.0f; }
    }
    return bins;
}

struct Screen {
    std::vector<Rgba> px = std::vector<Rgba>(W * H);
    TraceState st;
    TraceMode mode;
    explicit Screen(TraceMode m) : mode(m) {}
    void paint(View v, int frames = 1, bool a = true, bool b = true) {
        const std::vector<float> bins = air(v, a, b);
        for (int i = 0; i < frames; ++i) { paintTrace(px.data(), W, H, bins.data(), bins.size(), kMin, kMax, st, mode, kLive, kHeld, kAvg, v.lo, v.hi); }
    }
    const std::vector<float>& held() const { return mode == TraceMode::PeakHold ? st.peak : mode == TraceMode::MinHold ? st.minHold : st.average; }
};

// the frequencies at which the held line stands well above the floor (one figure for each separate run of columns)
std::vector<double> peaks(const std::vector<float>& held, View v) {
    std::vector<double> out;
    std::size_t x = 0;
    while (x < held.size()) {
        if (held[x] > -50.0f && held[x] < 100.0f) {
            std::size_t e = x;
            while (e + 1 < held.size() && held[e + 1] > -50.0f && held[e + 1] < 100.0f) { ++e; }
            out.push_back(v.lo + (static_cast<double>(x + e) / 2.0 + 0.5) / static_cast<double>(held.size()) * (v.hi - v.lo));
            x = e + 1;
        } else {
            ++x;
        }
    }
    return out;
}

bool at(const std::vector<double>& got, std::initializer_list<double> want, View v) {
    if (got.size() != want.size()) { return false; }
    const double tol = 3.0 * (v.hi - v.lo) / W + 3000.0;
    std::size_t i = 0;
    for (double hz : want) { if (std::fabs(got[i++] - hz) > tol) { return false; } }
    return true;
}

const View kFull{99.0e6, 101.0e6}, kZoom{100.2e6, 100.7e6}, kPan{100.3e6, 100.8e6}, kRetuned{99.4e6, 101.4e6};

void held(TraceMode mode, const char* name) {
    Screen s(mode);
    const auto say = [&](View v) { static char buf[200]; const auto p = peaks(s.held(), v); std::snprintf(buf, sizeof(buf), "%s: %zu peaks, first %.3f last %.3f MHz", name, p.size(), p.empty() ? 0.0 : p.front() / 1e6, p.empty() ? 0.0 : p.back() / 1e6); return buf; };
    s.paint(kFull, 30);
    CHECKV(at(peaks(s.held(), kFull), {kA, kB}, kFull), "%s", say(kFull));
    s.paint(kZoom);   // zoom in: only B is in it
    CHECKV(at(peaks(s.held(), kZoom), {kB}, kZoom), "zoomed %s", say(kZoom));
    s.paint(kPan);    // pan
    CHECKV(at(peaks(s.held(), kPan), {kB}, kPan), "panned %s", say(kPan));
    s.paint(kFull);   // Full span: both, where they are, and nothing else
    CHECKV(at(peaks(s.held(), kFull), {kA, kB}, kFull), "full again %s", say(kFull));
    s.paint(kRetuned);
    CHECKV(at(peaks(s.held(), kRetuned), {kA, kB}, kRetuned), "retuned %s", say(kRetuned));
}

}  // namespace

int main() {
    held(TraceMode::PeakHold, "peak hold");
    held(TraceMode::Average, "average");
    held(TraceMode::MinHold, "min hold");

    // peak hold still HOLDS through a view change: a signal that has stopped is still shown where it was, after zoom and back
    {
        Screen s(TraceMode::PeakHold);
        s.paint(kFull, 5);
        s.paint(kZoom, 3, true, false);
        s.paint(kFull, 3, false, false);
        const auto p = peaks(s.held(), kFull);
        CHECKV(at(p, {kA, kB}, kFull), "after the signals stopped: %zu peaks", p.size());
    }
    // a view that does not move changes nothing: the line held is the line today's code holds
    {
        Screen with(TraceMode::PeakHold), without(TraceMode::PeakHold);
        const std::vector<float> one = air(kFull), none = air(kFull, false, false);
        with.paint(kFull, 2);
        with.paint(kFull, 2, false, false);
        for (const std::vector<float>* b : {&one, &one, &none, &none}) { paintTrace(without.px.data(), W, H, b->data(), b->size(), kMin, kMax, without.st, TraceMode::PeakHold, kLive, kHeld, kAvg); }
        CHECKV(with.st.peak == without.st.peak, "static view differs");
    }
    // another bin width (the sample rate changed): it starts again, nothing from before is left
    {
        Screen s(TraceMode::PeakHold);
        s.paint(kFull, 5);
        const std::vector<float> coarse(500, -90.0f);
        paintTrace(s.px.data(), W, H, coarse.data(), coarse.size(), kMin, kMax, s.st, TraceMode::PeakHold, kLive, kHeld, kAvg, 99.0e6, 101.0e6);
        CHECKV(peaks(s.st.peak, kFull).empty(), "%zu peaks survive a new bin width", peaks(s.st.peak, kFull).size());
    }
    // persistence: the glow of the old view does not stay at its old columns
    {
        Screen s(TraceMode::Persistence);
        s.paint(kFull, 30);
        const std::size_t column = static_cast<std::size_t>((kB - kFull.lo) / (kFull.hi - kFull.lo) * W);
        const int row = static_cast<int>(0.2 * (H - 1));   // -20 dB
        const auto lit = [&](std::size_t x) { float v = 0.0f; for (int y = row - 3; y <= row + 3; ++y) { for (std::size_t dx = x - 4; dx <= x + 4; ++dx) { v = std::max(v, s.st.density[static_cast<std::size_t>(y) * W + dx]); } } return v; };
        CHECKV(lit(column) > 1.0f, "no glow where the signal is: %g", lit(column));
        s.paint(kZoom);
        CHECKV(lit(column) < 0.5f, "the old view's glow is still there: %g", lit(column));
    }
    // THE WATERFALL'S HISTORY. A line is painted into the top row, then kept with its frequencies, as the window does it.
    {
        const Rgba fill{6, 7, 10, 255}, bright{250, 200, 40, 255}, dim{20, 40, 80, 255};
        const std::uint32_t h = 3;
        const auto colOf = [](View v, double hz) { return static_cast<std::size_t>((hz - v.lo) / (v.hi - v.lo) * W); };
        const auto make = [&](WaterfallHistory& hist) {
            std::vector<Rgba> p(static_cast<std::size_t>(W) * h, fill);
            for (std::uint32_t n = 0; n < h; ++n) {
                std::memmove(p.data() + W, p.data(), sizeof(Rgba) * W * (h - 1));
                std::fill(p.begin(), p.begin() + W, dim);
                p[colOf(kFull, kB)] = bright;
                p[colOf(kFull, 99.3e6)] = bright;
                keepRow(hist, p.data(), W, h, kFull.lo, kFull.hi);
            }
            return p;
        };
        const auto brights = [&](const std::vector<Rgba>& p, View v, std::uint32_t y) { std::vector<double> out; for (std::size_t x = 0; x < W; ++x) { if (p[y * W + x].r == bright.r && (x == 0 || p[y * W + x - 1].r != bright.r)) { std::size_t e = x; while (e + 1 < W && p[y * W + e + 1].r == bright.r) { ++e; } out.push_back(v.lo + (static_cast<double>(x + e) / 2.0 + 0.5) / W * (v.hi - v.lo)); } } return out; };
        const auto show = [&](WaterfallHistory& hist, std::vector<Rgba>& p, View v) { return showRows(hist, p.data(), W, h, v.lo, v.hi, fill); };
        WaterfallHistory hist;
        std::vector<Rgba> p = make(hist);
        CHECKV(!show(hist, p, kFull), "a view that does not move was redrawn");
        show(hist, p, kZoom);
        for (std::uint32_t y = 0; y < h; ++y) { const auto b = brights(p, kZoom, y); CHECKV(b.size() == 1 && std::fabs(b[0] - kB) < 1500.0, "zoomed row %u: %zu lines, first %.4f", y, b.size(), b.empty() ? 0.0 : b[0] / 1e6); }
        show(hist, p, kFull);
        { const auto b = brights(p, kFull, 1); CHECKV(b.size() == 2 && std::fabs(b[1] - kB) < 2000.0 && std::fabs(b[0] - 99.3e6) < 2000.0, "Full span after a zoom: %zu lines", b.size()); }
        show(hist, p, kRetuned);
        { const auto b = brights(p, kRetuned, 0); CHECKV(b.size() == 1 && std::fabs(b[0] - kB) < 2000.0, "retuned (99.3 MHz is now outside): %zu lines", b.size()); }
        CHECKV(p[W - 1].r == fill.r, "beyond what was heard is not blank");
        show(hist, p, View{90.007e6, 110.007e6});   // ten columns to one, the lines in the middle of their group of ten
        CHECKV(brights(p, View{90.007e6, 110.007e6}, 0).size() == 2, "a one-column line is lost when zoomed far out: %zu lines", brights(p, View{90.007e6, 110.007e6}, 0).size());

        // MAIN's check 1: 200 small steps right and 200 back (0.3, 0.7 and 1.4 columns each), and zooming in and out ten times. The old line stays within a pixel of its frequency throughout.
        const double col = (kFull.hi - kFull.lo) / W;
        for (const double step : {0.3, 0.7, 1.4}) {
            WaterfallHistory s;
            std::vector<Rgba> q = make(s);
            View v = kFull;
            double worst = 0.0;
            const auto off = [&](View now) { const auto b = brights(q, now, 0); double best = 1.0e12; for (double hz : b) { best = std::min(best, std::fabs(hz - kB)); } return best / ((now.hi - now.lo) / W); };
            for (int i = 0; i < 400; ++i) {
                const double d = (i < 200 ? step : -step) * col * (step > 1.0 ? 0.5 : 1.0);   // the widest stays in view
                v.lo += d; v.hi += d;
                show(s, q, v);
                if (kB > v.lo && kB < v.hi) { worst = std::max(worst, off(v)); }
            }
            show(s, q, kFull);
            CHECKV(worst <= 1.01 && off(kFull) <= 0.51, "steps of %.1f columns: worst %.2f pixels, at the end %.2f", step, worst, off(kFull));
        }
        {
            WaterfallHistory s;
            std::vector<Rgba> q = make(s);
            View v = kFull;
            for (int i = 0; i < 10; ++i) {
                for (const double f : {0.8, 0.8, 0.8, 1.25, 1.25, 1.25}) { const double mid = kB - 0.137 * (v.hi - v.lo), lo = mid - (mid - v.lo) * f, hi = mid + (v.hi - mid) * f; v = {lo, hi}; show(s, q, v); }
            }
            show(s, q, kFull);
            const auto b = brights(q, kFull, 0);
            CHECKV(b.size() == 2 && std::fabs(b[1] - kB) <= col, "after ten zooms in and out: %zu lines, %.2f pixels out", b.size(), b.size() < 2 ? -1.0 : std::fabs(b[1] - kB) / col);
        }
    }
    // MAIN's check 1 for the held lines: 200 small retunes one way and 200 back, the signals stay where they are and no third one appears
    for (const TraceMode mode : {TraceMode::PeakHold, TraceMode::Average}) {
        Screen s(mode);
        View v = kFull;
        s.paint(v, 3);
        for (int i = 0; i < 400; ++i) { const double d = i < 200 ? 370.0 : -370.0; v.lo += d; v.hi += d; s.paint(v); }
        const auto p = peaks(s.held(), v);
        CHECKV(at(p, {kA, kB}, v), "after 400 small retunes: %zu peaks, first %.4f last %.4f", p.size(), p.empty() ? 0.0 : p.front() / 1e6, p.empty() ? 0.0 : p.back() / 1e6);
    }
    // MAIN's check 2: the time one redraw takes, 1920 wide, 700 lines of history, every line from another tuning (the worst case: no mapping can be used twice)
    {
        const std::uint32_t w = 1920, h = 700;
        const Rgba fill{6, 7, 10, 255};
        for (const bool distinct : {false, true}) {
            WaterfallHistory s;
            std::vector<Rgba> p(static_cast<std::size_t>(w) * h, fill);
            for (std::uint32_t n = 0; n < h; ++n) { const double o = distinct ? 1000.0 * n : 0.0; keepRow(s, p.data(), w, h, 99.0e6 + o, 101.0e6 + o); }
            for (const double width : {2.0e6, 0.25e6, 16.0e6}) {
                std::vector<double> ms;
                for (int i = 0; i < 21; ++i) {
                    const double lo = 100.0e6 - width / 2.0 + 5000.0 * (i + 1);
                    const auto t0 = std::chrono::steady_clock::now();
                    (void)showRows(s, p.data(), w, h, lo, lo + width, fill);
                    ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
                std::sort(ms.begin(), ms.end());
                std::printf("redraw 1920x700, %s, %.2f MHz wide: median %.2f ms, worst %.2f ms\n", distinct ? "every line another tuning" : "one tuning", width / 1e6, ms[10], ms.back());
                CHECKV(ms[10] < 16.0, "median %.1f ms", ms[10]);
            }
        }
    }
    std::printf("test_slint_host_held_view: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
