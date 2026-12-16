// PortAudio mono float32 audio output sink — implementation.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "sink/audio_out.hpp"

#include <portaudio.h>
#ifdef _WIN32
#include <pa_win_wasapi.h>
#endif

#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "sink/audio_default_device.hpp"
#include "sink/audio_silence.hpp"
#include "sink/null_output.hpp"
#include "sink/pa_init.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

namespace cascade::sink {

// The callback path may not lock. If either of these atomics fell back to a
// lock-based implementation the volume load / underrun bump inside pullBlock
// would block the realtime audio thread, so fail the build instead.
static_assert(std::atomic<float>::is_always_lock_free,
              "volume atomic must be lock-free for the audio callback");
static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "underrun counter must be lock-free for the audio callback");
static_assert(std::atomic<bool>::is_always_lock_free,
              "primed latch must be lock-free for the audio callback");
static_assert(std::atomic<std::size_t>::is_always_lock_free,
              "lead must be lock-free for the audio callback");

namespace {

// C trampoline handed to Pa_OpenStream. Deliberately does nothing beyond
// pullBlock so every behavior the realtime thread executes is reachable —
// and therefore testable — through the public static pullBlock().
int paOutCallback(const void* /*input*/, void* output, unsigned long frameCount,
                  const PaStreamCallbackTimeInfo* /*timeInfo*/,
                  PaStreamCallbackFlags statusFlags, void* userData) {
    // The host's own report of a late buffer, for the minute's log line (AudioOut::takeCallbackStats): one relaxed add, nothing else changes.
    static_cast<AudioOut*>(userData)->noteDeviceFlags((statusFlags & paOutputUnderflow) != 0);
    AudioOut::pullBlock(userData, static_cast<float*>(output),
                        static_cast<std::size_t>(frameCount));
    return paContinue;  // stream runs until close(); starvation plays silence
}

// "THE SYSTEM DEFAULT" AS A PORTAUDIO DEVICE (sink/audio_default_device.hpp has the why and the measurement): the
// facts of PortAudio's list handed to the pure choice. On Windows MME that is the host's first output, the sound
// mapper, which follows Windows' default output; everywhere else it is PortAudio's own default. Only the REAL open
// asks this: the list still marks PortAudio's default row, and the null output needs no device.
PaDeviceIndex systemDefaultOutputDevice() {
    const PaDeviceIndex def = Pa_GetDefaultOutputDevice();
    if (def == paNoDevice) { return def; }
    const PaDeviceInfo* info = Pa_GetDeviceInfo(def);
    const PaHostApiInfo* api = info != nullptr ? Pa_GetHostApiInfo(info->hostApi) : nullptr;
    if (api == nullptr) { return def; }
    int firstOutput = -1;
    for (int k = 0; k < api->deviceCount && firstOutput < 0; ++k) {
        const PaDeviceIndex idx = Pa_HostApiDeviceIndexToDeviceIndex(info->hostApi, k);
        const PaDeviceInfo* d = idx >= 0 ? Pa_GetDeviceInfo(idx) : nullptr;
        if (d != nullptr && d->maxOutputChannels > 0) { firstOutput = static_cast<int>(idx); }
    }
    return static_cast<PaDeviceIndex>(systemDefaultOutputChoice(api->type == paMME, static_cast<int>(def), firstOutput));
}

// WHAT A PORTAUDIO REFUSAL MEANS, as one of the five classes the health count
// has (core/health_events.hpp, 0.99.64). By the error CODE, never its text: the
// code is the same on every host API and in every language.
cascade::core::health::SoundReason soundReasonFor(PaError err) {
    using cascade::core::health::SoundReason;
    switch (err) {
        case paDeviceUnavailable: return SoundReason::Busy;
        case paInvalidDevice: return SoundReason::NoDevice;
        case paInvalidSampleRate:
        case paInvalidChannelCount:
        case paSampleFormatNotSupported:
        case paBadIODeviceCombination:
        case paIncompatibleHostApiSpecificStreamInfo: return SoundReason::Format;
        case paUnanticipatedHostError: return SoundReason::Host;
        default: break;
    }
    return SoundReason::Other;
}

}  // namespace

bool openRequestUsable(double sampleRateHz, int channels) {
    // Strictly above zero and below 2^32: ALSA holds the rate in an unsigned int,
    // and a NaN fails both comparisons so it is refused without being named.
    constexpr double kMaxRateHz = 4294967295.0;
    if (!(sampleRateHz > 0.0 && sampleRateHz < kMaxRateHz)) { return false; }
    return channels == 1 || channels == 2;
}

double usableSuggestedLatency(double deviceDefaultLowLatencySec) {
    // The negated range test also catches NaN, which compares false to both ends.
    if (!(deviceDefaultLowLatencySec >= 0.0 && deviceDefaultLowLatencySec <= 10.0)) {
        return 0.1;
    }
    return deviceDefaultLowLatencySec;
}

bool abortAnswerAllowsClose(int portAudioError) {
    return portAudioError == paNoError || portAudioError == paStreamIsStopped;
}

