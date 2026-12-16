// The centre's tab row (ui/tab_strip.slint), 0.99.122: with enough plugins the tabs ran past the right edge, "+ Window" half off and the new tab's close key out of reach. Every tab,
// every close key and "+ Window" is whole, over no other, and answers the pointer, at every width; with few tabs nothing moves.
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "render_harness.hpp"
#include "test_check.hpp"

#include "tab_strip_specimen.h"
#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>   // after the generated header

using namespace foxsdr::slinttest;
using Role = slint::language::AccessibleRole;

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

namespace {
struct Box {
    float x0, y0, x1, y1;
    std::string name;
};
}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = TabStripSpecimen::create();
    const char* const names[2][9] = {{"AIS", "AIS map", "AIS ships", "ADS-B map", "Satellites", "Satellites map", "Radiosondes (EXPERIMENTAL)", "APRS", "Decoder output"},
                                     {"AIS", "AIS-Karte", "AIS-Schiffe", "ADS-B-Karte", "Satelliten", "Satellitenkarte", "Radiosonden (EXPERIMENTELL)", "APRS-Stationen", "Dekoder-Ausgabe"}};
    const auto draw = [&] {
        render(ui, 1700, 700);
        settle(std::chrono::milliseconds(30));
        render(ui, 1700, 700);
    };
    const auto gather = [&](Role role) {
        std::vector<Box> out;
        slint::testing::ElementHandle::visit_elements(ui, [&](const slint::testing::ElementHandle& e) {
            const auto r = e.accessible_role();
            if (!r || *r != role) { return; }
            const auto p = e.absolute_position();
            const auto s = e.size();
            const auto l = e.accessible_label();
            out.push_back({p.x, p.y, p.x + s.width, p.y + s.height, l ? std::string(*l) : std::string()});
        });
        return out;
    };
    const auto press = [&](const Box& b, float down) {
        const slint::LogicalPosition at({(b.x0 + b.x1) / 2, (b.y0 + b.y1) / 2});
        ui->set_last(slint::SharedString(""));
        ui->window().dispatch_pointer_move_event(at);
        ui->window().dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
        if (down > 0) { ui->window().dispatch_pointer_move_event(slint::LogicalPosition({at.x, at.y + down})); }
        ui->window().dispatch_pointer_release_event(slint::LogicalPosition({at.x, at.y + down}), slint::PointerEventButton::Left);
        settle(std::chrono::milliseconds(600));
        return std::string(ui->get_last());
    };

    for (int lang = 0; lang < 2; ++lang) {
        CHECK(slint::select_bundled_translation(lang ? "de" : ""));
        for (const int total : {3, 6, 7, 12}) {
            const int n = total - 3;
            std::vector<PageTab> pages;
            for (int i = 0; i < n; ++i) {
                PageTab t{};
                t.title = slint::SharedString(names[lang][i]);
                pages.push_back(t);
            }
            ui->set_pages(std::make_shared<slint::VectorModel<PageTab>>(pages));
            for (const float w : {664.f, 920.f, 1024.f, 1240.f, 1280.f, 1600.f}) {
                const std::string at = std::string(lang ? "de " : "en ") + std::to_string(total) + " tabs, " + std::to_string(static_cast<int>(w));
                ui->set_strip_w(w);
                draw();
                if (total == 12 && (w == 664.f || w == 1240.f)) { render(ui, 1700, 700).savePng(shotDir() + "tab-strip-" + (lang ? "de-" : "en-") + std::to_string(static_cast<int>(w)) + ".png"); }
                const float h = ui->get_strip_h();
                const auto tabs = gather(Role::Tab);
                const auto keys = gather(Role::Button);
                CHECKV(static_cast<int>(tabs.size()) == total + 1, "%s: %d tabs, not %d", at.c_str(), static_cast<int>(tabs.size()), total + 1);
                CHECKV(static_cast<int>(keys.size()) == n, "%s: %d close keys, not %d", at.c_str(), static_cast<int>(keys.size()), n);
                float sum = 0;
                for (std::size_t i = 0; i < tabs.size(); ++i) {
                    const Box& a = tabs[i];
                    sum += a.x1 - a.x0;
                    CHECKV(a.x0 >= -0.5f && a.x1 <= w + 0.5f && a.y0 >= -0.5f && a.y1 <= h + 0.5f, "%s: tab %s at %.0f..%.0f, y %.0f..%.0f is outside the row %.0f x %.0f", at.c_str(), a.name.c_str(), a.x0, a.x1, a.y0, a.y1, w, h);
                    for (std::size_t j = i + 1; j < tabs.size(); ++j) {
                        const Box& b = tabs[j];
                        const bool over = std::min(a.x1, b.x1) - std::max(a.x0, b.x0) > 0.5f && std::min(a.y1, b.y1) - std::max(a.y0, b.y0) > 0.5f;
                        CHECKV(!over, "%s: tab %s lies over tab %s", at.c_str(), a.name.c_str(), b.name.c_str());
                    }
                }
                for (const Box& k : keys) { CHECKV(k.x0 >= 0 && k.x1 <= w + 0.5f && k.y1 <= h + 0.5f, "%s: %s at %.0f..%.0f is outside the row", at.c_str(), k.name.c_str(), k.x0, k.x1); }
                if (ui->get_rows() > 1) { CHECKV(sum > w - 16.f, "%s: %d rows for tabs %.0f wide in all", at.c_str(), static_cast<int>(ui->get_rows()), sum); }
                CHECKV(std::fabs(h - ui->get_rows() * 32.f) < 0.5f || ui->get_rows() == 1, "%s: the row is %.0f high for %d rows", at.c_str(), h, static_cast<int>(ui->get_rows()));
                // few tabs: one row from 8 px, each at its usual width and hard against the one before, as it always was
                if (total == 3 && tabs.size() == 4) {
                    for (std::size_t i = 0; i < tabs.size(); ++i) {
                        CHECKV(std::fabs(tabs[i].x0 - (i ? tabs[i - 1].x1 : 8.f)) < 0.5f && tabs[i].y0 < 0.5f && tabs[i].x1 - tabs[i].x0 >= 96.f, "%s: tab %s at %.0f..%.0f has moved", at.c_str(), tabs[i].name.c_str(), tabs[i].x0, tabs[i].x1);
                    }
                }
                if (total == 3 && !tabs.empty()) { CHECKV(ui->get_rows() == 1 && std::fabs(tabs[0].x0 - 8.f) < 0.5f && tabs[0].x1 - tabs[0].x0 >= 96.f, "%s: three tabs have moved", at.c_str()); }
                if (!tabs.empty() && !keys.empty()) {
                    const std::string closed = press(keys.back(), 0);
                    CHECKV(closed == "close " + std::to_string(n - 1), "%s: a press on the last close key gave '%s'", at.c_str(), closed.c_str());
                    const std::string added = press(tabs.back(), 0);
                    CHECKV(added == "add", "%s: a press on + Window gave '%s'", at.c_str(), added.c_str());
                    Box label = tabs[tabs.size() - 2];
                    label.x1 = label.x0 + 24.f;   // away from the close key
                    const std::string torn = press(label, 40.f);
                    CHECKV(torn == "torn " + std::to_string(n - 1), "%s: a drag down from the last page tab gave '%s'", at.c_str(), torn.c_str());
                }
            }
        }
    }
    // the Simple plugin menus have no "+ Window": the rows are still told from where the tabs end
    {
        ui->set_menus_simple(true);
        ui->set_strip_w(664.f);
        draw();
        const auto tabs = gather(Role::Tab);
        CHECKV(tabs.size() == 12u, "Simple plugin menus: %d tabs, not 12", static_cast<int>(tabs.size()));
        float low = 0;
        for (const Box& a : tabs) {
            low = std::max(low, a.y1);
            CHECKV(a.x0 >= -0.5f && a.x1 <= 664.5f && a.y1 <= ui->get_strip_h() + 0.5f, "Simple plugin menus: tab %s is outside the row", a.name.c_str());
        }
        CHECKV(std::fabs(ui->get_strip_h() - low) < 0.5f, "Simple plugin menus: the row is %.0f high and the last tab ends at %.0f", ui->get_strip_h(), low);
        ui->set_menus_simple(false);
    }
    CHECK(slint::select_bundled_translation(""));
    return testSummary("test_slint_tab_strip");
}
