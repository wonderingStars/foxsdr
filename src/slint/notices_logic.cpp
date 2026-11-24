// notices_logic.cpp - the notice queue (notices_logic.hpp).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "notices_logic.hpp"

#include <algorithm>

namespace foxsdr::slinthost::notice {

std::uint64_t NoticeQueue::seenOf(const std::string& key) const {
    for (const Seen& s : seen_) {
        if (s.key == key) { return s.episode; }
    }
    return 0;
}

void NoticeQueue::setSeen(const std::string& key, std::uint64_t episode) {
    for (Seen& s : seen_) {
        if (s.key == key) { s.episode = std::max(s.episode, episode); return; }
    }
    seen_.push_back({key, episode});
}

void NoticeQueue::markSeen(const std::string& key, std::uint64_t episode) { setSeen(key, episode); }

const Entry* NoticeQueue::current() const {
    const Entry* best = nullptr;
    for (const Entry& e : entries_) {
        if (best == nullptr) { best = &e; continue; }
        // the more important kind first (a smaller enum value), then the newer
        if (e.kind != best->kind ? static_cast<int>(e.kind) < static_cast<int>(best->kind) : e.order > best->order) { best = &e; }
    }
    return best;
}

std::size_t NoticeQueue::more() const { return entries_.empty() ? 0u : entries_.size() - 1u; }

std::string NoticeQueue::currentKey() const {
    const Entry* c = current();
    return c == nullptr ? std::string() : c->key;
}

bool NoticeQueue::post(const std::string& key, Kind kind, const std::string& text, Tone tone, std::uint64_t episode) {
    if (key.empty() || text.empty()) { return false; }
    // an episode the person hid (or the window started after) is not news
    if (episode != 0 && episode <= seenOf(key)) { return false; }
    for (Entry& e : entries_) {
        if (e.key != key) { continue; }
        if (e.episode == episode) {   // the host reads the engine's fact every tick: the same episode changes nothing but a translated text
            const bool changed = e.text != text || e.tone != tone;
            e.text = text;
            e.tone = tone;
            return changed && current() == &e;
        }
        e.kind = kind; e.text = text; e.tone = tone; e.episode = episode; e.order = ++counter_;   // a newer episode of the same thing replaces the old
        return true;
    }
    if (entries_.size() >= kMaxEntries) {   // the least important, then the oldest, makes room
        auto victim = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (static_cast<int>(it->kind) > static_cast<int>(victim->kind) || (it->kind == victim->kind && it->order < victim->order)) { victim = it; }
        }
        entries_.erase(victim);
    }
    Entry e;
    e.key = key; e.kind = kind; e.text = text; e.tone = tone; e.episode = episode; e.order = ++counter_;
    entries_.push_back(std::move(e));
    return true;
}

bool NoticeQueue::withdraw(const std::string& key) {
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->key != key) { continue; }
        const bool wasShown = current() == &*it;
        entries_.erase(it);
        return wasShown;   // a waiting entry going changes only the count
    }
    return false;
}

bool NoticeQueue::hide() {
    const Entry* c = current();
    if (c == nullptr) { return false; }
    const std::string key = c->key;
    const std::uint64_t episode = c->episode;
    setSeen(key, episode);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->key == key) { entries_.erase(it); break; }
    }
    return true;
}

Shown shownOf(const NoticeQueue& q) {
    Shown s;
    if (const Entry* c = q.current()) {
        s.shown = true;
        s.text = c->text;
        s.error = c->tone == Tone::Err;
        s.more = static_cast<int>(q.more());
    }
    return s;
}

std::string clampedLine(const std::string& text, std::size_t maxBytes) {
    if (text.size() <= maxBytes) { return text; }
    std::size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0u) == 0x80u) { --n; }   // not inside a character
    return text.substr(0, n);
}

}  // namespace foxsdr::slinthost::notice
