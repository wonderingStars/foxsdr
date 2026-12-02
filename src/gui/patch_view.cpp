// patch_view.cpp - drawing the patch canvas, and the pointer on it.
//
// The geometry this uses is all in patch_view_math.hpp and every rule it obeys
// is in core/patch_graph.hpp. What is left here is paint and input, which is
// the only part that genuinely needs a graphics context.
//
// THE PALETTE IS THE PRODUCT'S, taken from gui/theme.hpp by name. Two of its
// rules shape everything below and neither is decoration:
//
//   * AMBER IS A NUMBER. Every reading on a node is amber; no wire, border,
//     lamp or caption may be, because a figure and a warning that share a
//     colour are a figure you cannot trust at a glance.
//   * A CAPTION MAY BE ENGRAVED, A READING MUST BE ON GLASS. Node titles are
//     dark ink cut into brass, which is ~2.3:1 and fine for a label at rest.
//     Anything live sits in a dark well instead.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gui/patch_view.hpp"

#include <cstdio>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"
#include "gui/theme.hpp"
#include "gui/ui_scale.hpp"

namespace cascade::gui::patch {
using cascade::i18n::tr;

using core::patch::Connect;
using core::patch::Graph;
using core::patch::kNoNode;
using core::patch::Node;
using core::patch::NodeId;
using core::patch::NodeKind;
using core::patch::PortIndex;
using core::patch::PortType;
using core::patch::Wire;

namespace {

constexpr float kGridWorld = 26.0f;       // grid pitch, world units
constexpr double kRefusalHoldSec = 2.5;   // how long a refusal stays lettered
constexpr float kWireGrabPx = 7.0f;       // how near a click must be to cut one

ImVec2 iv(Vec2 v) { return ImVec2{v.x, v.y}; }

Vec2 vv(ImVec2 v) { return Vec2{v.x, v.y}; }

}  // namespace

const char* kindCaption(NodeKind k) {
    switch (k) {
        case NodeKind::Radio: return tr("RADIO");
        case NodeKind::Channel: return tr("CHANNEL");
        case NodeKind::Demod: return tr("DEMOD");
        case NodeKind::Decoder: return tr("DECODER");
        case NodeKind::Display: return tr("DISPLAY");
        case NodeKind::Sink: return tr("SINK");
        case NodeKind::Map: return tr("MAP");
        case NodeKind::Table: return tr("TABLE");
    }
    return tr("NODE");
}

// A node is drawn as a brass plate: a vertical gradient, a hairline edge, and
// a darker well under the caption for anything live. Selected gains an ivory
// edge rather than a glow, because the bench has no glowing edges.
void drawNodePlate(ImDrawList* dl, ImVec2 a, ImVec2 b, bool selected) {
    dl->AddRectFilledMultiColor(a, b, theme::kBrassMid, theme::kBrassMid, theme::kBrassDark,
                                theme::kBrassDark);
    dl->AddRect(a, b, selected ? theme::kIvory : theme::kBrassBright, theme::kPanelRounding,
                0, theme::kHairline);
}

const char* refusalText(Connect why) {
    switch (why) {
        case Connect::Ok: return "";
        case Connect::UnknownNode: return tr("that node is gone");
        case Connect::NoSuchPort: return tr("there is no port there");
        case Connect::TypeMismatch: return tr("those two carry different things");
        case Connect::InputOccupied: return tr("that input already has a wire");
        case Connect::AlreadyWired: return tr("those are already wired together");
        case Connect::SelfLoop: return tr("a node cannot feed itself");
        case Connect::WouldCycle: return tr("that would make a loop");
    }
    return tr("that connection was refused");
}

ImU32 portColour(PortType t) {
    switch (t) {
        // Phosphor is what the radio actually received, which is exactly what
        // these two carry.
        case PortType::Iq: return theme::kPhosphor;
        case PortType::Audio: return theme::kGold;
        // These carry no samples, so they take lettering colours.
        case PortType::Text: return theme::kCream;
        case PortType::Control: return theme::kBrassTint;
        // Targets on a map: ivory, the colour of the chart itself.
        case PortType::Track: return theme::kIvory;
    }
    return theme::kInkMuted;
}

void seedDefaultPatch(Graph& g, const char* radioName) {
    if (!g.nodes().empty()) { return; }
    // NOT WRAPPED: this is the default value handed to a new node's NAME
    // field, which is stored in the graph (and persisted with the patch) as
    // plain data from this point on, not re-read as a literal on every draw.
    g.addNode(NodeKind::Radio, radioName != nullptr ? radioName : "Radio", PortType::Iq,
              60.0f, 80.0f);
}

void drawPatchCanvas(Graph& g, Interaction& ui, const core::patch::Plan& plan,
                     const std::vector<NodeReading>& readings, ImVec2 origin,
                     ImVec2 size) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGuiIO& io = ImGui::GetIO();

