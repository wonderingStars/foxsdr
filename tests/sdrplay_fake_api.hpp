// A fake SDRplay API: the seam that makes an RSP driver provable on a machine
// with no RSP, no SDRplay API and no SDRplay service.
//
// WHY THIS IS THE PROOF AND NOT A CONVENIENCE. There is no SDRplay hardware on
// the bench this driver was written on and the vendor API is not installed -
// installing a third party's Windows service is the owner's decision, not an
// agent's. So nothing in src/source/sdrplay_source.cpp has ever met the real
// service. What CAN be held to account is every call the driver makes and
// every byte it writes into the parameter block, because the driver reaches
// the API through one table of function pointers
// (cascade::source::sdrplay_abi::Api) and this file fills that table in.
//
// WHAT THE FAKE IS FAITHFUL TO. The vendor's own header, restated in
// src/source/sdrplay_api_decl.hpp and pinned there by static_asserts against
// sizes measured from the real 3.07, 3.11 and 3.15 headers; and the call
// sequence SoapySDRPlay3 (MIT) performs, which is what a working host is known
// to do. It answers as the service does: GetDevices fills an array, SelectDevice
// hands back a device handle, GetDeviceParams hands back pointers into
// storage IT owns, Init starts calling our callbacks, Update takes effect and
// is acknowledged through the next stream callback's changed flags.
//
// WHAT IT CANNOT BE FAITHFUL TO, and this is stated here so nobody mistakes a
// green suite for a tested radio: the service's real timing, its real
// threading, its refusals, and whatever it does that its header does not say.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "source/sdrplay_api_decl.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>  // SetThreadPriority, for the service thread (see startService)
#endif

namespace fakesdrplay {

namespace abi = cascade::source::sdrplay_abi;

// A snapshot of everything that matters at the moment Init was called - the
// state the radio is actually started in, as opposed to whatever the
// parameter block holds by the time a test gets round to looking.
struct InitSnapshot {
    bool taken = false;
    double fsHz = 0.0;
    double rfHz = 0.0;
    int gRdB = 0;
    int LNAstate = 0;
    int bwType = 0;
    int ifType = 0;
    int agcEnable = 0;
    int agcSetPoint = 0;
    int decEnable = 0;
    int decFactor = 0;
    int dcEnable = 0;
    int iqEnable = 0;
};

class FakeSdrPlayApi {
public:
    FakeSdrPlayApi() {
        // One at a time: the API's entry points are plain C functions with no
        // context argument, so the thunks below have to find their object
        // through a file-scope pointer. Two live fakes would be two tests
        // quietly sharing one.
        instance() = this;
        std::memset(&devParams, 0, sizeof(devParams));
        std::memset(&chA, 0, sizeof(chA));
        std::memset(&chB, 0, sizeof(chB));
        params.devParams = &devParams;
        params.rxChannelA = &chA;
        params.rxChannelB = &chB;

        table.resolved = true;
        table.loadDetail = "fake";
        table.Open = &thunkOpen;
        table.Close = &thunkClose;
        table.ApiVersion = &thunkApiVersion;
        table.LockDeviceApi = &thunkLock;
        table.UnlockDeviceApi = &thunkUnlock;
        table.GetDevices = &thunkGetDevices;
        table.SelectDevice = &thunkSelectDevice;
        table.ReleaseDevice = &thunkReleaseDevice;
        table.GetErrorString = &thunkGetErrorString;
        table.GetLastError = nullptr;
        table.DebugEnable = &thunkDebugEnable;
        table.GetDeviceParams = &thunkGetDeviceParams;
        table.Init = &thunkInit;
        table.Uninit = &thunkUninit;
        table.Update = &thunkUpdate;
        table.SwapRspDuoActiveTuner = &thunkSwap;
    }

    ~FakeSdrPlayApi() {
        stopService();
        instance() = nullptr;
    }

    FakeSdrPlayApi(const FakeSdrPlayApi&) = delete;
    FakeSdrPlayApi& operator=(const FakeSdrPlayApi&) = delete;

    // --- what the tests configure ----------------------------------------

    // THE VENDOR'S RULES, ENFORCED - ONLY THOSE THE SDRplay API SPECIFICATION 3.15 STATES (2026-11-23). Off by default so every older
    // test keeps its fake; when on, a violation is recorded in orderingViolations:
    //   - section 3.7 (SelectDevice): a selected device "is no longer available for other applications", so selecting an RSP this
    //     process has already selected and not yet released answers sdrplay_api_Fail ("Command failed"; the 21 Nov RSPduo log);
    //   - section 3.15 (Init): a device that has not been selected answers sdrplay_api_NotInitialised ("Device has not been selected");
    //     section 3.16 (Uninit) says the same;
    //   - section 3.4 (LockDeviceApi): the lock is "typically" taken before GetDevices/SelectDevice (NOT required: not enforced), and
    //     "may also be used prior to calling sdrplay_api_ReleaseDevice() if it is necessary to reselect the same device": the fake
    //     RECORDS whether each ReleaseDevice ran under the lock (releasedWhileLocked) so the re-select test can pin that order.
    // Not in the specification, so not enforced: "ReleaseDevice without Uninit fails".
    bool enforceOrdering = false;
    std::vector<bool> releasedWhileLocked;
    std::vector<std::string> orderingViolations;
    float version = 3.15f;
    abi::ErrT openResult = abi::Success;
    abi::ErrT selectResult = abi::Success;
    abi::ErrT getParamsResult = abi::Success;
    abi::ErrT initResult = abi::Success;
    abi::ErrT updateResult = abi::Success;
    abi::ErrT swapResult = abi::Success;
    // What Uninit itself answers - Success on every prior test, because
    // nothing before the 0.97.1 hang report needed stop()'s OWN teardown call
    // to refuse. See uninitResult's use below: a stop() whose Uninit answers
    // sdrplay_api_ServiceNotResponding is the service declaring itself gone
    // through a DIFFERENT call than the one updateLocked already watches.
    abi::ErrT uninitResult = abi::Success;
    // ONE REFUSAL PART-WAY THROUGH A SEQUENCE (the 6e308c3 review). Two
    // setters send two Updates in a row - an RSP2 coming off Hi-Z (the AM
    // port, then the antenna switch) and the AGC going off (the AGC, then the
    // IF gain it restores) - and the case updateResult cannot express is the
    // FIRST being taken and the SECOND refused. -1 is off; N >= 0 lets N
    // Updates through and refuses the next one with refuseUpdateResult, then
    // turns itself off. Read and written by the driver's Update worker, which
    // is joined before the setter returns, so a plain int is enough.
    int refuseUpdateAfter = -1;
    abi::ErrT refuseUpdateResult = abi::Fail;
    // The service acknowledges a queued Update through the changed flags in
    // the next stream callback. With this on, the fake fires an empty callback
    // carrying the right flag the instant the Update returns - which is what
    // lets a test prove the driver asked for the acknowledgement without
    // waiting the full kUpdateWait for one that never comes.
    bool autoAck = true;

