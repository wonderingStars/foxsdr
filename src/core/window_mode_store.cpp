// window_mode_store.cpp - see window_mode_store.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/window_mode_store.hpp"

namespace cascade::core::windowmode {

namespace h = cascade::core::handover;

const char* lookWord(Face f) {
    switch (f) {
        case Face::Simple: return "simple";
        case Face::Standard: return "standard";
        case Face::Legacy: return "classic";
    }
    return "standard";
}

void setMode(Face face, const StorePorts& ports) {
    if (ports.setUiLook) { ports.setUiLook(lookWord(face)); }
    if (face != Face::Legacy && ports.setSimple) { ports.setSimple(face == Face::Simple); }
    if (ports.setWindowChoice) { ports.setWindowChoice(face == Face::Legacy ? h::Window::Legacy : h::Window::New); }
}

std::optional<Face> arrivalFace(const h::Marker& m, h::Window now, bool simpleSaved) {
    if (!m.present || !m.note.empty() || m.from == now) { return std::nullopt; }
    if (now == h::Window::Legacy) { return Face::Legacy; }
    if (m.view == h::View::Simple) { return Face::Simple; }
    if (m.view == h::View::Standard) { return Face::Standard; }
    return simpleSaved ? Face::Simple : Face::Standard;
}

bool agree(const Stores& s) {
    if (s.window == h::Window::Legacy) { return s.uiLook == "classic"; }
    if (s.uiLook.empty()) { return true; }
    return s.uiLook == (s.simple ? "simple" : "standard");
}

}  // namespace cascade::core::windowmode
