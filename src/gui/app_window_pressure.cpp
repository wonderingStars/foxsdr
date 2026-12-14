// app_window_pressure.cpp - THE "THIS COMPUTER IS SHORT" OFFER IN THE CLASSIC WINDOW (lane TB1, 0.99.120).
//
// WHAT THE OWNER ASKED (9 Dec 2026): the program never closes a plugin because processors are short. It says so, in the place the window already uses for notices
// (the top of the rail, with the fault notices and the team messages), lists the running plugins nothing is using (ticked, costliest first, with their cost as a share
// of a processor) and the ones in use apart (not ticked), and waits for "Close these" or "Keep everything running". No pop-up, no focus taken, no sound, nothing
// covering the spectrum. The engine decides what is offered (fact.pluginPressure); this draws it and sends the answer.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gui/app_window.hpp"

#include <cfloat>
#include <string>
#include <utility>

#include <imgui.h>

#include "core/app_commands.hpp"
#include "core/i18n.hpp"
#include "core/plugin_pressure_text.hpp"
#include "gui/theme.hpp"
#include "gui/ui_census.hpp"

namespace cascade::gui {

using cascade::i18n::trId;

void AppWindow::drawPluginPressureOffer() {
    if (uiSession_ == nullptr) { return; }
    std::string text;
    cascade::core::WireOffer fresh;
    if (!readFactText("fact.pluginPressure", text) || !cascade::core::decodeOffer(text, fresh)) {
        pressureOffer_ = cascade::core::WireOffer{};
        return;
    }
    pressureOffer_ = std::move(fresh);   // (its costs move about once a second; the ticks below are kept by plugin id)
    if (pressureOffer_.serial != pressureTickSerial_) {
        pressureTicks_.clear();
        pressureTickSerial_ = pressureOffer_.serial;
    }
    namespace words = cascade::core::pressure_text;
    cascade::gui::census::note("pressure:card");
    ImGui::PushID("pluginPressure");
    ImGui::PushStyleColor(ImGuiCol_Text, cascade::gui::theme::warning());
    ImGui::TextWrapped("%s", words::title().c_str());
    ImGui::PopStyleColor();
    ImGui::TextWrapped("%s", words::body().c_str());

    std::string ticked;
    std::size_t tickedCount = 0;
    bool wroteUnusedHead = false;
    bool wroteInUseHead = false;
    int index = 0;
    for (const cascade::core::OfferItem& it : pressureOffer_.items) {
        const bool unused = it.reason == cascade::core::UseReason::None;
        if (unused && !wroteUnusedHead) {
            wroteUnusedHead = true;
            ImGui::Spacing();
            ImGui::TextUnformatted(words::unusedHead().c_str());
        } else if (!unused && !wroteInUseHead) {
            wroteInUseHead = true;
            ImGui::Spacing();
            ImGui::TextUnformatted(words::inUseHead().c_str());
        }
        ImGui::PushID(it.id.c_str());
        const auto found = pressureTicks_.find(it.id);
        bool tick = found != pressureTicks_.end() ? found->second : it.preTicked;
        if (ImGui::Checkbox(it.name.c_str(), &tick)) { pressureTicks_[it.id] = tick; }
        const ImVec2 k0 = ImGui::GetItemRectMin();
        const ImVec2 k1 = ImGui::GetItemRectMax();
        cascade::gui::census::rect("pressure:tick:", index, k0.x, k0.y, k1.x, k1.y);
        cascade::gui::census::note("pressure:id:", it.id);
        ImGui::Indent();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", words::itemNote(it).c_str());
        ImGui::PopStyleColor();
        ImGui::Unindent();
        ImGui::PopID();
        if (tick) {
            if (tickedCount > 0) { ticked += '\n'; }
            ticked += it.id;
            ++tickedCount;
        }
        ++index;
    }
    ImGui::Spacing();
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    ImGui::BeginDisabled(tickedCount == 0);
    if (ImGui::Button(trId("Close these"), ImVec2(half, 0.0f))) {
        uiSubmit(cascade::core::cmd::makeText(FOXAPP_OP_PLUGIN_PRESSURE, ticked, 1, static_cast<std::int64_t>(pressureOffer_.serial)));
    }
    ImGui::EndDisabled();
    {
        const ImVec2 r0 = ImGui::GetItemRectMin();
        const ImVec2 r1 = ImGui::GetItemRectMax();
        cascade::gui::census::rect("pressure:close", r0.x, r0.y, r1.x, r1.y);
    }
    ImGui::SameLine();
    if (ImGui::Button(trId("Keep everything running"), ImVec2(-FLT_MIN, 0.0f))) {
        uiSubmit(cascade::core::cmd::makeInt(FOXAPP_OP_PLUGIN_PRESSURE, 2, static_cast<std::int64_t>(pressureOffer_.serial)));
    }
    {
        const ImVec2 k0 = ImGui::GetItemRectMin();
        const ImVec2 k1 = ImGui::GetItemRectMax();
        cascade::gui::census::rect("pressure:keep", k0.x, k0.y, k1.x, k1.y);
    }
    ImGui::Separator();
    ImGui::PopID();
}

}  // namespace cascade::gui
