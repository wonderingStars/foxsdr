// window_mode.cpp - see window_mode.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/window_mode.hpp"

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::windowmode {

using cascade::i18n::tr;
namespace h = cascade::core::handover;

const char* faceWord(Face f) {
    switch (f) {
        case Face::Simple: return "simple";
        case Face::Standard: return "standard";
        case Face::Legacy: return "legacy";
    }
    return "standard";
}

bool faceFromWord(const std::string& word, Face& out) {
    std::string t;
    for (const char c : word) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { continue; }
        t.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
    }
    for (const Face f : {Face::Simple, Face::Standard, Face::Legacy}) {
        if (t == faceWord(f)) {
            out = f;
            return true;
        }
    }
    return false;
}

Face faceOf(bool legacyWindow, bool simpleViewUp) {
    if (legacyWindow) { return Face::Legacy; }
    return simpleViewUp ? Face::Simple : Face::Standard;
}

std::string faceName(Face f) {
    switch (f) {
        case Face::Simple: return tr("Simple");
        case Face::Standard: return tr("Standard");
        case Face::Legacy: return tr("Classic");   // the person reads "Classic" (0.99.122; the first-run setup uses the same word)
    }
    return tr("Standard");
}

std::string faceLine(Face f) {
    switch (f) {
        case Face::Simple: return tr("Big buttons, the things most people do");
        case Face::Standard: return tr("Every control");
        case Face::Legacy: return tr("The old window");
    }
    return tr("Every control");
}

std::string controlTitle() { return tr("Change the view"); }

std::string controlLabel(Face inFront) { return cascade::core::formatText(tr("View: %s. Press to change it."), faceName(inFront).c_str()); }

std::vector<Choice> choices(Face inFront) {
    std::vector<Choice> out;
    for (const Face f : {Face::Simple, Face::Standard, Face::Legacy}) {
        Choice c;
        c.face = f;
        c.name = faceName(f);
        c.current = f == inFront;
        c.otherWindow = (f == Face::Legacy) != (inFront == Face::Legacy);
        c.line = faceLine(f);
        c.accessible = c.name + ". " + c.line;
        // the two sentences are two lines on screen (0.99.121 ran them together: "The old window This window closes and reopens.") and two sentences read aloud
        if (c.otherWindow) {
            const std::string reopens = tr("This window closes and reopens.");
            c.line += "\n" + reopens;
            c.accessible += ". " + reopens;
        }
        if (c.current) { c.accessible += std::string(" ") + tr("Showing now."); }
        out.push_back(std::move(c));
    }
    return out;
}

std::vector<Face> offered(Face inFront) {
    std::vector<Face> out;
    for (const Face f : {Face::Simple, Face::Standard, Face::Legacy}) {
        if (f != inFront) { out.push_back(f); }
    }
    return out;
}

Plan planFor(Face inFront, Face chosen) {
    Plan p;
    if (chosen == inFront) { return p; }   // Stay
    if (inFront != Face::Legacy && chosen != Face::Legacy) {
        p.kind = Kind::InPlace;
        p.simple = chosen == Face::Simple;
        return p;
    }
    p.kind = Kind::HandOver;
    if (chosen == Face::Legacy) {
        p.from = h::Window::New;
        p.target = h::Window::Legacy;
        p.view = h::View::Keep;
    } else {
        p.from = h::Window::Legacy;
        p.target = h::Window::New;
        p.view = chosen == Face::Simple ? h::View::Simple : h::View::Standard;
    }
    return p;
}

std::optional<bool> simpleOnArrival(const h::Marker& m) {
    if (!m.present || m.view == h::View::Keep) { return std::nullopt; }
    return m.view == h::View::Simple;
}

}  // namespace cascade::core::windowmode