    // THE WEDGED SERVICE. With hangInGetDevices set, GetDevices goes in and
    // does not come out until releaseHang is set - which is how the enumeration
    // bound (kEnumerateWait) and the hold-off after it are proved. The two
    // observation flags let a test see the worker go in and, afterwards, come
    // back out, so an abandoned thread is never left inside this object while
    // it is being destroyed.
    std::atomic<bool> hangInGetDevices{false};
    std::atomic<bool> releaseHang{false};
    std::atomic<bool> insideGetDevices{false};
    std::atomic<bool> leftGetDevices{false};

    // THE SAME WEDGE, ONE CALL EARLIER: sdrplay_api_Open. This is the one that
    // matters for the session mutex, because the driver takes that mutex
    // BEFORE Open and holds it through the call (sessionAcquire) - so a worker
    // parked here is a worker holding the lock every other thread needs to read
    // the session's state. The 0.99.81 patch-view freeze (AppWindow::scanNative
    // on the GUI thread, in std::mutex::lock) is exactly this. Polled, like the
    // hangs above, so the abandoned worker can leave when the test releases it.
    std::atomic<bool> hangInOpen{false};
    std::atomic<bool> releaseOpenHang{false};
    std::atomic<bool> insideOpen{false};
    std::atomic<bool> leftOpen{false};

    // THE SAME SERVICE, WEDGED WITH THE RADIO ALREADY OPEN. GetDevices is
    // what a SCAN goes into; sdrplay_api_Update is what every LIVE CONTROL
    // goes into - retune, LNA state, IF gain, AGC, set point, antenna, bias
    // tee, notches, HDR, sample rate - and the 0.96.2 report is a retune that
    // did not come back inside the hang watchdog's five seconds. Same shape,
    // same polling loop, and for the same reason: an ABANDONED worker has to
    // be able to leave when the test releases it rather than hold a vendor
    // call open past the end of the process.
    //
    // The hang is taken BEFORE any acknowledgement is fired, and the call
    // returns straight afterwards without firing one: by the time a test
    // releases this, the driver gave up on it long ago and the Link the
    // callback would be delivered into is no longer the fake's business.
    std::atomic<bool> hangInUpdate{false};
    std::atomic<bool> releaseUpdateHang{false};
    std::atomic<bool> insideUpdate{false};
    std::atomic<bool> leftUpdate{false};

