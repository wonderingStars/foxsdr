// TICKS THAT FOLLOW THE PROGRAM (0.99.122, fault E of the drive): a tester's Columns list ticked Altitude, pressed "Reset to default", and the column went while its box stayed ticked;
// the next press on it did nothing that could be seen. A Checkbox used to assign its own `checked` on a press, and in Slint that ends a one-way `checked: model.x` binding for good.
// With `follows` set, a press only asks, and what the program publishes moves the tick.
//
// Every checkbox that has `follows` set is driven here in the product's own component (ui/specimens/checkbox_follow_specimen.slint), one step after another:
//   the press asks for the other value, and the box still shows what the program holds (a refusal leaves it truthfully there);
//   the program confirms, and the box moves; the program changes it later by itself (Reset, a preset, a profile), and the box follows;
//   the screen reader's press asks in the same way. The keyboard's Space is checked on a bare checkbox (it is the same toggle() for all).
#include "render_harness.hpp"
#include "test_check.hpp"

#include "checkbox_follow_specimen.h"
#include "../page_keep.hpp"

#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>

#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace foxsdr::slinttest;
using std::chrono::milliseconds;

#define CHECKV(cond, ...)                         \
    do {                                          \
        const bool ok_ = static_cast<bool>(cond); \
        CHECK(ok_);                               \
        if (!ok_) {                               \
            std::printf("      ");                \
            std::printf(__VA_ARGS__);              \
            std::printf("\n");                    \
        }                                         \
    } while (0)

