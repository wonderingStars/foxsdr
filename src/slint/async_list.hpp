// async_list.hpp - a folder (or any slow listing) read on a thread of its own, asked for and taken by the window thread without ever waiting.
//
// WHY (0.99.121; the 0.99.120 field report "freeze: the frame was in other" at SettingsKeeper::listBundles): the window thread stood 5.3 s inside a folder's directory_iterator - a slow,
// busy or cloud-synced disk - and the window did not draw. docs/DIAGNOSTICS.md "The window does no disk work" has said so since 0.99.64; this is that rule for the Slint window's
// listings. The window thread only ASKS (never waits) and TAKES what an earlier listing found. One listing at a time: a folder that does not answer holds one thread, not one per tick,
// and what is on screen stays what it was. `inlineRun` lists on the calling thread instead (a bounded run, whose scripts expect the list at once). The listing holds nothing of its
// caller: a copy of `list`, and shared state - so the lister may be destroyed while a listing is still out.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace foxsdr::slintasync {

template <class T>
class AsyncList {
public:
    using ListFn = std::function<std::vector<T>()>;

    AsyncList(ListFn list, bool inlineRun) : st_(std::make_shared<State>()), list_(std::move(list)), inline_(inlineRun) {}

    // Window thread: start a listing unless one is running.
    void ask() {
        if (!list_) { return; }
        {
            std::lock_guard<std::mutex> lk(st_->m);
            if (st_->running) { return; }
            st_->running = true;
        }
        if (inline_) {
            finish(st_, list_());
            return;
        }
        try {
            std::thread([st = st_, list = list_] {
                std::vector<T> items;
                try {
                    items = list();
                } catch (...) {
                }
                finish(st, std::move(items));
            }).detach();
        } catch (const std::system_error&) {
            std::lock_guard<std::mutex> lk(st_->m);
            st_->running = false;   // no thread to be had: the list stays as it was; the next ask tries again
        }
    }

    // Window thread: true once for each finished listing, with its items.
    bool take(std::vector<T>& out) {
        std::lock_guard<std::mutex> lk(st_->m);
        if (!st_->ready) { return false; }
        out = std::move(st_->items);
        st_->items.clear();
        st_->ready = false;
        return true;
    }

    // A listing has been asked for and has not finished.
    bool busy() const {
        std::lock_guard<std::mutex> lk(st_->m);
        return st_->running;
    }

private:
    struct State {
        std::mutex m;
        bool running = false;
        bool ready = false;
        std::vector<T> items;
    };
    static void finish(const std::shared_ptr<State>& st, std::vector<T> items) {
        std::lock_guard<std::mutex> lk(st->m);
        st->items = std::move(items);
        st->ready = true;
        st->running = false;
    }

    std::shared_ptr<State> st_;
    ListFn list_;
    bool inline_;
};

}  // namespace foxsdr::slintasync
