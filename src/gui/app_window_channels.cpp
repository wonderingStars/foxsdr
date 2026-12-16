// app_window_channels.cpp - THE "Channels" CONTROL OF THE CLASSIC WINDOW'S DECK (lane CH1; "lets make these easier to find": a reviewer asked for CB and PMR446
// channels the program already had). It stands in the clear brass at the head of the MASTER compartment, above the engraved caption, right of the transport.
//   no plan     a key reading "Channels": it opens the plans by plain name
//   offered     the radio is inside a plan's range: the key says which channel is nearest; a press enters the plan there (nothing is tuned until it is pressed)
//   on a plan   previous, the plan and channel (a press opens "Go to channel" and the plans), next, leave; the wheel over it steps a channel
// The mute warning may take the same brass (core/tune_control.hpp, layoutMuteBanner's third place): while it does, the warning has it.
// The rules are core/channel_ui.hpp, shared with the new window; the tuning is the engine's CHANNEL op. Receive only.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gui/app_window.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>

#include <imgui.h>

#include "core/app_commands.hpp"
#include "core/channel_ui.hpp"
#include "core/i18n.hpp"
#include "core/tune_control.hpp"
#include "core/utf8_text.hpp"
#include "core/wire_a_ops.hpp"
#include "gui/ui_census.hpp"
#include "gui/ui_scale.hpp"

namespace cascade::gui {

namespace cu = cascade::core::channelui;
using cascade::i18n::tr;
using cascade::i18n::trId;

namespace {

// the engine's CHANNEL op (core/wire_a_ops.hpp)
constexpr int kSetPlan = 0, kNext = 1, kPrevious = 2, kGoTo = 3, kLeave = 4;
const char* const kPopup = "##deck_channels_popup";

void census_item(const char* name) {
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    census::note(name);
    census::rect(name, a.x, a.y, b.x, b.y);
}

}  // namespace

void AppWindow::drawDeckChannels(const ImVec2& tl, float width, float height, bool narrow) {
    std::string plan, label, hzText;
    (void)readFactText("fact.channel.1.plan", plan);
    if (!plan.empty()) {
        (void)readFactText("fact.channel.1.label", label);
        (void)readFactText("fact.channel.1.freqHz", hzText);
    }
    const cu::Control c = cu::control(plan, label, std::strtod(hzText.c_str(), nullptr), uiState_.tunedHz);
    // In the narrow form an offer reads "CB 19?" and its tip carries the whole sentence.
    const std::string face = narrow && c.mode == cu::Mode::Offer ? cu::shortText(c.planId, c.label) + "?" : c.text;

    const auto send = [&](int what, const std::string& text) { uiSubmit(cascade::core::cmd::makeText(FOXAPP_OP_CHANNEL, text, what)); };

    census::note("deck:channels");
    census::rect("deck:channels", tl.x, tl.y, tl.x + width, tl.y + height);
    if (c.mode == cu::Mode::On) { census::note("deck:channels.plan.", c.planId + "." + c.label); }
    if (c.mode == cu::Mode::Offer) { census::note("deck:channels.offer.", c.planId + "." + c.label); }

    // The lettering is fitted to the brass: smaller before it is cut, never under nine pixels.
    const float basePx = ImGui::GetFontSize();
    const float scaled = std::max(9.0f, std::min(basePx, height - 4.0f));
    const float textRoom = std::max(20.0f, c.mode == cu::Mode::On ? width - 3.0f * (height + 2.0f) - 8.0f : width - height - 12.0f);
    const float textW = ImGui::GetFont()->CalcTextSizeA(scaled, 10000.0f, 0.0f, face.c_str()).x;
    const float px = textW > textRoom ? std::max(9.0f, scaled * textRoom / textW) : scaled;
    ImGui::PushFont(nullptr, px / cascade::gui::uiscale::factor());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(3.0f, std::max(0.0f, (height - px) * 0.5f)));
    ImGui::PushID("deck_channels");