bool refusalMayBeOurOwnStream(int portAudioError, int hostApiType) {
    return portAudioError == paDeviceUnavailable && hostApiType == static_cast<int>(paALSA);
}

namespace {
std::atomic<const AudioStreamCalls*> g_newSinkCallsForTest{nullptr};   // setStreamCallsForNewSinksForTest
}  // namespace

void AudioOut::setStreamCallsForNewSinksForTest(const AudioStreamCalls* calls) { g_newSinkCallsForTest.store(calls); }

AudioOut::AudioOut() : ring_(kRingCapacity) {
    testCalls_ = g_newSinkCallsForTest.load();
    // Through the one shared, locked initialiser (sink/pa_init.hpp):
    // PortAudio's own count of Initialize/Terminate pairs is a plain int.
    paOk_ = paInitializeShared();
}

AudioOut::~AudioOut() {
    close();
    // Guarded release: Pa_Terminate() must pair with a SUCCESSFUL
    // Pa_Initialize() — PortAudio refcounts the pairs across instances.
    if (paOk_) { paTerminateShared(); }
}

namespace {
std::atomic<const std::vector<AudioDevice>*> g_testOutputs{nullptr};   // setOutputListForTest
}

void AudioOut::setOutputListForTest(const std::vector<AudioDevice>* list) { g_testOutputs.store(list); }

std::vector<AudioDevice> AudioOut::listOutputDevices() {
    if (const std::vector<AudioDevice>* list = g_testOutputs.load(); list != nullptr && nullAudioRequested()) { return *list; }
    std::vector<AudioDevice> devices;
    if (!paOk_) { return devices; }
    // NEVER WHILE AN OPEN IS IN PROGRESS. Enumeration is a PortAudio call and
    // so is the open a worker may be inside; running both at once is not
    // something PortAudio promises to survive. An empty list is the honest
    // answer for "cannot say right now" - the GUI does not ask while
    // gui::AudioOpen reports an open in flight, and this is the backstop for a
    // caller that forgets.
    std::unique_lock<std::mutex> lk(apiMutex_, std::try_to_lock);
    if (!lk.owns_lock()) { return devices; }
    const PaDeviceIndex count = Pa_GetDeviceCount();
    const PaDeviceIndex def = Pa_GetDefaultOutputDevice();
    bool mmeSeen = false;
    for (PaDeviceIndex i = 0; i < count; ++i) {
        const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
        // Input-only devices (microphones) are not output sinks; skip them
        // rather than presenting un-openable entries in the Sinks panel.
        if (info == nullptr || info->maxOutputChannels < 1) { continue; }
        devices.push_back(AudioDevice{
            static_cast<int>(i),
            info->name != nullptr ? std::string(info->name) : std::string(),
            i == def});
        const PaHostApiInfo* api = Pa_GetHostApiInfo(info->hostApi);
        if (api != nullptr && api->type == paMME) {
            devices.back().windowsInterface = 1;
            devices.back().soundMapper = !mmeSeen;
            mmeSeen = true;
        } else if (api != nullptr && api->type == paWASAPI) {
            devices.back().windowsInterface = 2;
        }
    }
    return devices;
}

bool AudioOut::open(int deviceIndex, double sampleRateHz, int channels) {
    OpenNote note;
    bool ok = false;
    {
        // Held for the WHOLE open, Pa_OpenStream included. On Windows that is
        // waveOutOpen, which has no timeout - so everything that takes this
        // lock with try_lock is answering "an open is in progress" rather than
        // waiting for a driver.
        std::lock_guard<std::mutex> lk(apiMutex_);
        ok = openLocked(deviceIndex, sampleRateHz, channels, note);
        if (ok) { opens_.fetch_add(1, std::memory_order_relaxed); }
        if (ok) { lastCallbackNs_.store(0, std::memory_order_relaxed); }   // the first callback of the new stream has no predecessor
        lastRefused_.store(!ok);
    }
    // SAID AFTER THE LOCK IS RELEASED (see OpenNote). One line per attempt that
    // has something new to say, success or refusal. Until this existed NO line
    // anywhere recorded which kind of output was opened or whether it opened,
    // so a report of "no audio from my speakers" could not tell a stream that
    // was never open from one that was open and being fed silence: both write
    // nothing (the starvation digest is silent unless a callback starved, and
    // nothing starves a stream fed zeros or one whose callback never runs).
    if (!note.line.empty()) {
        if (note.warn) {
            cascade::core::diagWarnf("%s", note.line.c_str());
        } else {
            cascade::core::diagLogf("%s", note.line.c_str());
        }
    }
    // THE ANONYMOUS COUNT OF A REFUSED OUTPUT (0.99.64): the host API and one of
    // five reasons, nothing the OS said. Here, after the lock is released and
    // off the realtime path: every refusal counts, because the health ledger
    // itself keeps a repeated one (the watchdog's once-a-second retry) to one a
    // session.
    if (note.failed) {
        cascade::core::health::noteSoundFail(note.api, note.reason);
    }
    return ok;
}

