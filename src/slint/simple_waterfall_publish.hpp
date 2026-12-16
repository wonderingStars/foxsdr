// simple_waterfall_publish.hpp - THE SIMPLE VIEW'S WATERFALL, its publisher (0.99.122, lane WF1).
//
// Feeds SimpleWaterfallModel (ui/simple_waterfall.slint) once a tick and turns a click, a drag, a wheel notch, an arrow key or a band key into the engine's own commands, by the rules of
// simple_waterfall_logic.hpp (tested without a window). The picture is made by the Standard view's row renderer (host_logic.cpp scrollWaterfallRow) from the same spectrum, into a buffer of
// its own: what the Standard view draws is not touched. While the page is not shown it reads nothing, draws nothing and holds no picture.
//
// A template over the generated model, so that the test runs this very code against the component's specimen (a real pointer, a stand-in radio) and main.cpp runs it against the window.
//
// It sends nothing anywhere: no count of its use, no frequency, nothing.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <slint.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "foxsdr_api.h"
#include "host_logic.hpp"
#include "safe_text.hpp"
#include "simple_waterfall_logic.hpp"

namespace foxsdr::swf {

struct Hooks {
    std::function<bool()> shown;                                                        // the Simple view is up and its Radio face is in front
    std::function<void(const std::vector<Act>&)> act;                                   // one engine command each
    std::function<bool(const std::string& key, std::string& value)> fact;               // the engine's facts
    std::function<std::int32_t(std::uint64_t, FoxSpectrumInfo&, float*, std::uint32_t)> spectrum;   // read_spectrum's contract
    std::function<int()> radio;                                                         // the radio the controls follow, 1-based
    std::function<double()> now;                                                        // seconds, rising
    std::function<std::vector<Known>()> bookmarks;
    std::function<void(const float*, std::size_t, double centreHz, double spanHz)> feedStations;    // the FM stations found: the Simple view's own rule (simple_view_logic.hpp StationList)
    std::function<std::vector<Known>()> stations;
    std::function<void()> clearStations;
    std::function<int()> source;                                                        // which kind of source it is: a change forgets what was found (unset: one source)
    std::function<bool()> realStations;                                                 // false: the built-in test signal, on which nothing is a station (unset: true)
    std::function<std::string()> loadMemory;                                            // "f=94800000,a=909000" ("" none)
    std::function<void(const std::string&)> saveMemory;
    Region region;
};

template <class Model, class MarkRow, class TickRow>
class Publisher {
public:
    static constexpr std::uint32_t kColumns = 1024, kRows = 300;

    Publisher(const Model& model, Hooks hooks) : model_(model), hooks_(std::move(hooks)), c_(hooks_.region) {}

    // Wires the component's keys and pointer (once).
    void wire() {
        model_.on_band_picked([this](int band) {
            if (!shown_) { return; }
            send(c_.chooseBand(band == 2 ? BandKind::Am : BandKind::Fm));
            publish();
        });
        model_.on_clicked_at([this](float frac) {
            if (!shown_) { return; }
            send(c_.click(frac, width()));
            publish();
        });
        model_.on_dragged_to([this](float frac) {
            if (!shown_) { return; }
            send(c_.drag(frac, width()));
            publish();
        });
        model_.on_drag_ended([this] { c_.dragEnd(); });
        model_.on_paged([this](int dir) {
            if (!shown_) { return; }
            send(c_.page(dir));
            publish();
        });
        model_.on_stepped([this](int steps) {
            if (!shown_) { return; }
            send(c_.step(steps));
            publish();
        });
    }

    // FOR THE PAGE'S STATION KEYS (the Simple view's publisher): whether the picture is on AM, and then the stations it marks.
    bool onAm() const { return shown_ && c_.onAm(); }
    std::vector<Known> amStations() const { return c_.amStations(); }

