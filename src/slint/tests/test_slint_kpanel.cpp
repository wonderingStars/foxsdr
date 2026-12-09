// A LANE PANEL'S WRAPPED VALUE MAKES ITS SECTION TALLER (0.99.119).
//
// THE FAULT: with a plugin's request held, SYSTEM, "Needed libraries" shows its folder's whole path, wrapped over many lines, and the section was not made tall enough
// for them: the "System" and "Web" headings were drawn across the path and across the key under it.
//
// The product's own Section and KPanel (ui/specimens/kpanel_specimen.slint): the next section must start at or below the end of the open one's content, with a
// short value, with a long address and a long Windows path, and after the rows change.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "kpanel_specimen.h"
#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;

namespace {

KRow row(int kind, const char* label, const std::string& value = std::string()) {
    KRow r{};
    r.kind = kind;
    r.id = slint::SharedString(label);
    r.label = slint::SharedString(label);
    r.value = slint::SharedString(value.c_str());
    r.enabled = true;
    r.options = std::make_shared<slint::VectorModel<slint::SharedString>>();
    return r;
}

std::shared_ptr<slint::VectorModel<KRow>> model(std::vector<KRow> rows) { return std::make_shared<slint::VectorModel<KRow>>(std::move(rows)); }

}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = KpanelSpecimen::create();
    slint::Window& win = ui->window();
    const std::string address = "https://example.org/downloads/mbelib-neo/releases/download/version-3/windows-x64/libraries/mbelib-neo-with-its-companion-files-for-this-computer-and-its-checksums/mbelib-neo-windows.zip";
    const std::string folder = "C:\\Users\\somebody-with-a-long-name\\AppData\\Roaming\\foxsdr\\plugin-libs\\TETRA_Monitor";

    // where the open body's last key ends, and where the next heading begins
    const auto box = [&](const char* label, float& top, float& bottom) {
        for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
            top = e.absolute_position().y;
            bottom = top + e.size().height;
            return true;   // the first: the key itself, or the heading's own row
        }
        return false;
    };
    const auto check = [&](const char* what, const char* lastKey) {
        (void)render(win, 296, 1400);
        float keyTop = 0, keyEnd = 0, nextTop = 0, nextEnd = 0;
        const bool have = box(lastKey, keyTop, keyEnd) && box("System", nextTop, nextEnd);
        CHECK(have);
        std::printf("  %s: the last key ends at %.0f, the next heading starts at %.0f\n", what, keyEnd, nextTop);
        CHECK(nextTop >= keyEnd);
        CHECK(nextTop - keyEnd < 40.0f);   // ...and not left far below it either (the body's own bottom padding is 12)
    };

    // the order the window does it in: the section opens with the library list, the requests arrive afterwards
    ui->set_upper(model({row(1, "A sentence of the upper panel that wraps onto a second line at this width."), row(2, "Check every row again")}));
    ui->set_lower(model({}));
    check("no request", "Check every row again");

    ui->set_lower(model({row(6, "Asked by", "TETRA Monitor"), row(2, "Open that folder (TETRA Monitor)")}));
    check("short values", "Open that folder (TETRA Monitor)");

    ui->set_lower(model({row(6, "Asked by", "TETRA Monitor"), row(6, "Address", address), row(2, "Open the download page (TETRA Monitor)"), row(6, "Asked by", "TETRA Monitor"), row(6, "Folder", folder),
                         row(2, "Open that folder (TETRA Monitor)")}));
    check("a long address and a long folder path", "Open that folder (TETRA Monitor)");

    // the library list itself, as "Needed libraries" draws it with no request at all: names long enough to wrap, each over a typed field whose label wraps
    std::vector<KRow> libraries;
    for (int i = 0; i < 6; ++i) {
        libraries.push_back(row(0, "SoapySDR module for the bladeRF (SoapyBladeRF), a name that wraps"));
        libraries.push_back(row(5, "Path of the file you downloaded: Fobos SDR library (libfobos, from RigExpert)"));
    }
    libraries.push_back(row(2, "Check this file"));
    ui->set_upper(model(libraries));
    ui->set_lower(model({}));
    check("a library list whose names and labels wrap", "Check this file");
    ui->set_upper(model({row(2, "Check every row again")}));
    ui->set_lower(model({row(6, "Asked by", "TETRA Monitor"), row(2, "Open that folder (TETRA Monitor)")}));

    ui->set_body_open(false);
    (void)render(win, 296, 1400);
    ui->set_body_open(true);
    check("the section opened with the requests already there", "Open that folder (TETRA Monitor)");

    return testSummary("test_slint_kpanel");
}