bool AudioOut::openLocked(int deviceIndex, double sampleRateHz, int channels, OpenNote& note) {
    // The one way out of every failing path: the reason, in words, said once
    // per distinct reason and then at most once a minute (see lastRefusal_).
    // The wording avoids "range", "offset" and the like on purpose: a line that
    // sounds like it is about tuning has its numbers masked by the log scrub
    // (core::scrubUploadLine), which would blank the very counts a reader needs.
    auto refuse = [&](const std::string& why, cascade::core::health::SoundReason reason,
                      cascade::core::health::AudioApi api = cascade::core::health::AudioApi::None, int portAudioCode = 0) {
        refusedOpens_.fetch_add(1u);          // for the watchdog's recovery line (audioRecoveryLine): counted whether it is said or not
        lastOpenError_.store(portAudioCode);
        lastRefusedApi_.store(api);
        note.failed = true;
        note.reason = reason;
        note.api = api;
        const auto now = std::chrono::steady_clock::now();
        if (why != lastRefusal_ || now - lastRefusalSaid_ >= std::chrono::seconds(60)) {
            lastRefusal_ = why;
            lastRefusalSaid_ = now;
            note.line = "audio: output could not be opened - " + why;
            note.warn = true;
        }
        return false;
    };

    using cascade::core::health::SoundReason;
    if (!paOk_) { return refuse("PortAudio did not start", SoundReason::NoDevice); }
    // Not just "positive": see openRequestUsable. Infinity and a rate past what
    // ALSA's unsigned int holds used to pass the old `> 0` test and go on into
    // the host API's integer period arithmetic.
    if (!openRequestUsable(sampleRateHz, channels)) {
        return refuse("the request itself was unusable (a rate or a channel count)",
                      SoundReason::Format);
    }
    // NOTHING IS CLOSED UNTIL THE NEW DEVICE HAS BEEN ASKED (0.99.119). Closing
    // first meant that a device which refused left silence, the audio watchdog
    // re-opened the old one a second later and reported a stop the program had
    // made itself (13 of 64 field reports).

    // THE SWITCH THAT SENDS SOUND NOWHERE (sink/audio_silence.hpp): no PortAudio
    // stream is opened at all.
    if (testCalls_ == nullptr && nullAudioRequested()) {
        // A device asked for by NUMBER must still be one PortAudio lists with
        // enough channels, so that what is refused with sound is refused
        // without. "The default" needs no device: a machine with no sound card
        // has a null output too.
        const PaDeviceIndex wanted = (deviceIndex < 0)
                                         ? Pa_GetDefaultOutputDevice()
                                         : static_cast<PaDeviceIndex>(deviceIndex);
        const PaDeviceInfo* device = (wanted >= 0 && wanted < Pa_GetDeviceCount())
                                         ? Pa_GetDeviceInfo(wanted)
                                         : nullptr;
        const AudioDevice* standIn = nullptr;
        if (const std::vector<AudioDevice>* list = g_testOutputs.load(); list != nullptr && deviceIndex >= 0) {
            for (const AudioDevice& d : *list) {
                if (d.index == deviceIndex) { standIn = &d; }
            }
            if (standIn == nullptr) { return refuse("no such output device", SoundReason::NoDevice); }
        } else if (deviceIndex >= 0 && (device == nullptr || device->maxOutputChannels < channels)) {
            return refuse("no such output device", SoundReason::NoDevice);
        }
        closeLocked();
        drainRing();
        everOpened_ = true;
        openedRequested_ = deviceIndex;
        // The device's name is remembered as it would be (recoveryDeviceIndex
        // pairs a number with it); like every device name it is never logged.
        openedName_ = standIn != nullptr ? standIn->name
                      : (device != nullptr && device->name != nullptr) ? std::string(device->name)
                                                                       : std::string();
        channels_ = channels;   // before the thread: pullBlock() reads it
        openedHostApi_ = kNullAudioApi;
        running_ = true;
        null_ = std::make_unique<NullOutput>(&AudioOut::pullBlock, this, sampleRateHz, channels);
        char opened[256];
        std::snprintf(opened, sizeof(opened),
                      "audio: output opened - %s, %d channel%s, %.0f S/s, %s, latency 0 ms "
                      "(%s=1: no sound device is opened and nothing is heard)",
                      kNullAudioApi, channels, channels == 1 ? "" : "s", sampleRateHz,
                      deviceIndex < 0 ? "system default" : "a chosen device", kNullAudioEnv);
        note.line = opened;
        note.warn = false;
        lastRefusal_.clear();
        return true;
    }

    const PaDeviceIndex dev = (deviceIndex < 0)
                                  ? systemDefaultOutputDevice()
                                  : static_cast<PaDeviceIndex>(deviceIndex);
    if (deviceIndex < 0 && dev == paNoDevice) {
        return refuse("no default output device", SoundReason::NoDevice);
    }
    if (dev == paNoDevice || dev < 0 || dev >= Pa_GetDeviceCount()) {
        return refuse("no such output device", SoundReason::NoDevice);
    }
    const PaDeviceInfo* info = Pa_GetDeviceInfo(dev);
    if (info == nullptr) { return refuse("no such output device", SoundReason::NoDevice); }
    // The HOST API names a driver model ("MME", "Windows WASAPI"), never a
    // person's device, so it is the one identity this log may carry. The
    // device's own NAME is deliberately never written: the operating system
    // hands back labels like "Headset (Alice's AirPods Pro)", and this line
    // goes into a bundle people paste into public bug reports (the same rule
    // as source::loggableSoundCardDescription).
    const PaHostApiInfo* api = Pa_GetHostApiInfo(info->hostApi);
    const std::string apiName =
        (api != nullptr && api->name != nullptr) ? std::string(api->name) : std::string("unknown host API");
    const cascade::core::health::AudioApi healthApi =
        cascade::core::health::audioApiFromName(apiName);
    if (info->maxOutputChannels < channels) {
        return refuse(apiName + " device has " + std::to_string(info->maxOutputChannels) +
                          " output channel(s) and " + std::to_string(channels) + " are needed",
                      SoundReason::Format, healthApi);
    }

    PaStreamParameters out{};
    out.device = dev;
    // 1 = the mono demod chain; 2 = interleaved L,R from the stereo FM path.
    out.channelCount = channels;
    out.sampleFormat = paFloat32;
    // Low-latency hint: an SDR should respond to tuning without an audible
    // lag. PortAudio rounds this up to whatever the host API can honor.
    // A device record whose default is not a sane number (see
    // usableSuggestedLatency) gets a conventional hint instead of a value the
    // host API would turn into a frame count by overflow.
    out.suggestedLatency = usableSuggestedLatency(info->defaultLowOutputLatency);
    out.hostApiSpecificStreamInfo = nullptr;
#ifdef _WIN32
    // SHARED-MODE WASAPI TAKES ONLY THE DEVICE'S OWN FORMAT RATE unless it is
    // told to convert: a speaker set to 44.1 or 96 kHz refused our 48 kHz with
    // "Invalid sample rate" (pa_win_wasapi.c, paWinWasapiAutoConvert: Windows
    // does the conversion). It lives until the open below has returned.
    PaWasapiStreamInfo wasapi{};
    if (api != nullptr && api->type == paWASAPI) {
        wasapi.size = sizeof(PaWasapiStreamInfo);
        wasapi.hostApiType = paWASAPI;
        wasapi.version = 1;
        wasapi.flags = paWinWasapiAutoConvert;
        out.hostApiSpecificStreamInfo = &wasapi;
    }
#endif

    // A STREAM THAT HAS STOPPED BY ITSELF HAS NOTHING TO KEEP, and its device
    // may be the one about to be opened again (the watchdog's re-open).
    if (stream_ != nullptr && !streamActiveLocked()) { closeLocked(); }

    PaStream* stream = nullptr;
    // WHY a refusal is worded from PortAudio's own error text: it is the
    // difference between "the device is in use" and "the format is not
    // supported", which is what the next question would be. A host-API
    // fault carries the operating system's own sentence as well.
    auto portAudioWhy = [&](PaError err) {
        std::string why = apiName + " refused the stream: " + Pa_GetErrorText(err);
        if (err == paUnanticipatedHostError) {
            const PaHostErrorInfo* h = Pa_GetLastHostErrorInfo();
            if (h != nullptr && h->errorText != nullptr && h->errorText[0] != '\0') {
                why += " (";
                why += h->errorText;
                why += ")";
            }
        }
        return why;
    };
    // Opens, and does not start: no callback exists for this stream yet, so the
    // one that is playing remains the ring's only reader.
    auto openNew = [&]() -> PaError {
        // PortAudio's list of open streams has no lock of its own, and a
        // sound card can be opening or closing on another thread (see
        // sink/pa_init.hpp). NoWait: this open is sometimes on the GUI
        // thread (the patch page's speaker, the Pipeline constructor).
        PaStreamListGuard listGuard(PaStreamListGuard::NoWait);
        if (testCalls_ != nullptr) {
            void* made = nullptr;
            const int answer = testCalls_->open(&made, &out, sampleRateHz);
            stream = static_cast<PaStream*>(made);
            return static_cast<PaError>(answer);
        }
        // paNoFlag keeps PortAudio's default out-of-range clipping enabled: a
        // demod transient beyond ±1.0 gets clamped instead of wrapping into
        // full-scale noise on some host APIs.
        return Pa_OpenStream(&stream, nullptr, &out, sampleRateHz, paFramesPerBufferUnspecified,
                             paNoFlag, &paOutCallback, this);
    };
    PaError openErr = openNew();
    if (stream_ != nullptr && api != nullptr &&
        refusalMayBeOurOwnStream(static_cast<int>(openErr), static_cast<int>(api->type))) {
        closeLocked();
        openErr = openNew();
    }
    if (openErr != paNoError) {
        return refuse(portAudioWhy(openErr), soundReasonFor(openErr), healthApi, static_cast<int>(openErr));
    }

    // THE SWAP. The old stream ends before the new one starts.
    closeLocked();
    drainRing();
    // The layout is set BEFORE the start: the callback reads it on its first
    // block. A stream that will not start puts it back.
    const int channelsBefore = channels_.load(std::memory_order_relaxed);
    channels_ = channels;
    PaError startErr = paNoError;
    if (testCalls_ != nullptr) {
        startErr = static_cast<PaError>(testCalls_->start(stream));
    } else {
        startErr = Pa_StartStream(stream);
    }
    if (startErr != paNoError) {
        {
            PaStreamListGuard failGuard(PaStreamListGuard::NoWait);
            if (testCalls_ != nullptr) {
                testCalls_->close(stream);
            } else {
                Pa_CloseStream(stream);
            }
        }
        channels_ = channelsBefore;
        return refuse(portAudioWhy(startErr), soundReasonFor(startErr), healthApi, static_cast<int>(startErr));
    }
    stream_ = stream;
    running_ = true;
    // Remember what this open WAS, so a later recovery can reproduce it. The
    // request is stored unresolved (-1 stays -1) and the name comes from the
    // device actually opened; together they survive the device list being
    // renumbered underneath us. See recoveryDeviceIndex().
    everOpened_ = true;
    openedRequested_ = deviceIndex;
    openedName_ = info->name != nullptr ? std::string(info->name) : std::string();
    // (channels_ was set before the start above. Only a SUCCESSFUL open changes
    // the layout: a refused stereo open leaves the previous, working layout in
    // place, because the caller's fallback path re-opens mono and the producer
    // reads channels() to decide what to push.)
    openedHostApi_ = apiName;

    // THE LINE THAT ANSWERS "was an output opened at all": the host API, the
    // layout, the rate, whether it followed the system default or a chosen
    // device, and the latency PortAudio actually granted (a hint rounded up to
    // what the host API can honour). A success also ends a run of refusals, so
    // the next refusal after it is a new fact and is said.
    const PaStreamInfo* si = nullptr;
    if (testCalls_ == nullptr) { si = Pa_GetStreamInfo(stream); }
    char latency[32] = "";
    if (si != nullptr) {
        std::snprintf(latency, sizeof(latency), ", latency %.0f ms", si->outputLatency * 1000.0);
    }
    char line[192];
    std::snprintf(line, sizeof(line), "audio: output opened - %s, %d channel%s, %.0f S/s, %s%s",
                  apiName.c_str(), channels, channels == 1 ? "" : "s", sampleRateHz,
                  deviceIndex < 0 ? "system default" : "a chosen device", latency);
    note.line = line;
    note.warn = false;
    lastRefusal_.clear();
    return true;
}