    bool open = false;
    const auto tip = [&](const char* text) {
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", text);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) { open = true; }
            // the wheel over the control steps a channel (away from you = next, as the counter tunes up)
            const float wheel = ImGui::GetIO().MouseWheel;
            if (c.mode == cu::Mode::On && wheel != 0.0f) { send(wheel > 0.0f ? kNext : kPrevious, std::string()); }
        }
    };
    const auto key = [&](const char* id, const std::string& words, float x, float w) {
        ImGui::SetCursorScreenPos(ImVec2(x, tl.y));
        return ImGui::Button((words + "###" + id).c_str(), ImVec2(w, height));
    };

    if (c.mode == cu::Mode::On) {
        const float side = height;
        const float mid = std::max(24.0f, width - 3.0f * (side + 2.0f));
        if (key("down", "<", tl.x, side)) { send(kPrevious, std::string()); }
        census_item("deck:channels.down");
        tip(tr("Previous channel"));
        if (c.away) { ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); }
        const bool number = key("number", c.text, tl.x + side + 2.0f, mid);
        if (c.away) { ImGui::PopStyleColor(); }
        if (number) { open = true; }
        census_item("deck:channels.number");
        tip(tr("Wheel: previous or next channel. Click the number to type one. Right-click for all channel plans."));
        if (key("up", ">", tl.x + side + 2.0f + mid + 2.0f, side)) { send(kNext, std::string()); }
        census_item("deck:channels.up");
        tip(tr("Next channel"));
        if (key("leave", "x", tl.x + width - side, side)) { send(kLeave, std::string()); }
        census_item("deck:channels.leave");
        tip(tr("Leave channel mode"));
    } else if (c.mode == cu::Mode::Offer) {
        const float side = height;
        if (key("offer", face, tl.x, width - side - 2.0f)) { send(kSetPlan, c.planId + "\t" + c.label); }
        census_item("deck:channels.key");
        const std::string offerTip = c.text + "\n" + tr("Press to tune by channel from here. Nothing is retuned until you press. Right-click for all channel plans.");
        tip(offerTip.c_str());
        if (key("plans", "v", tl.x + width - side, side)) { open = true; }
        census_item("deck:channels.plans");
        tip(tr("Channel plans"));
    } else {
        if (key("open", c.text, tl.x, std::min(width, std::max(90.0f, textW + 24.0f)))) { open = true; }
        census_item("deck:channels.key");
        tip(tr("Tune by channel number: CB, PMR446, marine VHF and others."));
    }

    ImGui::PopID();
    ImGui::PopStyleVar();
    ImGui::PopFont();

    if (open) {
        deckChannelNote_.clear();
        deckChannelGo_[0] = '\0';
        ImGui::OpenPopup(kPopup);
        ImGui::SetNextWindowPos(ImVec2(tl.x, tl.y + height + 2.0f));
    }
    if (!ImGui::BeginPopup(kPopup)) { return; }
    if (c.mode == cu::Mode::On) {
        ImGui::TextDisabled("%s", c.text.c_str());
        if (ImGui::MenuItem(trId("Previous channel"))) { send(kPrevious, std::string()); }
        if (ImGui::MenuItem(trId("Next channel"))) { send(kNext, std::string()); }
        if (ImGui::IsWindowAppearing()) { ImGui::SetKeyboardFocusHere(); }
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.0f);
        if (ImGui::InputText(trId("Go to channel"), deckChannelGo_, sizeof(deckChannelGo_), ImGuiInputTextFlags_EnterReturnsTrue)) {
            const std::string to = cu::resolveChannel(c.planId, deckChannelGo_);
            if (!to.empty()) {
                send(kGoTo, to);
                deckChannelNote_.clear();
                ImGui::CloseCurrentPopup();
            } else {
                const cu::Family* f = cu::familyOfPlan(c.planId);
                deckChannelNote_ = cascade::core::formatText(tr("%s has no channel %s"), f != nullptr ? tr(f->shortName) : "", deckChannelGo_);
            }
        }
        census_item("deck:channels.menu.goto");
        if (!deckChannelNote_.empty()) {
            census::note("deck:channels.refused");
            ImGui::TextUnformatted(deckChannelNote_.c_str());
        }
        if (ImGui::MenuItem(trId("Leave channel mode"))) { send(kLeave, std::string()); }
        ImGui::Separator();
    }
    ImGui::TextDisabled("%s", tr("Channel plans"));
    for (const cu::Family& f : cu::families()) {
        const std::string name = cu::familyName(f) + "###plan_" + f.plans.front().id;
        const std::string region = cu::regionOf(f);
        const bool active = cu::familyOfPlan(plan) == &f;
        if (f.plans.size() == 1) {
            if (ImGui::MenuItem(name.c_str(), region.c_str(), active)) { send(kSetPlan, f.plans.front().id); }
            census_item(("deck:channels.menu." + std::string(f.plans.front().id)).c_str());
        } else if (ImGui::BeginMenu(name.c_str())) {
            ImGui::TextDisabled("%s", region.c_str());
            for (const cu::Variant& v : f.plans) {
                if (ImGui::MenuItem((cu::variantName(v.id) + "###" + v.id).c_str(), nullptr, plan == v.id)) { send(kSetPlan, v.id); }
                census_item(("deck:channels.menu." + std::string(v.id)).c_str());
            }
            ImGui::EndMenu();
        } else {
            census_item(("deck:channels.menu." + std::string(f.plans.front().id)).c_str());
        }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) { ImGui::CloseCurrentPopup(); }   // Escape shuts it, as it does the view key's list
    ImGui::EndPopup();
}

}  // namespace cascade::gui
