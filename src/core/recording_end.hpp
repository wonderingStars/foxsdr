// recording_end.hpp - "A RECORDING ENDED WITHOUT YOUR PRESSING STOP": the causes, the engine's one record of it, and the words (0.99.114, design NL-10).
//
// THE FAULT. A take (the I/Q file or the audio file of a radio) can be ended by something other than the person: a patch that takes the radio, a sample-rate change, a radio that
// faulted or was unplugged, a plugin that went, a disk that refused the file, the 4 GB ceiling of a WAV file, another session pressing Stop. Of these only two said anything, and only
// in the Recorder section's line, which is not on the Patch page. The person found out when they looked for the file.
//
// WHAT THIS UNIT IS. Pure (no clock, no engine, no window): the CAUSES; the ledger the engine keeps (one event per ending, numbered, merged when the same thing is said twice in a
// second); the FACT that carries the newest event to every window (fact.recorder.ended, "<seq> <cause> <kinds> <radio> <audio-goes-on>"); and the SENTENCES the window shows, every one
// a tr() key made from the fact's words. Each sentence says what ended the recording, that what was recorded up to then is kept, and where the Recorder section is. No file name and no
// folder is ever in a sentence or in the fact (they are on the person's own screen in the Recorder section; nothing about a recording leaves the machine).
//
// WHO IS TOLD. tellsTheUser(): the causes the person did not choose. A source the person picked, or a radio they removed, ended a take the way they asked for it: that is the
// Recorder section's line (as before), no notice. The window decides nothing but where to show it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_RECORDING_END_HPP
#define CASCADE_CORE_RECORDING_END_HPP

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::recend {

enum class Cause : int {
    None = 0,
    PatchTook,       // the patch page took the receiver's radio: the I/Q take (one source's baseband) ends; an audio take goes on
    SourceChanged,   // the person chose another source
    RateChanged,     // the input sample rate changed (a recording's file has one rate)
    RadioFault,      // the receiver stopped on a fault: unplugged, a stream that died
    RadioRemoved,    // the person removed a radio that was recording
    DiskRefused,     // the disk refused a write (full, removed, read-only): a stall, the take is still open
    SizeLimit,       // the 4 GB ceiling of a WAV file
    PluginEnded,     // the plugin that started the take went away or lost its grant
    RemoteStop,      // another session (the web page, a plugin, a script) pressed Stop on a take the person started
    kCount
};

constexpr unsigned kIq = 1u;      // the I/Q take
constexpr unsigned kAudio = 2u;   // the audio take

struct Event {
    std::uint64_t seq = 0;          // numbered from 1; 0 = nothing has ended yet
    Cause cause = Cause::None;
    unsigned kinds = 0;             // kIq | kAudio
    unsigned radio = 1;             // the radio's number, from 1
    bool audioGoesOn = false;       // a patch took the radio and the audio take was NOT ended (it now records the receiver's own output)
};

inline const char* causeWord(Cause c) {
    switch (c) {
        case Cause::PatchTook: return "patch";
        case Cause::SourceChanged: return "source";
        case Cause::RateChanged: return "rate";
        case Cause::RadioFault: return "fault";
        case Cause::RadioRemoved: return "removed";
        case Cause::DiskRefused: return "disk";
        case Cause::SizeLimit: return "size";
        case Cause::PluginEnded: return "plugin";
        case Cause::RemoteStop: return "remote";
        default: return "none";
    }
}

inline Cause causeFromWord(const std::string& w) {
    for (int i = 1; i < static_cast<int>(Cause::kCount); ++i) {
        if (w == causeWord(static_cast<Cause>(i))) { return static_cast<Cause>(i); }
    }
    return Cause::None;
}

// The causes the person did not choose: they get a notice; the others are the Recorder section's line only.
inline bool tellsTheUser(Cause c) {
    switch (c) {
        case Cause::PatchTook:
        case Cause::RateChanged:
        case Cause::RadioFault:
        case Cause::DiskRefused:
        case Cause::SizeLimit:
        case Cause::PluginEnded:
        case Cause::RemoteStop:
            return true;
        default:
            return false;
    }
}

// THE LEDGER (the engine's, one for the whole engine: a removed radio's event must outlive its Receiver). note() numbers an event; the SAME cause, kinds and radio noted again within
// kMergeSeconds is the same ending said twice (a fault is seen on the frame it latches and again by the dead-radio path) and returns the existing event, unnumbered.
class Ledger {
public:
    static constexpr double kMergeSeconds = 1.0;
    Event note(Cause cause, unsigned kinds, unsigned radio, bool audioGoesOn, double nowS) {
        if (cause == Cause::None || (kinds & (kIq | kAudio)) == 0u) { return last_; }
        if (last_.seq != 0 && last_.cause == cause && last_.kinds == kinds && last_.radio == radio && nowS >= lastS_ && nowS - lastS_ <= kMergeSeconds) {
            lastS_ = nowS;
            return last_;
        }
        last_.seq = ++seq_;
        last_.cause = cause;
        last_.kinds = kinds & (kIq | kAudio);
        last_.radio = radio < 1u ? 1u : radio;
        last_.audioGoesOn = audioGoesOn;
        lastS_ = nowS;
        return last_;
    }
    const Event& last() const { return last_; }
    std::uint64_t seq() const { return seq_; }

private:
    Event last_;
    std::uint64_t seq_ = 0;
    double lastS_ = 0.0;
};

// ---- the fact ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------
// "" while nothing has ended, else "<seq> <cause> <kinds> <radio> <a|->": cause a word above, kinds iq, audio or iqaudio, the radio's number, and `a` when an audio take goes on after a
// patch took the radio. Words and numbers only.
inline std::string factValue(const Event& e) {
    if (e.seq == 0) { return std::string(); }
    const char* kinds = (e.kinds & kIq) && (e.kinds & kAudio) ? "iqaudio" : (e.kinds & kIq) ? "iq" : "audio";
    return std::to_string(static_cast<unsigned long long>(e.seq)) + " " + causeWord(e.cause) + " " + kinds + " " + std::to_string(e.radio) + (e.audioGoesOn ? " a" : " -");
}

struct Parsed {
    bool ok = false;
    Event event;
};

inline Parsed parseFact(const std::string& v) {
    Parsed p;
    std::vector<std::string> parts;
    for (std::size_t at = 0;;) {
        const std::size_t sp = v.find(' ', at);
        if (sp == std::string::npos) { parts.push_back(v.substr(at)); break; }
        parts.push_back(v.substr(at, sp - at));
        at = sp + 1;
    }
    if (parts.size() != 5) { return p; }
    for (char c : parts[0]) { if (c < '0' || c > '9') { return p; } }
    for (char c : parts[3]) { if (c < '0' || c > '9') { return p; } }
    if (parts[0].empty() || parts[3].empty() || parts[0].size() > 18 || parts[3].size() > 3) { return p; }
    const Cause cause = causeFromWord(parts[1]);
    if (cause == Cause::None) { return p; }
    unsigned kinds = 0;
    if (parts[2] == "iq") { kinds = kIq; }
    else if (parts[2] == "audio") { kinds = kAudio; }
    else if (parts[2] == "iqaudio") { kinds = kIq | kAudio; }
    else { return p; }
    if (parts[4] != "a" && parts[4] != "-") { return p; }
    p.event.seq = std::strtoull(parts[0].c_str(), nullptr, 10);
    p.event.cause = cause;
    p.event.kinds = kinds;
    p.event.radio = static_cast<unsigned>(std::strtoul(parts[3].c_str(), nullptr, 10));
    p.event.audioGoesOn = parts[4] == "a";
    p.ok = p.event.seq > 0 && p.event.radio >= 1u;
    return p;
}

// ---- the words (every one a tr() key; English from here) ----------------------------------------------------------------------------------------------------------------------------------
inline std::string kindsPhrase(unsigned kinds) {
    if ((kinds & kIq) && (kinds & kAudio)) { return i18n::tr("the I/Q and audio recordings"); }
    return (kinds & kIq) ? std::string(i18n::tr("the I/Q recording")) : std::string(i18n::tr("the audio recording"));
}

// The ending's own sentence, then (all but the disk's, whose own sentence says it) that what was recorded is kept, and where the Recorder section is.
inline std::string sentence(const Event& e) {
    const std::string what = kindsPhrase(e.kinds);
    std::string s;
    switch (e.cause) {
        case Cause::PatchTook:
            s = formatText(i18n::tr("The patch took over the radio, so %s ended."), what.c_str());
            break;
        case Cause::RateChanged:
            s = formatText(i18n::tr("The sample rate changed, so %s ended."), what.c_str());
            break;
        case Cause::RadioFault:
            s = formatText(i18n::tr("The radio stopped, so %s ended."), what.c_str());
            break;
        case Cause::PluginEnded:
            s = std::string(i18n::tr("The plugin that started the recording stopped, so the audio recording ended."));
            break;
        case Cause::RemoteStop:
            s = formatText(i18n::tr("Another program or the web page stopped the recording, so %s ended."), what.c_str());
            break;
        case Cause::SizeLimit:
            s = std::string(i18n::tr("The recording reached the 4 GB limit of a WAV file and ended. Choose RF64 as the I/Q take file, or set a file size limit, to go on into a new file."));
            break;
        case Cause::DiskRefused:
            s = std::string(i18n::tr("The disk would not take the file, so nothing more is being kept. Free some space, then stop and start the recording."));
            break;
        case Cause::SourceChanged:
            s = formatText(i18n::tr("The source changed, so %s ended."), what.c_str());
            break;
        case Cause::RadioRemoved:
            s = std::string(i18n::tr("The radio was closed, so its recording ended."));
            break;
        default:
            return std::string();
    }
    s += " ";
    s += i18n::tr("What was recorded up to then is kept. The Recorder section shows where.");
    if (e.cause == Cause::PatchTook && e.audioGoesOn) {
        s += " ";
        s += i18n::tr("The audio recording is still running, but it now records the receiver's own output, not the patch radio.");
    }
    return s;
}

// The sentence as the window shows it: of a radio other than the first, which one.
inline std::string noticeText(const Event& e) {
    const std::string s = sentence(e);
    if (s.empty() || e.radio <= 1u) { return s; }
    return formatText(i18n::tr("Radio %d: %s"), static_cast<int>(e.radio), s.c_str());
}

}  // namespace cascade::core::recend

#endif  // CASCADE_CORE_RECORDING_END_HPP
