// THE NOTICE BAR in the real main window (ui/main.slint, ui/cards.slint NoticeBar; the queue behind it is notices_logic.hpp, tests/test_slint_host_notices.cpp).
//
// What is held here, at 1024 x 640 (the smallest window a person can drag to), 1280 x 800, 1440 x 900 and 1920 x 1080, with the English sentence and with the longest translation:
//   - with no notice the bar has no height and nothing is drawn;
//   - with one, the bar's foot is on the status bar's top edge, its height is the sentence's (28 px for one line, at most 64 px), it is inside the window and below the strip;
//   - EVERY PIXEL OUTSIDE THE BAR IS THE PIXEL IT WAS WITHOUT THE NOTICE: nothing moved, and no control is covered except the waterfall's own foot the bar is laid over;
//   - it stacks one bar higher while the "Sound muted by" bar is up, and the two do not overlap; with the sections panel folded it takes that room too;
//   - amber for a notice, red for an error; "+N" when others wait;
//   - the Hide key reaches its callback; the KEYBOARD STAYS WHERE IT WAS: a notice appearing, and the Hide key being pressed and the bar going, leave the shortcut keys working;
//   - the bar's own source holds no focus() call and no focus scope.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
// (Included by test_slint_main_screen.cpp, which has the generated main.h and the harness: two tests of main.slint cannot share one build folder, the generated header's rule would be declared twice.)
#include "render_harness.hpp"
#include "test_check.hpp"

#include "main.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace notices_screen_checks {

using namespace foxsdr::slinttest;

#undef CHECKV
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

// The English sentence of the drop warning, its advice line after it (the longest the window will be handed in English: about 130 characters).
const char* const kEnglish = "FoxSDR is losing part of the signal: this computer cannot keep up with the radio. Lower the sample rate or close other programs.";
// The longest translation of a notice in the catalogues is about half as long again as the English: this stands in for it, with letters outside ASCII (the bar elides, it does not break).
const char* const kLongest =
    "FoxSDR verliert einen Teil des Signals: Dieser Computer kommt mit dem Funkger\xC3\xA4t nicht mehr mit. Senken Sie die Abtastrate, schlie\xC3\x9F" "en Sie andere Programme "
    "oder schalten Sie den Energiesparmodus aus, und starten Sie danach das Funkger\xC3\xA4t noch einmal.";

// The pixels of two frames of one size that differ outside the rectangle [x0, x1) x [y0, y1).
int differingOutside(const Frame& a, const Frame& b, int x0, int y0, int x1, int y1) {
    int n = 0, minX = 1 << 30, minY = 1 << 30, maxX = -1, maxY = -1;
    for (int y = 0; y < static_cast<int>(a.height); ++y) {
        for (int x = 0; x < static_cast<int>(a.width); ++x) {
            if (x >= x0 && x < x1 && y >= y0 && y < y1) { continue; }
            const Rgb p = a.at(x, y), q = b.at(x, y);
            if (p.r != q.r || p.g != q.g || p.b != q.b) { ++n; minX = std::min(minX, x); maxX = std::max(maxX, x); minY = std::min(minY, y); maxY = std::max(maxY, y); }
        }
    }
    if (n > 0) { std::printf("      (differences lie within x %d..%d, y %d..%d)\n", minX, maxX, minY, maxY); }   // where, so a red run says what moved
    return n;
}

