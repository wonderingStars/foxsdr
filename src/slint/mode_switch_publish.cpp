// mode_switch_publish.cpp - see mode_switch_publish.hpp. THE MODE CONTROL'S PUBLISHER (0.99.121, lane MS1).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "mode_switch_publish.hpp"

#include <memory>
#include <source_location>
#include <utility>
#include <vector>

#include "core/window_mode.hpp"
#include "safe_text.hpp"

namespace foxsdr::modeswitch {

namespace {
slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }
}  // namespace

void ModeSwitchPublisher::wire() {
    if (wired_) { return; }
    wired_ = true;
    namespace wm = cascade::core::windowmode;
    ui_.global<::ModeSwitch>().on_chosen([this](int face) {
        if (face < 0 || face > 2) { return; }
        host_.choose(static_cast<wm::Face>(face));
    });
}

void ModeSwitchPublisher::tick() {
    namespace wm = cascade::core::windowmode;
    const wm::Face front = host_.inFront();
    const std::vector<wm::Choice> rows = host_.rows();
    std::string sig = std::to_string(static_cast<int>(front)) + "|" + wm::controlTitle() + "|" + wm::controlLabel(front);
    for (const wm::Choice& c : rows) { sig += "|" + c.name + "|" + c.line + "|" + c.accessible + (c.current ? "|1" : "|0"); }
    if (sig == sig_) { return; }
    sig_ = std::move(sig);
    std::vector<::ModeRow> out;
    for (const wm::Choice& c : rows) {
        ::ModeRow r{};
        r.face = static_cast<int>(c.face);
        r.name = ss(c.name);
        r.line = ss(c.line);
        r.accessible = ss(c.accessible);
        r.current = c.current;
        out.push_back(std::move(r));
    }
    auto& g = ui_.global<::ModeSwitch>();
    g.set_rows(std::make_shared<slint::VectorModel<::ModeRow>>(std::move(out)));
    g.set_current_name(ss(wm::faceName(front)));
    g.set_title(ss(wm::controlTitle()));
    g.set_label(ss(wm::controlLabel(front)));
}

std::string ModeSwitchPublisher::stateLine() const {
    namespace wm = cascade::core::windowmode;
    return std::string("face=") + wm::faceWord(host_.inFront()) + ";open=" + (ui_.global<::ModeSwitch>().get_open() ? "1" : "0") + ";rows=" + std::to_string(host_.rows().size());
}

}  // namespace foxsdr::modeswitch