void AudioOut::close() {
    std::lock_guard<std::mutex> lk(apiMutex_);
    closeLocked();
}

void AudioOut::drainRing() {
    // Drain anything left from a previous session so a reopen starts silent
    // instead of replaying stale audio. Safe single-threaded consumption:
    // no callback exists yet, so this thread is the only reader. Bounded by
    // the ring's fill level, which cannot grow here (no producer is active
    // during open()).
    float scratch[256];
    while (ring_.read(scratch, sizeof(scratch) / sizeof(scratch[0])) != 0) {}
}

void AudioOut::closeLocked() {
    if (null_ != nullptr) {
        null_->stop();
        // What a run with no speaker can still say about sound: how much a device would have been given, and how loud.
        cascade::core::diagLogf(
            "audio: null output closed - %llu frames taken and thrown away, peak %.3f of full scale",
            static_cast<unsigned long long>(null_->framesTaken()), static_cast<double>(null_->peak()));
        null_.reset();
        running_ = false;
        return;
    }
    if (stream_ == nullptr) { return; }  // idempotent / close-without-open
    // Abort rather than Stop: Stop would block until the device drains its
    // queued buffers (tens of ms of already-heard audio); the stop button
    // should cut output immediately. Any samples still in the ring are
    // discarded by the next open()'s drain.
    PaError abortErr = paNoError;
    if (testCalls_ != nullptr) {
        abortErr = static_cast<PaError>(testCalls_->abort(stream_));
    } else {
        abortErr = Pa_AbortStream(static_cast<PaStream*>(stream_));
    }
    if (!abortAnswerAllowsClose(abortErr)) {
        // THE ABORT DID NOT TAKE, SO DO NOT CLOSE (crash 62DCA, 0.99.81,
        // 2026-10-25: an exit-time access violation in ucrtbase called only
        // from wdmaud.drv - the WMME driver completing a buffer - with no
        // cascade frame on the faulting thread). PortAudio's WMME backend
        // frees its WAVEHDRs in Pa_CloseStream unconditionally; if the abort
        // did not stop the device (a stalled waveOutReset), closing hands the
        // driver's own callback a freed header to write into, which is the
        // shape of that fault. A stream we could not abort is left open on
        // purpose: at process exit the operating system reclaims it, and a
        // leaked handle for the seconds until then is cheaper than a write
        // into freed memory. Never seen in the field (the fault is one
        // report and this path has not been provably hit); it is the cheap
        // guard the analysis asked for, not a reproduction.
        cascade::core::diagWarnf(
            "audio: the output stream would not abort (%s); it is left open rather than closed "
            "under a driver that may still be writing",
            Pa_GetErrorText(abortErr));
        stream_ = nullptr;
        running_ = false;
        return;
    }
    {
        // Pa_CloseStream takes the stream off PortAudio's unlocked list of
        // open streams as its first act (see sink/pa_init.hpp), while a sound
        // card may be opening or closing on another thread. NoWait, like the
        // open: ~AudioOut runs on the GUI thread at exit.
        PaStreamListGuard closeGuard(PaStreamListGuard::NoWait);
        if (testCalls_ != nullptr) {
            testCalls_->close(stream_);
        } else {
            Pa_CloseStream(static_cast<PaStream*>(stream_));
        }
    }
    stream_ = nullptr;
    running_ = false;
}