    // WHETHER TWO THREADS WERE EVER INSIDE thunkUpdate AT ONCE (the repair-
    // round review, 2026-09-28: the event callback used to call
    // sdrplay_api_Update straight from what stands in here for the
    // service's own thread, unserialised against a GUI-thread control's own
    // worker). concurrentInUpdate counts entries currently inside; a test
    // sets updateDelayMs to hold each call open long enough to give a second,
    // wrongly-unserialised caller a real window to land in, and
    // maxConcurrentInUpdate is the highest that counter was ever seen at -
    // 1 is correct (the API's own single-device-lock model), 2 is the bug.
    // A real overlap would also be a data race on `calls` itself
    // (push_back from two threads with no lock), which is exactly the kind
    // of undefined behaviour a raced sdrplay_api_Fail could plausibly be,
    // so this counter is deliberately a SEPARATE, safe observation of the
    // same event rather than relying on that race to crash reliably.
    std::atomic<int> concurrentInUpdate{0};
    std::atomic<int> maxConcurrentInUpdate{0};
    std::atomic<int> updateDelayMs{0};
    // HOW MANY CALLS HAVE PICKED A DELAY UP. The delay is read on the thread the driver makes the vendor call from, which a loaded PC may not have started yet
    // when the caller's own wait is over: a test that sets the delay for one call waits for this to move before it clears it.
    std::atomic<int> delayedUpdates{0};
    // THE DELAY FOR THE CALL ABOUT TO BE MADE, and clearing it once a call has taken it (at most 20 s waited, said if none did).
    int delayMark = 0;  // the test's thread only
    void delayUpdates(int ms) {
        delayMark = delayedUpdates.load();
        updateDelayMs.store(ms);
    }
    void clearUpdateDelayOnceTaken() {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (delayedUpdates.load() == delayMark && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
        if (delayedUpdates.load() == delayMark) { std::printf("    NOTE: no call took the update delay within 20 s\n"); }
        updateDelayMs.store(0);
    }

    // ONE SLOW UPDATE (the SDRplay diagnostic probe, 0.99.50): the Update
    // numbered slowUpdateNumber (0 is the first this fake is asked for) takes
    // slowUpdateMs before it answers; every other Update is prompt.
    // updateNumber counts every Update ever asked for.
    std::atomic<int> updateNumber{0};
    std::atomic<int> slowUpdateNumber{-1};
    std::atomic<int> slowUpdateMs{0};

    // A WITNESS FOR THE BIAS TEE (the probe, 0.99.50): set the moment any
    // Update or Init finds a bias-tee field of ANY model switched on in the
    // parameter block. The bias tee puts power on the antenna socket, and a
    // test must be able to say it never went on, not just that it ended off.
    std::atomic<bool> biasTeeEverOn{false};
    void noteBiasTee() {
        if (chA.rsp1aTunerParams.biasTEnable != 0 || chA.rsp2TunerParams.biasTEnable != 0 ||
            chA.rspDuoTunerParams.biasTEnable != 0 || devParams.rspDxParams.biasTEnable != 0 ||
            chB.rspDuoTunerParams.biasTEnable != 0) {
            biasTeeEverOn.store(true);
        }
    }

    // THE SERVICE THREAD DELIVERS AT THE RATE THE BLOCK IS SET FOR (the
    // probe, 0.99.50): each period carries fsHz / decimation * period
    // samples, up to startService's blockSamples. Off, every block is
    // blockSamples whatever the block says, as before.
    std::atomic<bool> serviceFollowsRate{false};

    // ...AND THE WEDGE HOLDS THE WHOLE DEVICE, NOT JUST THE ONE CALL.
    //
    // This is what the 0.96.4 hang report added to the two above, and it is
    // the only part of a wedged service the fake could not express. The GUI
    // thread's stack there is
    //
    //   ntdll -> KERNELBASE -> sdrplay_api.dll -> sdrplay_api.dll
    //         -> SdrPlaySource::stopStreamingLocked -> stop
    //         -> Pipeline::quiesceSourceThreadLocked -> Pipeline::start
    //
    // i.e. the TEARDOWN's sdrplay_api_Uninit parked on a synchronisation
    // object inside the vendor DLL, while the log two lines above says a
    // control had already been abandoned and "a worker is still inside
    // sdrplay_api_Update". One call per device at a time is what the API's own
    // device lock means, so a call that never returns is a device nothing else
    // can enter - and Uninit and ReleaseDevice are exactly what a teardown
    // enters it with.
    //
    // Modelled the same way as the hangs above: polled, so a caller released
    // later can still leave, and observed through flags so a test can say WHO
    // went in rather than only how long it took.
    std::atomic<int> updateHangDepth{0};
    std::atomic<bool> wedgedDeviceBlocksTeardown{true};
    std::atomic<bool> uninitEnteredWhileWedged{false};
    std::atomic<bool> releaseEnteredWhileWedged{false};

    // A WEDGED ReleaseDevice ON ITS OWN, with no Update involved at all.
    //
    // Added for the 0.97.1 hang report: a GUI thread inside closeDevice's
    // ReleaseDevice, with the log showing stop()'s OWN Uninit had already
    // answered sdrplay_api_ServiceNotResponding three lines earlier. That is a
    // third way the service goes quiet - not a wedged scan (hangInGetDevices)
    // and not a wedged live control (hangInUpdate) - so it needs its own knob
    // rather than reusing either. Modelled exactly like hangInGetDevices:
    // polled, so a caller released later can still leave, and observed
    // through flags so a test can say WHO went in.
    // A CLOSE THAT NEVER RETURNS (review of 885ebd7e, item 2): the driver calls Close while holding the session mutex, so a hang here is
    // the one that must not deadlock a later caller. Polled, like the others.
    std::atomic<bool> hangInClose{false};
    std::atomic<bool> releaseCloseHang{false};
    std::atomic<bool> insideClose{false};
    std::atomic<bool> leftClose{false};
    std::atomic<bool> hangInReleaseDevice{false};
    std::atomic<bool> releaseReleaseDeviceHang{false};
    std::atomic<bool> insideReleaseDevice{false};
    std::atomic<bool> leftReleaseDevice{false};

    // AN UNINIT THAT NEVER ANSWERS AT ALL, no earlier abandoned control
    // needed to reach it - the 2026-09-28 RSP2 report: nothing had touched
    // the vendor since open(), so stop()'s own Uninit was the FIRST call in,
    // and it blocked the GUI thread for about ten seconds before answering
    // sdrplay_api_ServiceNotResponding. Neither hangInUpdate (a live control)
    // nor wedgedDeviceBlocksTeardown (a teardown queued behind an already-
    // abandoned control) models that: both need something to have gone wrong
    // BEFORE this call. Modelled the same way as the other two: polled, so a
    // caller released later can still leave, and observed through flags so a
    // test can say WHO went in.
    // A SLOW BUT HEALTHY Uninit (a field PC's, past the driver's one second): it answers after this long. `callsDuringUninit` records every call that came in
    // while an Uninit (slow, or hung through hangInUninit) was still inside.
    std::atomic<int> uninitDelayMs{0};
    std::atomic<int> uninitDepth{0};
    std::vector<std::string> callsDuringUninit;
    std::atomic<bool> hangInUninit{false};
    std::atomic<bool> releaseUninitHang{false};
    std::atomic<bool> insideUninit{false};
    std::atomic<bool> leftUninit{false};

    // THE SERVICE'S OWN THREAD, AND A SERVICE THAT WEDGES WHEN IT IS KEPT
    // WAITING (0.99.32).
    //
    // Everything above delivers blocks on the TEST's thread, synchronously,
    // which is exactly why no test could ever see a stream callback that
    // blocked: the test was the one calling it. The real API calls the
    // callback from a thread of its own, at the radio's pace, and two field
    // logs (0.97.0 RSPdx, 0.99.27 RSP2) show what the service does when that
    // callback is held - the last health window holds exactly ten blocks, the
    // stream never comes back, and the next Uninit answers
    // sdrplay_api_ServiceNotResponding (14) and the next Init
    // sdrplay_api_AlreadyInitialised (9).
    //
    // startService() models that. A block of `blockSamples` every `period`,
    // delivered on a thread the fake owns; every call into the driver's
    // callback is timed, and one that takes longer than `wedgeAfter` wedges
    // the service for good: nothing more is delivered, Uninit and Update
    // answer ServiceNotResponding and Init answers AlreadyInitialised. The
    // real service's tolerance is NOT known - the field logs say "about ten
    // blocks", a few milliseconds at the rates involved - so the threshold a
    // test picks is a stand-in, chosen far above scheduling noise.
    //
    // The callback pointer and context are read under serviceMutex_, which
    // Init and a successful Uninit also take: the API's contract is that
    // Uninit returns with the callbacks stopped, so it must wait for one that
    // is in progress.
    void startService(unsigned int blockSamples, std::chrono::microseconds period,
                      std::chrono::milliseconds wedgeAfter) {
        stopService();
        serviceStop_.store(false);
        serviceThread_ = std::thread([this, blockSamples, period, wedgeAfter]() {
            // THE SERVICE THREAD RUNS AHEAD OF THE TEST'S OWN THREADS (2026-10-01).
            // Both this thread and the probe measuring it read steady_clock;
            // what differs is who gets the CPU. This loop sleeps to an
            // absolute schedule, so on Windows' 15.6 ms timer tick its 1 ms
            // periods arrive as bursts of ~15 blocks a tick, and a late
            // wake-up is caught up by the iterations after it - but only once
            // it runs. At normal priority, under a full ctest -j beside other
            // builds, it was measured waking up to 219 ms late, while the
            // probe's own thread woke on time and read the count: a 30 ms
            // window with NO callbacks ("no samples at all") followed by one
            // at 164%, or a 52 ms wake past the 50 ms clamp below dropping 26%
            // of a 150 ms window ("delivered 72% of the rate set"). 21 of 40
            // test_sdrplay_probe runs failed that way; catching up past the
            // clamp alone still failed 15 of 25; at this priority 0 of 60, the
            // latest wake-up in 140 instrumented services 16.6 ms - one tick
            // plus one period. A real service's samples come from the radio's
            // clock, not from whichever thread the OS runs first, so the
            // fake's stand-in for that clock is never queued behind the load.
            // Windows only: elsewhere sleeps are not tick-quantised and
            // raising a thread's priority needs privileges.
#if defined(_WIN32)
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#endif
            std::vector<short> xi(blockSamples);
            std::vector<short> xq(blockSamples);
            for (unsigned int k = 0; k < blockSamples; ++k) {
                xi[k] = static_cast<short>((k % 64u) * 256u);
                xq[k] = static_cast<short>(((k + 16u) % 64u) * 256u);
            }
            using clock = std::chrono::steady_clock;
            auto next = clock::now();
            unsigned int sampleNum = 0;
            while (!serviceStop_.load()) {
                next += period;
                std::this_thread::sleep_until(next);
                if (clock::now() - next > std::chrono::milliseconds(50)) { next = clock::now(); }
                if (serviceWedged.load()) { continue; }
                std::lock_guard<std::mutex> lk(serviceMutex_);
                if (streamA == nullptr) { continue; }
                unsigned int n = blockSamples;
                if (serviceFollowsRate.load()) {
                    const double dec = (chA.ctrlParams.decimation.enable != 0 &&
                                        chA.ctrlParams.decimation.decimationFactor > 0)
                                           ? static_cast<double>(chA.ctrlParams.decimation.decimationFactor)
                                           : 1.0;
                    const double want = devParams.fsFreq.fsHz / dec *
                                        std::chrono::duration<double>(period).count();
                    n = static_cast<unsigned int>(
                        std::min<double>(static_cast<double>(blockSamples), std::max(1.0, want)));
                }
                abi::StreamCbParamsT p{};
                p.firstSampleNum = sampleNum;
                p.numSamples = n;
                sampleNum += n;
                const auto t0 = clock::now();
                streamA(xi.data(), xq.data(), &p, n, 0, cbContext);
                const auto us =
                    std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - t0)
                        .count();
                if (us > longestCallbackUs.load()) { longestCallbackUs.store(us); }
                serviceBlocks.fetch_add(1);
                if (us > std::chrono::duration_cast<std::chrono::microseconds>(wedgeAfter).count()) {
                    serviceWedged.store(true);
                }
            }
        });
    }