namespace {
slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }
template <class T>
std::shared_ptr<slint::VectorModel<T>> modelOf(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

// What the host holds: every value a checkbox shows. A page is built from it at each publish, with NEW models, as the publisher builds one.
struct Held {
    int kind = 5;
    float viewW = 1240.f;
    bool column = false, onScreen = false, coverage = false, trails = true, altColours = false, layer = false;
    bool filterOn = false, filterGround = false, filterMilitary = false;
    bool mutes = false, keep = false, follow = false, remote = false, monitor = false, dataFlat = false, globe = false;
};

PageTab makePage(const Held& h) {
    PageTab t{};
    t.id = ss("p");
    t.kind = h.kind;
    t.title = ss("Page");
    if (h.kind == 5) {
        t.map.cols_open = true;
        MapColumnChoice c{};
        c.key = ss("altitude");
        c.label = ss("Altitude");
        c.shown = h.column;
        t.map.col_choices = modelOf(std::vector<MapColumnChoice>{c});
        t.map.on_screen_only = h.onScreen;
        t.map.coverage_on = h.coverage;
        t.map.trails_on = h.trails;
        t.map.alt_colours = h.altColours;
        LayerRow l{};
        l.label = ss("Night shade");
        l.on = h.layer;
        l.enabled = true;
        t.map.j.layers = modelOf(std::vector<LayerRow>{l});
        t.map.j.layers_open = true;
        t.map.j.filter.shown = true;
        t.map.j.filter.enabled = h.filterOn;
        t.map.j.filter.hide_ground = h.filterGround;
        t.map.j.filter.military = h.filterMilitary;
        t.map.j.filter.plugin_fields = true;
    } else if (h.kind == 14) {
        t.mute_shown = true;
        t.mutes = h.mutes;
    } else if (h.kind == 7) {
        t.module.keep_shown = true;
        t.module.keep_running = h.keep;
    } else if (h.kind == 1) {
        t.follow = h.follow;
    } else if (h.kind == 11) {
        t.transmit.have = true;
        t.transmit.key_enabled = true;
        t.transmit.remote_armed = h.remote;
        t.transmit.monitor = h.monitor;
        t.transmit.data_flat = h.dataFlat;
    } else if (h.kind == 3) {
        t.globe.offered = true;
        t.globe.active = true;
        GlobeControl g{};
        g.id = 7;
        g.kind = 1;
        g.label = ss("GREYLINE");
        g.value = h.globe ? 1 : 0;
        g.enabled = true;
        t.globe.controls = modelOf(std::vector<GlobeControl>{g});
    }
    return t;
}
}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = CheckboxFollowSpecimen::create();
    auto& win = ui->window();
    Held h;
    std::vector<bool> said;   // what the presses asked the host for

    const auto draw = [&]() {
        render(ui, 1600, 1600);
        settle(milliseconds(30));
        render(ui, 1600, 1600);
    };
    const auto publishPage = [&]() {
        ui->set_view_w(h.viewW);
        PageTab t = makePage(h);
        foxsdr::slinthost::keepPageModels(ui->get_page(), t);   // the product's publisher does exactly this: the rows stay the same controls
        ui->set_page(t);
        draw();
    };
    using Role = slint::language::AccessibleRole;
    const auto find = [&](const std::string& label, Role role) {
        std::vector<slint::testing::ElementHandle> out;
        for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
            const auto er = e.accessible_role();
            if (er && *er == role) { out.push_back(e); }
        }
        return out;
    };
    const auto pressKey = [&](const std::string& label) {
        const auto v = find(label, Role::Button);
        CHECKV(v.size() == 1, "%s: %zu keys", label.c_str(), v.size());
        if (v.size() == 1) { v[0].invoke_accessible_default_action(); draw(); }
    };

    // One checkbox through the whole story. `set` is the host publishing a value.
    const auto story = [&](const char* name, const std::string& label, const std::function<void(bool)>& set) {
        const auto shows = [&]() -> int {
            const auto v = find(label, Role::Checkbox);
            if (v.size() != 1) { return -1; }
            return v[0].accessible_checked().value_or(false) ? 1 : 0;
        };
        const auto click = [&]() {
            const auto v = find(label, Role::Checkbox);
            if (v.size() != 1) { return; }
            const auto p = v[0].absolute_position();
            const auto s = v[0].size();
            const slint::LogicalPosition at({p.x + 7.f, p.y + s.height / 2});
            win.dispatch_pointer_move_event(at);
            win.dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
            win.dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
            draw();
        };
        set(false);
        CHECKV(shows() == 0, "%s: at the start the box shows %d (-1: not exactly one on the sheet)", name, shows());
        if (shows() != 0) { return; }
        said.clear();
        click();
        CHECKV(said.size() == 1 && said[0], "%s: a press asked %zu times (wanted once, for on)", name, said.size());
        CHECKV(shows() == 0, "%s: before the program answers, and when it refuses, the box shows %d (wanted unticked)", name, shows());
        set(false);
        CHECKV(shows() == 0, "%s: refused: shows %d", name, shows());
        set(true);
        CHECKV(shows() == 1, "%s: confirmed: shows %d", name, shows());
        set(false);
        CHECKV(shows() == 0, "%s: the program turned it off by itself (Reset): shows %d", name, shows());
        set(true);
        CHECKV(shows() == 1, "%s: and on again: shows %d", name, shows());
        set(false);
        said.clear();
        click();
        CHECKV(said.size() == 1 && said[0], "%s: ticked, reset, pressed again: asked %s (wanted on)", name, said.empty() ? "nothing" : said[0] ? "on" : "off");
        set(true);
        said.clear();
        const auto v = find(label, Role::Checkbox);
        if (v.size() == 1) { v[0].invoke_accessible_default_action(); draw(); }
        CHECKV(said.size() == 1 && !said[0], "%s: the screen reader's press asked %zu times (wanted once, for off)", name, said.size());
        CHECKV(shows() == 1, "%s: the screen reader's press, unanswered: shows %d", name, shows());
    };
    const auto onPage = [&](const char* name, const std::string& label, bool Held::*field) {
        story(name, label, [&](bool v) { h.*field = v; publishPage(); });
    };

    auto& kit = ui->global<KitEvents>();
    auto& mapj = ui->global<MapJEvents>();
    kit.on_page_map_on_screen([&](int, bool v) { said.push_back(v); });
    kit.on_page_map_coverage([&](int, bool v) { said.push_back(v); });
    kit.on_page_map_trails([&](int, bool v) { said.push_back(v); });
    kit.on_page_map_alt_colours([&](int, bool v) { said.push_back(v); });
    kit.on_page_module_keep([&](int, bool v) { said.push_back(v); });
    kit.on_page_log_follow([&](int, bool v) { said.push_back(v); });
    mapj.on_act([&](int, slint::SharedString op, slint::SharedString arg) {
        const std::string o(op), a(arg);
        if (o == "col-show" || o == "layer" || o.rfind("filter-", 0) == 0) { said.push_back(!a.empty() && a.back() == '1'); }
    });
    ui->global<MenuEvents>().on_mute([&](int, bool v) { said.push_back(v); });
    ui->global<TransmitEvents>().on_remote_toggled([&](bool v) { said.push_back(v); });
    ui->global<TransmitEvents>().on_monitor_toggled([&](bool v) { said.push_back(v); });
    ui->global<TransmitEvents>().on_data_flat_toggled([&](bool v) { said.push_back(v); });
    ui->global<GlobeEvents>().on_toggled([&](int, int, bool v) { said.push_back(v); });
    ui->global<ScopeEvents>().on_demod_auto([&](bool v) { said.push_back(v); });
    ui->on_grant_toggled([&](int, bool v) { said.push_back(v); });
    ui->on_mute_toggled([&](bool v) { said.push_back(v); });

    // ---------------------------------------------------------------- the map page: the Columns list, the switches, the layers and the filter
    ui->set_what(0);
    h.kind = 5;
    publishPage();
    onPage("map: the Columns list", "Altitude", &Held::column);
    onPage("map: On screen only", "On screen only", &Held::onScreen);
    pressKey("Map options");
    onPage("map: Coverage", "Coverage", &Held::coverage);
    onPage("map: Trails", "Trails", &Held::trails);
    h.trails = true;
    onPage("map: Altitude colours", "Altitude colours", &Held::altColours);
    onPage("map: a layer", "Night shade", &Held::layer);
    onPage("map: Filter aircraft", "Filter aircraft", &Held::filterOn);
    onPage("map: Hide on ground", "Hide on ground", &Held::filterGround);
    onPage("map: Military or interesting", "Military or interesting", &Held::filterMilitary);
    h.viewW = 420.f;   // a narrow page draws "On screen only" in the options instead of the toolbar
    publishPage();
    if (find("On screen only", Role::Checkbox).empty()) { pressKey("Map options"); }
    onPage("map, narrow: On screen only", "On screen only", &Held::onScreen);
    h.viewW = 1240.f;

    // ---------------------------------------------------------------- the other pages
    h.kind = 14;
    publishPage();
    onPage("plugin settings page: Mute audio", "Mute audio while running", &Held::mutes);
    h.kind = 7;
    publishPage();
    onPage("module page: Keep running", "Keep running", &Held::keep);
    h.kind = 1;
    publishPage();
    onPage("decoder output: Follow", "Follow", &Held::follow);
    h.kind = 11;
    publishPage();
    onPage("transmit: Allow remote transmit", "Allow remote transmit", &Held::remote);
    onPage("transmit: Listen while transmitting", "Listen while transmitting", &Held::monitor);
    onPage("transmit: DATA (flat)", "DATA (flat)", &Held::dataFlat);
    h.kind = 3;
    publishPage();
    onPage("3D view: a control", "GREYLINE", &Held::globe);

    // ---------------------------------------------------------------- the demod scope, the Receiver control card, a drawer entry
    ui->set_what(1);
    story("demod scope: AUTO", "AUTO", [&](bool v) {
        DemodModel m{};
        m.auto_gain = v;
        ui->set_demod(m);
        draw();
    });
    ui->set_what(2);
    story("Receiver control card: a grant", "a.dll. no module of this name is fitted here - grant kept", [&](bool v) {
        StaleGrant g{};
        g.file = ss("a.dll");
        g.granted = v;
        ui->set_stale(modelOf(std::vector<StaleGrant>{g}));
        draw();
    });
    ui->set_what(3);
    story("plugin drawer: Mute audio", "Mute audio while running", [&](bool v) {
        ui->set_mutes(v);
        draw();
    });

    // ---------------------------------------------------------------- bare checkboxes: the keyboard, and the default is what it was
    ui->set_what(4);
    ui->set_value(false);
    draw();
    int asked = -1;
    ui->on_follows_toggled([&](bool v) { asked = v ? 1 : 0; });
    ui->on_plain_toggled([&](bool) {});
    ui->invoke_focus_follows();
    win.dispatch_key_press_event(ss(" "));
    win.dispatch_key_release_event(ss(" "));
    draw();
    CHECKV(asked == 1, "the keyboard's Space asked %d (wanted on)", asked);
    const auto bare = find("following", Role::Checkbox);
    CHECKV(bare.size() == 1 && !bare[0].accessible_checked().value_or(true), "the keyboard's press, unanswered, left the box unticked");
    const auto plain = find("plain", Role::Checkbox);
    CHECKV(plain.size() == 1, "the plain box");
    if (plain.size() == 1) {
        plain[0].invoke_accessible_default_action();
        draw();
        CHECKV(ui->get_plain_checked(), "a checkbox without `follows` still ticks itself, as before");
    }

    return testSummary("test_slint_checkbox_follow");
}
