// write_fence.hpp - a save that was left behind may not land on a newer write (lane E29).
//
// THE FAULT THIS CLOSES. A settings, bookmark or marker save the disk does not answer in time is ABANDONED (core/config_writer.hpp,
// finishOrAbandon): its thread is left to itself, and its one rename over the live file still happens whenever the disk comes back. That is
// right while nothing newer exists - a slow disk at quit still keeps the settings. But the window applies a pending settings import (also a
// restore from a backup, a profile switch, a reset, an undone reset) AFTER the engine's last save, and an abandoned save landing after that
// put the OLD session's file back over what had just been imported.
//
// THE RULE. Every write has a ticket, taken when it is ASKED FOR. Whoever is about to replace files by another route first says so
// (shutOutEarlierWrites), and from then on a write holding an earlier ticket does not make its rename onto one of them: it removes its
// temporary file and says why. Writes asked for afterwards are untouched, and so is every file that was not named.
//
// THE ORDER IS KEPT BY ONE LOCK. A writer holds it SHARED from its check to the end of its rename (Landing), so writers never wait for each
// other. Raising the fence takes it ALONE: a rename already under way finishes first, which puts it BEFORE the newer write. That wait is
// bounded; past the bound nothing is fenced and the caller must not write.
//
// Header only: the window's settings keeper (src/slint/lanek_logic.cpp) is built into test programs without the engine.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_WRITE_FENCE_HPP
#define CASCADE_CORE_WRITE_FENCE_HPP

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <system_error>
#include <utility>
#include <vector>

namespace cascade::core::writefence {

// How long raising the fence waits for a rename already inside the filesystem.
inline constexpr std::chrono::milliseconds kRenameWait{2000};

namespace detail {
struct State {
    std::shared_timed_mutex renames;
    std::atomic<std::uint64_t> sequence{1};
    std::vector<std::pair<std::filesystem::path, std::uint64_t>> shut;   // written alone, read shared (under `renames`)
};
// Never destroyed: a writer that was left behind may still be running while the process ends.
inline State& state() {
    static State* const s = new State();
    return *s;
}
inline thread_local std::uint64_t askedAt = 0;   // 0: the write on this thread was asked for as it began

inline bool sameFolder(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ec;
    if (std::filesystem::equivalent(a, b, ec) && !ec) { return true; }
    return a.lexically_normal() == b.lexically_normal();
}
}  // namespace detail

// The ticket of a write asked for now.
inline std::uint64_t ticket() { return detail::state().sequence.load(); }

// Held by a worker round the write it was handed, so that the write keeps the ticket of the moment it was ASKED FOR, not of the moment the
// worker got round to it.
class AskedAt {
public:
    explicit AskedAt(std::uint64_t at) : was_(detail::askedAt) { detail::askedAt = at; }
    ~AskedAt() { detail::askedAt = was_; }
    AskedAt(const AskedAt&) = delete;
    AskedAt& operator=(const AskedAt&) = delete;

private:
    std::uint64_t was_;
};

// What a file writer reads as it begins.
inline std::uint64_t thisWrite() { return detail::askedAt != 0 ? detail::askedAt : ticket(); }

// Held by a writer round the rename that makes its write land; the rename is made only while allowed().
class Landing {
public:
    Landing(const std::filesystem::path& target, std::uint64_t asked) : lock_(detail::state().renames) {
        for (const auto& [path, at] : detail::state().shut) {
            if (at <= asked) { continue; }
            const bool folderShut = detail::sameFolder(path, target.parent_path());
            const bool fileShut = path.filename() == target.filename() && detail::sameFolder(path.parent_path(), target.parent_path());
            if (folderShut || fileShut) { allowed_ = false; }
        }
    }
    bool allowed() const { return allowed_; }

private:
    std::shared_lock<std::shared_timed_mutex> lock_;
    bool allowed_ = true;
};

// A NEWER WRITE IS ABOUT TO REPLACE `paths` (files, or a folder for everything directly in it). True: from now on no write asked for before
// this call lands on one of them. False: a rename was still inside the filesystem after `bound`; nothing was fenced.
inline bool shutOutEarlierWrites(const std::vector<std::filesystem::path>& paths, std::chrono::milliseconds bound = kRenameWait) {
    detail::State& s = detail::state();
    std::unique_lock<std::shared_timed_mutex> alone(s.renames, std::defer_lock);
    if (!alone.try_lock_for(bound)) { return false; }
    const std::uint64_t now = s.sequence.fetch_add(1) + 1;
    for (const std::filesystem::path& p : paths) { s.shut.emplace_back(p, now); }
    return true;
}

}  // namespace cascade::core::writefence

#endif  // CASCADE_CORE_WRITE_FENCE_HPP