    // Once a tick, after the Simple view's own publisher (which says which face is in front).
    void tick(const FoxReceiverState& s) {
        if (!(hooks_.shown && hooks_.shown())) {
            if (shown_) { release(); }
            return;
        }
        if (!shown_) {
            shown_ = true;
            ticks_ = 0;
            seq_ = 0;
            bins_.resize(16384);
            if (!loaded_) {
                loaded_ = true;
                if (hooks_.loadMemory) { c_.loadMemory(hooks_.loadMemory()); }
                saved_ = c_.memory();
            }
        }
        const int radio = hooks_.radio ? hooks_.radio() : 1;
        if (radio != radio_) {
            radio_ = radio;
            ticks_ = 0;
            seq_ = 0;
            if (hooks_.clearStations && radioSeen_) { hooks_.clearStations(); }   // another radio's stations are not this one's
            clearPicture();
        }
        radioSeen_ = true;
        if (ticks_++ % 10 == 0) { readReach(); }

        Input in;
        in.nowS = hooks_.now ? hooks_.now() : 0.0;
        in.radio = radio;
        in.running = (s.flags & FOXAPI_RX_RUNNING) != 0u;
        in.tunedHz = s.tunedHz;
        in.centreHz = s.centreHz;
        in.sampleRateHz = s.sampleRateHz;
        in.bandwidthHz = s.bandwidthHz;
        in.demod = s.demodMode;
        in.reach = reach_;
        in.source = hooks_.source ? hooks_.source() : 0;
        in.realStations = !hooks_.realStations || hooks_.realStations();
        const bool newSource = in.source != source_;
        source_ = in.source;
        if ((s.rdsFlags & FOXAPI_RDS_PS_VALID) != 0u) {
            std::size_t n = 0;
            while (n < sizeof(s.rdsPs) && s.rdsPs[n] != '\0') { ++n; }
            std::size_t from = 0;
            while (from < n && s.rdsPs[from] == ' ') { ++from; }
            while (n > from && s.rdsPs[n - 1] == ' ') { --n; }
            in.heardName.assign(s.rdsPs + from, n - from);
        }
        FoxSpectrumInfo info{};
        info.structSize = sizeof(info);
        const bool fresh = hooks_.spectrum && hooks_.spectrum(seq_, info, bins_.data(), static_cast<std::uint32_t>(bins_.size())) == FOXAPI_OK;
        if (fresh) {
            seq_ = info.seq;
            if (in.running) {
                in.bins = bins_.data();
                in.binCount = info.copied;
                in.frameCentreHz = info.centreHz;
                in.frameSpanHz = info.spanHz;
                if (hooks_.feedStations && in.realStations) { hooks_.feedStations(bins_.data(), info.copied, info.centreHz, info.spanHz); }
            }
        }
        // another source's stations are not this one's, and the test signal has none (a frame or two can arrive before the source is known)
        if ((newSource || !in.realStations) && hooks_.clearStations) { hooks_.clearStations(); }
        if (hooks_.stations) { in.fmStations = hooks_.stations(); }
        if (hooks_.bookmarks) { in.bookmarks = hooks_.bookmarks(); }
        send(c_.tick(in, width()));
        draw(in);
        publish();
        const std::string memory = c_.memory();
        if (memory != saved_) {
            saved_ = memory;
            if (hooks_.saveMemory) { hooks_.saveMemory(memory); }
        }
    }

