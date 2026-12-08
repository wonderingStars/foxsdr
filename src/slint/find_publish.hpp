// find_publish.hpp - after a search row has opened a place, this brings it into view and marks it: it finds the control or heading in the live window by its label, scrolls the sections panel so it
// is on the screen, and draws the same 2 px accent edge the first-launch tour draws round the thing it is talking about, for a few seconds. It only looks and scrolls: it presses nothing,
// changes no setting and sends the engine no command.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <chrono>
#include <string>
#include <vector>

#include <slint.h>

#include "main.h"

namespace foxsdr::slintfind {

class Reveal {
public:
    enum class Region {
        Panel,      // inside the sections panel: scrolled into view
        Strip,      // the receiver strip: the topmost match
        Spectrum,   // right of the sections panel: the topmost match
        TitleBar,   // the topmost match
        StatusBar,  // the lowest match
    };
    struct Want {
        Region region = Region::Panel;
        std::string section;               // Panel: the section row's label in the language in force ("" none)
        std::vector<std::string> labels;   // the control or heading, best first; empty = the section row itself
    };

    explicit Reveal(const slint::ComponentHandle<MainWindow>& ui) : ui_(ui) {}

    void start(Want want);
    void tick();     // each host tick
    void cancel();   // takes the mark off

    // read-backs for the drive tests: "none", "looking", "shown" (the wanted control) or "section" (its section row only), or "missing"
    const std::string& state() const { return state_; }
    const std::string& label() const { return found_; }
    bool visible() const;   // the marked thing is wholly on the screen (inside the panel's visible part for a panel target)

private:
    struct Box {
        float x = 0, y = 0, w = 0, h = 0;
    };
    bool locate(const std::string& label, bool sectionRow, float belowY, Box& out) const;
    bool target(Box& out, std::string& label, bool& exact) const;   // where it is now, on the screen
    bool walk(bool needRow);                                        // Panel: scrolls from the top until the section row and then the control are on the screen
    void mark(const Box& b);

    slint::ComponentHandle<MainWindow> ui_;
    Want want_;
    std::string state_ = "none";
    std::string found_;
    int age_ = 0;
    float rowEnd_ = 0;        // Panel: the section row's lower edge, in the list's own coordinates
    bool haveRow_ = false;
    bool looking_ = false;
    bool marking_ = false;
    std::chrono::steady_clock::time_point until_{};
};

}  // namespace foxsdr::slintfind