// A window of its own (a second main window in the same process), so the main screen's own checks keep the one they set up.
inline void run() {
    auto ui = MainWindow::create();
    const auto renderAt = [&](std::uint32_t w, std::uint32_t h) { ui->set_win_w(static_cast<float>(w)); ui->set_win_h(static_cast<float>(h)); return render(ui, w, h); };

    int hides = 0;
    std::vector<std::string> shortcuts;
    ui->on_shortcut([&](slint::SharedString id) { shortcuts.push_back(std::string(id)); });
    ui->on_key_answer([&](slint::SharedString key, bool ctrl, bool, bool, bool) { return (std::string(key) == "M" && !ctrl) ? slint::SharedString("mute") : slint::SharedString(); });
    // the host's answer to Hide: the queue drops the entry and the next tick publishes nothing
    ui->on_notice_hide_clicked([&] { ++hides; ui->set_notice_text(""); ui->set_notice_more(0); });

    const Rgb warn = rgb(0x2a2312), warnLine = rgb(0x6b4d16), err = rgb(0x2a1717);
    const int status = 28, railW = 64, panelW = 296, stripAndTitleFolded = 36 + 104 + 81;   // the strip folds to a second row below 1760 px (the smallest window's)

    struct Size { std::uint32_t w, h; };
    for (const Size sz : {Size{1024, 640}, Size{1280, 800}, Size{1440, 900}, Size{1920, 1080}}) {
        const int W = static_cast<int>(sz.w), H = static_cast<int>(sz.h);
        std::printf("-- %d x %d\n", W, H);
        ui->set_notice_text(""); ui->set_notice_more(0); ui->set_notice_error(false); ui->set_muted_by(ss("")); ui->set_rail_folded(false);
        renderAt(sz.w, sz.h);
        settle(std::chrono::milliseconds(400));   // the sections panel's fold animation of the last size runs out
        const Frame base = renderAt(sz.w, sz.h);
        CHECKV(ui->get_notice_h() == 0.f, "no notice: the bar has no height (%f)", ui->get_notice_h());

        for (const char* sentence : {kEnglish, kLongest}) {
            const bool longest = sentence == kLongest;
            ui->set_notice_text(ss(sentence));
            const Frame f = renderAt(sz.w, sz.h);
            const int h = static_cast<int>(ui->get_notice_h() + 0.5f), y = static_cast<int>(ui->get_notice_y() + 0.5f);
            const int x0 = railW + panelW;
            CHECKV(h >= 28 && h <= 64, "height %d (%s)", h, longest ? "longest" : "English");
            CHECKV(y + h == H - status, "the bar's foot is the status bar's top: y %d h %d of %d", y, h, H);
            CHECKV(y >= stripAndTitleFolded && x0 >= 0 && x0 < W, "below the strip: y %d", y);
            if (!longest && W >= 1440) { CHECKV(h == 28, "English fits one line at %d wide: %d", W, h); }
            // the bar is drawn: its ground fills its rectangle (the text and the key take a share), its line is at its edge
            CHECKV(f.countNear(x0 + 4, y + 2, W - 4, y + h - 2, warn, 4) > (W - x0) * (h - 4) / 3, "the bar's ground");
            CHECKV(f.rowNear(y, x0 + 1, W - 1, warnLine, 6), "its top line");
            // NOTHING ELSE MOVED OR WAS COVERED: every pixel outside the bar is the one of the frame without it
            CHECKV(differingOutside(f, base, x0, y, W, y + h) == 0, "pixels outside the bar differ: %d", differingOutside(f, base, x0, y, W, y + h));
            // the long one is cut, not grown past 64 px, and its three lines are not taller than the bar
            if (longest) { CHECKV(h <= 64, "the longest translation: %d", h); }
        }

        // an error is red; the count of the others is shown
        ui->set_notice_text(ss(kEnglish)); ui->set_notice_error(true); ui->set_notice_more(2);
        {
            const Frame f = renderAt(sz.w, sz.h);
            const int h = static_cast<int>(ui->get_notice_h() + 0.5f), y = static_cast<int>(ui->get_notice_y() + 0.5f), x0 = railW + panelW;
            CHECKV(f.countNear(x0 + 4, y + 2, W - 4, y + h - 2, err, 4) > (W - x0) * (h - 4) / 3, "an error's ground is red");
            CHECK(f.countNear(x0 + 4, y + 2, W - 4, y + h - 2, warn, 4) == 0);
        }
        ui->set_notice_error(false); ui->set_notice_more(0);

        // STACKED: one bar higher while the muted bar is up, the two do not overlap
        {
            ui->set_notice_text(""); ui->set_muted_by(ss("POCSAG"));
            const Frame mutedOnly = renderAt(sz.w, sz.h);
            ui->set_notice_text(ss(kEnglish));
            const Frame both = renderAt(sz.w, sz.h);
            const int h = static_cast<int>(ui->get_notice_h() + 0.5f), y = static_cast<int>(ui->get_notice_y() + 0.5f), x0 = railW + panelW;
            CHECKV(y + h == H - status - 28, "stacked above the muted bar: y %d h %d", y, h);
            CHECKV(differingOutside(both, mutedOnly, x0, y, W, y + h) == 0, "the muted bar and everything else is untouched: %d", differingOutside(both, mutedOnly, x0, y, W, y + h));
            ui->set_muted_by(ss(""));
        }

        // THE PANEL FOLDED: the bar takes the room (it starts at the rail's edge)
        {
            ui->set_rail_folded(true);
            ui->set_notice_text("");
            renderAt(sz.w, sz.h);
            settle(std::chrono::milliseconds(400));   // the panel folds over 160 ms
            const Frame foldedBase = renderAt(sz.w, sz.h);
            ui->set_notice_text(ss(kEnglish));
            const Frame f = renderAt(sz.w, sz.h);
            const int h = static_cast<int>(ui->get_notice_h() + 0.5f), y = static_cast<int>(ui->get_notice_y() + 0.5f);
            CHECKV(f.countNear(railW + 4, y + 2, W - 4, y + h - 2, warn, 4) > (W - railW) * (h - 4) / 3, "folded: the bar starts at the rail");
            CHECKV(differingOutside(f, foldedBase, railW, y, W, y + h) == 0, "folded: nothing else differs: %d", differingOutside(f, foldedBase, railW, y, W, y + h));
            ui->set_rail_folded(false);
        }
        ui->set_notice_text("");
    }

    // ---- THE KEYBOARD STAYS WHERE IT WAS ----
    {
        const std::uint32_t W = 1440, H = 900;
        ui->set_notice_text(""); ui->set_muted_by(ss(""));
        renderAt(W, H);
        shortcuts.clear();
        keyTap(ui->window(), u8"m");
        CHECK(shortcuts.size() == 1 && shortcuts[0] == "mute");
        // a notice comes: the same key still reaches the shortcut table
        ui->set_notice_text(ss(kEnglish));
        renderAt(W, H);
        keyTap(ui->window(), u8"m");
        CHECKV(shortcuts.size() == 2, "after a notice appeared the shortcut key still works (%zu)", shortcuts.size());
        // the Hide key is pressed with the pointer: it reaches the host's callback, the bar goes, and the keyboard still works
        const int y = static_cast<int>(ui->get_notice_y() + 0.5f), h = static_cast<int>(ui->get_notice_h() + 0.5f);
        click(ui->window(), static_cast<float>(W) - 28.f, static_cast<float>(y) + static_cast<float>(h) / 2.f);
        CHECKV(hides == 1, "the Hide key reached its callback (%d)", hides);
        renderAt(W, H);
        CHECK(ui->get_notice_h() == 0.f);
        keyTap(ui->window(), u8"m");
        CHECKV(shortcuts.size() == 3, "after Hide the shortcut key still works (%zu)", shortcuts.size());
    }

    // ---- the bar's own source holds no focus ----
    {
        const std::filesystem::path cards = std::filesystem::path(__FILE__).parent_path().parent_path() / "ui" / "cards.slint";   // this file is src/slint/tests/..., the component src/slint/ui/cards.slint
        std::ifstream in(cards);
        std::stringstream all;
        all << in.rdbuf();
        const std::string text = all.str();
        const std::size_t a = text.find("export component NoticeBar");
        CHECK(a != std::string::npos);
        const std::string body = a == std::string::npos ? std::string() : text.substr(a);
        CHECK(!body.empty() && body.find(".focus()") == std::string::npos && body.find("FocusScope") == std::string::npos && body.find("forward-focus") == std::string::npos);
    }
}

}  // namespace notices_screen_checks

