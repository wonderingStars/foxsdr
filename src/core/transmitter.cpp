// The transmit thread and the rules about when it may run. See
// transmitter.hpp for the hard rule this file is built around and for why the
// rate matching is two stages.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/transmitter.hpp"

#include "core/diag_log.hpp"
#include "core/i18n.hpp"  // FOX_TR_NOOP: the input names are drawn through trId()
#include "core/thread_beats.hpp"
#include "core/utf8_text.hpp"  // formatUtf8: lastErrorInto cuts on a character

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace cascade::core {

namespace {

struct InputRow {
    TxInput input;
    const char* name;
};

constexpr InputRow kInputs[kTxInputCount] = {
    {TxInput::Microphone, FOX_TR_NOOP("MIC")},
    {TxInput::Tone, FOX_TR_NOOP("TONE")},
    // Named so a log line or a test can say what the audio is read from; never
    // offered on the page (so, unlike the two above, never drawn through tr() and not a
    // catalogue key) and never accepted from a file (txInputFromName/Index).
    {TxInput::Plugin, "PLUGIN"},
};

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

const char* txInputName(TxInput in) {
    const int i = static_cast<int>(in);
    if (i < 0 || i >= kTxInputCount) { return kInputs[0].name; }
    return kInputs[i].name;
}

TxInput txInputFromIndex(int index) {
    // OUT OF RANGE LANDS ON THE TONE, not on the microphone. A hand-edited
    // config with a number this build does not know must not point a
    // transmitter at a room. THE PLUGIN'S INDEX IS OUT OF RANGE for this: it is
    // not an input a person or a file can choose (core/tx_audio.hpp), and a config
    // that names it lands on the tone like any other number this build will not
    // take.
    if (index < 0 || index >= kTxHandInputCount) { return TxInput::Tone; }
    return static_cast<TxInput>(index);
}

bool txInputFromName(const char* name, TxInput& out) {
    if (name == nullptr) { return false; }
    for (const InputRow& row : kInputs) {
        if (row.input == TxInput::Plugin) { continue; }  // never chosen by name
        if (std::strcmp(row.name, name) == 0) {
            out = row.input;
            return true;
        }
    }
    return false;
}

// --- the rate matcher --------------------------------------------------------

void TxInterpolator::configure(double audioRateHz, double sinkRateHz) {
    if (!(audioRateHz > 0.0) || !(sinkRateHz > 0.0)) { return; }
    audioRateHz_ = audioRateHz;
    sinkRateHz_ = sinkRateHz;
    // A sink slower than the audio is not a transmit path this product has,
    // and pretending otherwise would decimate the modulation without an
    // anti-alias filter. Stage 1 becomes a pass-through and stage 2 does
    // whatever it can; the caller is the one that knows a rate like that is
    // a mistake.
    const double ratio = sinkRateHz_ / audioRateHz_;
    interp_ = static_cast<unsigned>(std::max(1.0, std::floor(ratio + 0.5)));
    upI_.reset(new dsp::RationalResampler(interp_, 1));
    upQ_.reset(new dsp::RationalResampler(interp_, 1));
    // Input samples of stage 1's output per output sample of stage 2. Within
    // about half a percent of 1 by construction, because interp_ is the
    // ROUNDED ratio.
    step_ = (audioRateHz_ * static_cast<double>(interp_)) / sinkRateHz_;
    reset();
}

void TxInterpolator::reset() {
    if (upI_) { upI_->reset(); }
    if (upQ_) { upQ_->reset(); }
    phase_ = 0.0;
    last_ = std::complex<float>(0.0f, 0.0f);
    primed_ = false;
}

std::size_t TxInterpolator::maxOut(std::size_t nIn) const {
    const std::size_t stage1 = nIn * static_cast<std::size_t>(interp_) + 1;
    if (!(step_ > 0.0)) { return stage1; }
    // One spare beyond the arithmetic: the fractional phase can be anywhere
    // inside a sample when a block starts, so one more output than the
    // average can fall inside it.
    return static_cast<std::size_t>(static_cast<double>(stage1) / step_) + 2;
}

std::size_t TxInterpolator::process(const std::complex<float>* in, std::size_t nIn,
                                    std::complex<float>* out, std::size_t outCap) {
    if (in == nullptr || out == nullptr || nIn == 0 || outCap == 0) { return 0; }
    if (!upI_ || !upQ_) { configure(audioRateHz_, sinkRateHz_); }

    inI_.resize(nIn);
    inQ_.resize(nIn);
    for (std::size_t i = 0; i < nIn; ++i) {
        inI_[i] = in[i].real();
        inQ_[i] = in[i].imag();
    }
    const std::size_t cap = upI_->maxOut(nIn);
    midI_.resize(cap);
    midQ_.resize(cap);
    const std::size_t m = upI_->process(inI_.data(), nIn, midI_.data(), cap);
    const std::size_t mq = upQ_->process(inQ_.data(), nIn, midQ_.data(), cap);
    // The two arms are the same filter fed the same number of samples, so
    // they produce the same count. Taking the smaller costs nothing and
    // means a future change to one of them cannot slide I against Q, which
    // is the entire content of a sideband.
    const std::size_t have = std::min(m, mq);

    std::size_t made = 0;
    for (std::size_t k = 0; k < have && made < outCap; ++k) {
        const std::complex<float> s(midI_[k], midQ_[k]);
        if (!primed_) {
            last_ = s;
            primed_ = true;
            continue;
        }
        while (phase_ < 1.0 && made < outCap) {
            const float t = static_cast<float>(phase_);
            out[made++] = std::complex<float>(last_.real() + (s.real() - last_.real()) * t,
                                              last_.imag() + (s.imag() - last_.imag()) * t);
            phase_ += step_;
        }
        phase_ -= 1.0;
        last_ = s;
    }
    return made;
}

// --- the transmitter ---------------------------------------------------------

Transmitter::Transmitter() {
    tone_.setSampleRateHz(48000.0);
    tone_.setFrequencyHz(dsp::kToneDefaultHz);
    tone_.setLevel(dsp::kToneDefaultLevel);
    modulator_.setSampleRateHz(48000.0);
}

Transmitter::~Transmitter() { stop(); }

void Transmitter::setSink(std::unique_ptr<source::IqSink> sink) {
    // UNKEYED FIRST, ALWAYS. Swapping a radio out from under a live
    // transmission would leave the old one keyed with nothing feeding it and
    // the new one inheriting a key it was never given.
    stop();
    std::lock_guard<std::mutex> lk(stateMutex_);
    sink_ = std::move(sink);
    // What was wanted of the last radio says nothing about this one: the engine states it again (followTransmitFrequency) before anything can key it.
    wantedKnown_ = false;
    retuneFailed_ = false;
    offFrequencyStanding_ = false;
    retuneError_.clear();
}

bool Transmitter::haveSink() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sink_ != nullptr;
}

source::IqSink* Transmitter::sink() {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sink_.get();
}

const source::IqSink* Transmitter::sink() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sink_.get();
}

