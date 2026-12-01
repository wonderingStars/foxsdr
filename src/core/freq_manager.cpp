// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/freq_manager.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "core/file_read.hpp"
#include "core/write_fault.hpp"
#include "core/write_fence.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using nlohmann::json;

namespace cascade::core {

namespace {

// Same tolerance rule as ConfigStore: absent OR wrong-typed leaves the
// default in place, so one hand-edited mistake never poisons its neighbors.

void getString(const json& j, const char* key, std::string& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_string()) {
        dst = it->get<std::string>();
    }
}

void getDouble(const json& j, const char* key, double& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_number()) {  // integer literals accepted too
        dst = it->get<double>();
    }
}

}  // namespace

std::string FreqManager::defaultPath() {
    // Mirrors ConfigStore::defaultPath so both files live in one app dir.
#ifdef _WIN32
    const char* base = std::getenv("APPDATA");
    const fs::path dir = (base && *base) ? fs::path(base) : fs::path(".");
#else
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    const fs::path dir = (xdg && *xdg)    ? fs::path(xdg)
                         : (home && *home) ? fs::path(home) / ".config"
                                           : fs::path(".");
#endif
    return (dir / "foxsdr" / "bookmarks.json").string();
}

bool FreqManager::load(const std::string& path, std::string& error) {
    // Clear first: every return below then already satisfies the contract
    // that failure paths leave an EMPTY list, never a stale one.
    list_.clear();
    ++version_;
    error.clear();

    std::error_code ec;
    if (!fs::exists(fs::path(path), ec)) {
        return true;  // first run: no bookmarks, and nothing went wrong
    }

    // READ THROUGH readTextFile (core/file_read.hpp, 0.99.65): a directory where the file should be
    // - and a read that fails - is answered here, on every platform. The stream this read used to
    // hand to the JSON parser threw out of its buffer on Linux ("Is a directory") and ended the
    // program, whatever allow_exceptions said.
    std::string text;
    switch (readTextFile(path, text)) {
        case ReadResult::Ok:
            break;
        case ReadResult::IsDirectory:
            error = "bookmarks: \"" + path + "\" is a directory, not a file";
            return false;
        case ReadResult::CannotOpen:
            error = "bookmarks: cannot open \"" + path + "\" for reading";
            return false;
        case ReadResult::ReadError:
            error = "bookmarks: \"" + path + "\" could not be read";
            return false;
    }

    // allow_exceptions=false: a corrupt file is an expected condition here,
    // not an exceptional one; parse errors surface as a discarded value.
    const json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) {
        error = "bookmarks: \"" + path + "\" is not valid JSON";
        return false;
    }
    if (!j.is_object()) {
        error = "bookmarks: root of \"" + path + "\" is not a JSON object";
        return false;
    }

    // Schema gate before reading entries, same reasoning as ConfigStore: a
    // different schema number may have reinterpreted fields, so none of the
    // entries can be trusted. Missing schemaVersion is fine (defaults to 1).
    {
        const auto it = j.find("schemaVersion");
        if (it != j.end() && (!it->is_number_integer() || it->get<int>() != 1)) {
            error = "bookmarks: \"" + path +
                    "\" has an unsupported schemaVersion (expected 1)";
            return false;
        }
    }

    const auto bm = j.find("bookmarks");
    if (bm == j.end()) {
        return true;  // valid object with no collection: empty list
    }
    if (!bm->is_array()) {
        error = "bookmarks: \"bookmarks\" in \"" + path + "\" is not an array";
        return false;
    }

    for (const auto& e : *bm) {
        // PER-ENTRY TOLERANCE — every `continue` here is one damaged entry
        // being dropped while the rest of the list survives.
        if (!e.is_object()) {
            continue;  // bare strings/numbers/etc. cannot carry a frequency
        }
        const auto fit = e.find("freqHz");
        if (fit == e.end() || !fit->is_number()) {
            continue;  // no usable frequency: the bookmark points at nothing
        }
        const double freq = fit->get<double>();
        if (!std::isfinite(freq) || freq < 0.0) {
            continue;  // non-finite or negative: not a tunable frequency
        }

        Bookmark b;
        b.freqHz = freq;
        getString(e, "name", b.name);
        getString(e, "mode", b.mode);  // unknown mode strings kept verbatim
        getDouble(e, "bandwidthHz", b.bandwidthHz);
        getString(e, "group", b.group);
        {
            const auto fav = e.find("favourite");
            if (fav != e.end() && fav->is_boolean()) { b.favourite = fav->get<bool>(); }
            const auto scan = e.find("scan");
            if (scan != e.end() && scan->is_boolean()) { b.scan = scan->get<bool>(); }
        }
        getDouble(e, "heardSeconds", b.heardSeconds);
        if (!std::isfinite(b.heardSeconds) || b.heardSeconds < 0.0) { b.heardSeconds = 0.0; }
        if (!std::isfinite(b.bandwidthHz) || b.bandwidthHz <= 0.0) {
            // The demod chain divides by bandwidth; repair with the struct
            // default rather than inventing an epsilon floor.
            b.bandwidthHz = Bookmark{}.bandwidthHz;
        }
        b.id = nextId_++;
        list_.push_back(std::move(b));
    }

    // stable_sort: entries with equal frequencies keep their file order,
    // matching the insertion-order stability add() provides.
    std::stable_sort(list_.begin(), list_.end(),
                     [](const Bookmark& a, const Bookmark& b) {
                         return a.freqHz < b.freqHz;
                     });
    return true;
}

