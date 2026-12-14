// THE CONTROL THREAD'S LOOK AT THE USB BUS, BOUNDED (src/usb/bounded_enumeration.hpp; 0.99.121, row 56 of the to-fix table).
//
// The field failure: two 0.99.118/120 reports of the engine's CONTROL thread 5.0 s and 5.2 s inside SetupAPI/CFGMGR32 (enumerateWinUsb, from scanNative), the pass, the
// window's heartbeat and every command behind it standing with it. What has to be true instead, held here with a stand-in walk that will not return (a gate), on every platform:
//   1. outside a scope the walk runs on the caller's own thread, exactly as before (the radio setup's check, a device's open);
//   2. inside a scope the caller gets its answer inside the scope's bound whatever the walk does: the LAST answer for the same key (nothing, on the first look), scope.late() true;
//   3. a walk already running for a key is joined, never started twice (a stuck SetupAPI costs one thread, not one per scan);
//   4. a walk that lands after its caller went on counts itself in lateEnumerationsLanded(), and the next look is the new answer;
//   5. keys do not mix; a throwing walk gives nothing and frees the key.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "test_check.hpp"
#include "usb/bounded_enumeration.hpp"

using namespace cascade::usb;

namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    std::atomic<int> entered{0};
    void release() { { std::lock_guard<std::mutex> lk(m); open = true; } cv.notify_all(); }
    void wait() {
        std::unique_lock<std::mutex> lk(m);
        cv.wait_for(lk, std::chrono::seconds(20), [this] { return open; });
    }
};

UsbDeviceInfo dev(std::uint16_t pid) {
    UsbDeviceInfo d;
    d.vid = 0x1d50;
    d.pid = pid;
    return d;
}

template <class F>
bool waitUntil(F f, int ms) {
    const auto t0 = Clock::now();
    while (msSince(t0) < ms) {
        if (f()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return f();
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_usb_bounded_enumeration\n");

    // 1. outside a scope: inline, on this thread, no wait bound
    {
        std::thread::id ranOn;
        const auto r = boundedEnumeration("t1", [&] { ranOn = std::this_thread::get_id(); return std::vector<UsbDeviceInfo>{dev(1)}; });
        CHECK(r.size() == 1 && ranOn == std::this_thread::get_id());
    }

    // 2 + 3 + 4. a walk that does not return, under a scope
    {
        auto gate = std::make_shared<Gate>();
        const std::uint64_t landed0 = lateEnumerationsLanded();
        auto walk = [gate] {
            gate->entered.fetch_add(1);
            gate->wait();
            return std::vector<UsbDeviceInfo>{dev(2), dev(3)};
        };
        {
            EnumerationBound scope(std::chrono::milliseconds(150));
            const auto t0 = Clock::now();
            const auto r = boundedEnumeration("t2", walk);
            const double ms = msSince(t0);
            std::printf("2: a walk that does not return, scope 150 ms: answered after %.0f ms with %zu devices, late=%d\n", ms, r.size(), scope.late() ? 1 : 0);
            CHECK(ms < 1500.0);
            CHECK(r.empty());                       // the first look has no last answer
            CHECK(scope.late());
            // a second look inside another scope joins the same walk: no second thread
            EnumerationBound scope2(std::chrono::milliseconds(100));
            const auto r2 = boundedEnumeration("t2", walk);
            CHECK(r2.empty() && scope2.late());
            CHECK(waitUntil([&] { return gate->entered.load() >= 1; }, 1000));
            CHECK(gate->entered.load() == 1);       // one walk, two looks
        }
        CHECK(lateEnumerationsLanded() == landed0);   // nothing has landed yet
        gate->release();
        CHECK(waitUntil([&] { return lateEnumerationsLanded() == landed0 + 1; }, 3000));   // 4: it landed after its caller went on
        // the next look: a new walk (the old one is done), and it answers inside the bound
        auto quick = [] { return std::vector<UsbDeviceInfo>{dev(9)}; };
        EnumerationBound scope3(std::chrono::milliseconds(2000));
        const auto r3 = boundedEnumeration("t2", quick);
        CHECK(r3.size() == 1 && r3[0].pid == 9 && !scope3.late());
    }

    // 2b. the LAST answer comes back for a later walk that stalls
    {
        {
            EnumerationBound s(std::chrono::milliseconds(2000));
            const auto r = boundedEnumeration("t3", [] { return std::vector<UsbDeviceInfo>{dev(7)}; });
            CHECK(r.size() == 1 && !s.late());
        }
        auto gate = std::make_shared<Gate>();
        EnumerationBound s(std::chrono::milliseconds(120));
        const auto r = boundedEnumeration("t3", [gate] { gate->wait(); return std::vector<UsbDeviceInfo>{}; });
        CHECK(r.size() == 1 && r[0].pid == 7 && s.late());   // what the last walk found, not "no radios"
        gate->release();
        CHECK(waitUntil([&] { return true; }, 1));
    }

    // 5. keys do not mix; a throwing walk gives nothing and frees the key
    {
        EnumerationBound s(std::chrono::milliseconds(2000));
        const auto a = boundedEnumeration("ka", [] { return std::vector<UsbDeviceInfo>{dev(21)}; });
        const auto b = boundedEnumeration("kb", [] { return std::vector<UsbDeviceInfo>{dev(22)}; });
        CHECK(a.size() == 1 && a[0].pid == 21 && b.size() == 1 && b[0].pid == 22);
        const auto t = boundedEnumeration("kt", []() -> std::vector<UsbDeviceInfo> { throw std::runtime_error("setupapi"); });
        CHECK(t.empty());
        const auto t2 = boundedEnumeration("kt", [] { return std::vector<UsbDeviceInfo>{dev(23)}; });
        CHECK(t2.size() == 1);
    }

    // the seam: tests of the engine stand in for the platform's walk
    {
        setEnumerationWalkForTest([](const std::string& key) { return std::vector<UsbDeviceInfo>{dev(key == "ks" ? 31 : 32)}; });
        const auto r = boundedEnumeration("ks", [] { return std::vector<UsbDeviceInfo>{dev(99)}; });
        CHECK(r.size() == 1 && r[0].pid == 31);
        setEnumerationWalkForTest(nullptr);
        const auto r2 = boundedEnumeration("ks", [] { return std::vector<UsbDeviceInfo>{dev(99)}; });
        CHECK(r2.size() == 1 && r2[0].pid == 99);
    }

    // scopes nest: the inner one's deadline governs inside it, the outer one again after it
    {
        EnumerationBound outer(std::chrono::milliseconds(5000));
        {
            auto gate = std::make_shared<Gate>();
            EnumerationBound inner(std::chrono::milliseconds(80));
            const auto t0 = Clock::now();
            (void)boundedEnumeration("kn", [gate] { gate->wait(); return std::vector<UsbDeviceInfo>{}; });
            CHECK(msSince(t0) < 1500.0 && inner.late() && !outer.late());
            gate->release();
        }
        const auto r = boundedEnumeration("kn2", [] { return std::vector<UsbDeviceInfo>{dev(41)}; });
        CHECK(r.size() == 1 && !outer.late());
    }

    return testSummary("test_usb_bounded_enumeration");
}