std::string AudioOut::openedDeviceName() const {
    std::unique_lock<std::mutex> lk(apiMutex_, std::try_to_lock);
    if (!lk.owns_lock()) { return std::string(); }
    return openedName_;
}

void AudioOut::refreshOpenedDeviceName(std::string& lastGood) const {
    std::unique_lock<std::mutex> lk(apiMutex_, std::try_to_lock);
    if (!lk.owns_lock() || openedName_.empty()) { return; }
    lastGood.assign(openedName_);
}

std::string AudioOut::openedHostApi() const {
    std::unique_lock<std::mutex> lk(apiMutex_, std::try_to_lock);
    if (!lk.owns_lock()) { return std::string(); }
    return openedHostApi_;
}

bool AudioOut::streamAlive() const {
    // AN OPEN IN PROGRESS IS NOT A DEAD STREAM, and answering false here would
    // be worse than useless: the audio watchdog reacts to false by opening the
    // device AGAIN, which is precisely the second concurrent waveOutOpen this
    // lock exists to prevent. So a sink that is busy being opened reports
    // alive - nothing needs doing about it, because something already is.
    std::unique_lock<std::mutex> lk(apiMutex_, std::try_to_lock);
    if (!lk.owns_lock()) { return true; }
    if (null_ != nullptr) { return true; }   // the null output never dies under the program
    if (stream_ == nullptr) { return false; }
    // The same rule for a PortAudio initialisation or termination in progress on another thread (a second sound user starting while
    // this pass asks): not a dead stream, and not a call to make now - sink/pa_init.hpp, "THE COUNT'S READERS".
    const PaCountReadGuard countGuard;
    if (!countGuard.held()) { return true; }
    return streamActiveLocked();
}

