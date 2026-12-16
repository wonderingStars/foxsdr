// object_faces_slint.hpp - the adapter between the plugin's slots and the Simple-mode object faces (lane OB1, 0.99.121): it turns one instrument reading into the extra
// fields of the Slint InstrumentState (the nine tubes, the Morse tape, the strip chart's pens, the radio's bars) using object_faces_logic. A template over the generated
// Slint types, so the window (main.slint) and the specimen sheet the test renders (specimens/object_faces_specimen.slint) use the very same code.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "object_faces_logic.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <slint.h>

namespace foxsdr::slintkit {

// What the plugin said: the ABI's slots, copied (kind numbers are CASCADE_INSTRUMENT_*: 9 COUNTER, 10 RADIO, 11 MORSE, 12 STRIP_CHART).
struct FaceInput {
    int kind = 0;
    bool have = false;
    bool lock = false;
    std::array<double, 8> values{};
    std::array<std::string, 8> texts;
};

namespace detail {
template <class T>
std::shared_ptr<slint::VectorModel<T>> modelOf(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }
}  // namespace detail

// Fills the object-face fields of `s` (a generated InstrumentState) for in.kind; the other kinds leave them empty. `strip` is the history of this page's strip chart
// (null for any other kind): it is sampled here against `nowMs`, and cleared while the plugin has nothing to say.
// `text` turns a std::string into a slint::SharedString: the publisher passes its own ss() (src/slint/safe_text.hpp: text the program did not write never reaches Slint
// unchecked, which the slint_text_sites test enforces), the specimen test passes a plain conversion (its text is its own and valid).
// The eight slots as text from the 64-bit values, for the GENERIC readout of EVERY kind (the window's own float arithmetic lost a nine-figure frequency).
template <class State, class Text>
void fillFigures(State& s, const double values[8], const Text& text) {
    const std::array<std::string, 8> f = genericFigures(values);
    std::vector<slint::SharedString> figs;
    for (const std::string& x : f) { figs.push_back(text(x)); }
    s.figures = detail::modelOf(std::move(figs));
    const MeterCells meter = meterCells(values[0]);   // the meter's register, from the same 64-bit value
    s.meter_text = text(meter.digits);
    s.meter_cells = meter.cells;
    s.meter_over = meter.over;
}

template <class State, class Mark, class Letter, class Pen, class Text>
void fillObjectFace(State& s, const FaceInput& in, StripHistory* strip, std::int64_t nowMs, const Text& text) {
    using slint::SharedString;
    if (in.kind == 9) {
        const CounterTubes t = counterTubes(in.values[0], in.have && in.lock);
        std::vector<SharedString> d;
        for (const char c : t.digits) { d.push_back(c == ' ' ? SharedString() : text(std::string(1, c))); }
        s.digits = detail::modelOf(std::move(d));
        s.unit = text(t.unit);
        const CounterReadouts r = counterReadouts(in.values.data(), in.have && in.lock);
        std::vector<SharedString> cells;
        for (const std::string& c : r.cell) { cells.push_back(text(c)); }
        s.readouts = detail::modelOf(std::move(cells));
        s.gate = text(r.gate);
    } else if (in.kind == 10) {
        // the meter shows the level the plugin measured, locked or not (OB3, 0.99.121: it used to light only with a lock); the SNR is its own note and exists only once locked
        s.bars = in.have ? radioSegments(in.values[3]) : -1;
        s.signal = text(in.have ? radioSignalText(in.values[3]) : std::string());
        s.signal_note = text(in.have ? radioSnrNote(in.values[1], in.lock) : std::string());
        s.radio_line = text(radioLine(in.texts[3], in.texts[2], in.values[0]));
    } else if (in.kind == 11) {
        const MorseTape t = morseTape(in.have ? in.texts[0] : std::string());
        std::vector<Mark> marks;
        for (const TapeMark& m : t.marks) { Mark k{}; k.x = static_cast<float>(m.x); k.w = static_cast<float>(m.w); marks.push_back(k); }
        std::vector<Letter> letters;
        for (const TapeLetter& l : t.letters) { Letter k{}; k.x = static_cast<float>(l.x); k.text = text(l.text); letters.push_back(k); }
        s.tape_marks = detail::modelOf(std::move(marks));
        s.tape_letters = detail::modelOf(std::move(letters));
    } else if (in.kind == 12 && strip != nullptr) {
        std::array<std::string, StripHistory::kPens> names;
        std::array<double, StripHistory::kPens> levels{};
        for (int i = 0; i < StripHistory::kPens; ++i) {
            names[static_cast<std::size_t>(i)] = in.texts[static_cast<std::size_t>(i)];
            levels[static_cast<std::size_t>(i)] = in.values[static_cast<std::size_t>(i)];
        }
        if (in.have) { strip->sample(nowMs, names, levels); } else { strip->clear(); }
        const StripScale sc = strip->scale(nowMs);
        std::vector<Pen> pens;
        for (int i = 0; i < StripHistory::kPens; ++i) {
            const std::size_t k = static_cast<std::size_t>(i);
            Pen p{};
            if (in.have && !names[k].empty()) {
                p.name = text(names[k]);
                p.path = text(strip->path(i, nowMs, sc, 1000.0, 300.0));
                if (levels[k] != 0.0) { p.level = text(formatDb(levels[k], 0, false, "dBFS")); }
                const double snr = in.values[k + 4];
                if (snr != 0.0) { p.snr = text(formatDb(snr, 0, false, "dB")); }
                double db = 0.0;
                if (strip->change(i, nowMs, db)) { p.change = text(formatDb(db, 1, true, "dB")); }
                p.step = strip->step(i, nowMs);
            }
            pens.push_back(p);
        }
        s.pens = detail::modelOf(std::move(pens));
    }
}

}  // namespace foxsdr::slintkit