bool FreqManager::save(const std::string& path, std::string& error) const {
    return writeFile(path, serialize(), error);
}

std::string FreqManager::serialize() const {
    json arr = json::array();
    for (const Bookmark& b : list_) {
        json e;
        e["name"] = b.name;
        e["freqHz"] = b.freqHz;
        e["mode"] = b.mode;
        e["bandwidthHz"] = b.bandwidthHz;
        if (!b.group.empty()) { e["group"] = b.group; }
        if (b.favourite) { e["favourite"] = true; }
        if (b.scan) { e["scan"] = true; }
        if (b.heardSeconds > 0.0) { e["heardSeconds"] = b.heardSeconds; }
        arr.push_back(std::move(e));
    }
    json j;
    j["schemaVersion"] = 1;
    j["bookmarks"] = std::move(arr);
    // error_handler_t::replace, like every dump() in this tree: this text
    // includes user-entered or remote strings, and a byte that is not valid
    // UTF-8 must cost one replacement character, never a throw out of a save
    // path. tests/test_json_dump_policy.cpp holds every site to this.
    return j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
}

bool FreqManager::writeFile(const std::string& path, const std::string& text,
                            std::string& error) {
    error.clear();
    const std::uint64_t asked = writefence::thisWrite();   // when this write was asked for (core/write_fence.hpp)
    const fs::path target(path);

    std::error_code ec;
    const fs::path parent = target.parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
        // create_directories is a no-op without error on an existing
        // directory, but reports one if a FILE squats on the path.
        if (ec || !fs::is_directory(parent)) {
            error = "bookmarks: cannot create directory \"" + parent.string() +
                    "\": " + (ec ? ec.message() : "path exists and is not a directory");
            return false;
        }
    }

    // ATOMIC WRITE — the ConfigStore approach verbatim. The temp file lives
    // in the target's own directory so the final rename is a same-volume
    // move; cross-volume "renames" degrade to copy+delete, which is exactly
    // the partial-write window this exists to close. The pid suffix keeps
    // parallel test suites from colliding.
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    fs::path tmp = target;
    tmp += "." + std::to_string(pid) + ".tmp";

    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            error = "bookmarks: cannot create temp file \"" + tmp.string() + "\"";
            return false;
        }
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        f.flush();
        writeFaultPoint("bookmarks", f);  // test seam: a write that fails part way
        if (!f) {
            f.close();
            fs::remove(tmp, ec);  // best effort; the write already failed
            error = "bookmarks: write to temp file \"" + tmp.string() + "\" failed";
            return false;
        }
    }

    {
        const writefence::Landing landing(target, asked);   // a save the disk made wait may not land on what has replaced the list since
        if (!landing.allowed()) {
            std::error_code ignored;
            fs::remove(tmp, ignored);
            error = "bookmarks: this save was left behind, and a newer write has replaced the file since";
            return false;
        }
        fs::rename(tmp, target, ec);
    }
    if (ec) {
        // Target locked, permission lost, etc. The old file is untouched —
        // that is the whole point — but the temp must not accumulate.
        std::error_code ignored;
        fs::remove(tmp, ignored);
        error = "bookmarks: atomic replace of \"" + path + "\" failed: " + ec.message();
        return false;
    }
    return true;
}

