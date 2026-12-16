// dab_face_logic.cpp - THE LCD RADIO OF THE SIMPLE VIEW: its rules (dab_face_logic.hpp; 0.99.122, lane LR1).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "dab_face_logic.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/i18n.hpp"

namespace foxsdr::simpleview::dabface {

const cascade::core::HostInstrument* radioOf(const std::vector<cascade::core::HostInstrument>& all, const std::string& plugin) {
    for (const cascade::core::HostInstrument& in : all) {
        if (in.plugin == plugin && in.kind == CASCADE_INSTRUMENT_RADIO) { return &in; }
    }
    return nullptr;
}

std::string cleanText(const std::string& raw) {
    static const char* const kBad = "\xef\xbf\xbd";   // U+FFFD
    std::string out;
    out.reserve(raw.size());
    const auto* p = reinterpret_cast<const unsigned char*>(raw.data());
    const std::size_t n = raw.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        if (c < 0x80u) {
            out += (c < 0x20u || c == 0x7Fu) ? ' ' : static_cast<char>(c);
            ++i;
            continue;
        }
        const std::size_t len = c >= 0xC2u && c <= 0xDFu ? 2u : c >= 0xE0u && c <= 0xEFu ? 3u : c >= 0xF0u && c <= 0xF4u ? 4u : 0u;
        bool good = len != 0u && i + len <= n;
        for (std::size_t k = 1; good && k < len; ++k) { good = (p[i + k] & 0xC0u) == 0x80u; }
        // overlong forms, surrogates and what lies past the last code point
        if (good && ((c == 0xE0u && p[i + 1] < 0xA0u) || (c == 0xEDu && p[i + 1] > 0x9Fu) || (c == 0xF0u && p[i + 1] < 0x90u) || (c == 0xF4u && p[i + 1] > 0x8Fu))) { good = false; }
        if (!good) {
            out += kBad;
            ++i;
            continue;
        }
        out.append(raw, i, len);
        i += len;
    }
    const std::size_t from = out.find_first_not_of(' ');
    if (from == std::string::npos) { return {}; }
    return out.substr(from, out.find_last_not_of(' ') - from + 1);
}

In inOf(const cascade::core::HostInstrument* in, bool running, bool receiverOn) {
    In out;
    out.running = running;
    out.receiverOn = receiverOn;
    if (in == nullptr || !in->have) { return out; }
    const auto slot = [in](int i) { return std::string(in->state.text[i], ::strnlen(in->state.text[i], CASCADE_INSTRUMENT_TEXT_CHARS)); };
    out.locked = (in->state.flags & CASCADE_INSTRUMENT_FLAG_LOCK) != 0u;
    out.hasSound = in->state.values[2] > 0.5;
    out.snrDb = in->state.values[1];
    out.levelDbfs = in->state.values[3];
    out.station = slot(0);
    out.label = slot(1);
    out.mode = slot(2);
    out.ensemble = slot(4);
    out.song = slot(5);
    out.artist = slot(6);
    out.labelRest = slot(7);
    return out;
}

Screen screenOf(const In& in) {
    Screen s;
    if (!in.running || !in.receiverOn) {
        s.state = State::Stopped;
        s.main = cascade::i18n::tr("Stopped");
        s.spoken = s.main;
        return s;
    }
    // the bars: the received level where it is measured (-70 to -10 dBFS, the instrument's own engraving), else the signal-to-noise ratio of a lock
    const double share = in.levelDbfs != 0.0 ? (in.levelDbfs + 70.0) / 60.0 : in.locked ? in.snrDb / 30.0 : 0.0;
    s.bars = std::clamp(static_cast<int>(std::lround(std::clamp(share, 0.0, 1.0) * kBars)), 0, kBars);
    if (!in.locked) {
        s.state = State::Searching;
        s.main = cascade::i18n::tr("NO SIGNAL");
        s.text = cascade::i18n::tr("searching");
        s.spoken = s.main + ". " + s.text;
        return s;
    }
    s.ensemble = cleanText(in.ensemble);
    s.mode = cleanText(in.mode);
    s.station = cleanText(in.station);
    if (s.station.empty()) {
        s.state = State::Waiting;
        s.main = cascade::i18n::tr("Waiting for the first results...");
        s.spoken = s.main;
        return s;
    }
    s.state = State::Playing;
    const std::string song = cleanText(in.song);
    const std::string label = cleanText(in.label + in.labelRest);   // joined before cleaning: a character cut between the two halves is whole again
    s.artist = cleanText(in.artist);
    s.mainIsSong = !song.empty();
    if (s.mainIsSong) {
        s.main = song;
        if (label != song && label != s.artist) { s.text = label; }
    } else {
        s.main = !label.empty() ? label : std::string(cascade::i18n::tr("Waiting for the first results..."));
    }
    s.spoken = s.station;
    for (const std::string* part : {&s.main, &s.artist, &s.text}) {
        if (!part->empty()) { s.spoken += ". " + *part; }
    }
    return s;
}

