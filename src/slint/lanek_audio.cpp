// lanek_audio.cpp - see lanek_audio.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "lanek_audio.hpp"

#include "sink/audio_silence.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <alsa/asoundlib.h>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#include <sapi.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "sapi.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace foxsdr::slintlanek {

namespace acc = cascade::core::access;

#if defined(_WIN32)
// THE WINDOW NEVER WAITS LONG FOR THE SOUND SYSTEM. waveOutOpen has been seen not to return (the 0.96.4 field hang, core/audio_open.hpp), and start() runs on the window thread: so the open, and the
// close, run on threads of their own that share nothing with the ToneOut but the answer. start() waits a quarter of a second for that answer, which an output that works gives well inside; past it the
// tone counts as running with nothing to write to, and feed() takes the answer on the tick it has come. What is left on the window thread is waveOutWrite, which only queues a block.
namespace {
constexpr int kToneRate = 22050;
constexpr int kToneBlockFrames = kToneRate / 20;   // 50 ms
constexpr int kToneBlocks = 4;
constexpr std::chrono::milliseconds kToneOpenWait{250};

std::function<unsigned()> g_openForTest;

// An opened output and its blocks. On the heap and moved whole, so the addresses the sound system was given stay good until it is closed.
struct ToneDevice {
    HWAVEOUT dev = nullptr;
    std::array<WAVEHDR, kToneBlocks> hdr{};
    std::array<std::vector<short>, kToneBlocks> pcm;
};

// One open in progress: what the thread that opens and the window both hold.
struct ToneOpening {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    bool abandoned = false;   // the tone was switched off before the answer: whoever opened it closes it
    bool hooked = false;      // the test seam answered: no sound call was made, and none is to be
    MMRESULT result = MMSYSERR_NOERROR;
    std::unique_ptr<ToneDevice> device;
};

void shutToneDevice(ToneDevice& d) {
    if (d.dev == nullptr) { return; }
    waveOutReset(d.dev);
    for (auto& h : d.hdr) { waveOutUnprepareHeader(d.dev, &h, sizeof(h)); }
    waveOutClose(d.dev);
    d.dev = nullptr;
}

void shutToneDeviceLater(std::unique_ptr<ToneDevice> d) {
    if (!d || d->dev == nullptr) { return; }
    std::thread([held = std::move(d)] { shutToneDevice(*held); }).detach();
}

// The opening thread's whole work.
void openTone(const std::shared_ptr<ToneOpening>& o, const std::function<unsigned()>& standIn) {
    auto device = std::make_unique<ToneDevice>();
    MMRESULT result = MMSYSERR_NOERROR;
    if (standIn) {
        result = static_cast<MMRESULT>(standIn());
    } else {
        WAVEFORMATEX f{};
        f.wFormatTag = WAVE_FORMAT_PCM;
        f.nChannels = 2;
        f.nSamplesPerSec = kToneRate;
        f.wBitsPerSample = 16;
        f.nBlockAlign = static_cast<WORD>(f.nChannels * f.wBitsPerSample / 8);
        f.nAvgBytesPerSec = f.nSamplesPerSec * f.nBlockAlign;
        result = waveOutOpen(&device->dev, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL);
        if (result != MMSYSERR_NOERROR) {
            device->dev = nullptr;
        } else {
            for (int i = 0; i < kToneBlocks; ++i) {
                auto& block = device->pcm[static_cast<std::size_t>(i)];
                block.assign(static_cast<std::size_t>(kToneBlockFrames) * 2, 0);
                WAVEHDR& h = device->hdr[static_cast<std::size_t>(i)];
                h.lpData = reinterpret_cast<LPSTR>(block.data());
                h.dwBufferLength = static_cast<DWORD>(block.size() * sizeof(short));
                waveOutPrepareHeader(device->dev, &h, sizeof(h));
                h.dwFlags |= WHDR_DONE;   // free: the first feed() fills it
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(o->m);
        o->done = true;
        o->result = result;
        o->hooked = static_cast<bool>(standIn);
        if (!o->abandoned) { o->device = std::move(device); }
    }
    o->cv.notify_all();
    if (device) { shutToneDevice(*device); }   // nobody wants it any more
}
}  // namespace

struct ToneOut::Impl {
    std::shared_ptr<ToneOpening> opening;   // an open whose answer has not been taken
    std::unique_ptr<ToneDevice> device;
    acc::ToneRenderer renderer{static_cast<float>(kToneRate)};
    std::vector<float> scratch;
    std::string error;
    Failure failure;
    bool open = false;     // running: with a device, with none (silent) or with the answer still to come
    bool silent = false;   // open with no device (sink/audio_silence.hpp)

    // Takes the answer of the open in progress if it is there within `wait`.
    void takeAnswer(std::chrono::milliseconds wait) {
        if (!opening) { return; }
        std::unique_lock<std::mutex> lock(opening->m);
        if (!opening->cv.wait_for(lock, wait, [this] { return opening->done; })) { return; }
        const MMRESULT result = opening->result;
        const bool hooked = opening->hooked;
        std::unique_ptr<ToneDevice> got = std::move(opening->device);
        lock.unlock();
        opening.reset();
        if (result != MMSYSERR_NOERROR) {
            error = "no sound output could be opened";
            failure = Failure{Api::Mme, result == MMSYSERR_ALLOCATED ? Reason::Busy
                                        : (result == WAVERR_BADFORMAT ? Reason::Format
                                           : (result == MMSYSERR_NODRIVER || result == MMSYSERR_BADDEVICEID ? Reason::NoDevice : Reason::Other))};
            open = false;
            return;
        }
        if (hooked) {
            silent = true;
            return;
        }
        scratch.assign(static_cast<std::size_t>(kToneBlockFrames) * 2, 0.0f);
        device = std::move(got);
    }
};

void ToneOut::setOpenForTest(std::function<unsigned()> open) { g_openForTest = std::move(open); }

ToneOut::ToneOut() : p_(std::make_unique<Impl>()) {}
ToneOut::~ToneOut() { stop(); }

bool ToneOut::start() {
    Impl& I = *p_;
    if (I.open) { return true; }
    if (!g_openForTest && cascade::sink::nullAudioRequested()) {
        I.silent = true;
        I.open = true;
        return true;
    }
    if (I.opening) {
        // An open that was switched off before it answered. Still unanswered: it is wanted again, and no second one is made. Answered since: its thread has closed it.
        bool spent = false;
        {
            std::lock_guard<std::mutex> lock(I.opening->m);
            spent = I.opening->done;
            I.opening->abandoned = false;
        }
        if (spent) { I.opening.reset(); }
    }
    if (!I.opening) {
        I.opening = std::make_shared<ToneOpening>();
        std::thread([o = I.opening, standIn = g_openForTest] { openTone(o, standIn); }).detach();
    }
    I.open = true;
    I.takeAnswer(kToneOpenWait);
    return I.open;
}

void ToneOut::stop() {
    Impl& I = *p_;
    if (I.opening) {
        bool answered = false;
        std::unique_ptr<ToneDevice> late;
        {
            std::lock_guard<std::mutex> lock(I.opening->m);
            answered = I.opening->done;
            if (answered) {
                late = std::move(I.opening->device);
            } else {
                I.opening->abandoned = true;
            }
        }
        if (answered) {
            I.opening.reset();
            shutToneDeviceLater(std::move(late));
        }
    }
    shutToneDeviceLater(std::move(I.device));
    I.silent = false;
    I.open = false;
}

bool ToneOut::running() const { return p_->open; }
bool ToneOut::nullOutput() const { return p_->open && p_->silent; }
const std::string& ToneOut::lastError() const { return p_->error; }
const ToneOut::Failure& ToneOut::lastFailure() const { return p_->failure; }

void ToneOut::feed(const acc::ToneParams& params) {
    Impl& I = *p_;
    if (!I.open) { return; }
    I.takeAnswer(std::chrono::milliseconds{0});   // an answer that came late; a refusal leaves running() false, which the window's tick reads
    if (!I.open || !I.device) { return; }
    for (auto& h : I.device->hdr) {
        if ((h.dwFlags & WHDR_DONE) == 0) { continue; }
        I.renderer.render(params, static_cast<std::size_t>(kToneBlockFrames), I.scratch.data());
        short* out = reinterpret_cast<short*>(h.lpData);
        for (std::size_t i = 0; i < I.scratch.size(); ++i) {
            float v = I.scratch[i];
            v = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
            out[i] = static_cast<short>(v * 32000.0f);
        }
        h.dwFlags &= ~static_cast<DWORD>(WHDR_DONE);
        waveOutWrite(I.device->dev, &h, sizeof(h));
    }
}

namespace {
class SapiDeviceSpeaker : public acc::Speaker {
public:
    SapiDeviceSpeaker() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        inited_ = SUCCEEDED(hr);   // S_FALSE: already done on this thread; RPC_E_CHANGED_MODE: another mode, still usable
        if (FAILED(CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_ISpVoice, reinterpret_cast<void**>(&voice_)))) { voice_ = nullptr; }
    }
    ~SapiDeviceSpeaker() override {
        if (voice_ != nullptr) { voice_->Release(); }
        if (inited_) { CoUninitialize(); }
    }
    bool ok() const { return voice_ != nullptr; }
    bool speak(const std::string& utf8, bool interrupt) override {
        if (voice_ == nullptr || utf8.empty()) { return false; }
        const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        if (n <= 0) { return false; }
        std::wstring w(static_cast<std::size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
        const DWORD flags = SPF_ASYNC | SPF_IS_NOT_XML | (interrupt ? SPF_PURGEBEFORESPEAK : 0);
        return SUCCEEDED(voice_->Speak(w.c_str(), flags, nullptr));
    }
    void stop() override { if (voice_ != nullptr) { voice_->Speak(L"", SPF_ASYNC | SPF_PURGEBEFORESPEAK | SPF_IS_NOT_XML, nullptr); } }
    std::string name() const override { return "sapi-default-output"; }

private:
    ISpVoice* voice_ = nullptr;
    bool inited_ = false;
};
}  // namespace

std::unique_ptr<acc::Speaker> makeDeviceSpeaker() {
    if (cascade::sink::nullAudioRequested()) { return std::make_unique<acc::RecordingSpeaker>(); }   // nobody hears it
    auto s = std::make_unique<SapiDeviceSpeaker>();
    if (!s->ok()) { return nullptr; }
    return s;
}
#elif defined(__linux__)
void ToneOut::setOpenForTest(std::function<unsigned()>) {}
// ALSA, as the engine's own sound output reaches it: the PCM named by FOXSDR_ALSA_DEVICE (a test names a file-writing one), else "default" (PulseAudio, PipeWire and dmix all answer to it).
// Non-blocking, no thread of its own: each tick writes the blocks the device has room for.
struct ToneOut::Impl {
    static constexpr unsigned kRate = 22050;
    static constexpr snd_pcm_uframes_t kBlockFrames = kRate / 20;   // 50 ms
    static constexpr int kBlocks = 4;
    snd_pcm_t* pcm = nullptr;
    acc::ToneRenderer renderer{static_cast<float>(kRate)};
    std::vector<float> scratch;
    std::vector<short> pcmOut;
    std::string error;
    Failure failure;
    bool open = false;
    bool silent = false;   // open with no device (sink/audio_silence.hpp)
};

ToneOut::ToneOut() : p_(std::make_unique<Impl>()) {}
ToneOut::~ToneOut() { stop(); }

bool ToneOut::start() {
    Impl& I = *p_;
    if (I.open) { return true; }
    if (cascade::sink::nullAudioRequested()) {
        I.silent = true;
        I.open = true;
        return true;
    }
    const char* env = std::getenv("FOXSDR_ALSA_DEVICE");
    const std::string device = (env != nullptr && env[0] != '\0') ? env : "default";
    int rc = snd_pcm_open(&I.pcm, device.c_str(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
    if (rc < 0) {
        I.error = std::string("no sound output could be opened: ") + snd_strerror(rc);
        I.pcm = nullptr;
        I.failure = Failure{Api::Alsa, rc == -EBUSY ? Reason::Busy : ((rc == -ENOENT || rc == -ENODEV) ? Reason::NoDevice : Reason::Other)};
        return false;
    }
    rc = snd_pcm_set_params(I.pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, Impl::kRate, 1 /* let ALSA resample */, 200000 /* us of buffer */);
    if (rc < 0) {
        I.error = std::string("the sound output refused 22.05 kHz stereo: ") + snd_strerror(rc);
        I.failure = Failure{Api::Alsa, Reason::Format};
        snd_pcm_close(I.pcm);
        I.pcm = nullptr;
        return false;
    }
    I.scratch.assign(static_cast<std::size_t>(Impl::kBlockFrames) * 2, 0.0f);
    I.pcmOut.assign(static_cast<std::size_t>(Impl::kBlockFrames) * 2, 0);
    I.open = true;
    return true;
}

void ToneOut::stop() {
    Impl& I = *p_;
    if (!I.open) { return; }
    if (I.silent) {
        I.silent = false;
        I.open = false;
        return;
    }
    snd_pcm_drop(I.pcm);
    snd_pcm_close(I.pcm);
    I.pcm = nullptr;
    I.open = false;
}

bool ToneOut::running() const { return p_->open; }
bool ToneOut::nullOutput() const { return p_->open && p_->silent; }
const std::string& ToneOut::lastError() const { return p_->error; }
const ToneOut::Failure& ToneOut::lastFailure() const { return p_->failure; }

void ToneOut::feed(const acc::ToneParams& params) {
    Impl& I = *p_;
    if (!I.open || I.silent) { return; }
    for (int block = 0; block < Impl::kBlocks; ++block) {
        const snd_pcm_sframes_t room = snd_pcm_avail_update(I.pcm);
        if (room == -EPIPE) { snd_pcm_prepare(I.pcm); continue; }   // an underrun: the tick was late; start the stream again
        if (room < static_cast<snd_pcm_sframes_t>(Impl::kBlockFrames)) { return; }   // the device is full (or the call failed): the next tick
        I.renderer.render(params, static_cast<std::size_t>(Impl::kBlockFrames), I.scratch.data());
        for (std::size_t i = 0; i < I.scratch.size(); ++i) {
            float v = I.scratch[i];
            v = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
            I.pcmOut[i] = static_cast<short>(v * 32000.0f);
        }
        const snd_pcm_sframes_t wrote = snd_pcm_writei(I.pcm, I.pcmOut.data(), Impl::kBlockFrames);
        if (wrote == -EPIPE || wrote == -ESTRPIPE) { snd_pcm_prepare(I.pcm); }
        else if (wrote < 0) {
            I.error = std::string("the sound output failed: ") + snd_strerror(static_cast<int>(wrote));
            I.failure = Failure{Api::Alsa, Reason::Host};   // a stream that died while it played
            stop();   // the device is closed, so running() is false and the window tells the person (lanek_publish.cpp tick)
            return;
        }
    }
}

std::unique_ptr<acc::Speaker> makeDeviceSpeaker() { return nullptr; }   // no speech engine is part of this build; the tone above is the sound path
#else
void ToneOut::setOpenForTest(std::function<unsigned()>) {}
struct ToneOut::Impl { std::string error = "no sound output on this platform"; Failure failure; };
ToneOut::ToneOut() : p_(std::make_unique<Impl>()) {}
ToneOut::~ToneOut() = default;
bool ToneOut::start() { return false; }
void ToneOut::stop() {}
bool ToneOut::running() const { return false; }
bool ToneOut::nullOutput() const { return false; }
void ToneOut::feed(const acc::ToneParams&) {}
const std::string& ToneOut::lastError() const { return p_->error; }
const ToneOut::Failure& ToneOut::lastFailure() const { return p_->failure; }
std::unique_ptr<acc::Speaker> makeDeviceSpeaker() { return nullptr; }
#endif

}  // namespace foxsdr::slintlanek