std::size_t FreqManager::insertSorted(Bookmark b) {
    // upper_bound (not lower_bound): equal frequencies land AFTER their
    // peers, so repeated adds of one frequency keep insertion order.
    const auto it = std::upper_bound(list_.begin(), list_.end(), b.freqHz,
                                     [](double f, const Bookmark& x) {
                                         return f < x.freqHz;
                                     });
    const std::size_t idx = static_cast<std::size_t>(it - list_.begin());
    // A fresh id unless the caller is re-inserting an entry that has one
    // (updateAt keeps the edited entry's identity).
    if (b.id == 0) { b.id = nextId_++; }
    list_.insert(it, std::move(b));
    ++version_;
    return idx;
}

std::size_t FreqManager::indexOfId(std::uint64_t id) const {
    if (id == 0) { return list_.size(); }
    for (std::size_t i = 0; i < list_.size(); ++i) {
        if (list_[i].id == id) { return i; }
    }
    return list_.size();
}

int FreqManager::add(Bookmark b) {
    const auto nameInUse = [this](const std::string& n) {
        for (const Bookmark& x : list_) {
            if (x.name == n) {
                return true;
            }
        }
        return false;
    };
    if (nameInUse(b.name)) {
        // First unused counter wins: "X" -> "X (2)" -> "X (3)" ... skipping
        // over suffixes the user already claimed by hand.
        int n = 2;
        std::string candidate;
        do {
            candidate = b.name + " (" + std::to_string(n) + ")";
            ++n;
        } while (nameInUse(candidate));
        b.name = std::move(candidate);
    }
    // A NEW entry, whatever the caller copied it from: an id carried over
    // from an existing bookmark would give two entries one identity.
    b.id = 0;
    return static_cast<int>(insertSorted(std::move(b)));
}

bool FreqManager::removeAt(std::size_t index) {
    if (index >= list_.size()) {
        return false;
    }
    list_.erase(list_.begin() + static_cast<std::ptrdiff_t>(index));
    ++version_;
    return true;
}

bool FreqManager::updateAt(std::size_t index, const Bookmark& b) {
    if (index >= list_.size()) {
        return false;
    }
    // A FREQUENCY THAT DID NOT MOVE KEEPS THE ROW'S PLACE. Erase-then-reinsert
    // lands a row AFTER its peers on the same frequency (insertSorted's
    // upper_bound), so an edit of any other field - the airband monitor's
    // heard-time flush every 20 s, a tick toggled, a star - used to send the
    // row behind the other rows on its frequency. Two ticked rows on one
    // frequency ("High" AM, "HighNfm" NFM) are one channel, named and moded by
    // the FIRST of them: the flush swapped them, the monitor saw a different
    // set and restarted on the other row (CI's arm64 run 37462575079). The
    // order among equal frequencies is the file's order, and only an edit that
    // moves the frequency may change it. A non-finite frequency never takes
    // this path (inf == inf would, NaN != NaN would not): it is re-inserted as
    // it always was.
    // The edited entry keeps its identity; the id the caller's copy carries
    // is not trusted (it may be a different entry's, or 0).
    Bookmark kept = b;
    kept.id = list_[index].id;
    if (std::isfinite(b.freqHz) && b.freqHz == list_[index].freqHz) {
        list_[index] = kept;
        ++version_;   // insertSorted bumps it on the other path; an edit in place is a change too
        return true;
    }
    // The frequency moved: erase-then-reinsert rather than assign-then-sort,
    // so the one insertion path that maintains the invariant is the only place
    // where ordering can be right or wrong.
    list_.erase(list_.begin() + static_cast<std::ptrdiff_t>(index));
    insertSorted(std::move(kept));
    return true;
}

