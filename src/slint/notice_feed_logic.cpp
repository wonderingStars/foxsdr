// notice_feed_logic.cpp - see notice_feed_logic.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "notice_feed_logic.hpp"

#include <algorithm>

#include "core/drop_warning.hpp"
#include "core/i18n.hpp"
#include "core/recording_end.hpp"
#include "core/utf8_text.hpp"

namespace foxsdr::slinthost::notice {

namespace {
constexpr unsigned kMaxRadios = 8;   // the engine's own ceiling on open radios
}

bool NoticeFeed::pollDrop(unsigned radioCount, const FactFn& fact) {
    namespace dw = cascade::core::dropwarn;
    const unsigned count = std::min(std::max(radioCount, 1u), kMaxRadios);
    if (posted_.size() < kMaxRadios) { posted_.resize(kMaxRadios, false); }
    bool changed = false;
    std::string first;
    for (unsigned n = 1; n <= kMaxRadios; ++n) {
        const std::string key = "drop." + std::to_string(n);
        dw::Parsed p;
        if (n <= count) {
            std::string value;
            if (fact && fact("fact.radio." + std::to_string(n) + ".dropNote", value)) { p = dw::parseFact(value); }
        }
        if (p.active) {
            std::string text = dw::sentence(p.advice, p.signalGenerator);
            if (count > 1) { text = cascade::core::formatText(cascade::i18n::tr("Radio %d: %s"), static_cast<int>(n), text.c_str()); }
            changed = queue_.post(key, Kind::DropWarning, text, Tone::Warn, p.episode) || changed;
            posted_[n - 1] = true;
            if (first.empty()) { first = text; }
        } else if (posted_[n - 1]) {
            changed = queue_.withdraw(key) || changed;
            posted_[n - 1] = false;
        }
    }
    if (first != dropSentence_) { dropSentence_ = first; changed = true; }
    return changed;
}

bool NoticeFeed::pollRecording(const FactFn& fact) {
    namespace re = cascade::core::recend;
    std::string value;
    const bool have = fact && fact("fact.recorder.ended", value);
    const re::Parsed p = have ? re::parseFact(value) : re::Parsed{};
    if (!recLooked_) {   // AT LAUNCH NOTHING REPLAYS: what the engine already holds is not news
        if (!have) { return false; }   // the engine's facts are not there yet: the first look is the first time the fact exists (an empty one: nothing has ended)
        recLooked_ = true;
        recSeen_ = p.ok ? p.event.seq : 0;
        if (p.ok) { queue_.markSeen("rec", p.event.seq); }
        return false;
    }
    if (!p.ok || p.event.seq <= recSeen_) { return false; }
    recSeen_ = p.event.seq;
    if (!re::tellsTheUser(p.event.cause)) { return false; }   // a source the person chose, a radio they removed: the Recorder section's line, as before
    const Tone tone = p.event.cause == re::Cause::DiskRefused ? Tone::Err : Tone::Warn;
    return queue_.post("rec", Kind::RecordingEnded, re::noticeText(p.event), tone, p.event.seq);
}

}  // namespace foxsdr::slinthost::notice
