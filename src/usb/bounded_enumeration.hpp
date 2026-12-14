// bounded_enumeration.hpp - the control thread's look at the USB bus, made on a worker and waited for with a bound.
//
// WHY THIS EXISTS (0.99.120 field reports "hang ntdll.dll @ cascade::usb::enumerateWinUsb": two of them, both on the engine's CONTROL thread, 5.0 s and 5.2 s, both in the
// first minute after the start, one inside SetupAPI and one inside CFGMGR32). Engine::scanNative lists the native radios inline - seven SetupAPI walks - because a walk opens
// nothing (usb_device.hpp rule 1). That held for the radio and not for Windows: the walk waits on the PnP manager, which can stand for seconds while Windows installs or
// removes a device, and the pass, the window's heartbeat and every command behind it stood with it.
//
// WHAT IT DOES, the shape bounded_walk.hpp already gave the Linux listing: the walk runs on a worker, the caller waits for it at most the budget of its scope, and when the budget
// is spent the worker is ABANDONED, not waited for. What the caller gets then is what the last walk of the SAME ids found (nothing, on the first look): the list may be a little
// old, never wrong about a radio that was plugged out a moment ago being "present" for longer than one scan. The abandoned worker finishes into the same slot whenever Windows
// answers, counts itself in lateEnumerationsLanded(), and the engine - which sees the count move - lists again, now from the answer (Engine::pumpLateUsbWalk).
//
// ONLY A THREAD THAT OPENED A SCOPE IS BOUNDED. Every other caller of the walks (the radio setup's check on its own thread, a device's open on its worker, the sweep) waits for the
// walk exactly as before: they cannot stand the control pass, and a "no radio" answered for a slow walk would be wrong for them. A walk that is already running for a key is
// joined by the next caller of the key, never started twice, so a stuck SetupAPI costs one thread, not one per scan.
//
// The worker holds nothing of its caller: a copy of the walk, and shared state.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "usb/usb_device.hpp"

namespace cascade::usb {

using EnumerationWalk = std::function<std::vector<UsbDeviceInfo>()>;

class EnumerationBound;

namespace enumdetail {

struct Run {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    bool abandoned = false;
    std::vector<UsbDeviceInfo> result;
};

struct Slot {
    std::mutex m;
    std::shared_ptr<Run> inFlight;       // a walk that has not answered yet (the caller that started it may have gone on)
    std::vector<UsbDeviceInfo> lastGood; // what the last finished walk of this key found
};

struct Registry {
    std::mutex m;
    std::map<std::string, std::shared_ptr<Slot>> slots;
    std::atomic<std::uint64_t> landed{0};   // walks that finished after their caller had gone on
    std::mutex seamM;
    std::function<std::vector<UsbDeviceInfo>(const std::string&)> seam;   // TESTS: stands in for the platform's walk (set by setEnumerationWalkForTest)
};

inline Registry& registry() {
    static Registry r;
    return r;
}

inline std::shared_ptr<Slot> slotFor(const std::string& key) {
    Registry& reg = registry();
    std::lock_guard<std::mutex> lk(reg.m);
    std::shared_ptr<Slot>& s = reg.slots[key];
    if (!s) { s = std::make_shared<Slot>(); }
    return s;
}

inline EnumerationBound*& activeScope() {
    thread_local EnumerationBound* s = nullptr;
    return s;
}

}  // namespace enumdetail

// While one of these lives on a thread, the walks that thread asks for (boundedEnumeration) share ONE deadline `total` from its construction.
class EnumerationBound {
public:
    explicit EnumerationBound(std::chrono::milliseconds total)
        : deadline_(std::chrono::steady_clock::now() + total), previous_(enumdetail::activeScope()) {
        enumdetail::activeScope() = this;
    }
    ~EnumerationBound() { enumdetail::activeScope() = previous_; }
    EnumerationBound(const EnumerationBound&) = delete;
    EnumerationBound& operator=(const EnumerationBound&) = delete;
    // True when a walk asked for under this scope did not answer in time and the caller was given the last answer instead.
    bool late() const { return late_; }
    std::chrono::steady_clock::time_point deadline() const { return deadline_; }
    void markLate() { late_ = true; }

private:
    std::chrono::steady_clock::time_point deadline_;
    EnumerationBound* previous_;
    bool late_ = false;
};

// Walks that finished AFTER the caller that asked for them had been given the last answer and gone on. The engine lists again when this moves.
inline std::uint64_t lateEnumerationsLanded() { return enumdetail::registry().landed.load(); }

// TESTS ONLY: a stand-in for the platform's walk; it is handed the key. Empty: the real walk.
inline void setEnumerationWalkForTest(std::function<std::vector<UsbDeviceInfo>(const std::string& key)> seam) {
    enumdetail::Registry& reg = enumdetail::registry();
    std::lock_guard<std::mutex> lk(reg.seamM);
    reg.seam = std::move(seam);
}

// THE PLATFORM'S WALKS CALL THIS: `walk` is the real SetupAPI walk, `key` names what it asks (the families' ids). Outside a scope: `walk()` itself, on this thread.
inline std::vector<UsbDeviceInfo> boundedEnumeration(const std::string& key, const EnumerationWalk& walk) {
    using namespace enumdetail;
    EnumerationBound* const scope = activeScope();
    Registry& reg = registry();
    EnumerationWalk effective = walk;
    {
        std::function<std::vector<UsbDeviceInfo>(const std::string&)> seam;
        {
            std::lock_guard<std::mutex> lk(reg.seamM);
            seam = reg.seam;
        }
        if (seam) { effective = [seam, key] { return seam(key); }; }
    }
    if (scope == nullptr) { return effective(); }

    const std::shared_ptr<Slot> slot = slotFor(key);
    std::shared_ptr<Run> run;
    {
        std::lock_guard<std::mutex> lk(slot->m);
        run = slot->inFlight;
    }
    if (!run) {
        run = std::make_shared<Run>();
        {
            std::lock_guard<std::mutex> lk(slot->m);
            if (slot->inFlight) {
                run = slot->inFlight;   // another thread started one between the two looks
            } else {
                slot->inFlight = run;
                try {
                    std::thread([run, slot, effective] {
                        std::vector<UsbDeviceInfo> r;
                        try {
                            r = effective();
                        } catch (...) {
                        }
                        bool abandoned = false;
                        {
                            std::lock_guard<std::mutex> lk2(slot->m);
                            slot->lastGood = r;
                            if (slot->inFlight == run) { slot->inFlight.reset(); }
                        }
                        {
                            std::lock_guard<std::mutex> lk2(run->m);
                            run->result = std::move(r);
                            run->done = true;
                            abandoned = run->abandoned;
                        }
                        if (abandoned) { registry().landed.fetch_add(1); }
                        run->cv.notify_all();
                    }).detach();
                } catch (const std::system_error&) {
                    slot->inFlight.reset();
                    // No thread to be had: the last answer, and the scope says it was late. Walking inline instead would put the stall back.
                    scope->markLate();
                    return slot->lastGood;
                }
            }
        }
    }
    std::unique_lock<std::mutex> lk(run->m);
    if (run->cv.wait_until(lk, scope->deadline(), [&run] { return run->done; })) { return run->result; }
    run->abandoned = true;
    lk.unlock();
    scope->markLate();
    std::lock_guard<std::mutex> lk3(slot->m);
    return slot->lastGood;
}

}  // namespace cascade::usb
