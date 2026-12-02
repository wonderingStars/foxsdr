// app_window_patch_table.cpp - the patch's TABLE part in this window (lane E32): the decoder lines routed into each Table's rows, and the part's face. EVERY RULE is the
// core's (core/patch_table.hpp, patch_table_feed.hpp), shared with the new window, and every sentence is core/patch_table_words.hpp's.
//
// The rows are held in memory by this window and nowhere else: nothing here writes a file or a setting, and nothing is sent.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gui/app_window.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include <imgui.h>

#include "core/patch_table_feed.hpp"
#include "core/patch_table_words.hpp"
#include "gui/theme.hpp"
#include "gui/ui_census.hpp"

namespace cascade::gui {

namespace pc = cascade::core::patch;

// THE ROWS EACH TABLE IS GIVEN, from the window's copy of DECODER_LINES, every frame whether or not the patch is drawn (rows keep arriving while the user is elsewhere). Only the rows
// above the highest routed are taken. With no Table in the patch they are passed over, so a Table added later starts with what is said from then on.
void AppWindow::routePatchTableRows() {
    patchTableFeed_.dropGone(patchDraft_);
    const std::deque<DecoderLineRow>& lines = decoderLineCache_.lines;
    if (lines.empty() || lines.back().id <= patchTableFeed_.routedId()) { return; }
    if (patchDraft_.count(pc::NodeKind::Table) == 0u) {
        patchTableFeed_.skipTo(lines.back().id);
        return;
    }
    std::size_t first = lines.size();
    while (first > 0 && lines[first - 1].id > patchTableFeed_.routedId()) { --first; }
    std::vector<pc::DecoderRowIn> fresh;
    fresh.reserve(lines.size() - first);
    for (std::size_t i = first; i < lines.size(); ++i) {
        const DecoderLineRow& row = lines[i];
        pc::DecoderRowIn r;
        r.id = row.id;
        r.node = static_cast<pc::NodeId>(row.node);
        r.part = row.part;
        r.spaces = row.spaces;
        r.name = row.plugin;
        r.text = row.text;
        fresh.push_back(std::move(r));
    }
    const std::int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    patchTableFeed_.take(fresh, patchDraft_, patchLists().parts, nowMs, pc::tableReceiverName());
}

// THE FACE: FIND, PAUSE and the counts on one line; under them the rows in a table of its own, whose heading row stays put while the rows scroll. A heading is a key that sorts; a row is a
// key that marks it with the table's selected look; a long message wraps inside its row.
void AppWindow::drawPatchTableFace(const pc::Node& n, float width, float bottomY, float drawZoom) {
    pc::TableData& t = patchTableFeed_.of(n.id);

    char find[128];
    cascade::core::formatUtf8(find, sizeof(find), "%s", t.find().c_str());
    ImGui::SetNextItemWidth(std::min(190.0f * drawZoom, width * 0.42f));
    if (ImGui::InputTextWithHint("##tablefind", pc::tableFindHint(), find, sizeof(find))) { t.setFind(find); }
    census::rect("patchtable:find", ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y);
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", pc::tableFindTooltip()); }
    ImGui::SameLine();
    const std::string pause = std::string(pc::tablePauseLabel(t)) + "###tablepause";
    if (ImGui::SmallButton(pause.c_str())) { t.setPaused(!t.paused()); }
    census::rect("patchtable:pause", ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y);
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", pc::tablePauseTooltip()); }

    const std::vector<const pc::TableRow*> view = t.view();   // after the two keys: what they changed is drawn this frame
    census::note("patchtable:rows:", std::to_string(view.size()));
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, theme::vec(t.paused() ? theme::kAmber : theme::kInkMuted));
    ImGui::TextUnformatted(pc::tableStatusText(t, view.size()).c_str());
    ImGui::PopStyleColor();