void Transmitter::setMode(dsp::TxMode m) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    pageMode_ = m;
    // The modulator follows the page - unless a plugin's data audio is on the air
    // with DATA (flat) ticked, when it is already on NFM and stays there.
    modulator_.setMode(sourceIsPlugin_ && dataFlat_ ? dsp::TxMode::NFM : m);
}

dsp::TxMode Transmitter::mode() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return pageMode_;
}

dsp::TxMode Transmitter::effectiveMode() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return modulator_.mode();
}

bool Transmitter::preemphasis() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return modulator_.preemphasis();
}

void Transmitter::setDataFlat(bool on) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    dataFlat_ = on;
    // Takes effect at once if a plugin's audio is the thing on the air.
    if (sourceIsPlugin_) { applySourceLocked(true); }
}

bool Transmitter::dataFlat() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return dataFlat_;
}

void Transmitter::applySourceLocked(bool plugin) {
    sourceIsPlugin_ = plugin;
    if (plugin && dataFlat_) {
        modulator_.setMode(dsp::TxMode::NFM);
        modulator_.setPreemphasis(false);
    } else {
        // THE MICROPHONE AND THE TONE ARE ALWAYS PRE-EMPHASISED, and so is a plugin's
        // audio when the operator has unticked DATA (flat): the page's mode, the
        // product's default.
        modulator_.setMode(pageMode_);
        modulator_.setPreemphasis(true);
    }
}

void Transmitter::setInput(TxInput in) {
    // A PLUGIN IS NOT AN INPUT A HAND CAN CHOOSE. It lands on the tone, which is
    // where every other number this build does not take lands.
    if (in == TxInput::Plugin || static_cast<int>(in) < 0 ||
        static_cast<int>(in) >= kTxInputCount) {
        in = TxInput::Tone;
    }
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (in == input_) { return; }
    input_ = in;
    // Whatever the microphone had queued belongs to the moment before the
    // operator chose it. drain() again at key-down catches the rest.
    audioIn_->drain();
}

TxInput Transmitter::input() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return input_;
}

TxInput Transmitter::activeInput() const {
    if (pluginOnlyKey()) { return TxInput::Plugin; }
    std::lock_guard<std::mutex> lk(stateMutex_);
    return input_;
}

void Transmitter::setPowerDb(double db) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (sink_ == nullptr || sink_->setGainDb(db)) { return; }
    // REFUSED WHILE KEYED, THE KEY OPENS (lane E14, 2026-11-30; shipped 0.99.117 dropped the answer). The operator asked for another power and the carrier
    // is not on it - what it is on is not known from here - so the transmission ends and says why. Not keyed, there is no carrier to end: the sink keeps its
    // power, which is what the page reads back, and start() has its own say at the next key-down.
    if (transmitting_.load(std::memory_order_relaxed)) {
        diagWarnf("tx: power refused while keyed - releasing the key");
        cutCarrierLocked(powerRefusedReason());
    }
}

void Transmitter::cutCarrierLocked(const char* why) {
    {
        std::lock_guard<std::mutex> lk(errorMutex_);
        autoUnkeyReason_ = why;
    }
    // QUIET FIRST, from this thread: stop() silences at once and drops what is queued. Then the TX thread is told to leave without playing a ramp; tick()
    // finds a thread that broke off, which is what takes every key with it (the latch, the PTT, the remote's hold and the plugin's) and counts a fault.
    if (sink_ != nullptr) { sink_->stop(); }
    run_.store(false, std::memory_order_relaxed);
    waitCv_.notify_all();
}

double Transmitter::powerDb() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sink_ != nullptr ? sink_->gainDb() : 0.0;
}

void Transmitter::setRetuneRetryMsForTest(int ms) { retuneRetryMs_.store(ms); }

Transmitter::Retune Transmitter::retuneHz(double hz) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (sink_ == nullptr) { return Retune::Failed; }
    // WHAT IS WANTED IS RECORDED FIRST, held or not: key-down is judged against it (keyDownLocked, onFrequencyLocked).
    wantedHz_ = hz;
    wantedKnown_ = true;
    // FROZEN WHILE KEYED (the owner's decision of 2026-11-02; see the header). `transmitting_` is set at key-down and cleared only when the key-up has been
    // acknowledged by tick() (keyUpLocked) - after the thread has played its tail and silenced the radio - so the tail counts as keyed without a second flag.
    // Read under the lock that key-down and key-up take, so a retune cannot slip between the thread's start and the flag. Nothing is written to the sink,
    // nothing is recorded as an error: a hold is not a failure.
    if (transmitting_.load(std::memory_order_relaxed)) { return Retune::Held; }
    // ALREADY THERE: nothing is written. This is the once-a-pass caller's guard against writing one number to a Pluto's socket a thousand times a second.
    // NOT AFTER A FAILED RETUNE: what a board is on after a write that failed is not known from what the driver remembers (a reply can be lost after the write
    // was taken), so the frequency is written again and only a success clears the failure.
    // NOT THE SAME FREQUENCY AGAIN, STRAIGHT AFTER IT FAILED (lane E44, review core-2 finding 2). The engine says what is wanted once a pass; a radio that has stopped
    // answering (a Pluto whose socket does not fail fast: every write can wait the driver's whole reply time on the control thread) would be written to on every pass until the
    // person closed it, and closing is itself a command that waits for a pass. A different frequency is written at once; the same one again after kRetuneRetryMs. The failure
    // stands meanwhile (retuneFailed_ is untouched, so no key is allowed, and the error is kept): only the write is skipped.
    const auto now = std::chrono::steady_clock::now();
    if (retuneFailed_ && std::fabs(hz - retuneFailedHz_) < kOnFrequencyHz && now - retuneFailedAt_ < std::max(std::chrono::milliseconds(retuneRetryMs_.load()), retuneFailedTook_ * 5)) {
        setError(retuneError_.c_str());   // (the driver's own reason, as every failed write said it: a key refused meanwhile has put its own sentence over it)
        return Retune::Failed;
    }
    if (retuneFailed_ || !onFrequencyLocked(hz)) {
        if (!sink_->setCenterFrequencyHz(hz)) {
            retuneFailedHz_ = hz;
            retuneFailedAt_ = std::chrono::steady_clock::now();
            retuneFailedTook_ = std::chrono::duration_cast<std::chrono::milliseconds>(retuneFailedAt_ - now);
            retuneFailed_ = true;
            offFrequencyStanding_ = true;
            retuneError_.assign(sink_->lastError());
            setError(sink_->lastError());
            return Retune::Failed;
        }
        retuneFailed_ = false;
    }
    // BACK ON FREQUENCY: what this class said about being off it is taken back (and nothing else that may have been said since).
    if (offFrequencyStanding_ && onFrequencyLocked(hz)) {
        offFrequencyStanding_ = false;
        std::lock_guard<std::mutex> elk(errorMutex_);
        if (lastError_ == retuneError_ || lastError_ == offFrequencyReason()) { lastError_.clear(); }
        retuneError_.clear();
    }
    return Retune::Done;
}

