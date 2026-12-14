// app_mode_switch.cpp - THE LEGACY WINDOW'S MODE KEY (0.99.121, lane MS1; core/window_mode.hpp has the choices and the rules, gui/mode_key_layout.hpp where it sits).
//
// The owner, 14 Dec 2026: a button at the top left of each window to change between the easy mode, the normal one and Legacy. Here it is the FIRST thing on the cabinet's rail: a brass key that says
// "Legacy" (the face in front), and a small list under it with the three names and the one line under each. Simple and Standard are the NEW window, so choosing either is the existing hand-over
// (core/window_handover.hpp, its rules unchanged: the settings-lock check, the question while a recording or a patch runs, the sentence when the other program is missing) that CARRIES the face
// chosen, so the new window opens in it. Choosing Legacy (the face in front) does nothing. A failed hand-over leaves the list open with its sentence and the key still saying Legacy.
//
// NOTHING IS SENT and nothing counts which face is used; if that is ever built the one call belongs in AppWindow::modeChoose below.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <string>
#include <vector>

#include <imgui.h>

#include "core/window_handover.hpp"
#include "core/window_mode.hpp"
#include "core/window_mode_store.hpp"
#include "gui/app_window.hpp"
#include "gui/fonts.hpp"
#include "gui/mode_key_layout.hpp"
#include "gui/theme.hpp"
#include "gui/ui_census.hpp"
#include "gui/ui_scale.hpp"
#include "gui/window_chrome.hpp"
#include "core/i18n.hpp"

namespace cascade::gui {

namespace wm = cascade::core::windowmode;
using cascade::i18n::trId;

// The Legacy window opened by a good hand-over says Legacy in the settings word; window-choice was written by the hand-over itself, and Legacy keeps no Simple memory, so those two ports are not given.
void AppWindow::setModeArrival(const cascade::core::handover::Marker& m) {
    const auto face = wm::arrivalFace(m, cascade::core::handover::Window::Legacy, false);
    if (!face) { return; }
    wm::StorePorts ports;
    ports.setUiLook = [this](const std::string& word) { uiLook_ = word; };
    wm::setMode(*face, ports);
}

void AppWindow::modeChoose(int face) {
    if (face < 0 || face > 2) { return; }
    const wm::Plan plan = wm::planFor(wm::Face::Legacy, static_cast<wm::Face>(face));
    if (plan.kind != wm::Kind::HandOver) { return; }   // the face in front: nothing happens
    handoverView_ = plan.view;                         // the new window opens in the face chosen here
    handoverChoose();                                  // preflight, the recording question, the hand-over: all as before
}

frame::Rect AppWindow::drawModeKey(float railX0, float railY0, float railX1, float railY1, float m) {
    (void)railY1;
    const ModeKeyBox box = modeKeyBox(railX0, railY0, railX1, m);
    if (!box.fits) { return frame::Rect{}; }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 tl(box.x0, box.y0);
    const ImVec2 br(box.x1, box.y1);
    const std::string name = wm::faceName(wm::Face::Legacy);
    const char* const listId = "##modeswitch-list";
    if (benchWordKey(dl, tl, br, name.c_str(), true, "modeswitch")) { ImGui::OpenPopup(listId); }
    if (cascade::gui::census::enabled()) {
        const ImVec2 a = ImGui::GetItemRectMin();
        const ImVec2 b = ImGui::GetItemRectMax();
        cascade::gui::census::rect("modeswitch", a.x, a.y, b.x, b.y);
    }
    ImGui::SetItemTooltip("%s", wm::controlTitle().c_str());
    // VERIFICATION ONLY, the house rule FOXSDR_OPEN_WINDOW_LAYOUT follows: a headless capture cannot press the key, so this opens the list once.
    static bool openedForCapture = false;
    if (!openedForCapture && std::getenv("FOXSDR_OPEN_MODE_LIST") != nullptr) { openedForCapture = true; ImGui::OpenPopup(listId); }
    const frame::Rect out{box.x0 - 2.0f, box.y0 - 2.0f, box.x1 + 2.0f, box.y1 + 2.0f};

    ImGui::SetNextWindowPos(ImVec2(box.x0, box.y1 + 4.0f), ImGuiCond_Always);
    if (!ImGui::BeginPopup(listId, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize)) { return out; }
    const float s = cascade::gui::uiscale::factor();
    const float rowW = 300.0f * s;
    const float pad = 6.0f * s;
    const float namePx = cascade::gui::fonts::uiPx();
    const float linePx = cascade::gui::fonts::tinyPx();
    ImGui::TextUnformatted(wm::controlTitle().c_str());
    ImGui::Separator();
    if (handoverAsking_) {
        // The existing question (a recording or a patch is running), here where the person is looking.
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + rowW);
        ImGui::TextWrapped("%s", handoverAsk_.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button(trId("Switch"))) { handoverGo(); ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button(trId("Stay here"))) { handoverAsking_ = false; ImGui::CloseCurrentPopup(); }
        ImGui::EndPopup();
        return out;
    }
    const std::vector<wm::Choice> rows = wm::choices(wm::Face::Legacy);
    int picked = -1;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const wm::Choice& c = rows[i];
        ImGui::PushID(static_cast<int>(i));
        const ImVec2 at = ImGui::GetCursorScreenPos();
        // The row is as tall as its two parts need: the line under the name wraps (in another language it is longer), and is never cut.
        const float lineH = cascade::gui::fonts::ui()->CalcTextSizeA(linePx, FLT_MAX, rowW - 2.0f * pad, c.line.c_str()).y;
        const float rowH = 3.0f * s + namePx + 2.0f * s + lineH + pad;
        if (ImGui::Selectable("##row", c.current, ImGuiSelectableFlags_NoAutoClosePopups, ImVec2(rowW, rowH))) { picked = static_cast<int>(c.face); }
        if (cascade::gui::census::enabled()) {
            const ImVec2 a = ImGui::GetItemRectMin();
            const ImVec2 b = ImGui::GetItemRectMax();
            cascade::gui::census::rect(i == 0 ? "modeswitch-simple" : i == 1 ? "modeswitch-standard" : "modeswitch-legacy", a.x, a.y, b.x, b.y);
        }
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        pdl->AddText(cascade::gui::fonts::ui(), namePx, ImVec2(at.x + pad, at.y + 3.0f * s), ImGui::GetColorU32(ImGuiCol_Text), c.name.c_str());
        pdl->AddText(cascade::gui::fonts::ui(), linePx, ImVec2(at.x + pad, at.y + 3.0f * s + namePx + 2.0f * s), ImGui::GetColorU32(ImGuiCol_TextDisabled), c.line.c_str(), nullptr, rowW - 2.0f * pad);
        if (c.current) { pdl->AddCircleFilled(ImVec2(at.x + rowW - pad - 4.0f * s, at.y + 3.0f * s + namePx * 0.5f), 3.0f * s, cascade::gui::theme::kBrassBright); }   // the face in front
        ImGui::PopID();
    }
    if (picked >= 0) { modeChoose(picked); }
    if (!handoverNote_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::bad());
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + rowW);
        ImGui::TextWrapped("%s", handoverNote_.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    } else if (picked >= 0 && !handoverAsking_) {
        ImGui::CloseCurrentPopup();   // the face in front chosen again, or the hand-over is under way
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) { ImGui::CloseCurrentPopup(); }
    ImGui::EndPopup();
    return out;
}

}  // namespace cascade::gui