    const float height = bottomY - ImGui::GetCursorScreenPos().y - 4.0f * drawZoom;
    if (height < 30.0f || width < 80.0f) { return; }
    const bool fields = t.hasFields();
    pc::TableColumn columns[pc::kTableColumns];
    int count = 0;
    columns[count++] = pc::TableColumn::Time;
    columns[count++] = pc::TableColumn::From;
    if (fields) {
        columns[count++] = pc::TableColumn::Address;
        columns[count++] = pc::TableColumn::Function;
    }
    columns[count++] = pc::TableColumn::Message;
    const std::uint64_t selected = t.selected();
    std::uint64_t pressedRow = 0;
    int pressedHeading = -1;
    // (the table's id names its shape: ImGui keeps a table's column count with its id)
    if (ImGui::BeginTable(fields ? "##patchtable5" : "##patchtable3", count, ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit, ImVec2(width, height))) {
        for (int c = 0; c < count; ++c) {
            const pc::TableColumn col = columns[c];
            const float w = col == pc::TableColumn::Time ? 62.0f : col == pc::TableColumn::From ? 104.0f : col == pc::TableColumn::Address ? 62.0f : col == pc::TableColumn::Function ? 62.0f : 0.0f;
            ImGui::TableSetupColumn(pc::tableHeadingText(col), col == pc::TableColumn::Message ? ImGuiTableColumnFlags_WidthStretch : ImGuiTableColumnFlags_WidthFixed, w * drawZoom);
        }
        ImGui::TableSetupScrollFreeze(0, 1);   // the headings stay in view
        ImGui::PushTextWrapPos(-1.0f);         // the face's own wrap position is the page's: a cell wraps only where this says
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
        for (int c = 0; c < count; ++c) {
            ImGui::TableSetColumnIndex(c);
            ImGui::PushID(c);
            const bool sorted = t.sortColumn() == columns[c];
            const std::string label = std::string(pc::tableHeadingText(columns[c])) + "###heading";
            if (ImGui::Selectable(label.c_str(), false)) { pressedHeading = static_cast<int>(columns[c]); }
            census::rect("patchtable:heading:" + std::to_string(static_cast<int>(columns[c])), ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y);
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", pc::tableHeadingTooltip()); }
            if (sorted) {   // an arrow drawn, not a letter: not every font the window may be using has one
                const ImVec2 r0 = ImGui::GetItemRectMin();
                const float h = ImGui::GetTextLineHeight();
                const float x = r0.x + ImGui::CalcTextSize(pc::tableHeadingText(columns[c])).x + 4.0f * drawZoom;
                const float a = 3.5f * drawZoom;
                const float y = r0.y + 0.5f * h;
                const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
                if (t.descending()) {
                    ImGui::GetWindowDrawList()->AddTriangleFilled(ImVec2(x, y - a * 0.6f), ImVec2(x + 2 * a, y - a * 0.6f), ImVec2(x + a, y + a * 0.8f), ink);
                } else {
                    ImGui::GetWindowDrawList()->AddTriangleFilled(ImVec2(x, y + a * 0.6f), ImVec2(x + a, y - a * 0.8f), ImVec2(x + 2 * a, y + a * 0.6f), ink);
                }
            }
            ImGui::PopID();
        }
        for (const pc::TableRow* row : view) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(count - 1);
            const float messageW = std::max(40.0f, ImGui::GetContentRegionAvail().x);
            const float rowH = std::max(ImGui::GetTextLineHeight(), ImGui::CalcTextSize(row->message.c_str(), nullptr, false, messageW).y);
            ImGui::TableSetColumnIndex(0);
            if (!ImGui::IsRectVisible(ImVec2(1.0f, rowH))) {   // out of view: its room, and nothing drawn
                ImGui::Dummy(ImVec2(1.0f, rowH));
                continue;
            }
            ImGui::PushID(static_cast<int>(row->seq));
            const ImVec2 at = ImGui::GetCursorPos();
            if (ImGui::Selectable("##row", row->seq == selected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, ImVec2(0.0f, rowH))) { pressedRow = row->seq; }
            if (row == view.front()) { census::rect("patchtable:row:first", ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y, ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y); }
            ImGui::SetCursorPos(at);
            for (int c = 0; c < count; ++c) {
                ImGui::TableSetColumnIndex(c);
                const std::string& cell = pc::tableCell(*row, columns[c]);
                if (columns[c] == pc::TableColumn::Message) {
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + messageW);
                    ImGui::TextUnformatted(cell.c_str());
                    ImGui::PopTextWrapPos();
                } else {
                    ImGui::TextUnformatted(cell.c_str());
                }
            }
            ImGui::PopID();
        }
        ImGui::PopTextWrapPos();
        bool wired = false;
        for (const pc::Wire& w : patchDraft_.wires()) { wired = wired || w.to == n.id; }
        const char* empty = pc::tableEmptyText(t, view.size(), wired);
        if (empty[0] != '\0') {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(count - 1);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::PushStyleColor(ImGuiCol_Text, theme::vec(theme::kInkMuted));
            ImGui::TextUnformatted(empty);
            ImGui::PopStyleColor();
            ImGui::PopTextWrapPos();
        }
        ImGui::EndTable();
    }
    // Applied after the rows are drawn: `view` points into the table's own rows.
    if (pressedHeading >= 0) { t.pressHeading(static_cast<pc::TableColumn>(pressedHeading)); }
    if (pressedRow != 0) { t.select(pressedRow); }
}

}  // namespace cascade::gui