bool Transmitter::onFrequencyLocked(double hz) const {
    // Written as "less than" so a frequency that is not a number is never "on".
    return std::fabs(sink_->centerFrequencyHz() - hz) < kOnFrequencyHz;
}

const char* Transmitter::offFrequencyReason() { return cascade::i18n::tr("the radio is not on the wanted transmit frequency, so it was not keyed"); }

bool Transmitter::setFrequencyHz(double hz) { return retuneHz(hz) == Retune::Done; }

bool Transmitter::frequencyHeld() const { return transmitting_.load(std::memory_order_relaxed); }

double Transmitter::frequencyHz() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return sink_ != nullptr ? sink_->centerFrequencyHz() : 0.0;
}

void Transmitter::setToneHz(double hz) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    tone_.setFrequencyHz(hz);
}

double Transmitter::toneHz() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return tone_.frequencyHz();
}

// --- the key -----------------------------------------------------------------

void Transmitter::setPttHeld(bool held) { pttHeld_.store(held, std::memory_order_relaxed); }

bool Transmitter::pttHeld() const { return pttHeld_.load(std::memory_order_relaxed); }

void Transmitter::setLatched(bool on) {
    if (on == latched_.load(std::memory_order_relaxed)) { return; }
    latched_.store(on, std::memory_order_relaxed);
    if (on) {
        std::lock_guard<std::mutex> lk(stateMutex_);
        latchedAt_ = std::chrono::steady_clock::now();
    }
}

bool Transmitter::latched() const { return latched_.load(std::memory_order_relaxed); }

void Transmitter::keyRemote() {
    // THE STAMP IS WRITTEN FIRST, and unconditionally. Everything below is
    // logging; the only thing that keeps the key closed is this timestamp
    // being recent, so a re-assertion must extend the hold even if every
    // other line here were removed.
    remoteKeyedAtMs_.store(nowMs(), std::memory_order_relaxed);
    if (!remoteKeyed_.exchange(true, std::memory_order_relaxed)) {
        diagLogf("tx: keyed by the web remote");
    }
}

void Transmitter::releaseRemote(const char* why) {
    if (!remoteKeyed_.exchange(false, std::memory_order_relaxed)) { return; }
    diagLogf("tx: remote key released (%s)", why != nullptr ? why : "no reason given");
}

bool Transmitter::remoteKeyed() const { return remoteKeyed_.load(std::memory_order_relaxed); }

std::int64_t Transmitter::remoteHoldRemainingMs() const {
    if (!remoteKeyed_.load(std::memory_order_relaxed)) { return 0; }
    const std::int64_t left = kRemotePttHoldMs.count() -
                              (nowMs() - remoteKeyedAtMs_.load(std::memory_order_relaxed));
    return left > 0 ? left : 0;
}

// --- the plugin's key (0.99.74) ------------------------------------------------

void Transmitter::setPluginLink(std::shared_ptr<TxAudioLink> link) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    link_ = std::move(link);
}

bool Transmitter::pluginOnlyKey() const {
    return pluginKey_.load(std::memory_order_relaxed) &&
           !pttHeld_.load(std::memory_order_relaxed) &&
           !latched_.load(std::memory_order_relaxed) &&
           !remoteKeyed_.load(std::memory_order_relaxed);
}

void Transmitter::setPluginKey(bool on) {
    if (!on) {
        pluginKey_.store(false, std::memory_order_relaxed);
        return;
    }
    // THE FAULT LATCH. A plugin whose key was cut - by the cap, by a fault, by the
    // frozen-window handle - is not let back in by asking again: the operator arms a
    // new window, and the caller clears the latch then. Without this the cap would
    // be a one-frame interruption for a plugin that holds active() high for ever.
    if (pluginFault_.load(std::memory_order_relaxed)) { return; }
    if (!pluginKey_.load(std::memory_order_relaxed)) {
        // THE CAP MEASURES THE CARRIER, NOT THE REQUEST (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). The stamp used to be taken at every
        // rising edge of the request, so a plugin that dropped active() for one drive and raised it again - while the radio stayed keyed - restarted the cap, and
        // one that did it every 59 seconds was never cut: "never held longer than kLatchTimeout" was not true of the carrier. A rising edge starts a new episode
        // only when the carrier is not the plugin's own continuing one: the radio is not keyed, or the plugin's key has not been part of this carrier (it joins
        // one a hand is holding), or a hand is holding it now. (A carrier that really ended - the TX thread saw the key gone and played its ramp - is a new key
        // with a new cap: keyUpLocked clears pluginInCarrier_.) No lock is taken here: this runs between the request's two stores, and a wait for the TX thread's
        // block would turn the instant into a gap the TX thread can see.
        const bool handsOn = pttHeld_.load(std::memory_order_relaxed) || latched_.load(std::memory_order_relaxed) ||
                             remoteKeyed_.load(std::memory_order_relaxed);
        const bool sameCarrier = transmitting_.load(std::memory_order_relaxed) && pluginInCarrier_.load(std::memory_order_relaxed) && !handsOn;
        // The stamp BEFORE the flag, so the cap never reads a stale one.
        if (!sameCarrier) { pluginKeyedAtMs_.store(nowMs(), std::memory_order_relaxed); }
        pluginInCarrier_.store(true, std::memory_order_relaxed);
        pluginKey_.store(true, std::memory_order_relaxed);
    }
}

bool Transmitter::pluginKeyRequested() const {
    return pluginKey_.load(std::memory_order_relaxed);
}

bool Transmitter::pluginKeyed() const {
    return transmitting_.load(std::memory_order_relaxed) && pluginOnlyKey();
}

bool Transmitter::pluginFault() const { return pluginFault_.load(std::memory_order_relaxed); }

std::string Transmitter::pluginFaultReason() const {
    std::lock_guard<std::mutex> lk(errorMutex_);
    return pluginFaultReason_;
}