    void stopService() {
        serviceStop_.store(true);
        if (serviceThread_.joinable()) { serviceThread_.join(); }
    }

    // A SLOW Init (0.99.36 review): Init takes this long before it installs
    // the callbacks. The real call is unbounded and has been seen taking
    // seconds; a stall clock started before it would count Init's own time
    // as silence.
    std::atomic<int> initDelayMs{0};

    std::atomic<bool> serviceWedged{false};
    std::atomic<long long> longestCallbackUs{0};
    std::atomic<unsigned long long> serviceBlocks{0};

    // --- what the tests observe ------------------------------------------

    std::vector<std::string> calls;
    // The tuner selector the most recent Update was addressed to - Tuner_A,
    // Tuner_B, or Tuner_Neither before any Update. The call log above records
    // only the reason, which cannot tell an acknowledgement sent to the right
    // tuner from one sent to the wrong one.
    abi::TunerSelectT lastUpdateTuner = abi::Tuner_Neither;

    // The third argument of the most recent SwapRspDuoActiveTuner (the AM port
    // asked for: 1 = Hi-Z, 0 = the 50 ohm port), -1 before any swap.
    int lastSwapAmPort = -1;

    // EVERY sdrplay_api_Update call, with all three arguments the vendor's
    // header gives it (tuner, reasonForUpdate, reasonForUpdateExt1): the call
    // log above is a string with the tuner left out, and a suite that cannot
    // see the tuner cannot see a driver passing the wrong one (the 0.99.59
    // RSPdx-R2 report). Guarded by callsMutex_ like `calls`.
    struct UpdateRecord {
        abi::TunerSelectT tuner;
        unsigned int reason;
        unsigned int ext1;
    };
    std::vector<UpdateRecord> updates;
    InitSnapshot atInit;
    int openCount = 0;
    int closeCount = 0;
    int selectCount = 0;
    int releaseCount = 0;
    bool initialised = false;

    // The storage the "service" owns. The driver writes straight into these,
    // exactly as it writes into the service's own memory.
    abi::DevParamsT devParams{};
    abi::RxChannelParamsT chA{};
    abi::RxChannelParamsT chB{};