    ImGui::SetCursorScreenPos(origin);
    // OVERLAPPABLE, because the controls on each node's face are real widgets
    // submitted after this button, on top of it. Without this the canvas owns
    // every click and a node's frequency box could never be typed into; with
    // it, a widget the pointer is over takes the click and the canvas does not
    // see it (ImGui decides by last frame's hovered item).
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##patchcanvas", size,
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle |
                               ImGuiButtonFlags_MouseButtonRight);
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 br{origin.x + size.x, origin.y + size.y};

    dl->PushClipRect(origin, br, true);
    dl->AddRectFilled(origin, br, theme::kWell);

    // --- pan and zoom, BEFORE anything is drawn -------------------------------
    // Handled first so the grid, the wires and the nodes are all this frame's
    // answer. Doing it afterwards draws one frame of the old view on every
    // scroll, which reads as the canvas lagging the mouse.
    //
    // A PAN IS HELD BY THE BUTTON THAT STARTED IT: the middle button anywhere
    // on the canvas, as it always was, or - since 0.99.49, for a touchpad with
    // no middle button - the LEFT button pressed on empty canvas (the pointer
    // section below starts that one, from pressTarget's answer).
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) {
        ui.panning = true;
        ui.panButton = ImGuiMouseButton_Middle;
    }
    if (ui.panning) {
        if (ImGui::IsMouseDown(ui.panButton)) {
            if (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f) {
                ui.view = panBy(ui.view, Vec2{io.MouseDelta.x, io.MouseDelta.y});
                ui.dirty = true;
            }
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        } else {
            ui.panning = false;
        }
    }

    // THE STORED PAN IS CANVAS-RELATIVE, AND THE COMPOSED ONE IS NOT.
    //
    // ui.view.pan is a scroll within the canvas: (0,0) means "world origin at
    // the canvas's top-left corner". The drawing needs a transform to SCREEN,
    // so it composes that scroll with wherever the canvas happens to be in the
    // window. Storing an absolute screen offset instead is a bug that hides
    // perfectly: the first rendered check of this page showed an empty grid,
    // because the seeded node at world (60, 80) was being drawn at screen
    // (60, 80) - above and left of the canvas, and clipped away. It would also
    // have made the patch jump whenever the page was moved or resized.
    View v{Vec2{origin.x + ui.view.pan.x, origin.y + ui.view.pan.y}, ui.view.zoom};

    // THE WHEEL PANS, AND CTRL+WHEEL ZOOMS (0.99.49; a plain wheel zoomed
    // until then). A two-finger touchpad scroll arrives as the wheel, both
    // axes of it, and on a laptop it is the natural way to move round a patch;
    // a touchpad pinch arrives as Ctrl+wheel. See gui::patch::wheelView.
    if (hovered && (io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f)) {
        WheelInput wheel;
        wheel.x = io.MouseWheelH;
        wheel.y = io.MouseWheel;
        wheel.ctrl = io.KeyCtrl;
        wheel.shift = io.KeyShift;
        v = wheelView(v, vv(io.MousePos), wheel);
        ui.view.zoom = v.zoom;
        ui.view.pan = Vec2{v.pan.x - origin.x, v.pan.y - origin.y};
        ui.dirty = true;
    }

    // THE INTERFACE SIZE COMPOSES WITH THE PATCH'S OWN ZOOM AT DRAW TIME
    // ONLY: `v` above is the canvas's raw pan/zoom state - the value
    // persisted, and the value zoomAbout reads and writes above - and must
    // stay exactly that, or the interface scale would get silently baked
    // into a saved patch the first time the user scroll-wheel-zooms it (the
    // risk round 2 flagged and the reason this was deferred then). `dv` is a
    // SEPARATE view for drawing and hit-testing, recomputed every frame from
    // the CURRENT interface factor and stored nowhere: a node's plate, its
    // ports, its wires and its face controls (app_window.cpp's
    // drawPatchFaces, which composes the same factor onto the same
    // patchUi_.view.zoom) all grow together, closing the gap an Opus review
    // found (M4): the face's TEXT already grew via FontScaleMain while the
    // PLATE stayed at `zoom` alone, so "RADIO  Radio" ran half off its own
    // header and "Signal generator" wrapped inside a box that never grew to
    // fit it.
    const View dv{v.pan, v.zoom * cascade::gui::uiscale::factor()};

    // --- the grid -------------------------------------------------------------
    // Drawn in world units so it scrolls and scales with the patch. A grid
    // fixed to the screen instead makes a canvas feel like the nodes are
    // sliding over wallpaper rather than being somewhere.
    {
        const float step = kGridWorld * dv.zoom;
        if (step >= 6.0f) {  // below this it is just a wash of lines
            const float x0 = origin.x - std::fmod(origin.x - dv.pan.x, step);
            for (float x = x0; x < br.x; x += step) {
                dl->AddLine(ImVec2{x, origin.y}, ImVec2{x, br.y}, theme::kEnamelDark);
            }
            const float y0 = origin.y - std::fmod(origin.y - dv.pan.y, step);
            for (float y = y0; y < br.y; y += step) {
                dl->AddLine(ImVec2{origin.x, y}, ImVec2{br.x, y}, theme::kEnamelDark);
            }
        }
    }

    const Vec2 mouseWorld = screenToWorld(dv, vv(io.MousePos));

    // --- the wires ------------------------------------------------------------
    // Under the nodes, always. A wire crossing a node's face would read as
    // connecting to it.
    for (const Wire& w : g.wires()) {
        const WireEnds e = wireEnds(g, w);
        if (!e.found) { continue; }
        Vec2 c1, c2;
        wireCurve(e.from, e.to, c1, c2);
        const Node* src = g.find(w.from);
        const ImU32 col = portColour(src->outputs[w.fromPort]);
        const bool sel = ui.wireSelected && ui.selectedWire == w;
        dl->AddBezierCubic(iv(worldToScreen(dv, e.from)), iv(worldToScreen(dv, c1)),
                           iv(worldToScreen(dv, c2)), iv(worldToScreen(dv, e.to)),
                           sel ? theme::kIvory : col, (sel ? 3.0f : 1.8f) * dv.zoom, 0);
    }

    // The wire being dragged, following the pointer.
    if (ui.wiring && ui.wireFrom.found) {
        const Node* n = g.find(ui.wireFrom.node);
        if (n != nullptr) {
            const Vec2 a = ui.wireFrom.input ? inputPortPos(*n, ui.wireFrom.port)
                                             : outputPortPos(*n, ui.wireFrom.port);
            Vec2 c1, c2;
            // An in-flight wire is drawn from the port towards the pointer in
            // the direction it will finally run, so it does not flip round at
            // the moment of release.
            if (ui.wireFrom.input) {
                wireCurve(mouseWorld, a, c1, c2);
                dl->AddBezierCubic(iv(worldToScreen(dv, mouseWorld)),
                                   iv(worldToScreen(dv, c1)), iv(worldToScreen(dv, c2)),
                                   iv(worldToScreen(dv, a)), theme::kInkMuted,
                                   1.6f * dv.zoom, 0);
            } else {
                wireCurve(a, mouseWorld, c1, c2);
                dl->AddBezierCubic(iv(worldToScreen(dv, a)), iv(worldToScreen(dv, c1)),
                                   iv(worldToScreen(dv, c2)),
                                   iv(worldToScreen(dv, mouseWorld)), theme::kInkMuted,
                                   1.6f * dv.zoom, 0);
            }
        }
    }

    // --- the nodes ------------------------------------------------------------
    ImFont* font = ImGui::GetFont();
    for (const Node& n : g.nodes()) {
        const Vec2 tl{n.x, n.y};
        const Vec2 size2 = nodeSize(n);
        const ImVec2 a = iv(worldToScreen(dv, tl));
        const ImVec2 b = iv(worldToScreen(dv, Vec2{tl.x + size2.x, tl.y + size2.y}));
        drawNodePlate(dl, a, b, ui.selected == n.id);
        if (core::patch::hasBlockingProblem(plan, n.id)) {
            // The EDGE, not the plate. The plate is brass because the node
            // is still a node; recolouring it would say this is a different
            // kind of thing rather than a thing with something wrong.
            dl->AddRect(a, b, theme::kAlarm, theme::kPanelRounding, 0,
                        2.0f * ui.view.zoom);
        }

        // The caption, engraved into the brass. The 11.0f base grows with the
        // interface-scale factor (gui/ui_scale.hpp) the same way every other
        // caption in the application does; dv.zoom is this CANVAS's own,
        // separate, mouse-wheel zoom, and the two multiply together rather
        // than one replacing the other - a user can have a small interface
        // and a zoomed-in patch, or the reverse.
        const float cap = 11.0f * dv.zoom;
        if (cap >= 5.0f) {
            char title[96];
            cascade::core::formatUtf8(title, sizeof(title), "%s  %s", kindCaption(n.kind), n.name.c_str());
            // Clipped short of the close key, so a long name never runs
            // under it.
            const Rect ck = closeKeyRect(n);
            const ImVec2 ck0 = iv(worldToScreen(dv, Vec2{ck.x0, ck.y0}));
            dl->PushClipRect(a, ImVec2{ck0.x - 2.0f, b.y}, true);
            dl->AddText(font, cap, ImVec2{a.x + 7.0f * dv.zoom, a.y + 5.0f * dv.zoom},
                        theme::kEngraved, title);
            dl->PopClipRect();
        }

        // THE CLOSE KEY, engraved like the caption and ivory under the
        // pointer - the bench's "this is live" cue, not a warning colour,
        // because closing a node is an ordinary act, not a fault.
        if (dv.zoom >= 0.5f) {
            const Rect ck = closeKeyRect(n);
            const ImVec2 c0 = iv(worldToScreen(dv, Vec2{ck.x0, ck.y0}));
            const ImVec2 c1 = iv(worldToScreen(dv, Vec2{ck.x1, ck.y1}));
            const bool over = pointInCloseKey(n, screenToWorld(dv, vv(io.MousePos)));
            const ImU32 col = over ? theme::kIvory : theme::kEngraved;
            const float in = 3.5f * dv.zoom;
            dl->AddLine(ImVec2{c0.x + in, c0.y + in}, ImVec2{c1.x - in, c1.y - in}, col,
                        1.4f * dv.zoom);
            dl->AddLine(ImVec2{c1.x - in, c0.y + in}, ImVec2{c0.x + in, c1.y - in}, col,
                        1.4f * dv.zoom);
        }

        // THE GRIP: a filled brass corner where pointInResizeGrip() looks for
        // it, lit while the pointer is on it or it is being dragged. It was
        // three hairlines until 2026-10-27, partly painted over by the face's
        // well, and the owner
        // asked for parts that could be made larger - which they already
        // could be, by a grip nobody could see.
        if (dv.zoom >= 0.35f) {
            const bool hot = ui.resizeNode == n.id ||
                             pointInResizeGrip(n, screenToWorld(dv, vv(io.MousePos)));
            const float in = 2.0f * dv.zoom;
            const float gs = (kResizeGrip - 4.0f) * dv.zoom;
            dl->AddTriangleFilled(ImVec2{b.x - in, b.y - in - gs}, ImVec2{b.x - in, b.y - in},
                                  ImVec2{b.x - in - gs, b.y - in},
                                  hot ? theme::kIvory : theme::kBrassTint);
        }

        // The well under it: the node's live face. Empty when nothing has been
        // measured or decoded - a figure nobody computed is worse than none.
        // Its bottom is faceRect()'s, above the grip.
        const ImVec2 wa{a.x + 6.0f * dv.zoom, a.y + (kHeaderHeight - 2.0f) * dv.zoom};
        const ImVec2 wb{b.x - 6.0f * dv.zoom, b.y - kResizeGrip * dv.zoom};
        if (wb.x > wa.x && wb.y > wa.y) {
            dl->AddRectFilled(wa, wb, theme::kWell, theme::kKeyRounding);

            // The reading, if this node has one. Numbers are AMBER, because
            // the palette reserves amber for numbers; decoded text is
            // PHOSPHOR, because it is what the radio actually received. Both
            // ON GLASS rather than on the brass, because theme.hpp's rule is
            // that a caption may be engraved and a live figure may not.
            for (const NodeReading& r : readings) {
                if (r.node != n.id) { continue; }
                const float fs = 13.0f * dv.zoom;
                if (fs < 6.0f) { break; }
                const ImVec2 at{wa.x + 5.0f * dv.zoom, wa.y + 3.0f * dv.zoom};
                if (r.hasDb) {
                    char txt[24];
                    std::snprintf(txt, sizeof(txt), "%.0f dB", static_cast<double>(r.db));
                    dl->AddText(font, fs, at, theme::kAmber, txt);
                } else {
                    char txt[32];
                    cascade::core::formatUtf8(txt, sizeof(txt), "%llu line%s",
                                  static_cast<unsigned long long>(r.lines),
                                  r.lines == 1 ? "" : "s");
                    dl->AddText(font, fs, at, theme::kAmber, txt);
                    if (!r.text.empty()) {
                        // Wrapped to the well and clipped to it: a long line
                        // must not spill across the neighbouring nodes.
                        dl->PushClipRect(wa, wb, true);
                        dl->AddText(font, fs * 0.92f,
                                    ImVec2{at.x, at.y + fs * 1.35f}, theme::kPhosphor,
                                    r.text.c_str(), nullptr, (wb.x - at.x) - 4.0f * dv.zoom);
                        dl->PopClipRect();
                    }
                }
                break;
            }
        }

        // The ports, on the edges where the hit test looks for them.
        const float r = 4.0f * dv.zoom;
        for (PortIndex i = 0; i < static_cast<PortIndex>(n.inputs.size()); ++i) {
            const ImVec2 p = iv(worldToScreen(dv, inputPortPos(n, i)));
            dl->AddCircleFilled(p, r, portColour(n.inputs[i]), 12);
            dl->AddCircle(p, r, theme::kEnamelDark, 12, 1.0f);
        }
        for (PortIndex i = 0; i < static_cast<PortIndex>(n.outputs.size()); ++i) {
            const ImVec2 p = iv(worldToScreen(dv, outputPortPos(n, i)));
            dl->AddCircleFilled(p, r, portColour(n.outputs[i]), 12);
            dl->AddCircle(p, r, theme::kEnamelDark, 12, 1.0f);
        }
    }

    // --- the pointer ----------------------------------------------------------
    // WHAT THE PRESS LANDED ON decides what the drag does, in one place
    // (gui::patch::pressTarget) - so "a drag that starts on a node does not
    // pan" is a property the tests can hold, not an accident of ordering here.
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const PressOn on = pressTarget(g, mouseWorld, dv.zoom, kWireGrabPx);
        const NodeId hit = nodeAt(g, mouseWorld);
        const Node* n = hit != kNoNode ? g.find(hit) : nullptr;
        switch (on) {
            case PressOn::Port:
                ui.wiring = true;
                ui.wireFrom = portAt(g, mouseWorld);
                break;
            case PressOn::CloseKey:
                // Closing takes the node's wires with it (removeNode).
                g.removeNode(hit);
                if (ui.selected == hit) { ui.selected = kNoNode; }
                ui.wireSelected = false;
                ui.dirty = true;
                break;
            case PressOn::Grip:
                if (n != nullptr) {
                    ui.selected = hit;
                    ui.wireSelected = false;
                    // `grab` is the pointer's offset from the CORNER, so the
                    // corner does not jump to the pointer.
                    const Vec2 s = nodeSize(*n);
                    ui.resizeNode = hit;
                    ui.grab = Vec2{mouseWorld.x - (n->x + s.x), mouseWorld.y - (n->y + s.y)};
                }
                break;
            case PressOn::Header:
                if (n != nullptr) {
                    ui.selected = hit;
                    ui.wireSelected = false;
                    ui.dragNode = hit;
                    ui.grab = Vec2{mouseWorld.x - n->x, mouseWorld.y - n->y};
                }
                break;
            case PressOn::Body:
                ui.selected = hit;
                ui.wireSelected = false;
                break;
            case PressOn::Wire:
                // Near a wire: selects it.
                ui.selected = kNoNode;
                ui.wireSelected = false;
                for (const Wire& w : g.wires()) {
                    const WireEnds e = wireEnds(g, w);
                    if (!e.found) { continue; }
                    if (distanceToWire(e.from, e.to, mouseWorld) * dv.zoom <= kWireGrabPx) {
                        ui.selectedWire = w;
                        ui.wireSelected = true;
                        break;
                    }
                }
                break;
            case PressOn::Empty:
                // Empty canvas: the selection clears, and holding the button
                // down drags the view (pressPans).
                ui.selected = kNoNode;
                ui.wireSelected = false;
                break;
        }
        if (pressPans(on)) {
            ui.panning = true;
            ui.panButton = ImGuiMouseButton_Left;
        }
    }

    if (ui.dragNode != kNoNode) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            Node* n = g.mutableNode(ui.dragNode);
            if (n != nullptr) {
                n->x = mouseWorld.x - ui.grab.x;
                n->y = mouseWorld.y - ui.grab.y;
                ui.dirty = true;
            }
        } else {
            ui.dragNode = kNoNode;
        }
    }

    if (ui.resizeNode != kNoNode) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            Node* n = g.mutableNode(ui.resizeNode);
            if (n != nullptr) {
                resizeNodeTo(*n, Vec2{mouseWorld.x - ui.grab.x, mouseWorld.y - ui.grab.y});
                ui.dirty = true;
            }
        } else {
            ui.resizeNode = kNoNode;
        }
    }

    // THE RESIZE CURSOR (2026-10-27): the desktop's own sign that a corner can
    // be pulled, while one is being dragged and while the pointer rests on the
    // grip of the part that is on top there.
    if (ui.resizeNode != kNoNode) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
    } else if (hovered && !ui.panning && !ui.wiring && ui.dragNode == kNoNode) {
        const NodeId over = nodeAt(g, mouseWorld);
        const Node* on = over != kNoNode ? g.find(over) : nullptr;
        if (on != nullptr && pointInResizeGrip(*on, mouseWorld)) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
        }
    }

    if (ui.wiring && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
        const PortHit drop = portAt(g, mouseWorld);
        ui.refusal = Connect::Ok;
        if (drop.found && drop.node != kNoNode) {
            // A wire may be drawn from either end; whichever end is the OUTPUT
            // is the source. Forcing the user to start at the output would be
            // an arbitrary rule they would discover by it not working.
            const PortHit& out = ui.wireFrom.input ? drop : ui.wireFrom;
            const PortHit& in = ui.wireFrom.input ? ui.wireFrom : drop;
            if (!out.input && in.input) {
                const Connect r = g.connect(out.node, out.port, in.node, in.port);
                if (r == Connect::Ok) { ui.dirty = true; }
                if (r != Connect::Ok) {
                    ui.refusal = r;
                    ui.refusedAt = ImGui::GetTime();
                    ui.refusedNear = mouseWorld;
                }
            } else {
                // Two inputs or two outputs: there is no sense in which that
                // is a connection, and saying so is better than silence.
                ui.refusal = Connect::TypeMismatch;
                ui.refusedAt = ImGui::GetTime();
                ui.refusedNear = mouseWorld;
            }
        }
        ui.wiring = false;
    }

    // Delete removes whichever ONE thing is selected - but never while a text
    // box has the keyboard. A node's frequency box lives on the canvas now, and
    // Delete pressed while editing it must edit the number, not destroy the
    // node it belongs to.
    if (hovered && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Delete)) {
        if (ui.wireSelected) {
            g.disconnect(ui.selectedWire);
            ui.wireSelected = false;
            ui.dirty = true;
        } else if (ui.selected != kNoNode) {
            g.removeNode(ui.selected);
            ui.selected = kNoNode;
            ui.dirty = true;
        }
    }

    // --- the refusal ----------------------------------------------------------
    if (ui.refusal != Connect::Ok && ImGui::GetTime() - ui.refusedAt < kRefusalHoldSec) {
        const ImVec2 at = iv(worldToScreen(dv, ui.refusedNear));
        const char* msg = refusalText(ui.refusal);
        const ImVec2 sz = ImGui::CalcTextSize(msg);
        const ImVec2 pad{6.0f, 3.0f};
        const ImVec2 box0{at.x + 12.0f, at.y + 10.0f};
        const ImVec2 box1{box0.x + sz.x + pad.x * 2.0f, box0.y + sz.y + pad.y * 2.0f};
        dl->AddRectFilled(box0, box1, theme::kEnamel, theme::kPanelRounding);
        dl->AddRect(box0, box1, theme::kAlarm, theme::kPanelRounding, 0, theme::kHairline);
        // Rust, not amber: this is a warning and amber belongs to numbers.
        dl->AddText(ImVec2{box0.x + pad.x, box0.y + pad.y}, theme::kAlarmHot, msg);
    }

    dl->PopClipRect();
}

}  // namespace cascade::gui::patch
