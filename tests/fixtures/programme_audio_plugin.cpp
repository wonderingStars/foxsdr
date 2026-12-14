// A DAB-shaped plugin: I/Q decoder, its own preset, and decoded PCM output.
// The real AppWindow must let this programme survive its default carrier mute.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "plugin_abi.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

namespace {
// MU1 (0.99.120): two switches for the runs that need a decoder that HOLDS the receiver's sound and plays none, or one the DSP thread cannot keep
// up with. Both are off unless the environment names them, so every existing test sees the fixture it always saw.
//   FOXSDR_PROGRAMME_FIXTURE_SILENT=1     starts with nothing to play (a DAB radio with no ensemble): its preset still silences the receiver
//   FOXSDR_PROGRAMME_FIXTURE_BURN_US=<n>  process() spends n microseconds of the DSP thread's time on every block (the runner then sheds it)
// MU2 (0.99.120): a third, read when the host asks what the module is:
//   FOXSDR_PROGRAMME_FIXTURE_DATA_ONLY=1  the module declares no CASCADE_CAP_AUDIO_OUT (and calls itself "Data Decoder Fixture"): an I/Q decoder with a preset and
//                                         nothing to play, as ADS-B or AIS are. The receiver is silenced on its preset all the same.
bool startsPlaying() {
    const char* v = std::getenv("FOXSDR_PROGRAMME_FIXTURE_SILENT");
    return !(v != nullptr && v[0] == '1');
}
long burnUs() {
    const char* v = std::getenv("FOXSDR_PROGRAMME_FIXTURE_BURN_US");
    return v != nullptr ? std::atol(v) : 0L;
}
std::atomic<bool> g_play{startsPlaying()};
struct Instance { std::uint64_t frame = 0; };
void* create(double, double) { return new (std::nothrow) Instance(); }
void process(void*, const float*, size_t) {
    static const long us = burnUs();
    if (us <= 0) { return; }
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) {}
}
int32_t text(void*, char*, size_t) { return 0; }
void destroy(void* h) { delete static_cast<Instance*>(h); }
int32_t active(void*) { return g_play.load() ? 1 : 0; }
int32_t pull(void* h, float* pcm, size_t frames) {
    auto* s = static_cast<Instance*>(h);
    for (size_t i = 0; i < frames; ++i) {
        pcm[i] = 0.5f * static_cast<float>(std::sin(6.2831853071795864769 * 1000.0 *
                                                 static_cast<double>(s->frame++) / 48000.0));
    }
    return static_cast<int32_t>(frames);
}
uint32_t presetCount() { return 1u; }
int32_t presetGet(uint32_t i, CascadePreset* p) {
    if (i != 0u || p == nullptr) { return 0; }
    std::memset(p, 0, sizeof(*p));
    p->structSize = static_cast<uint32_t>(sizeof(*p));
    std::strcpy(p->label, "Programme 12B");
    p->frequencyHz = 225648000.0;
    p->demodMode = CASCADE_DEMOD_RAW;
    p->sampleRateHz = 1000000.0;
    p->flags = CASCADE_PRESET_DEVICE_CENTRE;
    return 1;
}
const CascadeIqDecoderApi kIq = {
    sizeof(CascadeIqDecoderApi), 0.0, 0.0, &create, &process, nullptr, &text, &destroy};
const CascadeAudioOutApi kAudio = {sizeof(CascadeAudioOutApi), 48000u, 1u, &pull, &active};
const CascadePresetApi kPreset = {sizeof(CascadePresetApi), &presetCount, &presetGet};
const CascadeCapabilityEntry kCaps[] = {
    {CASCADE_CAP_IQ_DECODER, sizeof(kIq), &kIq},
    {CASCADE_CAP_AUDIO_OUT, sizeof(kAudio), &kAudio},
    {CASCADE_CAP_PRESET, sizeof(kPreset), &kPreset},
};
const CascadePluginDesc kDesc = {
    sizeof(CascadePluginDesc), CASCADE_PLUGIN_ABI_VERSION, "Programme Audio Fixture", "1.0.0",
    "FoxSDR tests", "PolyForm-Noncommercial-1.0.0",
    CASCADE_CAP_IQ_DECODER | CASCADE_CAP_AUDIO_OUT | CASCADE_CAP_PRESET, 3u, kCaps};
// ...the same module without its sound (lane MU2): a data decoder
const CascadeCapabilityEntry kDataCaps[] = {
    {CASCADE_CAP_IQ_DECODER, sizeof(kIq), &kIq},
    {CASCADE_CAP_PRESET, sizeof(kPreset), &kPreset},
};
const CascadePluginDesc kDataDesc = {
    sizeof(CascadePluginDesc), CASCADE_PLUGIN_ABI_VERSION, "Data Decoder Fixture", "1.0.0",
    "FoxSDR tests", "PolyForm-Noncommercial-1.0.0",
    CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PRESET, 2u, kDataCaps};
bool dataOnly() {
    const char* v = std::getenv("FOXSDR_PROGRAMME_FIXTURE_DATA_ONLY");
    return v != nullptr && v[0] == '1';
}
}
extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t abi) {
    if (abi != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return dataOnly() ? &kDataDesc : &kDesc;
}
extern "C" CASCADE_PLUGIN_EXPORT void programme_fixture_play(int on) { g_play.store(on != 0); }
