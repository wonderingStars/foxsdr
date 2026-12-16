// drop_warning.hpp - THE "SAMPLES ARE BEING DROPPED" WARNING'S RULE (0.99.114): when does the program tell the person, and what does it say.
//
// WHY. The engine counts the samples it cannot take in time and files a report once a session, and until now NOTHING said so on screen: the person hears gaps and clicks and decoders
// miss frames. The field data (docs of NL-11): when a minute lost 10% or more of its samples, the next minute lost at least 1% in 81% of the cases; the loss is large and it lasts, so
// a persistent on-screen message is right. A note of this kind was built once and removed (2026-11-23, review of e7b4a33c); its faults are this unit's checklist:
//   - it was in a section only one bank shows        -> the window draws it in the one notice area, above every page, and the receiver chip turns amber;
//   - it was said once per session                   -> one EPISODE is raise to clear; after a clear the next one raises again;
//   - it lingered after the fix                      -> a rate change, a source change and a stop clear it AT ONCE (onChange);
//   - it flickered                                   -> it needs THREE clean minutes to clear, and only a closed minute changes the state;
//   - it blamed the computer without checking        -> the advice is chosen from what the engine measured (battery saver, slowed clock, how busy the DSP thread was);
//   - it was not translated, and said "decoders" and "the radio" to a person with neither -> every sentence is a tr() key; the signal generator has its own words.
//
// PURE: no clock, no log, no engine. The engine feeds it one closed DSP minute at a time (Engine::closeDspMinute) and publishes the result as one fact
// (fact.radio.<n>.dropNote); both the engine's log line and the window's sentence are made here, from the same word, so a test holds the whole thing with no window.
//
// THE RULE (judged per closed DSP minute, share = dropped / read; the program's own deliberate pause is counted apart as `absent` and is already out of `dropped`):
//   RAISE      when one full minute lost 10% or more, or two minutes IN A ROW each lost 1% or more.
//   CLEAR      after three minutes in a row each under 0.2%.
//   NEUTRAL    a minute in which nothing was read (the receiver was stopped), and the first minute after an onChange (it holds two regimes): neither raises, nor counts as clean,
//              and does not break a run.
//   AT ONCE    onChange() (a rate change, a source switch, a receiver stop) ends an episode and forgets the counts.
// THE RADIO'S LINK (0.99.122, lane SF2): samples that never ARRIVE are not dropped by any ring, so a B200 on USB 2 lost 39% of its signal and
// this warning stayed silent. linkLoss() turns a USB radio's shortfall over a whole minute into lost samples; the engine adds them to the
// minute's figures (dropped and read), so the same rule raises and clears, with its own two sentences.
//
// The cut-offs are the design's, PROVISIONAL (marked in each constant): the busy and clock figures only exist in 0.99.113 builds and no field minute carries them yet.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_DROP_WARNING_HPP
#define CASCADE_CORE_DROP_WARNING_HPP

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::dropwarn {

// The shares are whole fractions (1/10, 1/100, 1/500), compared with integers: 1% is exactly 1%, never "0.0099999".
constexpr std::uint64_t kRaiseOneMinuteDen = 10;   // one minute that lost 1/10 (10%) or more raises
constexpr std::uint64_t kRaiseRunDen = 100;        // each of two minutes in a row that lost 1/100 (1%) or more raises
constexpr int kRunMinutes = 2;
constexpr std::uint64_t kCleanDen = 500;           // a minute that lost under 1/500 (0.2%) is clean
constexpr int kCleanMinutesToClear = 3;
constexpr double kBusyShare = 0.80;              // PROVISIONAL: the DSP thread was busy for more than this share of the minute
constexpr int kSlowClockPercent = 70;            // PROVISIONAL: the processor ran under this percentage of its maximum clock

// A minute outside this length is not a minute (a PC that slept, a clock that stalled): the radio's share of it is not judged.
constexpr std::uint64_t kLinkMinuteMinMs = 45000;
constexpr std::uint64_t kLinkMinuteMaxMs = 65000;

// The samples a radio's link lost in a minute: what `rateHz` promised minus what was read, when under `line` of the promise arrived; else 0.
// Nothing read is a stopped receiver (neutral, as everywhere here); an unknown rate or a wrong length of minute is not judged.
inline std::uint64_t linkLoss(std::uint64_t read, double rateHz, std::uint64_t lenMs, double line) {
    if (read == 0 || !(rateHz > 0.0) || lenMs < kLinkMinuteMinMs || lenMs > kLinkMinuteMaxMs) { return 0; }
    const double expected = rateHz * static_cast<double>(lenMs) / 1000.0;
    if (!(static_cast<double>(read) < line * expected)) { return 0; }
    return static_cast<std::uint64_t>(expected) - read;
}

// What the sentence's second line advises. First match wins, in this order: the battery saver, a slowed clock, a busy DSP thread, the radio's
// link, else nothing the figures explain.
enum class Advice { BatterySaver = 0, SlowClock = 1, Busy = 2, Other = 3, Link = 4 };

// One closed DSP minute, as Engine::closeDspMinute has it.
struct Minute {
    std::uint64_t dropped = 0;    // samples the pipeline ring dropped (the deliberate pause is not in it)
    std::uint64_t read = 0;       // samples the source delivered
    std::uint64_t busyNs = 0;     // the DSP thread's busy time in the minute
    std::uint64_t lenMs = 0;      // the minute's real length
    bool batterySaver = false;    // the machine's battery saver is on
    int clockPercent = -1;        // the processor's clock as a percentage of its maximum; -1 unknown
    bool signalGenerator = false; // the source is the built-in signal generator (no radio)
    bool linkShort = false;       // the figures include samples the radio's link never delivered (linkLoss)
};

struct Result {
    bool raised = false;     // this minute began an episode
    bool cleared = false;    // this minute ended one
};

class State {
public:
    // A closed minute. Returns what it changed.
    Result onMinute(const Minute& m);
    // A rate change, a source switch or a receiver stop: the episode ends at once, the counts are forgotten, and the next closed minute (which holds two regimes) is neutral.
    // Returns true when an episode was active.
    bool onChange();
    // The minute clock has armed (the DSP thread's first read of the ring): the changes that built the stream - the source's first install, the first rate - are not the person's, so
    // nothing is skipped and nothing is remembered from before. Without it the first minute of every session would be skipped as "two regimes".
    void onArm() { skipNext_ = false; badRun_ = 0; cleanRun_ = 0; }

    bool active() const { return active_; }
    // The number of the episode on show: raised from 1, +1 at each raise; kept after a clear so a window that hid one never mistakes the next for it. 0 = never raised.
    std::uint64_t episode() const { return episode_; }
    Advice advice() const { return advice_; }
    bool signalGenerator() const { return generator_; }
    // Whether the episode was raised by a minute in which the radio's link lost samples.
    bool fromLink() const { return fromLink_; }
    // The share of the raising minute, in per cent x100 (1234 = 12.34%), for the log line.
    int raisedShareX100() const { return raisedShareX100_; }
    int raisedBusyPercent() const { return raisedBusyPercent_; }

private:
    bool active_ = false;
    std::uint64_t episode_ = 0;
    Advice advice_ = Advice::Other;
    bool generator_ = false;
    bool fromLink_ = false;
    int badRun_ = 0;        // minutes in a row at kShareRaiseRun or more
    int cleanRun_ = 0;      // minutes in a row under kShareClean
    bool skipNext_ = false; // the first minute after a change
    int raisedShareX100_ = 0;
    int raisedBusyPercent_ = 0;
};

// The advice for a minute: battery saver first, then a slowed clock while the thread was busy, then simply busy, else nothing the figures explain.
inline Advice adviceFor(const Minute& m) {
    const bool busy = m.lenMs > 0 && static_cast<double>(m.busyNs) / 1.0e6 > kBusyShare * static_cast<double>(m.lenMs);
    if (m.batterySaver) { return Advice::BatterySaver; }
    if (busy && m.clockPercent >= 0 && m.clockPercent < kSlowClockPercent) { return Advice::SlowClock; }
    if (busy) { return Advice::Busy; }
    if (m.linkShort) { return Advice::Link; }
    return Advice::Other;
}

inline Result State::onMinute(const Minute& m) {
    Result r;
    if (m.read == 0) { return r; }                       // stopped: neutral, the counts stay as they were
    if (skipNext_) { skipNext_ = false; return r; }      // the minute a change fell in: two regimes, not judged
    const std::uint64_t dropped = m.dropped > m.read ? m.read : m.dropped;
    const bool bad = dropped * kRaiseRunDen >= m.read;
    const bool clean = dropped * kCleanDen < m.read;
    badRun_ = bad ? badRun_ + 1 : 0;
    cleanRun_ = clean ? cleanRun_ + 1 : 0;
    if (!active_) {
        if (dropped * kRaiseOneMinuteDen >= m.read || badRun_ >= kRunMinutes) {
            active_ = true;
            ++episode_;
            advice_ = adviceFor(m);
            generator_ = m.signalGenerator;
            fromLink_ = m.linkShort;
            raisedShareX100_ = static_cast<int>(static_cast<double>(dropped) / static_cast<double>(m.read) * 10000.0 + 0.5);
            raisedBusyPercent_ = m.lenMs > 0 ? static_cast<int>(static_cast<double>(m.busyNs) / 1.0e6 * 100.0 / static_cast<double>(m.lenMs) + 0.5) : 0;
            cleanRun_ = 0;
            r.raised = true;
        }
    } else if (cleanRun_ >= kCleanMinutesToClear) {
        active_ = false;
        badRun_ = 0;
        cleanRun_ = 0;
        r.cleared = true;
    }
    return r;
}

inline bool State::onChange() {
    const bool was = active_;
    active_ = false;
    badRun_ = 0;
    cleanRun_ = 0;
    skipNext_ = true;
    return was;
}

// ---- the fact and the sentence -------------------------------------------------------------------------------------------------------------------------------------------------------
// The fact's value is "" while there is no episode, else "<episode> <advice> <source>": advice one of saver, clock, busy, other; source radio or signal. Nothing else: no device, no number
// of samples, no path (the window makes the sentence from the words, translated, and a remote client could do the same).
inline const char* adviceWord(Advice a) {
    switch (a) {
        case Advice::BatterySaver: return "saver";
        case Advice::SlowClock: return "clock";
        case Advice::Busy: return "busy";
        case Advice::Link: return "link";
        default: return "other";
    }
}

inline std::string factValue(const State& s) {
    if (!s.active()) { return std::string(); }
    return std::to_string(static_cast<unsigned long long>(s.episode())) + " " + adviceWord(s.advice()) + (s.signalGenerator() ? " signal" : " radio");
}

struct Parsed {
    bool active = false;
    std::uint64_t episode = 0;
    Advice advice = Advice::Other;
    bool signalGenerator = false;
};

inline Parsed parseFact(const std::string& value) {
    Parsed p;
    const std::size_t a = value.find(' ');
    if (a == std::string::npos || a == 0) { return p; }
    const std::size_t b = value.find(' ', a + 1);
    if (b == std::string::npos) { return p; }
    for (std::size_t i = 0; i < a; ++i) {
        if (value[i] < '0' || value[i] > '9') { return p; }
    }
    p.episode = std::strtoull(value.substr(0, a).c_str(), nullptr, 10);
    const std::string adv = value.substr(a + 1, b - a - 1), src = value.substr(b + 1);
    if (adv == "saver") { p.advice = Advice::BatterySaver; }
    else if (adv == "clock") { p.advice = Advice::SlowClock; }
    else if (adv == "busy") { p.advice = Advice::Busy; }
    else if (adv == "other") { p.advice = Advice::Other; }
    else if (adv == "link") { p.advice = Advice::Link; }
    else { return Parsed{}; }
    if (src != "radio" && src != "signal") { return Parsed{}; }
    p.signalGenerator = src == "signal";
    p.active = p.episode > 0;
    return p;
}

// The two lines, in the person's language (every one a tr() key, English from here).
inline std::string firstLine(bool signalGenerator) {
    return signalGenerator ? std::string(i18n::tr("FoxSDR is losing part of the signal: this computer cannot keep up with the signal source."))
                           : std::string(i18n::tr("FoxSDR is losing part of the signal: this computer cannot keep up with the radio."));
}
inline std::string linkLine() { return i18n::tr("FoxSDR is losing part of the signal: the radio's samples are not all arriving."); }
inline std::string adviceLine(Advice a, bool signalGenerator) {
    switch (a) {
        case Advice::Link: return i18n::tr("Lower the sample rate, or try another USB port.");
        case Advice::BatterySaver: return i18n::tr("Battery saver (called Energy saver on newer Windows 11) is on. Plug in the power or turn it off.");
        case Advice::SlowClock: return i18n::tr("The processor is running slowed down. Plug in the power, or let it cool.");
        case Advice::Busy: return i18n::tr("Lower the sample rate or close other programs.");
        default: return signalGenerator ? std::string(i18n::tr("Close other programs, then restart the receiver.")) : std::string(i18n::tr("Close other programs, then restart the radio."));
    }
}
inline std::string sentence(Advice a, bool signalGenerator) {
    return (a == Advice::Link ? linkLine() : firstLine(signalGenerator)) + " " + adviceLine(a, signalGenerator);
}

// THE SENTENCE THE WINDOWS SHOW (lane KM1, 0.99.121): of the first radio among 1..radioCount (at least 1, at most 8: the engine's own ceiling) that has an episode, read from
// fact.radio.<n>.dropNote through `fact(key, out)` (true when the engine has that fact). "" when none has. With several radios the sentence names its radio ("Radio 2: ...").
template <class FactFn>
inline std::string firstSentence(unsigned radioCount, FactFn&& fact) {
    const unsigned count = radioCount < 1u ? 1u : (radioCount > 8u ? 8u : radioCount);
    for (unsigned n = 1; n <= count; ++n) {
        std::string value;
        if (!fact("fact.radio." + std::to_string(n) + ".dropNote", value)) { continue; }
        const Parsed p = parseFact(value);
        if (!p.active) { continue; }
        std::string text = sentence(p.advice, p.signalGenerator);
        if (count > 1) { text = cascade::core::formatText(i18n::tr("Radio %d: %s"), static_cast<int>(n), text.c_str()); }
        return text;
    }
    return std::string();
}

// The receiver chip's short value while an episode is on.
inline std::string chipValue() { return i18n::tr("LOSING SAMPLES"); }

// The log lines of a raise and of a clear: fixed words and numbers only (they enter every later report's tail, and a line over DiagLog::kLineBytes is masked whole by the scrub).
inline std::string raisedLogText(const State& s) {
    char buf[112];
    std::snprintf(buf, sizeof(buf), "dsp: warning raised: share=%d.%02d%% busy_pct=%d advice=%s source=%s", s.raisedShareX100() / 100, s.raisedShareX100() % 100, s.raisedBusyPercent(),
                  adviceWord(s.advice()), s.signalGenerator() ? "signal" : "radio");
    return buf;
}
inline const char* clearedLogText(bool byChange) { return byChange ? "dsp: warning cleared: the rate, the source or the receiver changed" : "dsp: warning cleared: three clean minutes"; }

}  // namespace cascade::core::dropwarn

#endif  // CASCADE_CORE_DROP_WARNING_HPP
