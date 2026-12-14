// What the window keeps of a plugin page when the host publishes the page again (moved out of kit_publish.cpp so a test can call the real thing).
//
// A list the window shows is handed over again at every publish, and a `for` row in a .slint file is rebuilt when its list is a DIFFERENT model object: a row rebuilt between a
// real press and its release never hears the click (model_reuse.hpp says why). keepPageModels hands the new page the model objects the old page already holds, changing only the
// rows that differ, in place. EVERY LIST OF A PAGE A HAND CAN PRESS A ROW OF BELONGS HERE: a list that is missing from this function is rebuilt on every publish, and the control that
// was pressed on it is dead while rows or cell texts keep changing (the map page's Columns menu, 0.99.120: "I had to stop the radio before adding columns").
//
// A template over the page type, because the window's generated PageTab is one type in the product and another in each test's specimen; the members it touches are the same.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "model_reuse.hpp"

namespace foxsdr::slinthost {

template <class PageT>
void keepPageModels(const PageT& old, PageT& t) {
    t.presets = reuseModelFrom(old.presets, t.presets);
    t.head.sections = reuseModelFrom(old.head.sections, t.head.sections);
    t.runs_on = reuseModelFrom(old.runs_on, t.runs_on);
    t.fields = reuseModelFrom(old.fields, t.fields);
    t.lines = reuseModelFrom(old.lines, t.lines);
    t.lines_strip = reuseModelFrom(old.lines_strip, t.lines_strip);
    t.bars = reuseModelFrom(old.bars, t.bars);
    t.columns = reuseModelFrom(old.columns, t.columns);
    t.rows = reuseModelFrom(old.rows, t.rows);
    t.widths = reuseModelFrom(old.widths, t.widths);
    t.map.targets = reuseModelFrom(old.map.targets, t.map.targets);
    t.map.legend = reuseModelFrom(old.map.legend, t.map.legend);
    t.map.list_columns = reuseModelFrom(old.map.list_columns, t.map.list_columns);
    t.map.list_rows = reuseModelFrom(old.map.list_rows, t.map.list_rows);
    t.map.list_widths = reuseModelFrom(old.map.list_widths, t.map.list_widths);
    // THE COLUMNS MENU'S ROWS (0.99.121): its Checkbox / Up / Down rows are pressed with the hand while the page republishes about every tick (cell texts change with each aircraft). A new model each publish
    // rebuilt the row under the press and the tick never arrived; with the radio stopped nothing republished, which is why the tester found it only worked then.
    t.map.col_choices = reuseModelFrom(old.map.col_choices, t.map.col_choices);
    t.map.j.layers = reuseModelFrom(old.map.j.layers, t.map.j.layers);
    t.map.j.grid_labels = reuseModelFrom(old.map.j.grid_labels, t.map.j.grid_labels);
    // THE 3D GLOBE'S COLUMN (drive fixes 4, item 4): the Satellites globe's controls, chips and labels change on every publish (the satellites move), and a list handed over as a new model rebuilt
    // FOOTPRINT, GROUND TRACKS, NIGHT SIDE and the satellite chips under a real press; a scripted click presses and releases inside one tick and never showed it.
    t.globe.labels = reuseModelFrom(old.globe.labels, t.globe.labels);
    t.globe.controls = reuseModelFrom(old.globe.controls, t.globe.controls);
    t.globe.readouts = reuseModelFrom(old.globe.readouts, t.globe.readouts);
    t.globe.chips = reuseModelFrom(old.globe.chips, t.globe.chips);
}

}  // namespace foxsdr::slinthost