    // THE SERVICE REFUSES AN LNA STATE THE TUNED BAND DOES NOT HAVE (the field's sdrplay_api_OutOfRange). {the band's top in Hz, its LNA states}, in rising
    // order; the last entry holds for every frequency above it too. Empty (the default): nothing is checked. A test writes the numbers of the vendor's tables
    // itself, so that it never asks the driver what the driver should be held to. Checked on Init and on an Update that carries the gain or the frequency.
    std::vector<std::pair<double, int>> lnaBands;
    bool lnaOutOfRange(const abi::RxChannelParamsT& ch) const {
        if (lnaBands.empty()) { return false; }
        int states = lnaBands.back().second;
        for (const std::pair<double, int>& b : lnaBands) {
            if (ch.tunerParams.rfFreq.rfHz < b.first) {
                states = b.second;
                break;
            }
        }
        return ch.tunerParams.gain.LNAstate >= states;
    }
    // THE AGC SET POINT'S RANGE, AS THE SPECIFICATION GIVES IT (SDRplay API Specification 3.15, section 2.5.3): -72, -60 or -48 up to -20 (0 with the extended
    // minimum gain reduction), by the ADC rate (below 8.064 MSPS, 8.064 to 9.216, above 9.216). Off by default; when on, an Update carrying the AGC (and an Init
    // with the AGC enabled) whose set point is outside answers sdrplay_api_OutOfRange and is counted in agcRangeRefusals. The numbers are written out here on
    // purpose, so the test never asks the driver what the driver should be held to.
    bool enforceAgcSetPointRange = false;
    std::atomic<int> agcRangeRefusals{0};
    bool agcSetPointOutOfRange(const abi::RxChannelParamsT& ch) const {
        const double fs = devParams.fsFreq.fsHz;
        const int lo = fs > 9216000.0 ? -48 : (fs >= 8064000.0 ? -60 : -72);
        const int hi = ch.tunerParams.gain.minGr == abi::EXTENDED_MIN_GR ? 0 : -20;
        return ch.ctrlParams.agc.setPoint_dBfs < lo || ch.ctrlParams.agc.setPoint_dBfs > hi;
    }
    abi::DeviceParamsT params{};

    abi::Api table;

    // --- building a device list ------------------------------------------

    // `tuners` is what GetDevices lists in DeviceT::tuner. The default is
    // Tuner_A: that is what a single-tuner RSP is listed with as far as the
    // vendor's own clients are concerned - SDRplay's RSPdxR2 ExtIO picks the
    // channel block by `chosenDev->tuner == sdrplay_api_Tuner_A` on a device it
    // never assigns `tuner` to, and the API specification's example program
    // (3.15, section 4) selects a non-RSPduo device as listed. Through 0.99.60
    // this defaulted to Tuner_Neither, which no vendor source supports, and
    // every test therefore ran against a service the driver could not have met.
    void addDevice(const char* serial, unsigned char hwVer,
                   abi::RspDuoModeT duoModes = abi::RspDuoMode_Unknown,
                   abi::TunerSelectT tuners = abi::Tuner_A) {
        abi::DeviceT d{};
        std::snprintf(d.SerNo, sizeof(d.SerNo), "%s", serial);
        d.hwVer = hwVer;
        d.valid = 1;
        d.rspDuoMode = duoModes;
        d.tuner = tuners;
        d.rspDuoSampleFreq = 0.0;
        d.dev = nullptr;
        devices.push_back(d);
    }

    // The last device added is listed but NOT ready: `valid` is 0 (specification 3.15, section 2.1.4: "indicates device is ready to use").
    void markLastDeviceNotReady() { devices.back().valid = 0; }

    // A service that lists nothing any more (an RSP that is selected is "no longer available for other applications", specification 3.7).
    void unlistAllDevices() { devices.clear(); }

    void addRspDuo(const char* serial) {
        // A free RSPduo offers every mode and both tuners; the driver is
        // expected to narrow that to single-tuner at SelectDevice.
        addDevice(serial, abi::kRspDuo,
                  static_cast<abi::RspDuoModeT>(abi::RspDuoMode_Single_Tuner |
                                                abi::RspDuoMode_Dual_Tuner |
                                                abi::RspDuoMode_Master),
                  abi::Tuner_Both);
    }

    // --- driving the callbacks -------------------------------------------

    // One block of signal, as the service delivers it: separate I and Q arrays
    // of int16, numbered CONTIGUOUSLY from the block before (0.99.84): the
    // service names every block's first sample in firstSampleNum, and a
    // driver that reads it would see a gap between two blocks both claiming
    // to start at 0. The real service's numbering was not observed on this
    // machine; the contiguity is gr-sdrplay3's understanding of it.
    void pushSamples(const short* xi, const short* xq, unsigned int n) {
        pushBlock(xi, xq, n, nextSampleNum, 0);
    }

    // The same block with the service's words chosen by the test: where it
    // says the block starts, and whether it raises `reset` (a
    // re-initialisation inside the API, after which the numbering is new).
    // The next pushSamples continues from the end of this block.
    void pushBlock(const short* xi, const short* xq, unsigned int n,
                   unsigned int firstSampleNum, unsigned int reset) {
        nextSampleNum = firstSampleNum + n;
        if (streamA == nullptr) { return; }
        abi::StreamCbParamsT p{};
        p.firstSampleNum = firstSampleNum;
        p.numSamples = n;
        streamA(const_cast<short*>(xi), const_cast<short*>(xq), &p, n, reset, cbContext);
    }

    // Where the next pushSamples block starts; a stream the service restarts
    // (Init) numbers from wherever it likes, which a test says with pushBlock.
    unsigned int nextSampleNum = 0;

    // `tuner` is the selector the service passes with the event - the tuner
    // the event is ABOUT. Tuner_A unless a test says otherwise, which is what
    // every single-tuner model reports.
    void fireEvent(abi::EventT id, const abi::EventParamsT& p,
                   abi::TunerSelectT tuner = abi::Tuner_A) {
        if (eventCb == nullptr) { return; }
        abi::EventParamsT copy = p;
        eventCb(id, tuner, &copy, cbContext);
    }

    void fireDeviceRemoved() {
        abi::EventParamsT p{};
        fireEvent(abi::DeviceRemoved, p);
    }

    void fireOverload(bool detected, abi::TunerSelectT tuner = abi::Tuner_A) {
        abi::EventParamsT p{};
        p.powerOverloadParams.powerOverloadChangeType =
            detected ? abi::Overload_Detected : abi::Overload_Corrected;
        fireEvent(abi::PowerOverloadChange, p, tuner);
    }

    void fireGainChange(double currGain) {
        abi::EventParamsT p{};
        p.gainParams.currGain = currGain;
        fireEvent(abi::GainChange, p);
    }

    // --- helpers for the assertions --------------------------------------