    const Controller& controller() const { return c_; }
    bool shown() const { return shown_; }
    bool holdsPicture() const { return !picture_.empty(); }
    int framesDrawn() const { return frames_; }

private:
    double width() const {
        const float w = model_.get_view_width();
        return w > 1.0f ? static_cast<double>(w) : 1000.0;
    }
    void send(const std::vector<Act>& acts) {
        if (!acts.empty() && hooks_.act) { hooks_.act(acts); }
    }
    void readReach() {
        ReachIn r;
        std::string text;
        const std::string pre = "fact.radio." + std::to_string(radio_) + ".";
        if (hooks_.fact && hooks_.fact(pre + "range", text)) {
            const std::size_t comma = text.find(',');
            if (comma != std::string::npos) {
                const double lo = std::strtod(text.c_str(), nullptr), hi = std::strtod(text.c_str() + comma + 1, nullptr);
                if (hi > lo) {
                    r.hasRange = true;
                    r.rangeLoHz = lo;
                    r.rangeHiHz = hi;
                }
            }
        }
        text.clear();
        if (hooks_.fact && hooks_.fact(pre + "directSampling", text) && !text.empty()) { r.directChoice = std::atoi(text.c_str()); }
        text.clear();
        if (hooks_.fact && hooks_.fact("fact.converter.live", text)) {
            int mode = 0, inverted = 0;
            double lo = 0.0;
            if (std::sscanf(text.c_str(), "%d %lf %d", &mode, &lo, &inverted) == 3 && mode >= 0 && mode <= 2) {
                r.converter.mode = static_cast<cascade::core::ConverterMode>(mode);
                r.converter.loHz = lo;
                r.converter.inverted = inverted != 0;
            }
        }
        reach_ = r;
    }
    static foxsdr::slinthost::Rgba empty() { return foxsdr::slinthost::heat(0.0f); }
    void clearPicture() {
        picture_.assign(picture_.size(), empty());
        levels_.reset();
        drawn_ = Window();
        dirty_ = true;
    }
    void draw(const Input& in) {
        const Window& window = c_.view().window;
        if (!window.valid()) { return; }
        if (picture_.empty()) {
            picture_.assign(static_cast<std::size_t>(kColumns) * kRows, empty());
            buffers_[0] = slint::SharedPixelBuffer<slint::Rgba8Pixel>(kColumns, kRows);
            buffers_[1] = slint::SharedPixelBuffer<slint::Rgba8Pixel>(kColumns, kRows);
            dirty_ = true;
        }
        // the history is by frequency: when the picture moves along the band, what was heard moves with it
        if (drawn_.valid() && (std::fabs(window.loHz - drawn_.loHz) > 1.0 || std::fabs(window.hiHz - drawn_.hiHz) > 1.0)) {
            const int columns = shiftColumns(drawn_, window, static_cast<int>(kColumns));
            if (columns != 0) {
                const foxsdr::slinthost::Rgba e = empty();
                shiftPicture(reinterpret_cast<Pixel*>(picture_.data()), static_cast<int>(kColumns), static_cast<int>(kRows), columns, Pixel{e.r, e.g, e.b, e.a});
                dirty_ = true;
                drawn_ = window;
            }
        } else {
            drawn_ = window;
        }
        if (in.bins != nullptr && in.running) {
            windowRow(in.bins, in.binCount, in.frameCentreHz, in.frameSpanHz, window, kColumns, row_);
            levels_.feed(row_);
            foxsdr::slinthost::scrollWaterfallRow(picture_.data(), kColumns, kRows, row_.data(), row_.size(), levels_.floorDb, levels_.ceilDb);
            dirty_ = true;
            ++frames_;
        }
        if (!dirty_) { return; }
        dirty_ = false;
        slint::SharedPixelBuffer<slint::Rgba8Pixel>& buffer = buffers_[which_];
        std::memcpy(static_cast<void*>(buffer.begin()), picture_.data(), picture_.size() * sizeof(foxsdr::slinthost::Rgba));
        model_.set_picture(slint::Image(buffer));
        which_ ^= 1;
    }
    void publish() {
        const View& v = c_.view();
        model_.set_vfo_pos(static_cast<float>(v.vfoPos));
        model_.set_vfo_half(static_cast<float>(v.vfoHalf));
        model_.set_vfo_shown(v.vfoShown);
        model_.set_lit(v.lit);
        model_.set_value(foxsdr::slintsafe::shared(v.value));
        model_.set_note(foxsdr::slintsafe::shared(v.note));
        model_.set_stopped(v.stopped);
        model_.set_am_ok(v.amOk);
        model_.set_can_down(v.canDown);
        model_.set_can_up(v.canUp);
        std::string sig = "m";
        char num[40];
        for (const Mark& m : v.marks) {
            std::snprintf(num, sizeof(num), "|%.4f,%d,", m.pos, m.row);
            sig += num + m.label;
        }
        if (sig != marksSig_) {
            marksSig_ = sig;
            std::vector<MarkRow> rows;
            for (const Mark& m : v.marks) {
                MarkRow r{};
                r.pos = static_cast<float>(m.pos);
                r.label = foxsdr::slintsafe::shared(m.label);
                r.row = m.row;
                rows.push_back(std::move(r));
            }
            model_.set_marks(std::make_shared<slint::VectorModel<MarkRow>>(std::move(rows)));
        }
        sig = "t";
        for (const Tick& t : v.ticks) {
            std::snprintf(num, sizeof(num), "|%.4f,%d,", t.pos, t.major ? 1 : 0);
            sig += num + t.label;
        }
        if (sig != ticksSig_) {
            ticksSig_ = sig;
            std::vector<TickRow> rows;
            for (const Tick& t : v.ticks) {
                TickRow r{};
                r.pos = static_cast<float>(t.pos);
                r.label = foxsdr::slintsafe::shared(t.label);
                r.major = t.major;
                rows.push_back(std::move(r));
            }
            model_.set_ticks(std::make_shared<slint::VectorModel<TickRow>>(std::move(rows)));
        }
    }
    void release() {
        shown_ = false;
        c_.hidden();
        model_.set_picture(slint::Image());
        picture_ = {};
        row_ = {};
        bins_ = {};
        buffers_[0] = {};
        buffers_[1] = {};
        levels_.reset();
        drawn_ = Window();
        marksSig_.clear();
        ticksSig_.clear();
    }

    const Model& model_;
    Hooks hooks_;
    Controller c_;
    ReachIn reach_;
    std::vector<float> bins_;
    std::vector<float> row_;
    std::vector<foxsdr::slinthost::Rgba> picture_;
    slint::SharedPixelBuffer<slint::Rgba8Pixel> buffers_[2];
    int which_ = 0;
    bool dirty_ = false;
    Levels levels_;
    Window drawn_;                   // the window the picture's columns stand for
    std::string marksSig_, ticksSig_, saved_;
    std::uint64_t seq_ = 0;
    int radio_ = 0;
    int source_ = 0;       // the source kind last seen
    int ticks_ = 0;
    int frames_ = 0;
    bool shown_ = false;
    bool loaded_ = false;
    bool radioSeen_ = false;
};

}  // namespace foxsdr::swf