void Transmitter::clearPluginFault() {
    pluginFault_.store(false, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(errorMutex_);
    pluginFaultReason_.clear();
}

void Transmitter::cutPluginKey(const char* why) {
    pluginKey_.store(false, std::memory_order_relaxed);
    pluginInCarrier_.store(false, std::memory_order_relaxed);   // (a plugin let back in by a new arming window begins a new episode)
    pluginFault_.store(true, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(errorMutex_);
    pluginFaultReason_ = why != nullptr ? why : "the plugin's key was cut";
    // The panel letters this beside the key, in the same amber as the latch's own.
    if (autoUnkeyReason_.empty()) { autoUnkeyReason_ = pluginFaultReason_; }
}

std::uint64_t Transmitter::pluginFramesSent() const {
    return pluginFrames_.load(std::memory_order_relaxed);
}
std::uint64_t Transmitter::pluginUnderruns() const {
    return pluginUnderruns_.load(std::memory_order_relaxed);
}

std::int64_t Transmitter::msSinceTick() const {
    return nowMs() - controlAliveMs_.load(std::memory_order_relaxed);
}

std::uint64_t Transmitter::faultCount() const { return faults_.load(std::memory_order_relaxed); }

void Transmitter::setLatchTimeoutForTest(std::chrono::milliseconds t) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    latchTimeout_ = t;
}

bool Transmitter::transmitting() const {
    return transmitting_.load(std::memory_order_relaxed);
}

const char* Transmitter::sleepReason() { return cascade::i18n::tr("the PC went to sleep, so transmitting stopped"); }

const char* Transmitter::micStoppedReason() { return cascade::i18n::tr("the microphone stopped, so the key was released"); }

const char* Transmitter::powerRefusedReason() { return cascade::i18n::tr("the radio refused the power setting, so the key was released"); }

void Transmitter::cutForSleep() {
    // THE FLAGS FIRST, then the lock: a key-down that is under way holds stateMutex_, so either it sees these and refuses, or it finishes and the cut below
    // takes it down. Both are seq_cst (the default) for that reason.
    asleep_.store(true);
    sleepCutPending_.store(true);
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (transmitting_.load(std::memory_order_relaxed)) {
        diagLogf("tx: the PC is going to sleep - the key is released");
        cutCarrierLocked(sleepReason());
    }
}

void Transmitter::sleepOver() { asleep_.store(false); }

bool Transmitter::takeSleepCut() { return sleepCutPending_.exchange(false); }

bool Transmitter::sleeping() const { return asleep_.load() || sleepCutPending_.load(); }

std::uint64_t Transmitter::blocksSent() const { return blocks_.load(std::memory_order_relaxed); }
std::uint64_t Transmitter::blocksShort() const {
    return shortBlocks_.load(std::memory_order_relaxed);
}

float Transmitter::takeInputPeak() { return audioIn_->takePeak(); }

std::function<bool(int)> Transmitter::microphoneOpener() {
    // BY VALUE, and that is the whole point: the worker this is handed to may
    // still be inside waveInOpen when the Transmitter is destroyed, so it holds
    // the microphone alive rather than a pointer back into an object that is
    // gone. The same shape as Pipeline::audioOpener.
    return [in = audioIn_](int deviceIndex) { return in->open(deviceIndex, 48000.0); };
}

void Transmitter::setError(std::string msg) {
    std::lock_guard<std::mutex> lk(errorMutex_);
    lastError_ = std::move(msg);
}

std::string Transmitter::lastError() const {
    std::lock_guard<std::mutex> lk(errorMutex_);
    return lastError_;
}

void Transmitter::lastErrorInto(char* out, std::size_t cap) const {
    if (out == nullptr || cap == 0) { return; }
    std::lock_guard<std::mutex> lk(errorMutex_);
    formatUtf8(out, cap, "%s", lastError_.c_str());
}

std::string Transmitter::lastAutoUnkeyReason() const {
    std::lock_guard<std::mutex> lk(errorMutex_);
    return autoUnkeyReason_;
}

void Transmitter::frontEndAlive() { frontEndAliveMs_.store(nowMs(), std::memory_order_relaxed); }

void Transmitter::frontEndAliveAt(std::int64_t steadyMs) {
    frontEndAliveMs_.store(steadyMs, std::memory_order_relaxed);
}

void Transmitter::tick() {
    // THE LIVENESS STAMP, and it is the first thing this function does. Every
    // other decision below can be skipped without a radio being left keyed;
    // this one cannot, because it is what the TX thread watches.
    controlAliveMs_.store(nowMs(), std::memory_order_relaxed);

    // THE LATCH'S OWN DEADLINE.
    if (latched_.load(std::memory_order_relaxed)) {
        bool expired = false;
        long long limitMs = 0;
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            expired = (std::chrono::steady_clock::now() - latchedAt_) >= latchTimeout_;
            limitMs = static_cast<long long>(latchTimeout_.count());
        }
        if (expired) {
            latched_.store(false, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(errorMutex_);
                char note[96];
                // In seconds where the product's own minute lives, in
                // milliseconds where a test has shortened it - "after 0
                // seconds" is a sentence nobody can act on.
                if (limitMs >= 1000) {
                    std::snprintf(note, sizeof(note),
                                  "the latch released itself after %lld seconds",
                                  limitMs / 1000);
                } else {
                    std::snprintf(note, sizeof(note),
                                  "the latch released itself after %lld ms", limitMs);
                }
                autoUnkeyReason_ = note;
            }
            diagWarnf("tx: the transmit latch released itself after %lld ms", limitMs);
        }
    }

    // THE REMOTE KEY'S OWN DEADLINE is enforced by the TX thread (engine/
    // stage3b-pre, docs/engine-stage3.md OPEN 7: threadBody), so it holds
    // whether or not anything is ticking. But the TX thread only runs while
    // the radio is keyed: an assertion that went stale with NOTHING
    // transmitting (asserted, and no tick for the whole hold) has no thread
    // to drop it, and must not key the radio now for a browser that stopped
    // asking - so it is dropped here, before `want` is read. (With the radio
    // keyed this can also win the race with the TX thread's own check; either
    // way the release is the same one, said the same way.)
    if (remoteKeyed_.load(std::memory_order_relaxed)) {
        const std::int64_t held = nowMs() - remoteKeyedAtMs_.load(std::memory_order_relaxed);
        if (held >= kRemotePttHoldMs.count() && remoteKeyed_.exchange(false, std::memory_order_relaxed)) {
            {
                std::lock_guard<std::mutex> lk(errorMutex_);
                autoUnkeyReason_ = "the web remote stopped asking, so the key was released";
            }
            diagLogf("tx: remote key released (the hold expired after %lld ms)", static_cast<long long>(held));
        }
    }

    // THE PLUGIN KEY'S OWN DEADLINE, and the same number as the latch's: one
    // continuous key is never longer than kLatchTimeout, whoever is holding it. When
    // it fires the key is cut AND latched out (cutPluginKey), so a plugin that holds
    // active() high for ever is not simply let back in on the next frame.
    if (pluginKey_.load(std::memory_order_relaxed)) {
        bool expired = false;
        long long limitMs = 0;
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            limitMs = static_cast<long long>(latchTimeout_.count());
        }
        expired = (nowMs() - pluginKeyedAtMs_.load(std::memory_order_relaxed)) >= limitMs;
        if (expired) {
            char note[112];
            if (limitMs >= 1000) {
                std::snprintf(note, sizeof(note),
                              "a plugin held the key for %lld seconds, so it was released",
                              limitMs / 1000);
            } else {
                std::snprintf(note, sizeof(note),
                              "a plugin held the key for %lld ms, so it was released", limitMs);
            }
            cutPluginKey(note);
            diagWarnf("tx: the plugin's key was cut by the %lld ms cap", limitMs);
        }
    }

    const bool want = pttHeld_.load(std::memory_order_relaxed) ||
                      latched_.load(std::memory_order_relaxed) ||
                      remoteKeyed_.load(std::memory_order_relaxed) ||
                      pluginKey_.load(std::memory_order_relaxed);
    const bool have = transmitting_.load(std::memory_order_relaxed);

    if (want && !have) {
        std::lock_guard<std::mutex> lk(stateMutex_);
        if (!keyDownLocked()) {
            // A key that could not be honoured must not leave a latch closed
            // and a panel lamp lit, so the request is dropped as well - and
            // the remote's with it, or a browser that asked once would have
            // the refusal retried on every frame for two seconds.
            latched_.store(false, std::memory_order_relaxed);
            pttHeld_.store(false, std::memory_order_relaxed);
            releaseRemote("the radio would not key");
            faults_.fetch_add(1, std::memory_order_relaxed);
            // ...and the plugin's, latched out: a refusal is a fault, and a plugin
            // asking again on every frame must not become a retry loop on the radio.
            if (pluginKey_.load(std::memory_order_relaxed)) {
                cutPluginKey("the radio would not key");
            }
        }
        return;
    }
    if (!want && have) {
        // THE TAIL IS PLAYED BEFORE THE THREAD IS STOPPED. Stopping it first
        // (as this did until 0.99.35) meant the thread never processed a
        // single block with the key up, so every transmission ended with the
        // radio silenced at full envelope - the step the ramp exists to
        // remove, on every PTT release, latch expiry and remote expiry.
        stopThread(true);
        std::lock_guard<std::mutex> lk(stateMutex_);
        keyUpLocked(nullptr);
        return;
    }
    // ONE LOOK AT WHETHER THE TX THREAD HAS ENDED, shared by the two branches that judge HOW (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). The
    // load is an ACQUIRE that pairs with the RELEASE store the thread ends with (threadBody): whatever it wrote before - endedReleased_ - is seen by a tick that
    // sees the end. Two separate looks (one for each branch) let a thread that ended between them be judged "broke off" by a flag the second look never read; and
    // relaxed, on a weakly-ordered CPU (the Pi), the end could be seen before the flag - a clean key-up booked as a fault.
    const bool threadEnded = have && !run_.load(std::memory_order_acquire);
    if (threadEnded && endedReleased_.load(std::memory_order_relaxed)) {
        // THE TX THREAD PLAYED THE KEY DOWN ITSELF, because nothing asserted
        // it any more - a PTT let go, a LATCH opened, a page closed, a remote
        // hold run out: key-up needs no tick (engine/stage3b), so the thread
        // can end before this runs. Not a fault, and not a release to enforce:
        // this is the bookkeeping only. A key asked for SINCE (a LATCH pressed
        // again before this tick) is kept, and keys on the next tick - wiping
        // it, as the branch below does, would drop a press the operator made
        // after the key had gone up (tests/test_transmit_key_race.cpp E).
        stopThread(false);
        std::lock_guard<std::mutex> lk(stateMutex_);
        keyUpLocked(nullptr);
        return;
    }
    if (threadEnded) {
        // The TX thread let go on its own - a fault, or the dead-man's
        // handle. It has already silenced the radio; this is the bookkeeping
        // and the panel catching up with it.
        stopThread(false);
        std::lock_guard<std::mutex> lk(stateMutex_);
        keyUpLocked("the transmitter stopped on its own");
        latched_.store(false, std::memory_order_relaxed);
        pttHeld_.store(false, std::memory_order_relaxed);
        faults_.fetch_add(1, std::memory_order_relaxed);
        // THE PLUGIN'S KEY TOO, AND LATCHED OUT. A fault or the dead-man's handle
        // is exactly when nothing should key this radio again until a person has
        // looked: the reason the thread recorded is the one the plugin is cut with.
        if (pluginKey_.load(std::memory_order_relaxed)) {
            std::string why;
            {
                std::lock_guard<std::mutex> elk(errorMutex_);
                why = autoUnkeyReason_;
            }
            cutPluginKey(why.empty() ? "the transmitter stopped on its own" : why.c_str());
        }
        // AND THE REMOTE'S, which is the one an operator at the far end
        // cannot see has happened. A fault or the dead-man's handle must not
        // leave a browser re-asserting into a transmitter that has already
        // let go; the next assertion then keys a radio that just faulted.
        releaseRemote("the transmitter stopped on its own");
    }
}

