// A real module in a real AppWindow, on its own preset with the default I/Q
// mute. Measure the finished audio rather than just the plugin's claim.
//
// CONVERTED (stub campaign B9, PLUGIN-ROW-KEYS' pending list; master's test unedited except as the reasons below say). It was master's own test of
// master's AppWindow: it reached the pipeline, the plugin host, the mute decision and the preset through `a.pipeline_`, `a.pluginHost_`,
// `a.applyPluginPreset` and the rest - fields this branch's window does not have, because the engine owns them (the window's only door is the table).
// The house pattern (tests/test_audio_lead_app.cpp): th::engine(a) through AppWindowTestAccess, and tests/pass_seam.hpp for every call that must
// run on the pass thread - so the test is registered again as _stepped, and the same assertions run against the pass on its own thread.
//   * rescanPlugins, startReceiver, stopReceiver, updateAudioMute, setPluginMutes, applyPluginPreset and pluginMutes are Engine members now;
//   * the saved overrides are read as the window reads them: the engine hands its half of the config over (publishConfig), the window's copy is
//     currentConfig();
//   * `currentDiagContext().audio.mutedByPlugin` - the window's builder of the diagnostics block - is Engine::refreshDiagContext, which renders the
//     block a crash or a hang report prints (core::diagContextBlock): the same fact, asked for the way a report reads it ("muted: ... a decoder
//     plugin"), after the engine has rendered it. Whether the preset lines (de-emphasis, an explicit rate request, keep-tuned-on-start) the test's
//     fixture rides on are in the engine's applyPluginPreset is held by the line-for-line comparison in docs/engine-stage4.md 6.22 (B9).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/config.hpp"
#include "core/diag_report.hpp"
#include "core/package_identity.hpp"
#include "core/plugin_run.hpp"
#include "gui/app_window.hpp"
#include "gui/tuning_reads.hpp"
#include "net/web_server.hpp"
#include "test_host.hpp"
#include "pass_seam.hpp"
#include "test_check.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace cc = cascade::core;
namespace cascade::gui {
struct AppWindowTestAccess {
    static cascade::engine::Engine& eng(AppWindow& a) { return th::engine(a); }
    static void scan(AppWindow& a) { passseam::on(eng(a), [&] { eng(a).rescanPlugins(); }); }
    static void start(AppWindow& a) { passseam::on(eng(a), [&] { eng(a).startReceiver(); }); }
    static void stop(AppWindow& a) { passseam::on(eng(a), [&] { eng(a).stopReceiver("test"); }); }
    // The audio mute, which a frame decides after its look and before it draws.
    static void frame(AppWindow& a) { passseam::mute(eng(a), [&] { eng(a).updateAudioMute(); }); }
    static void userMute(AppWindow& a, bool muted) {
        passseam::on(eng(a), [&] { eng(a).userMuted_ = muted; });
        frame(a);
    }
    static const std::vector<cc::LoadedPlugin>& plugins(AppWindow& a) { return eng(a).pluginHost_.plugins(); }
    static bool autoMute(AppWindow& a, const cc::LoadedPlugin& p) {
        return passseam::read<bool>(eng(a), [&] { return eng(a).pluginMutes(p); });
    }
    static void preset(AppWindow& a, const cc::LoadedPlugin& p, const CascadePreset& ps) {
        passseam::on(eng(a), [&] { eng(a).applyPluginPreset(p, ps); });
    }
    static cc::Pipeline& pipeline(AppWindow& a) { return eng(a).pipeline_; }
    // What the window reads: the engine publishes (lists too) and the window takes the state.
    static FoxReceiverState look(AppWindow& a) {
        passseam::pass(eng(a), [&] {
            eng(a).pumpFrameBegin();
            eng(a).pumpInputs();
            eng(a).pumpPlugins();
            (void)eng(a).pumpPublish();
        });
        a.statusLines_ = eng(a).statusText();
        a.refreshUiState();
        return a.uiState_;
    }
    static std::string banner(AppWindow& a, bool& playing) {
        (void)look(a);
        return a.muteBannerWords(playing);
    }
    // The module files the banner's Stop key acts on (lane MU1).
    // Who holds the sound, by kind, as the window reads the state and the two facts (lane MU2).
    static cascade::gui::MuteHolders holders(AppWindow& a) {
        (void)look(a);
        return a.muteHoldersNow();
    }
    static std::string bannerKeys(AppWindow& a) {
        (void)look(a);
        return a.muteBannerKeys();
    }
    // The engine's verdict on decoders denied part of the stream (fact.plugin.starved), set as the watch would: "<module file><TAB><name>" a line.
    static void starve(AppWindow& a, const std::string& lines) {
        passseam::on(eng(a), [&] { eng(a).iqLossText_ = lines; });
    }
    static void tune(AppWindow& a, double hz) {
        passseam::on(eng(a), [&] { (void)eng(a).applyCommand(cc::cmd::makeNum(FOXAPI_OP_SET_FREQUENCY, hz)); });
        frame(a);
    }
    // The web page's status document, as the server would send it now.
    static std::string webJson(AppWindow& a) {
        return passseam::read<std::string>(eng(a), [&] {
            return cascade::net::statusJson(eng(a).webStatusNow(), [](std::size_t) { return false; });
        });
    }
    static bool hasMuteDecision(AppWindow& a) {
        return passseam::read<bool>(eng(a), [&] { return !eng(a).mutedBy_.empty(); });
    }
    static std::string muteSubject(AppWindow& a) {
        return passseam::read<std::string>(eng(a), [&] { return eng(a).muteSubjectText(); });
    }
    // What a crash or a hang report would say the audio is muted by: the engine renders the diagnostics block, and the block says who.
    static bool diagMuted(AppWindow& a) {
        passseam::on(eng(a), [&] { eng(a).refreshDiagContext(); });
        return cc::diagContextBlock().find("a decoder plugin") != std::string::npos;
    }
    static void overrideMute(AppWindow& a, const cc::LoadedPlugin& p, bool on) {
        passseam::on(eng(a), [&] { eng(a).setPluginMutes(p, on); });
    }
    static cc::AppConfig config(AppWindow& a) {
        passseam::on(eng(a), [&] { eng(a).publishConfig(); });
        return th::currentConfig(a);
    }
};
}
using Access = cascade::gui::AppWindowTestAccess;