    // EVERY READER OF `calls` TAKES callsMutex_, the lock note() writes under: a
    // worker the driver has left inside the fake can still be logging while a test
    // counts, and an unlocked size() beside a push_back is the data race
    // ThreadSanitizer reported in the first Linux run (37355910809, in
    // testALateAnswerGivesTheRadioBack). Tests count with callCount(), never with
    // calls.size().
    std::size_t callCount() const {
        std::lock_guard<std::mutex> lk(callsMutex_);
        return calls.size();
    }

    bool called(const std::string& what) const {
        std::lock_guard<std::mutex> lk(callsMutex_);
        for (const std::string& c : calls) {
            if (c == what) { return true; }
        }
        return false;
    }

    // The index of the first call equal to `what`, or -1.
    int indexOf(const std::string& what) const {
        std::lock_guard<std::mutex> lk(callsMutex_);
        for (std::size_t i = 0; i < calls.size(); ++i) {
            if (calls[i] == what) { return static_cast<int>(i); }
        }
        return -1;
    }

    // The index of the first call that starts with `prefix`, or -1. The
    // parameterised calls are logged as "SelectDevice(tuner=1,mode=1)" and
    // "Update(0x00020000,0x00000000)", so a test can ask either exactly or by
    // shape.
    int indexStarting(const std::string& prefix) const {
        std::lock_guard<std::mutex> lk(callsMutex_);
        for (std::size_t i = 0; i < calls.size(); ++i) {
            if (calls[i].size() >= prefix.size() &&
                calls[i].compare(0, prefix.size(), prefix) == 0) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    int countStarting(const std::string& prefix) const {
        std::lock_guard<std::mutex> lk(callsMutex_);
        int n = 0;
        for (const std::string& c : calls) {
            if (c.size() >= prefix.size() && c.compare(0, prefix.size(), prefix) == 0) { ++n; }
        }
        return n;
    }

    std::string joined() const {
        std::lock_guard<std::mutex> lk(callsMutex_);
        std::string s;
        for (const std::string& c : calls) {
            if (!s.empty()) { s += " "; }
            s += c;
        }
        return s;
    }

    static std::string updateCall(unsigned int reason, unsigned int ext1) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Update(0x%08x,0x%08x)", reason, ext1);
        return std::string(buf);
    }

private:
    static FakeSdrPlayApi*& instance() {
        static FakeSdrPlayApi* p = nullptr;
        return p;
    }

    // MUTEX-GUARDED, not because the driver is expected to call this
    // concurrently (it must not - that is exactly what the 2026-09-28
    // overlap test checks) but because the HARNESS must never turn a real
    // regression into a crash instead of a clean, named assertion failure:
    // an unsynchronised std::vector::push_back from two threads is
    // undefined behaviour, and a test's own UB is not evidence of anything.
    void note(std::string s) {
        std::lock_guard<std::mutex> lk(callsMutex_);
        if (uninitDepth.load() > 0 && s != "Uninit") { callsDuringUninit.push_back(s); }
        calls.push_back(std::move(s));
    }
    mutable std::mutex callsMutex_;

    // A call that has to queue behind a worker parked inside Update, because
    // the vendor DLL lets one call at a time near a device. `entered` records
    // that this call went in while the device was wedged, which is the fact a
    // test wants: elapsed time alone cannot tell "we did not call it" from "we
    // called it and it happened to be quick".
    static void queueBehindWedgedDevice(FakeSdrPlayApi* f, std::atomic<bool>& entered) {
        if (!f->wedgedDeviceBlocksTeardown.load() || f->updateHangDepth.load() <= 0) { return; }
        entered.store(true);
        while (f->updateHangDepth.load() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    std::vector<abi::DeviceT> devices;
    abi::StreamCallbackT streamA = nullptr;
    abi::StreamCallbackT streamB = nullptr;
    abi::EventCallbackT eventCb = nullptr;
    void* cbContext = nullptr;
    // Any non-null value; the driver only ever passes it back to us.
    void* handle = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xD1A1));

    // See startService().
    bool apiLocked_ = false;
    std::vector<std::string> selectedSerials_;
    std::mutex serviceMutex_;
    std::thread serviceThread_;
    std::atomic<bool> serviceStop_{true};

    // --- the thunks -------------------------------------------------------

    static abi::ErrT thunkOpen() {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr) { return abi::Fail; }
        f->note("Open");
        ++f->openCount;
        if (f->hangInOpen.load()) {
            f->insideOpen.store(true);
            while (!f->releaseOpenHang.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            f->leftOpen.store(true);
        }
        return f->openResult;
    }

    static abi::ErrT thunkClose() {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr) { return abi::Fail; }
        f->note("Close");
        ++f->closeCount;
        if (f->hangInClose.load()) {
            f->insideClose.store(true);
            while (!f->releaseCloseHang.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
            f->leftClose.store(true);
        }
        return abi::Success;
    }

    static abi::ErrT thunkApiVersion(float* v) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr || v == nullptr) { return abi::Fail; }
        f->note("ApiVersion");
        *v = f->version;
        return abi::Success;
    }