bool Transmitter::keyDownLocked() {
    if (sink_ == nullptr) {
        setError("there is no transmitter open");
        return false;
    }
    // WHY THE KEY LAST OPENED IS HISTORY FROM HERE: a refusal below says its own reason, never the previous key's.
    {
        std::lock_guard<std::mutex> lk(errorMutex_);
        autoUnkeyReason_.clear();
    }
    // NOTHING KEYS INTO A SLEEP, nor after one until the key rules have let go of what they held (cutForSleep).
    if (sleeping()) {
        const char* why = sleepReason();
        {
            std::lock_guard<std::mutex> lk(errorMutex_);
            autoUnkeyReason_ = why;
        }
        if (pluginKey_.load(std::memory_order_relaxed)) { cutPluginKey(why); }
        return false;
    }
    if (sink_->faulted()) {
        setError(sink_->lastError());
        return false;
    }
    // NEVER ON A FREQUENCY NOBODY CHOSE (lane E14, 2026-11-30; shipped 0.99.117 did). A radio that refused the last retune - or says it took it and is
    // not there - is still on whatever it held before, and keying it would put a carrier there while the screen shows the dial's frequency. This is the ONE
    // place any key becomes a carrier (PTT, latch, remote, plugin), so the rule is here and no route can forget it; and it is BEFORE start(), so the radio
    // is never keyed and then un-keyed. It clears by itself: retuneHz() succeeding is all it takes. (A Transmitter nobody has told what is wanted - a
    // transmitter driven directly, with no dial behind it - has nothing to be off.)
    if (wantedKnown_ && (retuneFailed_ || !onFrequencyLocked(wantedHz_))) {
        const char* why = offFrequencyReason();
        offFrequencyStanding_ = true;
        setError(why);
        {
            std::lock_guard<std::mutex> lk(errorMutex_);
            autoUnkeyReason_ = why;
        }
        // The plugin's key is cut with this reason rather than tick()'s general one, so the page says why its window closed.
        if (pluginKey_.load(std::memory_order_relaxed)) { cutPluginKey(why); }
        // No frequency in the log (PRIVACY.md).
        diagWarnf("tx: refused to key - the radio is not on the wanted frequency");
        return false;
    }
    if (!sink_->start()) {
        setError(sink_->lastError());
        diagWarnf("tx: refused to key - %s", sink_->lastError());
        return false;
    }
    // EVERY HISTORY CLEARED AT KEY-DOWN. A modulator carrying the tail of the
    // last transmission, a microphone ring holding what was said before the
    // key went down, an interpolator half way through somebody else's word -
    // each of them would be transmitted, and the last one is the one nobody
    // would forgive.
    modulator_.reset();
    modulator_.setSampleRateHz(48000.0);
    tone_.setSampleRateHz(48000.0);
    audioIn_->drain();
    // The plugin's ring, emptied the same way and for the same reason: audio queued
    // before this key went down is from a transmission that is over. The TX thread is
    // not running here, so this thread is the ring's only reader.
    if (link_) { link_->clear(); }
    pluginFrames_.store(0, std::memory_order_relaxed);
    pluginUnderruns_.store(0, std::memory_order_relaxed);
    // What the modulator runs in for THIS key: the page's mode, or NFM with the
    // pre-emphasis off for a plugin's data audio. The thread re-checks it each block.
    applySourceLocked(pluginOnlyKey());
    interp_.configure(48000.0, sink_->sampleRateHz());
    modulator_.setKeyed(true);
    blocks_.store(0, std::memory_order_relaxed);
    shortBlocks_.store(0, std::memory_order_relaxed);
    controlAliveMs_.store(nowMs(), std::memory_order_relaxed);

    // A NEW CARRIER: the plugin's cap begins with it when the plugin is asking for the key (and a plugin that is not has no part in it).
    if (pluginKey_.load(std::memory_order_relaxed)) {
        pluginKeyedAtMs_.store(nowMs(), std::memory_order_relaxed);
        pluginInCarrier_.store(true, std::memory_order_relaxed);
    } else {
        pluginInCarrier_.store(false, std::memory_order_relaxed);
    }
    transmitting_.store(true, std::memory_order_relaxed);
    startThread();
    // The mode and the rate, never the frequency: what somebody transmits on
    // is as private as what they listen to (PRIVACY.md).
    diagLogf("tx: keyed - %s, %.0f S/s", dsp::txModeName(modulator_.mode()),
             sink_->sampleRateHz());
    return true;
}