bool AudioOut::streamActiveLocked() const {
    // Pa_IsStreamActive: 1 = the callback is being called, 0 = stopped, and a
    // negative PaError when the host API cannot answer at all — which is what
    // a vanished device tends to produce. Only 1 means the user is hearing
    // anything, so every other answer is treated as dead. Cheap enough to
    // call at a polling rate: it reads stream state, it does not touch the
    // device.
    if (testCalls_ != nullptr) { return testCalls_->isActive(stream_) == 1; }
    return Pa_IsStreamActive(static_cast<PaStream*>(stream_)) == 1;
}

int recoveryDeviceIndex(int lastRequested, const std::string& lastName,
                        const std::vector<AudioDevice>& present) {
    if (lastRequested < 0) { return -1; }  // "follow the default" is the intent
    // Exact pairing first. PortAudio lists one physical device once per host
    // API, so names are NOT unique — matching on the name alone would answer
    // with whichever duplicate came first and quietly move the stream to a
    // different host API than the one that was open. If the remembered index
    // still carries the remembered name, nothing moved: reopen it as it was.
    for (const auto& d : present) {
        if (d.index == lastRequested && d.name == lastName) { return d.index; }
    }
    // The pairing is gone, so the list renumbered (or the device did move
    // host APIs). Now the name is the best handle there is.
    for (const auto& d : present) {
        if (d.name == lastName) { return d.index; }
    }
    return -1;  // the chosen device is gone; the default is the only fallback
}

int clampDeviceRow(int row, const std::vector<AudioDevice>& present) {
    const int n = static_cast<int>(present.size());
    if (n == 0) {
        return -1;  // the combo's "No audio output devices" branch
    }
    if (row >= 0 && row < n) {
        return row;  // still valid: a selection that works is never moved
    }
    // Out of range: the list shrank under a remembered row (or nothing has
    // been chosen yet). Prefer the default device's row; LAST match wins, as
    // the panel's own default-seeking loop has always done.
    int fallback = 0;
    for (int i = 0; i < n; ++i) {
        if (present[static_cast<std::size_t>(i)].isDefault) {
            fallback = i;
        }
    }
    return fallback;
}

std::size_t AudioOut::write(const float* samples, std::size_t n) {
    // SpscRing::write already caps at free space and never blocks; the
    // accepted count is the whole contract.
    return ring_.write(samples, n);
}

std::size_t AudioOut::writeStereo(const float* interleaved, std::size_t frames) {
    // Whole frames only. freeSpace() is conservative for the producer (it can
    // under-report while the callback is mid-read, never over-report), so
    // capping here cannot make ring_.write split the last frame — which would
    // swap L and R for the rest of the session.
    const std::size_t roomFrames = ring_.freeSpace() / 2;
    if (frames > roomFrames) { frames = roomFrames; }
    if (frames == 0) { return 0; }
    return ring_.write(interleaved, frames * 2) / 2;
}

