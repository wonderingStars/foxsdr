// audio_stream_stand_in.hpp - the five stream calls of sink::AudioOut, answered by hand (sink::AudioStreamCalls).
//
// WHY. What happens to the PLAYING stream when the next one is refused, will not start or will not abort cannot be asked of a
// real sound system: nothing makes a device refuse on demand. With this table installed AudioOut runs its real open and close
// path - the device list is PortAudio's own - and no device is opened, so nothing can be heard and no callback ever runs.
//
// The table must outlive every AudioOut it is installed on (their destructors close through it), so it is a file-scope object.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <portaudio.h>
#ifdef _WIN32
#include <pa_win_wasapi.h>
#endif

#include <cstddef>
#include <string>
#include <vector>

#include "sink/audio_out.hpp"

namespace standin {

struct Stream {
    int id = 0;
    bool started = false;
    bool closed = false;
    bool dead = false;  // the host ended it by itself: not active any more
};

inline std::vector<Stream*> streams;
inline std::vector<std::string> calls;  // "open 1", "start 1", "abort 1", "close 1"; "open refused"

// What the next calls answer.
inline int refuseDevice = -1;                  // an open of this PortAudio device index is refused with openAnswer
inline int refuseOpens = 0;                    // ...and so are the next this many opens, of any device
inline PaError openAnswer = paInvalidSampleRate;
inline PaError startAnswer = paNoError;
inline PaError abortAnswer = paNoError;        // given for a started stream; a stopped one answers paStreamIsStopped, as PortAudio does

// What was seen.
inline int mostStartedAtOnce = 0;
inline cascade::sink::AudioOut* watched = nullptr;
inline int channelsAtStart = 0;                // watched->channels() at the moment a stream was started: what its callback would read
inline PaStreamParameters lastParams{};
inline bool lastHadHostInfo = false;
#ifdef _WIN32
inline PaWasapiStreamInfo lastWasapi{};
#endif

inline void reset() {
    calls.clear();
    refuseDevice = -1;
    refuseOpens = 0;
    openAnswer = paInvalidSampleRate;
    startAnswer = paNoError;
    abortAnswer = paNoError;
    mostStartedAtOnce = 0;
    channelsAtStart = 0;
}

inline Stream* of(void* s) { return static_cast<Stream*>(s); }

inline int startedNow() {
    int n = 0;
    for (const Stream* s : streams) { n += (s->started && !s->closed) ? 1 : 0; }
    return n;
}

inline int open(void** out, const void* params, double /*sampleRateHz*/) {
    lastParams = *static_cast<const PaStreamParameters*>(params);
    lastHadHostInfo = lastParams.hostApiSpecificStreamInfo != nullptr;
#ifdef _WIN32
    lastWasapi = lastHadHostInfo ? *static_cast<const PaWasapiStreamInfo*>(lastParams.hostApiSpecificStreamInfo) : PaWasapiStreamInfo{};
#endif
    if (lastParams.device == refuseDevice || refuseOpens > 0) {
        if (refuseOpens > 0) { --refuseOpens; }
        calls.push_back("open refused");
        return openAnswer;
    }
    Stream* s = new Stream;  // kept for the life of the test: AudioOut may hold it until it is destroyed
    s->id = static_cast<int>(streams.size()) + 1;
    streams.push_back(s);
    calls.push_back("open " + std::to_string(s->id));
    *out = s;
    return paNoError;
}

inline int start(void* p) {
    calls.push_back("start " + std::to_string(of(p)->id));
    if (watched != nullptr) { channelsAtStart = watched->channels(); }
    if (startAnswer != paNoError) { return startAnswer; }
    of(p)->started = true;
    if (startedNow() > mostStartedAtOnce) { mostStartedAtOnce = startedNow(); }
    return paNoError;
}

inline int abort(void* p) {
    calls.push_back("abort " + std::to_string(of(p)->id));
    if (!of(p)->started || of(p)->dead) { return paStreamIsStopped; }
    if (abortAnswer != paNoError) { return abortAnswer; }
    of(p)->started = false;
    return paNoError;
}

inline int close(void* p) {
    calls.push_back("close " + std::to_string(of(p)->id));
    of(p)->started = false;
    of(p)->closed = true;
    return paNoError;
}

inline int isActive(void* p) { return (of(p)->started && !of(p)->dead && !of(p)->closed) ? 1 : 0; }

inline const cascade::sink::AudioStreamCalls table{&open, &start, &abort, &close, &isActive};

// The position of `call` in what was recorded, or -1.
inline int at(const std::string& call) {
    for (std::size_t i = 0; i < calls.size(); ++i) {
        if (calls[i] == call) { return static_cast<int>(i); }
    }
    return -1;
}

}  // namespace standin