std::size_t FreqManager::addMany(std::vector<Bookmark> items) {
    // What is already here, by (frequency, name, group), so a re-import is a
    // no-op. The group is part of it since 2026-10: two airports both have an
    // "EMERG 121.5", and the second airport's must not vanish because the
    // first's is already in the list. Hashed as one string, O(n) to look up.
    const auto key = [](const Bookmark& b) {
        char f[40];
        std::snprintf(f, sizeof(f), "%.3f|", b.freqHz);
        return std::string(f) + b.name + '\x1f' + b.group;
    };
    std::unordered_set<std::string> have;
    have.reserve(list_.size() + items.size());
    for (const Bookmark& b : list_) { have.insert(key(b)); }
    std::size_t added = 0;
    list_.reserve(list_.size() + items.size());
    for (Bookmark& b : items) {
        if (!std::isfinite(b.freqHz) || b.freqHz < 0.0) { continue; }
        if (!have.insert(key(b)).second) { continue; }
        b.id = nextId_++;
        list_.push_back(std::move(b));
        ++added;
    }
    if (added > 0) {
        std::stable_sort(list_.begin(), list_.end(),
                         [](const Bookmark& a, const Bookmark& b) { return a.freqHz < b.freqHz; });
        ++version_;
    }
    return added;
}

std::size_t FreqManager::removeGroup(const std::string& group) {
    const std::size_t before = list_.size();
    list_.erase(std::remove_if(list_.begin(), list_.end(),
                               [&](const Bookmark& b) { return b.group == group; }),
                list_.end());
    const std::size_t removed = before - list_.size();
    if (removed > 0) { ++version_; }
    return removed;
}

std::size_t FreqManager::renameGroup(const std::string& from, const std::string& to) {
    if (from == to) { return 0; }
    std::size_t moved = 0;
    for (Bookmark& b : list_) {
        if (b.group == from) {
            b.group = to;
            ++moved;
        }
    }
    if (moved > 0) { ++version_; }
    return moved;
}

std::vector<std::size_t> FreqManager::nearestSubset(double hereHz, std::size_t maxCount,
                                                    std::size_t maxFavourites) const {
    std::vector<std::size_t> out;
    if (list_.size() <= maxCount) {
        for (std::size_t i = 0; i < list_.size(); ++i) { out.push_back(i); }
        return out;
    }
    for (std::size_t i = 0; i < list_.size() && out.size() < std::min(maxFavourites, maxCount); ++i) {
        if (list_[i].favourite) { out.push_back(i); }
    }
    const std::size_t favs = out.size();
    // Walk outward from where hereHz would sit, nearer side first.
    std::size_t hi = range(hereHz, 1.0e300).first;
    std::size_t lo = hi;
    while (out.size() < maxCount && (lo > 0 || hi < list_.size())) {
        const bool takeLo = lo > 0 && (hi >= list_.size() ||
                                       hereHz - list_[lo - 1].freqHz <= list_[hi].freqHz - hereHz);
        const std::size_t i = takeLo ? --lo : hi++;
        // A favourite already taken is not taken twice; one beyond the
        // favourite cap is as welcome here as any other.
        if (list_[i].favourite && std::binary_search(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(favs), i)) {
            continue;
        }
        out.push_back(i);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::pair<std::size_t, std::size_t> FreqManager::range(double loHz, double hiHz) const {
    const auto lo = std::lower_bound(list_.begin(), list_.end(), loHz,
                                     [](const Bookmark& x, double f) { return x.freqHz < f; });
    const auto hi = std::upper_bound(lo, list_.end(), hiHz,
                                     [](double f, const Bookmark& x) { return f < x.freqHz; });
    return {static_cast<std::size_t>(lo - list_.begin()), static_cast<std::size_t>(hi - list_.begin())};
}

}  // namespace cascade::core