std::vector<Station> stationsOf(const std::vector<CascadePanelRow>& rows, const std::vector<cascade::core::HostCommand>& commands, const std::string& playing) {
    std::vector<Station> out;
    bool marked = false;
    for (const CascadePanelRow& r : rows) {
        if (r.kind != CASCADE_ROW_CELLS) { continue; }
        const std::uint32_t id = cascade::core::panelRowPressable(r, commands);
        if (id == 0u) { continue; }
        const bool rowOnly = std::any_of(commands.begin(), commands.end(), [id](const cascade::core::HostCommand& c) { return c.id == id && c.rowOnly; });
        if (!rowOnly) { continue; }
        Station s;
        s.name = cleanText(std::string(r.cells[0], ::strnlen(r.cells[0], CASCADE_PANEL_CELL_CHARS)));
        if (s.name.empty()) { continue; }
        s.command = id;
        const cascade::core::PanelRowLook look = cascade::core::panelRowLook(r);
        s.on = look == cascade::core::PanelRowLook::Selected || look == cascade::core::PanelRowLook::Good;
        marked = marked || s.on;
        out.push_back(std::move(s));
    }
    if (!marked && !playing.empty()) {
        for (Station& s : out) {
            if (s.name == playing) { s.on = true; break; }
        }
    }
    return out;
}

int stationStep(const std::vector<Station>& stations, int dir) {
    const int n = static_cast<int>(stations.size());
    if (n == 0) { return -1; }
    int at = -1;
    for (int i = 0; i < n; ++i) {
        if (stations[static_cast<std::size_t>(i)].on) { at = i; break; }
    }
    if (at < 0) { return dir > 0 ? 0 : n - 1; }
    if (n == 1) { return -1; }
    return ((at + (dir > 0 ? 1 : -1)) % n + n) % n;
}

std::uint32_t commandFor(const std::vector<Station>& now, const Station& shown) {
    std::uint32_t byName = 0;
    for (const Station& s : now) {
        if (s.name != shown.name) { continue; }
        if (s.command == shown.command) { return s.command; }
        if (byName == 0) { byName = s.command; }
    }
    return byName;
}

namespace {
constexpr const char* kSep = " - ";
// "DAB 12B - BBC National DAB" has a name; "DAB 7A - 188.928 MHz" has only a frequency after the dash.
bool hasName(const std::string& label) {
    const std::size_t at = label.find(kSep);
    if (at == std::string::npos) { return false; }
    const std::string after = cleanText(label.substr(at + std::strlen(kSep)));
    const auto endsWith = [&after](const char* unit) { return after.size() >= 3 && after.compare(after.size() - 3, 3, unit) == 0; };
    return !after.empty() && !endsWith("MHz") && !endsWith("kHz");
}
}  // namespace

Channels channelsOf(const std::vector<slintkit::Preset>& presets, double deviceCentreHz, double tunedHz) {
    static constexpr std::size_t kUnnamed = 3;   // shown when no preset has a name
    Channels out;
    const bool anyNamed = std::any_of(presets.begin(), presets.end(), [](const slintkit::Preset& p) { return hasName(p.label); });
    for (std::size_t i = 0; i < presets.size(); ++i) {
        const slintkit::Preset& p = presets[i];
        const std::size_t at = p.label.find(kSep);
        Channel c;
        c.full = cleanText(p.label);
        c.label = at == std::string::npos ? c.full : cleanText(p.label.substr(at + std::strlen(kSep)));
        c.preset = static_cast<int>(i);
        c.on = slintkit::presetLit(p, deviceCentreHz, tunedHz);
        const bool front = c.on || (anyNamed ? hasName(p.label) : i < kUnnamed);
        (front ? out.shown : out.more).push_back(std::move(c));
    }
    return out;
}

bool soundMissing(const In& in) { return in.running && in.receiverOn && in.locked && !in.hasSound && !cleanText(in.station).empty(); }

}  // namespace foxsdr::simpleview::dabface