void AudioOut::setRoute(int route) {
    route_.store(route >= kRouteBoth && route <= kRouteNone ? route : kRouteBoth, std::memory_order_relaxed);
}

void AudioOut::setSilenced(bool silenced) { silenced_.store(silenced, std::memory_order_relaxed); }

void AudioOut::setVolume(float v01) {
    // Negated comparison so NaN (which fails every ordering test) lands on
    // the silent side instead of poisoning every output sample.
    if (!(v01 >= 0.0f)) { v01 = 0.0f; }
    if (v01 > 1.0f) { v01 = 1.0f; }
    volume_.store(v01, std::memory_order_relaxed);
}

std::size_t AudioOut::pullBlock(void* self, float* dst, std::size_t frames) {
    auto* ao = static_cast<AudioOut*>(self);
    // THE CALLBACK'S OWN TIMING (takeCallbackStats): this thread is the only writer of the maxima, so a plain load-compare-store is enough.
    {
        const std::int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch()).count();
        const std::int64_t lastNs = ao->lastCallbackNs_.exchange(nowNs, std::memory_order_relaxed);
        if (lastNs > 0 && nowNs > lastNs) {
            const std::uint64_t gapUs = static_cast<std::uint64_t>((nowNs - lastNs) / 1000);
            if (gapUs > ao->cbLongestGapUs_.load(std::memory_order_relaxed)) { ao->cbLongestGapUs_.store(gapUs, std::memory_order_relaxed); }
        }
        ao->cbCount_.fetch_add(1, std::memory_order_relaxed);
        ao->cbFrames_.fetch_add(frames, std::memory_order_relaxed);
        if (frames > ao->cbLargestRequest_.load(std::memory_order_relaxed)) { ao->cbLargestRequest_.store(frames, std::memory_order_relaxed); }
    }
    // The device buffer holds frames * channels interleaved floats; the ring
    // already stores them in that exact order, so this stays one flat read.
    const std::size_t chan =
        static_cast<std::size_t>(ao->channels_.load(std::memory_order_relaxed) == 2 ? 2 : 1);
    const std::size_t n = frames * chan;

    if (ao->trimPending_.exchange(false, std::memory_order_acq_rel)) {
        // Only this callback consumes the ring. Drop complete stereo frames
        // from the OLD end, retaining at most the new lead plus the matcher's
        // margin. A fixed stack buffer keeps the realtime path allocation-free;
        // the ring bounds this loop even if the producer is writing at once.
        const std::size_t target =
            (ao->leadFrames_.load(std::memory_order_relaxed) + kTargetMarginFrames) * chan;
        const std::size_t queued = ao->ring_.size();
        std::size_t discard = queued > target ? queued - target : 0;
        discard -= discard % chan;
        if (discard != 0) {
            float scratch[256];
            while (discard != 0) {
                const std::size_t take = std::min(discard, sizeof(scratch) / sizeof(scratch[0]));
                const std::size_t got = ao->ring_.read(scratch, take);
                if (got == 0) { break; }
                discard -= got;
            }
            ao->primed_.store(false, std::memory_order_relaxed);
        }
    }

    if (!ao->primed_.load(std::memory_order_relaxed)) {
        // Charged as a priming callback whether or not this is the one that
        // crosses the threshold — the count is "how many callbacks ran while
        // building the lead", and the last of them is one of those too.
        ao->primingCallbacks_.fetch_add(1, std::memory_order_relaxed);
        // THE LEAD IS READ HERE, on every unprimed block, from the atomic the
        // window's once-a-minute poll writes (setLeadFrames): the callback never
        // sees a half-written value and never waits for one. It is a runtime
        // value since 0.99.73 - a computer that cannot keep up at 120 ms is
        // given more, and this is where the sink starts to honour it.
        const std::size_t lead = ao->leadFrames_.load(std::memory_order_relaxed);
        if (ao->ring_.size() < lead * chan) {
            // Still short of the lead: silence, and NOT an underrun — nothing
            // has failed to arrive, because playback was never promised yet.
            std::memset(dst, 0, n * sizeof(float));
            return 0;
        }
        // The lead is there. Latch primed and fall through into the same
        // real read below — the ring already holds the prime PLUS whatever
        // this callback is about to take, so the callback that crosses the
        // threshold is the first one that actually plays.
        ao->primed_.store(true, std::memory_order_relaxed);
    }

    // Read straight into the device buffer, then scale in place — one pass,
    // no intermediate storage, nothing the realtime thread must wait on. The
    // same `vol` multiplies every sample, so both channels are scaled
    // identically by construction.
    const std::size_t got = ao->ring_.read(dst, n);
    const float vol = ao->volume_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < got; ++i) { dst[i] *= vol; }
    // THE ROUTE AND THE SOLO SILENCE (setRoute / setSilenced): a gain per channel that moves toward its target one fixed step a frame, so a switch is
    // a 10 ms ramp. The common case (both channels, not silenced, gains already at 1) takes the first branch and costs two compares.
    {
        const int route = ao->route_.load(std::memory_order_relaxed);
        const bool silenced = ao->silenced_.load(std::memory_order_relaxed);
        float targetL = 1.0f;
        float targetR = 1.0f;
        if (chan == 2) {
            if (route == kRouteRight || route == kRouteNone) { targetL = 0.0f; }
            if (route == kRouteLeft || route == kRouteNone) { targetR = 0.0f; }
        } else if (route == kRouteNone) {
            targetL = 0.0f;
            targetR = 0.0f;
        }
        if (silenced) {
            targetL = 0.0f;
            targetR = 0.0f;
        }
        if (targetL != 1.0f || targetR != 1.0f || ao->routeGainL_ != 1.0f || ao->routeGainR_ != 1.0f) {
            constexpr float kStep = 1.0f / static_cast<float>(kRouteRampFrames);
            const auto toward = [kStep](float cur, float target) {
                return cur < target ? std::min(target, cur + kStep) : std::max(target, cur - kStep);
            };
            float gl = ao->routeGainL_;
            float gr = ao->routeGainR_;
            if (chan == 2) {
                for (std::size_t f = 0; f + 1 < got; f += 2) {
                    gl = toward(gl, targetL);
                    gr = toward(gr, targetR);
                    dst[f] *= gl;
                    dst[f + 1] *= gr;
                }
            } else {
                for (std::size_t f = 0; f < got; ++f) {
                    gl = toward(gl, targetL);
                    dst[f] *= gl;
                }
                gr = gl;
            }
            ao->routeGainL_ = gl;
            ao->routeGainR_ = gr;
        }
    }
    if (got < n) {
        // Starved: the device buffer beyond `got` is whatever the host left
        // there (often the previous period — an audible stutter-loop).
        // Silence it and count ONE underrun event for this callback; the
        // event count is what buffer-health UI wants, not a sample count.
        // A got == n == 0 call never reaches here: a zero-length request
        // cannot starve.
        std::memset(dst + got, 0, (n - got) * sizeof(float));
        ao->underruns_.fetch_add(1, std::memory_order_relaxed);
        // Drop back to unprimed rather than keep riding a ring that just ran
        // dry: the next callback plays silence until the lead rebuilds, which
        // trades one short gap for what would otherwise be a stutter of many
        // small starvations while the producer catches up one block at a
        // time.
        ao->primed_.store(false, std::memory_order_relaxed);
    }
    return got;
}

