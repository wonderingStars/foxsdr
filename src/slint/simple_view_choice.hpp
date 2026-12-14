// simple_view_choice.hpp - THE ONE WRITER OF THE SAVED SIMPLE / STANDARD CHOICE, usable with no window (0.99.121, the join of lanes SV1 and SW1).
//
// The choice is the raw entry "simpleview" in the 3D views' text (the interface half's view3d; simple_view_logic.hpp: savedOfSimple). SimpleViewPublisher::setSimple writes it while the new window runs;
// the first-run setup writes it BEFORE the main window and the Simple view are made, so it cannot go through the publisher. Both call this, so there is one rule: other entries of the text stay,
// Simple writes the entry, Standard removes it, and a text that already says so comes back unchanged (the caller saves only a change).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FOXSDR_SLINT_SIMPLE_VIEW_CHOICE_HPP
#define FOXSDR_SLINT_SIMPLE_VIEW_CHOICE_HPP

#include <string>

#include "simple_view_logic.hpp"
#include "view3d_prefs.hpp"

namespace foxsdr::simpleview {

inline std::string withSimpleChoice(const std::string& view3dText, bool simple) {
    namespace v3 = foxsdr::slintview3d;
    v3::ViewPrefs p = v3::ViewPrefs::parse(view3dText);
    if (simpleOfSaved(p.raw(v3::kRawSimpleView)) == simple) { return view3dText; }
    p.setRaw(v3::kRawSimpleView, savedOfSimple(simple));
    return p.serialize();
}

}  // namespace foxsdr::simpleview

#endif  // FOXSDR_SLINT_SIMPLE_VIEW_CHOICE_HPP