void Transmitter::keyUpLocked(const char* reason) {
    transmitting_.store(false, std::memory_order_relaxed);
    pluginInCarrier_.store(false, std::memory_order_relaxed);   // the carrier is over, and so is the plugin's episode in it
    modulator_.setKeyed(false);
    if (sink_ != nullptr) {
        // Idempotent, and usually a no-op: the TX thread silences the radio
        // on its way out. This is the second attempt, for the case where the
        // thread had to be abandoned.
        sink_->stop();
    }
    // WHATEVER A PLUGIN HAD QUEUED IS NOT SENT LATER. The thread has been joined (every
    // caller stops it first), so this is the ring's only reader; and the modulator is
    // pointed back at the page's mode and the pre-emphasis, so an idle transmitter
    // always reads as the page left it.
    if (link_) { link_->clear(); }
    applySourceLocked(false);
    if (reason != nullptr) {
        // DOES NOT OVERWRITE A REASON ALREADY GIVEN. When the TX thread lets
        // go on its own it has already recorded WHY - the radio faulted, or
        // the window stopped responding - and tick() then calls this with its
        // own generic sentence. Writing that over the specific one replaces
        // the cause with the observation, which is how both of those turned
        // into "the transmitter stopped on its own" on the panel and in
        // tests/test_transmitter.cpp before this guard.
        std::lock_guard<std::mutex> lk(errorMutex_);
        if (autoUnkeyReason_.empty()) { autoUnkeyReason_ = reason; }
    }
    diagLogf("tx: unkeyed after %llu block(s)%s%s",
             static_cast<unsigned long long>(blocks_.load(std::memory_order_relaxed)),
             reason != nullptr ? " - " : "", reason != nullptr ? reason : "");
}

void Transmitter::startThread() {
    {
        std::lock_guard<std::mutex> lk(waitMutex_);
        exited_ = false;
    }
    endedReleased_.store(false, std::memory_order_relaxed);
    run_.store(true, std::memory_order_relaxed);
    thread_ = std::thread(&Transmitter::threadBody, this);
}

void Transmitter::stopThread(bool playTail) {
    if (playTail) {
        // KEY UP, AND LET THE THREAD FINISH ON ITS OWN. Lowering the key is
        // all it takes: the next block the thread modulates carries the
        // raised-cosine ramp to zero (kCwRampMs, half of one kAudioBlock),
        // modulator_.idle() then trips the thread's `tailDone`, and the
        // thread silences the radio itself on the way out. run_ is left alone
        // so the ramp is played rather than skipped. Under stateMutex_
        // because the thread reads the modulator under it - so a block is
        // either wholly before the key-up or wholly after it.
        std::lock_guard<std::mutex> lk(stateMutex_);
        modulator_.setKeyed(false);
    } else {
        run_.store(false, std::memory_order_relaxed);
        waitCv_.notify_all();
    }
    if (!thread_.joinable()) {
        run_.store(false, std::memory_order_relaxed);
        return;
    }
    // A BOUNDED JOIN, and stateMutex_ IS NOT HELD ACROSS IT. The TX thread's
    // last act takes that mutex to silence the radio, so a join underneath it
    // would be a deadlock - and a deadlock here is a keyed transmitter and a
    // window that will not close.
    //
    // THE TAIL IS SPENT INSIDE THIS SAME BOUND, not as a second wait in front
    // of it, so the shutdown budget's one charge of kThreadJoinWait still
    // covers the whole of it. In practice the tail is one block - about ten
    // milliseconds - plus the sink's finish() letting its queue reach the air
    // (on the Pluto at most its ring and two buffers of zeros, about 20 ms at
    // its slowest rate), and a thread that has not finished it by the bound is
    // inside a sink write, which is itself bounded; run_ is then dropped so it
    // leaves after that write rather than modulating another block.
    bool exited = false;
    {
        std::unique_lock<std::mutex> lk(waitMutex_);
        exited = waitCv_.wait_for(lk, kThreadJoinWait, [this] { return exited_; });
    }
    run_.store(false, std::memory_order_relaxed);
    waitCv_.notify_all();
    if (!exited) {
        // NOT ABANDONED, AND THAT IS DELIBERATE - this is the one bounded
        // wait in the product that is followed by a real join, so it is worth
        // saying why it is safe here when it is not safe for a driver's
        // reader thread. Everything the TX thread can be inside is ALREADY
        // bounded: one sink write (IqSink::kWriteWait on the Pluto) or the
        // sink's own stop (PlutoTx::kWriterJoinWait), both of which return on
        // their own. So the thread always comes back; this wait is what turns
        // "it took longer than it should have" into a line in the log rather
        // than into silence, and the join below then costs whatever is left
        // of the sink's own bound. The shutdown budget charges both numbers,
        // which is an upper bound on the pair and not their sum in practice.
        diagWarnf("tx: the transmit thread did not return within %lld ms; waiting for the "
                  "radio's own bound",
                  static_cast<long long>(kThreadJoinWait.count()));
    }
    thread_.join();
}

