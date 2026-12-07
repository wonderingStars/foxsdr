// panewf3d_logic.cpp - see panewf3d_logic.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "panewf3d_logic.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace foxsdr::slintview3d {

namespace {

bool okSlot(int s) { return s >= 0 && s < kPaneSlots; }
std::size_t idx(int s) { return static_cast<std::size_t>(s); }

std::string numSig(double v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.4f|", v);
    return b;
}

double nowMsReal() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

}  // namespace

std::string encodePaneChoices(const std::array<PaneChoice, kPaneSlots>& c) {
    std::string s;
    bool any = false;
    for (const PaneChoice& p : c) {
        const int depth = std::clamp(p.depth, 0, 2);
        s += static_cast<char>('0' + (p.on ? 3 : 0) + depth);
        if (p.on || depth != 1) { any = true; }
    }
    return any ? s : std::string();
}

std::array<PaneChoice, kPaneSlots> decodePaneChoices(const std::string& text) {
    std::array<PaneChoice, kPaneSlots> out{};
    for (std::size_t i = 0; i < out.size() && i < text.size(); ++i) {
        const int v = text[i] - '0';
        if (v < 0 || v > 5) { continue; }
        out[i].on = v >= 3;
        out[i].depth = v % 3;
    }
    return out;
}

struct PaneWf3dBank::Run {
    WaterfallHistory history;
    scene3d::Scene scene;
    std::vector<float> grid;
    std::string sig;
    std::int64_t lastPushMs = 0;
    int w = 0, h = 0;
    std::size_t paints = 0, realRows = 0, triangles = 0, pixels = 0;
    double worstMs = 0.0;
};

PaneWf3dBank::PaneWf3dBank() {
    for (int i = 0; i < kPaneSlots; ++i) {
        camera_[idx(i)] = waterfall3dDefaultCamera();
        wellW_[idx(i)] = 0;
        wellH_[idx(i)] = 0;
    }
}
PaneWf3dBank::~PaneWf3dBank() = default;

PaneChoice PaneWf3dBank::choice(int slot) const { return okSlot(slot) ? choice_[idx(slot)] : PaneChoice{}; }

void PaneWf3dBank::setChoice(int slot, PaneChoice c) {
    if (!okSlot(slot)) { return; }
    c.depth = std::clamp(c.depth, 0, 2);
    choice_[idx(slot)] = c;
    if (run_[idx(slot)]) { run_[idx(slot)]->sig.clear(); }
}

void PaneWf3dBank::setChoices(const std::array<PaneChoice, kPaneSlots>& c) {
    for (int i = 0; i < kPaneSlots; ++i) { setChoice(i, c[idx(i)]); }
}

scene3d::Camera PaneWf3dBank::camera(int slot) const { return okSlot(slot) ? camera_[idx(slot)] : waterfall3dDefaultCamera(); }

void PaneWf3dBank::setCamera(int slot, const scene3d::Camera& c) {
    if (!okSlot(slot)) { return; }
    camera_[idx(slot)] = scene3d::clamped(c);
}

void PaneWf3dBank::resetCamera(int slot) {
    if (okSlot(slot)) { camera_[idx(slot)] = waterfall3dDefaultCamera(); }
}

void PaneWf3dBank::setWellSize(int slot, int w, int h) {
    if (!okSlot(slot)) { return; }
    wellW_[idx(slot)] = w;
    wellH_[idx(slot)] = h;
}

void PaneWf3dBank::renderSize(int slot, int& w, int& h) const {
    w = kPaneDefaultW;
    h = kPaneDefaultH;
    if (!okSlot(slot)) { return; }
    if (wellW_[idx(slot)] >= 64 && wellH_[idx(slot)] >= 64) {
        w = wellW_[idx(slot)];
        h = wellH_[idx(slot)];
    }
    w = std::min(w, kPaneMaxW);
    h = std::min(h, kPaneMaxH);
}

void PaneWf3dBank::onScreen(const std::array<bool, kPaneSlots>& slots) {
    for (int i = 0; i < kPaneSlots; ++i) {
        if (slots[idx(i)]) {
            if (!run_[idx(i)]) { run_[idx(i)] = std::make_unique<Run>(); }
        } else {
            run_[idx(i)].reset();   // the history, the scene and the grid of a pane that is gone
        }
    }
}

bool PaneWf3dBank::live(int slot) const { return okSlot(slot) && run_[idx(slot)] != nullptr; }

std::size_t PaneWf3dBank::liveCount() const {
    std::size_t n = 0;
    for (const auto& r : run_) { n += r ? 1u : 0u; }
    return n;
}