namespace {
void env(const char* key, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(key, value.c_str());
    ::SetEnvironmentVariableA(key, value.c_str());
#else
    setenv(key, value.c_str(), 1);
#endif
}
bool advance(cascade::gui::AppWindow& app, std::uint64_t frames) {
    auto& p = Access::pipeline(app);
    const auto before = p.audioSamplesProduced();
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < end) {
        Access::frame(app);
        if (p.audioSamplesProduced() - before >= frames) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}
double amplitude(const std::vector<float>& pcm) {
    double re = 0.0, im = 0.0;
    for (size_t i = 0; i < pcm.size(); ++i) {
        const double phase = 6.2831853071795864769 * 1000.0 * static_cast<double>(i) / 48000.0;
        re += pcm[i] * std::cos(phase);
        im += pcm[i] * std::sin(phase);
    }
    return 2.0 * std::hypot(re, im) / static_cast<double>(pcm.size());
}
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // argv[1] = the fixture module. A second argument ("data-only", lane MU2, with FOXSDR_PROGRAMME_FIXTURE_DATA_ONLY=1 in the environment, which makes the
    // module a decoder with a preset and no sound of its own) runs the data decoder's half instead: what the screens say when ADS-B or AIS silences the receiver.
    if (argc != 2 && argc != 3) { return 2; }
    const bool dataOnlyRun = argc == 3;
#if defined(_WIN32)
    const int pid = static_cast<int>(::GetCurrentProcessId());
    const char* ext = ".dll";
#else
    const int pid = static_cast<int>(getpid());
#if defined(__APPLE__)
    const char* ext = ".dylib";
#else
    const char* ext = ".so";
#endif
#endif
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_programme_audio_" + std::to_string(pid) + "_" + passseam::name());
    fs::create_directories(scratch);
    for (const char* name : {"APPDATA", "LOCALAPPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME",
                             "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        env(name, scratch.string());
    }
    for (const char* name : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL"}) {
        env(name, "http://127.0.0.1:9");
    }
    cc::PackageIdentity identity;
    identity.packaged = true;
    identity.fullName = "programme-audio-app-test";
    cc::setPackageIdentityForTest(identity);
    const fs::path pluginDir(cc::PluginHost::userPluginDir());
    fs::create_directories(pluginDir);
    fs::copy_file(fs::path(argv[1]), pluginDir / (std::string("programme-audio-1.0.0") + ext),
                  fs::copy_options::overwrite_existing);
    {
        th::TestWindow app;
        Access::scan(app);
        const cc::LoadedPlugin* plugin = nullptr;
        for (const auto& p : Access::plugins(app)) {
            if (p.loaded && p.name == (dataOnlyRun ? "Data Decoder Fixture" : "Programme Audio Fixture")) { plugin = &p; }
        }
        CHECK(plugin != nullptr);
        if (plugin != nullptr && dataOnlyRun) {
            // LANE MU2: a data decoder holds the receiver's sound off on its preset and has no sound to play. It reads "Sound is off while ... is decoding", not "held";
            // the word is OFF; the Stop plugin key and the meter are as they were; the lamp is still the user's mute alone.
            CHECK(plugin->audioOut == nullptr && plugin->preset != nullptr);
            CascadePreset preset{};
            preset.structSize = sizeof(preset);
            if (plugin->preset != nullptr) {
                CHECK(plugin->preset->get(0u, &preset) == 1);
                const std::string off = "Sound is off while Data Decoder Fixture is decoding; it has no sound to play.";
                Access::overrideMute(app, *plugin, true);
                Access::preset(app, *plugin, preset);
                Access::start(app);
                CHECK(advance(app, 16000u));
                FoxReceiverState st = Access::look(app);
                CHECK(Access::pipeline(app).audioMuted());
                CHECK(cascade::gui::pluginMuteDown(st) && std::string(st.audioMutedBy) == "Data Decoder Fixture");
                cascade::gui::MuteHolders h = Access::holders(app);
                CHECK(h.ownSound.empty() && h.dataOnly == "Data Decoder Fixture");
                CHECK(cascade::gui::pluginHoldNote(st, h) == off);
                CHECK(cascade::gui::pluginHoldWord(h) == "OFF");
                CHECK(cascade::gui::pluginHeldByLine(h) == off && cascade::gui::pluginTakeSilentLine(h) == off);
                CHECK(!cascade::gui::masterMuteLamp(st) && cascade::gui::audioHardMuted(st));   // the lamp is the user's; the meter reads the real silence
                bool bannerPlaying = true;
                CHECK(Access::banner(app, bannerPlaying) == off && !bannerPlaying);
                CHECK(Access::bannerKeys(app) == std::string("programme-audio-1.0.0") + ext);   // the Stop plugin key stays: it is how the sound comes back
                const std::string web = Access::webJson(app);
                CHECK(web.find("\"audioMutedBy\":\"Data Decoder Fixture\"") != std::string::npos);
                CHECK(web.find("\"audioMutedDataOnly\":[\"Data Decoder Fixture\"]") != std::string::npos);
                CHECK(web.find("\"audioMutedOwnSound\":[]") != std::string::npos);
                // the user's Mute key lights the lamp and changes nothing about who holds the sound
                Access::userMute(app, true);
                st = Access::look(app);
                CHECK(cascade::gui::masterMuteLamp(st));
                CHECK(Access::banner(app, bannerPlaying) == off);
                Access::userMute(app, false);
                // tuned away with the decoder kept running: the banner still says it (the latch), in the same words
                Access::tune(app, 100.0e6);
                CHECK(advance(app, 16000u));
                CHECK(Access::banner(app, bannerPlaying) == off);
                Access::stop(app);
            }
        } else if (plugin != nullptr) {
            CHECK(Access::autoMute(app, *plugin));
            CHECK(Access::config(app).pluginMuteOverride.empty());
            CascadePreset preset{};
            preset.structSize = sizeof(preset);
            CHECK(plugin->preset != nullptr);
            if (plugin->preset != nullptr) {
                CHECK(plugin->preset->get(0u, &preset) == 1);
#if defined(_WIN32)
                auto play = reinterpret_cast<void (*)(int)>(::GetProcAddress(
                    static_cast<HMODULE>(plugin->nativeHandle), "programme_fixture_play"));
#else
                auto play = reinterpret_cast<void (*)(int)>(dlsym(plugin->nativeHandle, "programme_fixture_play"));
#endif
                CHECK(play != nullptr);
                // THE SCREENS' READING IS THE PIPELINE'S (gui/tuning_reads.hpp), in all four combinations of "a plugin suppresses
                // the receiver's sound" and "a programme is playing". The lamp and the meter are compared with Pipeline::audioMuted
                // itself, never with a restatement of it.
                const auto agree = [&](const char* what, bool suppressed, bool playing) {
                    CHECK(advance(app, 16000u));
                    const FoxReceiverState st = Access::look(app);
                    const bool hard = Access::pipeline(app).audioMuted();
                    const bool lamp = cascade::gui::masterMuteLamp(st);
                    const bool meter = cascade::gui::audioHardMuted(st);
                    std::printf("  %s: pipeline muted %d, lamp %d, meter %d, by '%s', flags 0x%x, stop key acts on '%s'\n", what, hard ? 1 : 0, lamp ? 1 : 0,
                                meter ? 1 : 0, st.audioMutedBy, static_cast<unsigned>(st.audioFlags), Access::bannerKeys(app).c_str());
                    CHECK(hard == (suppressed && !playing));
                    // LANE MU1: the lamp is the USER's mute and nothing else - a plugin that holds the sound and plays none is "held", with its own
                    // sentence and the banner's Stop plugin key, and the meter still reads what the speakers get.
                    CHECK(!lamp);
                    CHECK(meter == hard);
                    const std::string held = "Sound is held by Programme Audio Fixture, which is not playing anything.";
                    CHECK(cascade::gui::pluginHoldNote(st) == (suppressed && !playing ? held : std::string()));
                    bool bannerPlaying = true;
                    const std::string words = Access::banner(app, bannerPlaying);
                    CHECK(!bannerPlaying);
                    CHECK(words == (suppressed && !playing ? held : std::string()));   // with no latch: it is on the deck the moment a plugin holds the sound
                    CHECK((Access::bannerKeys(app) == std::string("programme-audio-1.0.0") + ext) == suppressed);   // what the Stop plugin key acts on: the plugin that suppresses the receiver
                    CHECK(cascade::gui::pluginMuteDown(st) == (suppressed && !playing));
                    CHECK((std::string(st.audioMutedBy) == "Programme Audio Fixture") == suppressed);
                    CHECK(((st.audioFlags & FOXAPI_AUDIO_PROGRAMME) != 0u) == playing);
                    CHECK(cascade::gui::programmeNote(st) ==
                          (suppressed && playing ? std::string("Playing sound from Programme Audio Fixture") : std::string()));
                    const std::string web = Access::webJson(app);
                    CHECK((web.find("\"audioMutedBy\":\"Programme Audio Fixture\"") != std::string::npos) == (suppressed && !playing));
                    // LANE MU2: a plugin with sound of its own is named as such - the sentence, the word and the page's lists are lane MU1's, unchanged
                    const cascade::gui::MuteHolders holders = Access::holders(app);
                    CHECK(suppressed && !playing ? (holders.ownSound == "Programme Audio Fixture" && holders.dataOnly.empty()) : (holders.ownSound.empty() && holders.dataOnly.empty()));
                    CHECK(cascade::gui::pluginHoldWord(holders) == "HELD");
                    CHECK((web.find("\"audioMutedOwnSound\":[\"Programme Audio Fixture\"]") != std::string::npos) == (suppressed && !playing));
                    CHECK(web.find("\"audioMutedDataOnly\":[]") != std::string::npos);
                };
                // Not suppressed: the user's choice to hear this plugin's channel (the override), set before the preset is taken.
                Access::overrideMute(app, *plugin, false);
                Access::preset(app, *plugin, preset);
                Access::start(app);
                agree("not suppressed, playing", false, true);
                if (play != nullptr) {
                    play(0);
                    agree("not suppressed, not playing", false, false);
                    play(1);
                }
                Access::stop(app);
                Access::overrideMute(app, *plugin, true);

                Access::preset(app, *plugin, preset);
                Access::start(app);
                agree("suppressed, playing", true, true);
                if (play != nullptr) {
                    play(0);
                    agree("suppressed, not playing", true, false);
                    play(1);
                    agree("suppressed, playing again", true, true);
                }
                CHECK(advance(app, 24000u));
                auto& pipeline = Access::pipeline(app);
                std::vector<float> left(4096), right(4096);
                CHECK(pipeline.audioTapStereo(left.data(), right.data(), left.size()) == left.size());
                const double programme = amplitude(left);
                std::printf("AppWindow default I/Q preset mute: 1 kHz amplitude %.4f\n", programme);
                CHECK(Access::hasMuteDecision(app));
                CHECK(programme > 0.45 && programme < 0.55);
                CHECK(!pipeline.audioMuted());
                CHECK(Access::muteSubject(app).empty());
                CHECK(!Access::diagMuted(app));

                Access::userMute(app, true);
                CHECK(advance(app, 16000u));
                CHECK(pipeline.audioTapStereo(left.data(), right.data(), left.size()) == left.size());
                CHECK(pipeline.audioMuted());
                for (float sample : left) { CHECK(sample == 0.0f); }
                // THE USER'S KEY WINS while a programme plays: muted on the lamp and the meter.
                {
                    const FoxReceiverState st = Access::look(app);
                    CHECK(cascade::gui::masterMuteLamp(st) && cascade::gui::audioHardMuted(st));
                }
                Access::userMute(app, false);
                CHECK(advance(app, 16000u));
                CHECK(pipeline.audioTapStereo(left.data(), right.data(), left.size()) == left.size());
                CHECK(amplitude(left) > 0.45);

                // An existing explicit unmute remains the same saved inverse
                // default; the audio fix does not reinterpret configurations.
                Access::overrideMute(app, *plugin, false);
                CHECK(!Access::autoMute(app, *plugin));
                CHECK(Access::config(app).pluginMuteOverride.size() == 1u);
                Access::overrideMute(app, *plugin, true);
                CHECK(Access::autoMute(app, *plugin));
                CHECK(Access::config(app).pluginMuteOverride.empty());

                if (play != nullptr) {
                    play(0);
                    CHECK(advance(app, 16000u));
                    CHECK(pipeline.audioMuted());
                    CHECK(!Access::muteSubject(app).empty());
                    CHECK(Access::diagMuted(app));
                    // THE CLASSIC WINDOW'S BANNER: the user tunes away and the plugin is kept running, so the mute is held.
                    Access::tune(app, 100.0e6);
                    CHECK(advance(app, 16000u));
                    bool playing = true;
                    CHECK(Access::banner(app, playing) == "Sound is held by Programme Audio Fixture, which is not playing anything.");
                    CHECK(!playing);
                    play(1);
                    CHECK(advance(app, 16000u));
                    CHECK(Access::banner(app, playing) == "Playing sound from Programme Audio Fixture");
                    CHECK(playing);
                    play(0);
                    CHECK(advance(app, 16000u));
                    CHECK(Access::banner(app, playing) == "Sound is held by Programme Audio Fixture, which is not playing anything.");
                    CHECK(!playing);
                    // A DECODER DENIED PART OF THE STREAM (lane MU1): the banner says so after the hold sentence, and its one Stop plugin key acts on the starved
                    // decoder as well as on the holder - each file once, the holder's first.
                    const std::string held = "Sound is held by Programme Audio Fixture, which is not playing anything.";
                    const std::string missed = "Other Decoder missed part of the signal: this computer is not keeping up, so it may decode nothing.";
                    Access::starve(app, "other-1.0.0.dll\tOther Decoder");
                    CHECK(advance(app, 16000u));
                    CHECK(Access::banner(app, playing) == held + " " + missed);
                    CHECK(Access::bannerKeys(app) == std::string("programme-audio-1.0.0") + ext + "\nother-1.0.0.dll");
                    Access::starve(app, std::string("programme-audio-1.0.0") + ext + "\tProgramme Audio Fixture");
                    CHECK(advance(app, 16000u));
                    CHECK(Access::bannerKeys(app) == std::string("programme-audio-1.0.0") + ext);   // (the same file is one key, not two)
                    // ...and on its own, with nothing held, it is still said (the plugin plays its sound, the stream is the trouble)
                    play(1);
                    Access::starve(app, "other-1.0.0.dll\tOther Decoder");
                    CHECK(advance(app, 16000u));
                    CHECK(Access::banner(app, playing) == "Playing sound from Programme Audio Fixture " + missed);   // the programme plays and the stream is the trouble: both are said
                    CHECK(!playing);   // (amber: there is something to read)
                    Access::starve(app, "");
                    play(0);
                    CHECK(advance(app, 16000u));
                    CHECK(Access::banner(app, playing) == held);
                }
                Access::stop(app);
                CHECK(pipeline.audioMuted());
            }
        }
    }
    return testSummary("test_programme_audio_app");
}
