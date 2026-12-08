// find_publish.cpp - find_publish.hpp's implementation. The element tree is the one the screen reader and the drive scripts use (slint-testing.h, docs 6.46; the product is built with the debug
// information it needs).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "find_publish.hpp"

#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>

#include <algorithm>

namespace foxsdr::slintfind {

namespace {
constexpr int kFirstLook = 2;      // ticks for the opened section to be laid out
constexpr int kGiveUp = 40;        // ticks before the section row is accepted instead of the control
constexpr auto kMarkFor = std::chrono::milliseconds(4000);
constexpr float kPad = 3.0f;
}  // namespace

void Reveal::start(Want want) {
    cancel();
    want_ = std::move(want);
    looking_ = true;
    age_ = 0;
    haveRow_ = false;
    rowEnd_ = 0;
    state_ = "looking";
}

void Reveal::cancel() {
    looking_ = false;
    marking_ = false;
    state_ = "none";
    found_.clear();
    ui_->set_find_mark_shown(false);
}

bool Reveal::locate(const std::string& label, bool sectionRow, float belowY, Box& out) const {
    const auto panel = ui_->get_tour_panel();
    bool found = false;
    for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui_, label)) {
        if (sectionRow && !e.accessible_expandable().value_or(false)) { continue; }
        const auto p = e.absolute_position();
        const auto s = e.size();
        if (s.width <= 1.0f || s.height <= 1.0f) { continue; }
        const bool inPanelColumn = p.x >= panel.x - 1.0f && p.x < panel.x + panel.w;
        if (want_.region == Region::Panel && !inPanelColumn) { continue; }
        if (want_.region == Region::Spectrum && p.x < panel.x + panel.w) { continue; }
        if (p.y < belowY) { continue; }
        const bool better = !found || (want_.region == Region::StatusBar ? p.y > out.y : p.y < out.y);
        if (better) { out = {p.x, p.y, s.width, s.height}; found = true; }
    }
    return found;
}

bool Reveal::target(Box& out, std::string& label, bool& exact) const {
    float belowY = -1.0e9f;
    if (want_.region == Region::Panel && haveRow_) { belowY = ui_->get_tour_panel().y + ui_->get_panel_scroll_y() + rowEnd_ - 1.0f; }
    for (const std::string& l : want_.labels) {
        if (!l.empty() && locate(l, false, belowY, out)) {
            label = l;
            exact = true;
            return true;
        }
    }
    if (want_.region == Region::Panel && !want_.section.empty() && locate(want_.section, true, -1.0e9f, out)) {
        label = want_.section;
        exact = want_.labels.empty();
        return true;
    }
    return false;
}

// The window reports only what is on the screen, so a control far down the list is found by looking at the list from the top, a panel's height at a time. All of it happens inside one tick: the
// positions are worked out when they are asked for, and nothing is painted in between.
bool Reveal::walk(bool needRow) {
    const auto panel = ui_->get_tour_panel();
    if (panel.h <= 1.0f || panel.w <= 1.0f) { return false; }
    const float start = ui_->get_panel_scroll_y();
    const float lowest = std::min(0.0f, panel.h - ui_->get_panel_content_h());
    const float step = std::max(60.0f, panel.h - 60.0f);
    haveRow_ = false;
    for (float at = 0.0f;; at = std::max(lowest, at - step)) {
        ui_->set_panel_scroll_y(at);
        Box b;
        if (!haveRow_ && !want_.section.empty() && locate(want_.section, true, -1.0e9f, b)) {
            haveRow_ = true;
            rowEnd_ = b.y + b.h - panel.y - at;
        }
        std::string label;
        bool exact = false;
        if ((haveRow_ || !needRow || want_.section.empty()) && target(b, label, exact) && exact) {
            // a quarter of the way down, so what heads it is on the screen with it; the list is left where it was when the control is already on the screen there
            const float inList = b.y - panel.y - at;
            const bool alreadyThere = inList + start >= 0.0f && inList + b.h + start <= panel.h;
            ui_->set_panel_scroll_y(alreadyThere ? start : std::clamp(panel.h * 0.25f - inList, lowest, 0.0f));
            return true;
        }
        if (at <= lowest) { break; }
    }
    ui_->set_panel_scroll_y(start);
    return false;
}

void Reveal::mark(const Box& b) {
    float x0 = b.x - kPad, y0 = b.y - kPad, x1 = b.x + b.w + kPad, y1 = b.y + b.h + kPad;
    if (want_.region == Region::Panel) {   // never drawn outside what the panel shows
        const auto panel = ui_->get_tour_panel();
        x0 = std::max(x0, panel.x);
        x1 = std::min(x1, panel.x + panel.w);
        y0 = std::max(y0, panel.y);
        y1 = std::min(y1, panel.y + panel.h);
    }
    TourRect r;
    r.x = x0;
    r.y = y0;
    r.w = std::max(0.0f, x1 - x0);
    r.h = std::max(0.0f, y1 - y0);
    ui_->set_find_mark(r);
    ui_->set_find_mark_shown(r.w > 0.0f && r.h > 0.0f);
}

bool Reveal::visible() const {
    if (state_ != "shown" && state_ != "section") { return false; }
    Box b;
    std::string label;
    bool exact = false;
    if (!target(b, label, exact)) { return false; }
    if (want_.region == Region::Panel) {
        const auto panel = ui_->get_tour_panel();
        return b.y >= panel.y - 0.5f && b.y + b.h <= panel.y + panel.h + 0.5f && panel.w > 1.0f;
    }
    const auto size = ui_->window().size();
    const float scale = ui_->window().scale_factor();
    return b.x >= 0 && b.y >= 0 && b.x + b.w <= static_cast<float>(size.width) / scale + 0.5f && b.y + b.h <= static_cast<float>(size.height) / scale + 0.5f;
}

void Reveal::tick() {
    if (!looking_ && !marking_) { return; }
    ++age_;
    if (looking_) {
        if (age_ < kFirstLook || age_ % 3 != 0) { return; }   // the rows of a section just opened arrive over a few ticks
        const bool panel = want_.region == Region::Panel;
        const bool needRow = age_ < kGiveUp / 2;   // Simple's "Your plugins" has no row of its own: after a while the control alone is looked for
        bool found = panel ? walk(needRow) : false;
        Box b;
        std::string label;
        bool exact = false;
        if (!found && age_ >= kGiveUp && panel && haveRow_) {   // the control is not drawn (a radio is needed, say): its section's row is shown instead
            Want rowOnly = want_;
            rowOnly.labels.clear();
            const std::vector<std::string> wanted = want_.labels;
            want_ = rowOnly;
            found = walk(true);
            want_.labels = wanted;
        }
        if (panel && !found && age_ < kGiveUp) { return; }
        if (!target(b, label, exact) || (!panel && !exact && age_ < kGiveUp)) {
            if (age_ >= kGiveUp) { looking_ = false; state_ = "missing"; }
            return;
        }
        looking_ = false;
        marking_ = true;
        found_ = label;
        state_ = exact && !want_.labels.empty() ? "shown" : "section";
        until_ = std::chrono::steady_clock::now() + kMarkFor;
        mark(b);
        return;
    }
    if (std::chrono::steady_clock::now() >= until_) {
        marking_ = false;
        ui_->set_find_mark_shown(false);
        return;
    }
    if (age_ % 4 != 0) { return; }   // the mark follows a scroll or a re-layout
    Box b;
    std::string label;
    bool exact = false;
    if (target(b, label, exact)) { mark(b); } else { ui_->set_find_mark_shown(false); }
}

}  // namespace foxsdr::slintfind