void Transmitter::stop() {
    const bool was = transmitting_.load(std::memory_order_relaxed);
    pttHeld_.store(false, std::memory_order_relaxed);
    latched_.store(false, std::memory_order_relaxed);
    // The plugin's request goes with the rest. It is rebuilt by the frame loop, and is
    // refused there once the radio is gone; the FAULT LATCH is left as it is, because a
    // stop is not a fault and not a way to clear one.
    pluginKey_.store(false, std::memory_order_relaxed);
    // setSink() calls this, so swapping or removing a radio opens the remote
    // key too - a browser's assertion must not be inherited by the next board
    // any more than a latch is.
    releaseRemote("the transmitter was shut down");
    // With the tail, for the same reason tick()'s key-up has one: a radio
    // swapped out or a window closed mid-transmission must not end it with a
    // step either. The ramp costs one block inside the same bounded wait.
    stopThread(true);
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (was) { keyUpLocked("the transmitter was shut down"); }
    transmitting_.store(false, std::memory_order_relaxed);
    if (sink_ != nullptr) { sink_->stop(); }
}

void Transmitter::threadBody() {
    // THE HEARTBEAT (core/thread_beats.hpp, 6.27). This thread exists for one transmission, so the registration is its life.
    // The monitor reports a TX thread that stops beating - a sink write that never returns, a lock never given back - by
    // name; it touches nothing else. The dead-man's handles below stay this thread's own and are not read by the monitor.
    cascade::core::beats::Registration beat(cascade::core::beats::kThreadTransmit);
    constexpr double kAudioRate = 48000.0;
    std::vector<float> audio(kAudioBlock);
    std::vector<std::complex<float>> base(kAudioBlock);
    std::vector<std::complex<float>> rf;

    const auto blockPeriod = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(static_cast<double>(kAudioBlock) / kAudioRate));
    auto next = std::chrono::steady_clock::now();
    // Set only when the loop ends because the ramp reached zero - the one
    // exit after which the radio is FINISHED rather than stopped.
    bool rampedDown = false;
    // When the microphone last gave a sample - or was not what this carrier was waiting for (kMicSilentWait counts from there).
    std::int64_t micHeardAt = nowMs();

    while (run_.load(std::memory_order_relaxed)) {
        beat.beat("block");
        next += blockPeriod;

        // --- THE DEAD-MAN'S HANDLES -----------------------------------------
        // Checked HERE, by the thread that is transmitting, and by nothing
        // else - see the hard rule in the header. Two stamps and one hold:
        const std::int64_t now = nowMs();
        const bool localKey = pttHeld_.load(std::memory_order_relaxed) ||
                              latched_.load(std::memory_order_relaxed);
        // THE FRONT END. A PTT or LATCH is a hand on the window; a window
        // that has stopped stamping cannot let go of it, so this thread does.
        // Checked first: when both stamps have stopped (in stage 3a they are
        // stamped from the same frame), the window is the cause worth naming.
        const std::int64_t frontAge = now - frontEndAliveMs_.load(std::memory_order_relaxed);
        if (localKey && frontAge > kKeyAliveWait.count()) {
            {
                std::lock_guard<std::mutex> lk(errorMutex_);
                autoUnkeyReason_ = "the window stopped responding, so the key was released";
            }
            diagWarnf("tx: no frame from the window in %lld ms - releasing the key",
                      static_cast<long long>(frontAge));
            break;
        }
        // THE CONTROL SIDE (tick()). Whatever the key, if the thing that would
        // apply a release has stopped, this thread releases it.
        const std::int64_t age = now - controlAliveMs_.load(std::memory_order_relaxed);
        if (age > kKeyAliveWait.count()) {
            {
                std::lock_guard<std::mutex> lk(errorMutex_);
                autoUnkeyReason_ = "the transmit control stopped responding, so the key was released";
            }
            diagWarnf("tx: no tick in %lld ms - releasing the key", static_cast<long long>(age));
            break;
        }
        // THE REMOTE KEY'S HOLD. One assertion is worth kRemotePttHoldMs and
        // no more; enforced here so it holds whoever is ticking.
        if (remoteKeyed_.load(std::memory_order_relaxed)) {
            const std::int64_t held = now - remoteKeyedAtMs_.load(std::memory_order_relaxed);
            if (held >= kRemotePttHoldMs.count() && remoteKeyed_.exchange(false, std::memory_order_relaxed)) {
                {
                    std::lock_guard<std::mutex> lk(errorMutex_);
                    autoUnkeyReason_ = "the web remote stopped asking, so the key was released";
                }
                diagWarnf("tx: remote key released (the hold expired after %lld ms)",
                          static_cast<long long>(held));
            }
        }
        // NOTHING ASSERTS THE KEY ANY MORE - a PTT let go, a LATCH opened, the
        // page closed (the front end clears them itself, at once), or the
        // remote's hold just ran out: the key goes down HERE, WITH ITS TAIL
        // (the ramp below plays, then the thread finishes), without waiting for
        // tick() - key-up never waits behind the control side.
        // (0.99.84 merge: and the PLUGIN'S key, master's 0.99.74 fourth key - its request is one the control side rebuilds every pass, its
        // cap and fault latch are enforced in tick() and cutPluginKey, and its own dead-man's handle is the control tick checked above.)
        const bool anyKey = localKey || remoteKeyed_.load(std::memory_order_relaxed) ||
                            pluginKey_.load(std::memory_order_relaxed);

        bool tailDone = false;
        std::size_t made = 0;
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            if (sink_ == nullptr) { break; }
            if (!anyKey) { modulator_.setKeyed(false); }

            // --- the audio --------------------------------------------------
            // A PLUGIN'S AUDIO GOES OUT ONLY WHILE ITS KEY IS THE ONLY KEY DOWN, read
            // afresh every block: a PTT, the LATCH or the web remote taking the key
            // takes the source with it, and the modulator is pointed at what that
            // source needs (the page's mode and the pre-emphasis, or NFM flat).
            //
            // AND THE RAMP-DOWN AFTER IT STAYS THE PLUGIN'S. When the plugin's key is
            // released with no hand on the other keys, the few milliseconds of tail the
            // modulator plays are the plugin's too - silence, because the plugin is no
            // longer asking - and not the microphone's or the tone's: switching source
            // at the unkey would put a slice of the hand's input on the air that nobody
            // keyed.
            const bool handKey = pttHeld_.load(std::memory_order_relaxed) ||
                                 latched_.load(std::memory_order_relaxed) ||
                                 remoteKeyed_.load(std::memory_order_relaxed);
            const bool pluginAsking = pluginKey_.load(std::memory_order_relaxed);
            const bool fromPlugin = !handKey && (pluginAsking || sourceIsPlugin_);
            if (fromPlugin != sourceIsPlugin_) {
                // A hand has just let go and the plugin is the only key again: whatever
                // it had queued is from before the hand took the key and is not sent now.
                // This thread is the ring's only reader, so it may empty it.
                if (fromPlugin && link_) { link_->clear(); }
                applySourceLocked(fromPlugin);
            }
            if (fromPlugin) {
                // Nothing is read once the plugin has stopped asking: what is still queued
                // was discarded with the key (or is the drain, which keeps the key asked).
                const std::size_t got =
                    (link_ && pluginAsking) ? link_->read(audio.data(), kAudioBlock) : 0;
                if (got < kAudioBlock) {
                    // Silence for what the plugin has not supplied: a modem that is
                    // between frames, or a DSP thread that is behind, costs a few
                    // milliseconds of unmodulated carrier, never a thread that stops
                    // noticing the key has been released.
                    std::fill(audio.begin() + static_cast<std::ptrdiff_t>(got), audio.end(),
                              0.0f);
                    if (pluginAsking) { pluginUnderruns_.fetch_add(1, std::memory_order_relaxed); }
                }
                micHeardAt = now;
                pluginFrames_.fetch_add(got, std::memory_order_relaxed);
                // WHAT THE MODULATOR IS GIVEN IS FINITE AND INSIDE [-1, 1], whatever
                // the plugin returned. A NaN into the NFM phase accumulator would
                // poison every sample after it, and an amplitude of 50 into the AM or
                // SSB arm is exactly the splatter the modulators are scaled to avoid.
                sanitiseTxAudio(audio.data(), kAudioBlock);
            } else if (input_ == TxInput::Tone) {
                micHeardAt = now;
                tone_.generate(audio.data(), kAudioBlock);
            } else {
                const std::size_t got = audioIn_->read(audio.data(), kAudioBlock);
                // CW sends no audio, and the ramp after a key let go needs none.
                if (got > 0 || !anyKey || modulator_.mode() == dsp::TxMode::CW) {
                    micHeardAt = now;
                } else if (now - micHeardAt >= kMicSilentWait.count()) {
                    {
                        std::lock_guard<std::mutex> elk(errorMutex_);
                        autoUnkeyReason_ = micStoppedReason();
                    }
                    diagWarnf("tx: no audio from the microphone in %lld ms - releasing the key", static_cast<long long>(now - micHeardAt));
                    break;
                }
                if (got < kAudioBlock) {
                    // Padded rather than waited for. A microphone that is
                    // momentarily behind should cost a few milliseconds of
                    // silence on the air, not a thread that stops noticing
                    // the key has been released.
                    std::fill(audio.begin() + static_cast<std::ptrdiff_t>(got), audio.end(),
                              0.0f);
                }
            }

            modulator_.process(audio.data(), kAudioBlock, base.data());
            // THE TAIL. Key-up does not stop this thread: it lowers the
            // modulator's envelope, and the thread keeps feeding the radio
            // until the ramp has reached zero. Cutting at the key instead
            // would put the step back that the ramp exists to remove.
            tailDone = modulator_.idle();

            rf.resize(interp_.maxOut(kAudioBlock));
            made = interp_.process(base.data(), kAudioBlock, rf.data(), rf.size());
            if (made > 0) {
                beat.beat("sink-write");
                const std::size_t took = sink_->write(rf.data(), made);
                blocks_.fetch_add(1, std::memory_order_relaxed);
                if (took < made) { shortBlocks_.fetch_add(1, std::memory_order_relaxed); }
            }
            if (sink_->faulted()) {
                setError(sink_->lastError());
                {
                    std::lock_guard<std::mutex> elk(errorMutex_);
                    autoUnkeyReason_ = "the radio faulted, so the key was released";
                }
                diagWarnf("tx: fault - %s", sink_->lastError());
                break;
            }
        }

        if (tailDone) {
            rampedDown = true;
            break;
        }

        std::unique_lock<std::mutex> lk(waitMutex_);
        waitCv_.wait_until(lk, next, [this] { return !run_.load(std::memory_order_relaxed); });
    }

    // THE LAST ACT: SILENCE THE RADIO, from this thread. Not from whoever
    // joins us - the whole point of the dead-man's handle is that there may
    // be nobody left to join us.
    //
    // FINISHED WHEN THE RAMP IS IN, STOPPED OTHERWISE. write() handing the
    // ramp to the sink is not the ramp reaching the air: the Pluto queues up
    // to its ring plus the DAC's buffers behind write(), and stop() throws
    // that queue away and steps the attenuator at full carrier - so until
    // 0.99.35 the ramp this thread had just written never left the board.
    // finish() lets the queue play out first. Every other exit (a fault, the
    // dead-man's handle, run_ dropped by the bounded wait) has no ramp at the
    // end of the queue, only carrier nobody is keying, and is stopped at once.
    beat.beat("silence");
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        if (sink_ != nullptr) {
            if (rampedDown) {
                sink_->finish();
            } else {
                sink_->stop();
            }
        }
    }
    // transmitting_ IS NOT CLEARED HERE, and the first draft of this file
    // cleared it - which quietly broke the recovery path. tick() notices a
    // thread that let go on its own by seeing transmitting_ still set while
    // run_ has gone; a thread that cleared the flag itself would look exactly
    // like a transmitter that had never been keyed, so nothing would ever
    // join it and the panel would never say why the key opened.

    endedReleased_.store(rampedDown, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(waitMutex_);
        // THE PUBLICATION: tick() loads run_ with ACQUIRE and reads endedReleased_ only after it (see tick()).
        run_.store(false, std::memory_order_release);
        exited_ = true;
    }
    waitCv_.notify_all();
}

}  // namespace cascade::core
