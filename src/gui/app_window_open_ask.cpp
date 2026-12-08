// app_window_open_ask.cpp - A PLUGIN'S REQUEST TO OPEN A WEB PAGE OR ITS FOLDER, the legacy window's half (0.99.119; the facts and the answers are core/open_ask.hpp's).
//
// THE FAULT. A plugin's panel row ("Open the download page") only ASKS the host (plugin_abi.h request_open_url / request_open_library_folder), and this window drew nothing for
// it at all: the row looked dead and the request could never be confirmed. This draws the confirmation beside the pointer, where the press was made: who asks, exactly what would
// be opened, one key to open it and one to dismiss. NOTHING is opened without that press. It is not modal.
//
// An own window with viewports on (as the torn-off plugin pages are), so it is not drawn behind the page whose row was pressed.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gui/app_window.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

#include <imgui.h>

#include "core/app_commands.hpp"
#include "core/i18n.hpp"
#include "core/open_ask.hpp"
#include "gui/ui_census.hpp"

namespace cascade::gui {

namespace oa = cascade::core::openask;
using cascade::i18n::tr;

void AppWindow::onOpenAskAnswer(const FoxCommandResult& r) {
    const auto it = openAskSent_.find(r.ticket);
    if (it == openAskSent_.end()) { return; }
    if (r.status == FOXAPI_FAILED) { openAskFailed_.emplace_back(it->second, std::string(r.message)); }
    openAskSent_.erase(it);
}

void AppWindow::drawOpenAsk() {
    std::vector<oa::Request> asks;
    std::string text;
    if (readFactText("fact.plugin.open.count", text)) {
        const int count = std::min(std::atoi(text.c_str()), 16);
        for (int i = 1; i <= count; ++i) {
            oa::Request r;
            if (readFactText(("fact.plugin.open." + std::to_string(i)).c_str(), text) && oa::parseRequest(text, r)) { asks.push_back(std::move(r)); }
        }
    }
    if (readFactText("fact.plugin.open.refused.count", text)) {
        const int count = std::min(std::atoi(text.c_str()), 16);
        for (int i = 1; i <= count; ++i) {
            oa::Request r;
            if (readFactText(("fact.plugin.open.refused." + std::to_string(i)).c_str(), text) && oa::parseRefusal(text, r)) { asks.push_back(std::move(r)); }
        }
    }
    if (asks.empty() && openAskFailed_.empty()) { return; }

    const ImGuiIO& io = ImGui::GetIO();
    const float width = ImGui::GetFontSize() * 28.0f;
    // Beside the pointer when it comes up, kept on the screen the pointer is on (or inside the main window where there are no windows of their own).
    const ImGuiViewport* main = ImGui::GetMainViewport();
    ImVec2 lo = main->WorkPos;
    ImVec2 hi(main->WorkPos.x + main->WorkSize.x, main->WorkPos.y + main->WorkSize.y);
    const bool viewports = (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) != 0;
    const ImVec2 mouse = ImGui::IsMousePosValid() ? io.MousePos : main->GetCenter();
    if (viewports) {
        for (const ImGuiPlatformMonitor& m : ImGui::GetPlatformIO().Monitors) {
            if (mouse.x >= m.WorkPos.x && mouse.y >= m.WorkPos.y && mouse.x < m.WorkPos.x + m.WorkSize.x && mouse.y < m.WorkPos.y + m.WorkSize.y) {
                lo = m.WorkPos;
                hi = ImVec2(m.WorkPos.x + m.WorkSize.x, m.WorkPos.y + m.WorkSize.y);
                break;
            }
        }
    }
    const float guess = ImGui::GetFrameHeightWithSpacing() * (3.0f + 5.0f * static_cast<float>(std::min<std::size_t>(asks.size() + openAskFailed_.size(), 3u)));
    const ImVec2 at(std::max(lo.x, std::min(mouse.x + ImGui::GetFontSize(), hi.x - width)), std::max(lo.y, std::min(mouse.y + ImGui::GetFontSize(), hi.y - guess)));
    ImGui::SetNextWindowPos(at, ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, std::max(200.0f, hi.y - lo.y)));
    if (viewports) {
        ImGuiWindowClass cls;
        cls.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge;
        ImGui::SetNextWindowClass(&cls);
    }
    const std::string title = std::string(tr("A plugin asks you to open something")) + "###open_ask";
    if (ImGui::Begin(title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::TextWrapped("%s", tr("Nothing opens until you press its key."));
        int n = 0;
        for (const oa::Request& r : asks) {
            ImGui::PushID(n++);
            ImGui::Separator();
            const bool refused = r.kind == "refused";
            const char* const sentence = refused ? tr("{} asked for a web address that FoxSDR does not accept. Nothing was opened.")
                                         : r.kind == "url" ? tr("{} asks to open a web page")
                                                           : tr("{} asks to open its folder for libraries");
            ImGui::TextWrapped("%s", oa::fill(sentence, r.pluginName).c_str());
            if (!refused) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", r.target.c_str());
                ImGui::PopStyleColor();
                if (ImGui::Button(r.kind == "url" ? tr("Open this address") : tr("Open this folder"))) {
                    const std::uint64_t ticket = uiSubmitTicket(cascade::core::cmd::makeText(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, oa::answerText(r)));
                    if (ticket != 0u) { openAskSent_[ticket] = r.pluginName; }
                }
                if (census::enabled()) {
                    census::note("openask:" + r.kind + ":" + r.pluginName + ":" + r.target);
                    census::rect("openask:" + r.kind + ":open", ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y);
                }
                ImGui::SameLine();
            } else if (census::enabled()) {
                census::note("openask:refused:" + r.pluginName);
            }
            if (ImGui::Button(tr("Dismiss"))) { uiSubmit(cascade::core::cmd::makeText(FOXAPP_OP_PLUGIN_OPEN_DISMISS, oa::answerText(r))); }
            if (census::enabled()) {
                census::rect("openask:" + r.kind + ":dismiss", ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y);
            }
            ImGui::PopID();
        }
        for (std::size_t i = 0; i < openAskFailed_.size();) {
            ImGui::PushID(n++);
            ImGui::Separator();
            ImGui::TextWrapped("%s", oa::fill(tr("FoxSDR could not open what {} asked for."), openAskFailed_[i].first).c_str());
            ImGui::TextWrapped("%s", openAskFailed_[i].second.c_str());
            const bool gone = ImGui::Button(tr("Dismiss"));
            ImGui::PopID();
            if (gone) {
                openAskFailed_.erase(openAskFailed_.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
    ImGui::End();
}

}  // namespace cascade::gui
