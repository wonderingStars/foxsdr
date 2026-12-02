// THE "Turn on and off plugins" DRAWER ENDS ABOVE THE NEXT ROW (lane E29; lane E18 saw it with three decoders running, and the released 0.99.117
// does the same): the last entry's "Mute audio while running" box lay on the "Target details" row. The real main window, rendered headlessly at
// the two small sizes the tree's clip sweep uses (tools/slint_clip_sweep.py SIZES: 1280x720 and 800x560), with the drawer's model as the host
// publishes it. The controls are found by their accessible labels, as a scripted run finds them, so what is compared is where each is drawn.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "decode_drawer_specimen.h"

#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>

#include <algorithm>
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

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }
template <class T>
std::shared_ptr<slint::VectorModel<T>> model(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

// The host's own sentences (src/slint/kit_publish.cpp), English.
const char* const kCostNote = "3 decoders are running at once. They share one machine, and several at a time is what makes the audio stutter.";
const char* const kTailNote = "The window holds the newest 500 lines.";
// Sentences long enough to wrap, as the host's are in a longer language: the census line, the note when nothing publishes a preset, a long module name.
const char* const kDecodeNote = "Nothing is decoding: the receiver is stopped, so no fitted decoder is being fed any signal at all.";
const char* const kEmptyNote = "No fitted module publishes a preset or is fed a signal, so there is nothing here to turn on or off.";
const char* const kLongName = "Page Probe With A Very Long Module Name That Takes Two Lines In The Drawer";

struct Box { float x = 0, y = 0, w = 0, h = 0; float bottom() const { return y + h; } };

std::vector<Box> boxes(const slint::ComponentHandle<MainWindow>& ui, const char* label, slint::language::AccessibleRole role) {
    std::vector<Box> out;
    for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
        if (e.accessible_role() != role) { continue; }
        const auto p = e.absolute_position();
        const auto s = e.size();
        out.push_back({p.x, p.y, s.width, s.height});
    }
    std::sort(out.begin(), out.end(), [](const Box& a, const Box& b) { return a.y < b.y; });
    return out;
}

// The drawer open with `decoders` entries as three running ones are published; `notes` sets the wrapped sentences above the entries.
void fill(const slint::ComponentHandle<MainWindow>& ui, int decoders, const std::string& costNote, const std::string& tailNote, const std::string& decodeNote = "",
          const std::string& lastName = "", const std::string& emptyNote = "") {
    const auto drow = [](int kind, const char* id, const char* name, const char* chip, bool open) {
        DecodeRow r{};
        r.kind = kind; r.id = ss(id); r.name = ss(name); r.chip = ss(chip); r.tone = ChipTone::Neutral; r.dot = LampState::Off; r.show_dot = true; r.open = open; r.enabled = true;
        r.note_tone = ChipTone::Neutral;
        return r;
    };
    std::vector<DecodeRow> rows;
    rows.push_back(drow(3, "fitted", "Plugins", "3/3", false));
    rows.push_back(drow(4, "plugins", "Turn on and off plugins", "3 FED", true));
    rows.push_back(drow(5, "details", "Target details", "NONE", false));
    ui->set_decode_rows(model(std::move(rows)));
    std::vector<PluginEntry> entries;
    for (int i = 0; i < decoders; ++i) {
        PluginEntry e{};
        const std::string tag(1, static_cast<char>('A' + i));
        e.file = ss("page_probe_" + tag + ".dll");
        e.name = ss(i == decoders - 1 && !lastName.empty() ? lastName : "Page Probe " + tag);
        PresetKeyModel key{};
        key.label = ss("Probe " + tag + " 144.800");
        e.presets = model<PresetKeyModel>({key});
        e.save_label = ss("+ Save 225.6480 MHz as a preset");
        e.save_shown = true;
        e.decoder = true;
        e.offers_stop = true;
        entries.push_back(e);
    }
    ui->set_plugin_entries(model(std::move(entries)));
    ui->set_output_key_label(ss("Show decoder output"));
    ui->set_cost_note(ss(costNote));
    ui->set_tail_note(ss(tailNote));
    ui->set_decode_note(ss(decodeNote));
    ui->set_empty_entries_text(ss(emptyNote));
    ui->set_stop_all_label(ss(decoders >= 2 ? "STOP ALL 3 RUNNING" : ""));
    ui->set_bank_index(1);
}

// `lastLabel` / `lastRole`: the drawer's own last line (the last entry's mute box, or the sentence that stands where the entries would).
void checkAt(const slint::ComponentHandle<MainWindow>& ui, std::uint32_t w, std::uint32_t h, const char* what, const char* lastLabel = "Mute audio while running",
             slint::language::AccessibleRole lastRole = slint::language::AccessibleRole::Checkbox) {
    ui->set_win_w(static_cast<float>(w));
    ui->set_win_h(static_cast<float>(h));
    ui->set_panel_scroll_y(0.f);
    render(ui, w, h);
    settle(milliseconds(40));
    render(ui, w, h);
    using Role = slint::language::AccessibleRole;
    // At these sizes the foot of the drawer lies below the panel's edge (and a control scrolled out of view is not in the element tree): the
    // panel is scrolled down, a little at a time, until the next row stands in the upper two thirds of the window.
    std::vector<Box> mutes, next;
    for (int scrolled = 0; scrolled <= 2000; scrolled += 40) {
        ui->set_panel_scroll_y(-static_cast<float>(scrolled));
        render(ui, w, h);
        mutes = boxes(ui, lastLabel, lastRole);
        next = boxes(ui, "Target details", Role::Button);
        if (next.size() == 1 && next[0].y < static_cast<float>(h) * 0.66f && !mutes.empty()) { break; }
    }
    settle(milliseconds(40));
    const Frame f = render(ui, w, h);
    f.savePng(shotDir() + "decode-drawer-" + what + "-" + std::to_string(w) + "x" + std::to_string(h) + ".png");
    CHECKV(!mutes.empty() && next.size() == 1, "%s %ux%u: %zu last lines, %zu 'Target details' rows", what, w, h, mutes.size(), next.size());
    if (mutes.empty() || next.size() != 1) { return; }
    const float last = mutes.back().bottom();
    // The drawer's own foot is 12 px under its last line (sections.slint: padding-bottom), then the next row.
    CHECKV(last + 8.f <= next[0].y, "%s %ux%u: the drawer's last line ends at y %.1f and the 'Target details' row begins at y %.1f", what, w, h, static_cast<double>(last), static_cast<double>(next[0].y));
    CHECKV(next[0].y - last <= 40.f, "%s %ux%u: %.1f px of empty drawer under its last line", what, w, h, static_cast<double>(next[0].y - last));
}
}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    const std::uint32_t sizes[2][2] = {{1280, 720}, {800, 560}};
    for (const auto& s : sizes) {
        fill(ui, 3, kCostNote, "");
        checkAt(ui, s[0], s[1], "three-running");
        fill(ui, 3, kCostNote, kTailNote);
        checkAt(ui, s[0], s[1], "two-notes");
        fill(ui, 3, kCostNote, kTailNote, kDecodeNote, kLongName);   // every wrapping line of the drawer at once
        checkAt(ui, s[0], s[1], "all-wrapping");
        fill(ui, 0, "", "", kDecodeNote, "", kEmptyNote);             // no entry at all: the sentence that stands there is the drawer's last line
        checkAt(ui, s[0], s[1], "no-entries", kEmptyNote, slint::language::AccessibleRole::Text);
        fill(ui, 1, "", "");
        checkAt(ui, s[0], s[1], "one-no-note");
    }
    return testSummary("test_slint_decode_drawer");
}