void PaneWf3dBank::push(int slot, std::int64_t tMs, const float* bins, std::size_t n, std::uint64_t windowKey) {
    if (!live(slot)) { return; }
    Run& r = *run_[idx(slot)];
    r.history.push(tMs, bins, n, windowKey);
    r.lastPushMs = tMs;
}

void PaneWf3dBank::invalidate(int slot) {
    if (live(slot)) { run_[idx(slot)]->sig.clear(); }
}

std::optional<Wf3dResult> PaneWf3dBank::paintIfChanged(int slot, const PaneFrame& f, const std::function<scene3d::Rgba*(int, int)>& begin) {
    if (!live(slot) || !choice_[idx(slot)].on || !begin) { return std::nullopt; }
    Run& r = *run_[idx(slot)];
    int w = 0, h = 0;
    renderSize(slot, w, h);
    const PaneChoice ch = choice_[idx(slot)];
    const scene3d::Camera cam = camera_[idx(slot)];
    // the signature: everything the picture is made of. The age of the newest row matters only while frames arrive (a stopped radio is refreshed once a second).
    const bool fresh = f.nowMs - r.lastPushMs < 3000;
    std::string sig = std::to_string(w) + "x" + std::to_string(h) + "|" + numSig(cam.azimuthDeg) + numSig(cam.elevationDeg) + numSig(cam.zoom) + std::to_string(ch.depth) + "|" + numSig(f.dbMin) + numSig(f.dbMax) +
                      numSig(f.centreHz) + numSig(f.spanHz) + numSig(f.tunedHz) + "|" + std::to_string(r.history.size()) + "|" + std::to_string(r.lastPushMs) + "|" + std::to_string(fresh ? 0 : f.nowMs / 1000) + "|" +
                      (f.running ? "R" : "-");
    for (const Wf3dMarker& m : f.markers) { sig += numSig(m.hz) + m.label + ";"; }
    if (sig == r.sig) { return std::nullopt; }
    r.sig = sig;

    int rows = 0, cols = 0;
    gridSizeFor(w, h, rows, cols);
    const double depthS = kWf3dDepthsS[idx(std::clamp(ch.depth, 0, 2))];
    r.realRows = r.history.grid(f.nowMs, depthS, rows, cols, r.grid);
    Wf3dInput in;
    in.grid = r.grid.data();
    in.rows = rows;
    in.cols = cols;
    in.centreHz = f.centreHz;
    in.spanHz = f.spanHz;
    in.tunedHz = f.tunedHz;
    in.dbMin = f.dbMin;
    in.dbMax = f.dbMax;
    in.depthS = depthS;
    in.markers = f.markers;
    in.shading = 0;   // a pane has no strength key: the one-hue shading reads without it
    in.camera = cam;
    in.captionAge = f.captionAge;
    const double t0 = nowMsReal();
    scene3d::Rgba* mem = begin(w, h);
    if (mem == nullptr) { return std::nullopt; }
    Wf3dResult res = paintWaterfall3d(r.scene, mem, w, h, in);
    const double ms = nowMsReal() - t0;
    r.worstMs = std::max(r.worstMs, ms);
    ++r.paints;
    r.triangles = res.triangles;
    r.pixels = r.scene.pixelsWritten();
    r.w = w;
    r.h = h;
    return res;
}

std::size_t PaneWf3dBank::historyRows(int slot) const { return live(slot) ? run_[idx(slot)]->history.size() : 0u; }
std::size_t PaneWf3dBank::paints(int slot) const { return live(slot) ? run_[idx(slot)]->paints : 0u; }
std::size_t PaneWf3dBank::lastRealRows(int slot) const { return live(slot) ? run_[idx(slot)]->realRows : 0u; }
std::size_t PaneWf3dBank::lastTriangles(int slot) const { return live(slot) ? run_[idx(slot)]->triangles : 0u; }
std::size_t PaneWf3dBank::lastPixels(int slot) const { return live(slot) ? run_[idx(slot)]->pixels : 0u; }
double PaneWf3dBank::worstPaintMs(int slot) const { return live(slot) ? run_[idx(slot)]->worstMs : 0.0; }

std::size_t PaneWf3dBank::bytesHeld(int slot) const {
    if (!live(slot)) { return 0u; }
    const Run& r = *run_[idx(slot)];
    int w = 0, h = 0;
    renderSize(slot, w, h);
    const std::size_t rowBytes = sizeof(float) * static_cast<std::size_t>(kWf3dStoreCols) + sizeof(std::int64_t);
    return r.history.size() * rowBytes + r.grid.capacity() * sizeof(float) + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * sizeof(float);
}

}  // namespace foxsdr::slintview3d