std::size_t AudioOut::ringFrames() const {
    const std::size_t chan = static_cast<std::size_t>(channels() == 2 ? 2 : 1);
    return ring_.size() / chan;
}

std::size_t AudioOut::ringCapacityFrames() const {
    const std::size_t chan = static_cast<std::size_t>(channels() == 2 ? 2 : 1);
    return ring_.capacity() / chan;
}

void AudioOut::setLeadFrames(std::size_t frames) {
    // Never below today's 120 ms (a smaller lead is the stutter the whole feature
    // exists to avoid) and never above what the ring can hold with the matcher's
    // margin and headroom to spare (kMaxLeadFrames, 960 ms). Called from the
    // window's thread, never the callback: one relaxed store.
    if (frames < kPrimeFrames) { frames = kPrimeFrames; }
    if (frames > kMaxLeadFrames) { frames = kMaxLeadFrames; }
    const std::size_t before = leadFrames_.exchange(frames, std::memory_order_relaxed);
    if (frames < before) { trimPending_.store(true, std::memory_order_release); }
}

bool validAudioBufferSetting(int ms) {
    if (ms == 0) { return true; }   // AUTOMATIC
    for (const int step : kAudioLeadStepsMs) {
        if (ms == step) { return true; }
    }
    return false;
}

int nextAudioLead(std::uint64_t underrunsLastMinute, int currentLeadMs, int configuredMs) {
    // A fixed setting never steps, whatever the minute was.
    if (configuredMs != 0) { return currentLeadMs; }
    // Fewer than three is a stutter, not a computer that fell behind. The way
    // down is not here: one bad-enough minute raises, and only a quarter hour
    // of quiet ones lowers (audioLeadAfterQuietMinutes below).
    if (underrunsLastMinute < static_cast<std::uint64_t>(kAudioLeadStarvedPerMinute)) {
        return currentLeadMs;
    }
    // One rung up, the first above where the lead is now. At (or above) the top
    // there is none, and the lead is left exactly as it is.
    for (const int step : kAudioLeadStepsMs) {
        if (step > currentLeadMs) { return step; }
    }
    return currentLeadMs;
}

int audioLeadAfterQuietMinutes(int quietMinutes, int currentLeadMs, int configuredMs) {
    // A fixed setting never steps, down included.
    if (configuredMs != 0) { return currentLeadMs; }
    if (quietMinutes < kAudioLeadQuietMinutesToStepDown) { return currentLeadMs; }
    // One rung down, the highest below where the lead is now. At (or below)
    // the 120 ms start there is none, and the lead is left exactly as it is.
    int down = currentLeadMs;
    for (const int step : kAudioLeadStepsMs) {
        if (step < currentLeadMs) { down = step; }
    }
    return down;
}

}  // namespace cascade::sink