    static abi::ErrT thunkLock() {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr) { return abi::Fail; }
        f->note("LockDeviceApi");
        f->apiLocked_ = true;
        return abi::Success;
    }

    static abi::ErrT thunkUnlock() {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr) { return abi::Fail; }
        f->note("UnlockDeviceApi");
        f->apiLocked_ = false;
        return abi::Success;
    }

    static abi::ErrT thunkGetDevices(abi::DeviceT* out, unsigned int* n, unsigned int maxDevs) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr || out == nullptr || n == nullptr) { return abi::Fail; }
        f->note("GetDevices");
        // A SERVICE THAT NEVER ANSWERS - the one behaviour this fake could not
        // express before, and the one that produced a hang report from the
        // field (0.96.1). The real API takes no timeout and cannot be
        // cancelled, so the only faithful imitation is to not return. Polled
        // rather than parked on a condition variable so the ABANDONED worker
        // can still leave when the test releases it, instead of holding a
        // vendor call open past the end of the process.
        if (f->hangInGetDevices.load()) {
            f->insideGetDevices.store(true);
            while (!f->releaseHang.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            f->leftGetDevices.store(true);
        }
        unsigned int count = 0;
        for (const abi::DeviceT& d : f->devices) {
            if (count >= maxDevs) { break; }
            out[count++] = d;
        }
        *n = count;
        return abi::Success;
    }

    static abi::ErrT thunkSelectDevice(abi::DeviceT* d) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr || d == nullptr) { return abi::Fail; }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "SelectDevice(tuner=%d,mode=%d)",
                      static_cast<int>(d->tuner), static_cast<int>(d->rspDuoMode));
        f->note(buf);
        ++f->selectCount;
        if (f->enforceOrdering) {
            const std::string serial(d->SerNo, strnlen(d->SerNo, sizeof(d->SerNo)));
            if (std::find(f->selectedSerials_.begin(), f->selectedSerials_.end(), serial) !=
                f->selectedSerials_.end()) {
                f->orderingViolations.push_back("SelectDevice of an RSP already selected");
                return abi::Fail;
            }
            if (f->selectResult == abi::Success) { f->selectedSerials_.push_back(serial); }
        }
        if (f->selectResult != abi::Success) { return f->selectResult; }
        d->dev = f->handle;
        return abi::Success;
    }

    static abi::ErrT thunkReleaseDevice(abi::DeviceT* d) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr || d == nullptr) { return abi::Fail; }
        f->note("ReleaseDevice");
        queueBehindWedgedDevice(f, f->releaseEnteredWhileWedged);
        // A SERVICE THAT NEVER ANSWERS ReleaseDevice ON ITS OWN - see
        // hangInReleaseDevice. Noted first, so the call is on the record
        // before it disappears, exactly like hangInGetDevices.
        if (f->hangInReleaseDevice.load()) {
            f->insideReleaseDevice.store(true);
            while (!f->releaseReleaseDeviceHang.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            f->leftReleaseDevice.store(true);
        }
        if (f->enforceOrdering) {
            f->releasedWhileLocked.push_back(f->apiLocked_);
            const std::string serial(d->SerNo, strnlen(d->SerNo, sizeof(d->SerNo)));
            const auto it = std::find(f->selectedSerials_.begin(), f->selectedSerials_.end(), serial);
            if (it != f->selectedSerials_.end()) { f->selectedSerials_.erase(it); }
        }
        ++f->releaseCount;
        d->dev = nullptr;
        return abi::Success;
    }

    static const char* thunkGetErrorString(abi::ErrT err) {
        switch (err) {
            case abi::Success: return "Success";
            case abi::Fail: return "Fail";
            case abi::HwVerError: return "HwVerError";
            case abi::ServiceNotResponding: return "ServiceNotResponding";
            case abi::AlreadyInitialised: return "AlreadyInitialised";
            case abi::NotInitialised: return "NotInitialised";
            default: break;
        }
        return "Error";
    }

    static abi::ErrT thunkDebugEnable(void*, abi::DbgLvlT) {
        FakeSdrPlayApi* f = instance();
        if (f != nullptr) { f->note("DebugEnable"); }
        return abi::Success;
    }

    static abi::ErrT thunkGetDeviceParams(void* dev, abi::DeviceParamsT** out) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr || out == nullptr) { return abi::Fail; }
        f->note("GetDeviceParams");
        if (f->getParamsResult != abi::Success) { return f->getParamsResult; }
        if (dev != f->handle) { return abi::InvalidParam; }
        *out = &f->params;
        return abi::Success;
    }

    static abi::ErrT thunkInit(void* dev, abi::CallbackFnsT* cbs, void* ctx) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr || cbs == nullptr) { return abi::Fail; }
        f->note("Init");
        if (f->enforceOrdering && f->selectedSerials_.empty()) {
            f->orderingViolations.push_back("Init of an RSP that is not selected");
            return abi::NotInitialised;
        }
        if (f->initDelayMs.load() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(f->initDelayMs.load()));
        }
        // A WEDGED SERVICE still holds the stream it stopped delivering, so a
        // second Init is refused exactly as both field logs show it.
        if (f->serviceWedged.load()) { return abi::AlreadyInitialised; }
        if (f->initResult != abi::Success) { return f->initResult; }
        if (dev != f->handle) { return abi::InvalidParam; }
        if (f->lnaOutOfRange(f->chA)) { return abi::OutOfRange; }
        if (f->enforceAgcSetPointRange && f->chA.ctrlParams.agc.enable != abi::AGC_DISABLE && f->agcSetPointOutOfRange(f->chA)) {
            f->agcRangeRefusals.fetch_add(1);
            return abi::OutOfRange;
        }
        {
            std::lock_guard<std::mutex> lk(f->serviceMutex_);
            f->streamA = cbs->StreamACbFn;
            f->streamB = cbs->StreamBCbFn;
            f->eventCb = cbs->EventCbFn;
            f->cbContext = ctx;
        }
        f->initialised = true;
        f->noteBiasTee();

        InitSnapshot s;
        s.taken = true;
        s.fsHz = f->devParams.fsFreq.fsHz;
        s.rfHz = f->chA.tunerParams.rfFreq.rfHz;
        s.gRdB = f->chA.tunerParams.gain.gRdB;
        s.LNAstate = f->chA.tunerParams.gain.LNAstate;
        s.bwType = static_cast<int>(f->chA.tunerParams.bwType);
        s.ifType = static_cast<int>(f->chA.tunerParams.ifType);
        s.agcEnable = static_cast<int>(f->chA.ctrlParams.agc.enable);
        s.agcSetPoint = f->chA.ctrlParams.agc.setPoint_dBfs;
        s.decEnable = f->chA.ctrlParams.decimation.enable;
        s.decFactor = f->chA.ctrlParams.decimation.decimationFactor;
        s.dcEnable = f->chA.ctrlParams.dcOffset.DCenable;
        s.iqEnable = f->chA.ctrlParams.dcOffset.IQenable;
        f->atInit = s;
        return abi::Success;
    }

    static abi::ErrT thunkUninit(void*) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr) { return abi::Fail; }
        f->note("Uninit");
        struct Inside {
            FakeSdrPlayApi* f;
            explicit Inside(FakeSdrPlayApi* fake) : f(fake) { f->uninitDepth.fetch_add(1); }
            ~Inside() { f->uninitDepth.fetch_sub(1); }
        } inside(f);
        if (f->uninitDelayMs.load() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(f->uninitDelayMs.load()));
        }
        // A SERVICE THAT NEVER ANSWERS UNINIT AT ALL, with no earlier
        // abandoned control - see hangInUninit's own comment. Checked before
        // queueBehindWedgedDevice, which models a different precondition
        // (an EARLIER call already wedged inside this device).
        if (f->hangInUninit.load()) {
            f->insideUninit.store(true);
            while (!f->releaseUninitHang.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            f->leftUninit.store(true);
            return abi::ServiceNotResponding;
        }
        // Noted first, then queued behind a wedged device - so the call is on
        // the record even when it never comes back out. See updateHangDepth.
        queueBehindWedgedDevice(f, f->uninitEnteredWhileWedged);
        if (f->serviceWedged.load()) { return abi::ServiceNotResponding; }
        if (f->uninitResult != abi::Success) {
            // A REFUSAL, NOT A HANG: the service answered - the same shape
            // sdrplay_api_Update refuses with (updateResult) - so the
            // callbacks are not promised stopped and initialised_ is left for
            // the caller to decide about. This is what stop()'s OWN Uninit
            // does in the 0.97.1 report: comes back fast with
            // sdrplay_api_ServiceNotResponding, not a hang.
            return f->uninitResult;
        }
        // The API's contract: Uninit returns with the callbacks stopped - so
        // it waits for a service-thread callback that is in progress.
        {
            std::lock_guard<std::mutex> lk(f->serviceMutex_);
            f->streamA = nullptr;
            f->streamB = nullptr;
            f->eventCb = nullptr;
            f->cbContext = nullptr;
        }
        f->initialised = false;
        return abi::Success;
    }

    static abi::ErrT thunkUpdate(void* dev, abi::TunerSelectT tuner, abi::ReasonForUpdateT reason,
                                 abi::ReasonForUpdateExt1T ext1) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr) { return abi::Fail; }
        (void) dev;
        f->lastUpdateTuner = tuner;
        {
            std::lock_guard<std::mutex> lk(f->callsMutex_);
            f->updates.push_back(UpdateRecord{tuner, static_cast<unsigned int>(reason),
                                              static_cast<unsigned int>(ext1)});
        }
        f->note(updateCall(static_cast<unsigned int>(reason), static_cast<unsigned int>(ext1)));

        // THE OVERLAP DETECTOR (2026-09-28) - see concurrentInUpdate's own
        // comment. Counts this call in for its whole duration, including the
        // optional delay below, so a second call arriving while this one is
        // still "inside" is caught regardless of which branch below it takes.
        struct InUpdateGuard {
            FakeSdrPlayApi* f;
            explicit InUpdateGuard(FakeSdrPlayApi* fake) : f(fake) {
                const int now = f->concurrentInUpdate.fetch_add(1, std::memory_order_acq_rel) + 1;
                int prevMax = f->maxConcurrentInUpdate.load(std::memory_order_relaxed);
                while (now > prevMax &&
                      !f->maxConcurrentInUpdate.compare_exchange_weak(
                          prevMax, now, std::memory_order_acq_rel)) {
                }
            }
            ~InUpdateGuard() { f->concurrentInUpdate.fetch_sub(1, std::memory_order_acq_rel); }
        } inUpdateGuard(f);
        f->noteBiasTee();
        const int delayMs = f->updateDelayMs.load(std::memory_order_relaxed);
        if (delayMs > 0) {
            f->delayedUpdates.fetch_add(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        }
        if (f->updateNumber.fetch_add(1) == f->slowUpdateNumber.load() &&
            f->slowUpdateMs.load() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(f->slowUpdateMs.load()));
        }

        // A SERVICE THAT NEVER ANSWERS A CONTROL. See hangInUpdate: noted
        // first, so the call is on the record before it disappears, and
        // returned without an acknowledgement once released.
        if (f->hangInUpdate.load()) {
            f->insideUpdate.store(true);
            f->updateHangDepth.fetch_add(1);
            while (!f->releaseUpdateHang.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            f->updateHangDepth.fetch_sub(1);
            f->leftUpdate.store(true);
            return f->updateResult;
        }
        if (f->serviceWedged.load()) { return abi::ServiceNotResponding; }
        if (f->refuseUpdateAfter == 0) {
            f->refuseUpdateAfter = -1;
            return f->refuseUpdateResult;
        }
        if (f->refuseUpdateAfter > 0) { --f->refuseUpdateAfter; }
        if (f->updateResult != abi::Success) { return f->updateResult; }
        if ((reason & (abi::Update_Tuner_Gr | abi::Update_Tuner_Frf)) != 0 && f->lnaOutOfRange(tuner == abi::Tuner_B ? f->chB : f->chA)) {
            return abi::OutOfRange;
        }
        if (f->enforceAgcSetPointRange && (reason & abi::Update_Ctrl_Agc) != 0 && f->agcSetPointOutOfRange(tuner == abi::Tuner_B ? f->chB : f->chA)) {
            f->agcRangeRefusals.fetch_add(1);
            return abi::OutOfRange;
        }

        if (f->autoAck && f->streamA != nullptr) {
            abi::StreamCbParamsT p{};
            p.numSamples = 0;
            if ((reason & abi::Update_Tuner_Gr) != 0) { p.grChanged = 1; }
            if ((reason & abi::Update_Tuner_Frf) != 0) { p.rfChanged = 1; }
            if ((reason & abi::Update_Dev_Fs) != 0) { p.fsChanged = 1; }
            if (p.grChanged != 0 || p.rfChanged != 0 || p.fsChanged != 0) {
                f->streamA(nullptr, nullptr, &p, 0, 0, f->cbContext);
            }
        }
        return abi::Success;
    }

    static abi::ErrT thunkSwap(void* dev, abi::TunerSelectT* tuner,
                               abi::RspDuoAmPortSelectT amPort) {
        FakeSdrPlayApi* f = instance();
        if (f == nullptr || tuner == nullptr) { return abi::Fail; }
        (void) dev;
        f->lastSwapAmPort = static_cast<int>(amPort);
        f->note("SwapRspDuoActiveTuner");
        if (f->swapResult != abi::Success) { return f->swapResult; }
        *tuner = (*tuner == abi::Tuner_A) ? abi::Tuner_B : abi::Tuner_A;
        return abi::Success;
    }
};

}  // namespace fakesdrplay
