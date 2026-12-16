// setup_win_sound.cpp - the setup's test tune on a named output (0.99.121, lane SW1): the real SoundPort over sink::AudioOut. FOXSDR_CI_NULL_AUDIO=1 makes AudioOut itself a silent sink, so
// every test and hidden run that sets it plays NOTHING. Used only by the program; the tests use core::setup::SilentSoundPort.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

#include "core/setup_host.hpp"
#include "core/thread_beats.hpp"
#include "setup_win_hooks.hpp"
#include "sink/audio_out.hpp"

namespace foxsdr::setupwin {

namespace {

using cascade::core::setup::SoundPort;

// A short rising tune (C, E, G, then C above), a soft sine, repeated until stopped.
class DeviceSoundPort : public SoundPort {
public:
    ~DeviceSoundPort() override { stopTune(); }

    Outputs outputs() override {
        Outputs o;
        devices_ = out_.listOutputDevices();
        for (std::size_t i = 0; i < devices_.size(); ++i) {
            o.names.push_back(devices_[i].name);
            o.iface.push_back(devices_[i].windowsInterface == 1 ? kSoundOld : devices_[i].windowsInterface == 2 ? kSoundNew : kSoundOther);
            if (devices_[i].soundMapper) { o.mapper = static_cast<int>(i); }
            if (devices_[i].isDefault) { o.windowsDefault = static_cast<int>(i); }
        }
        return o;
    }

    void playTune(int index) override {
        stopTune();
        if (index < 0 || index >= static_cast<int>(devices_.size())) { return; }
        const int device = devices_[static_cast<std::size_t>(index)].index;
        stop_ = false;
        thread_ = std::thread([this, device] {
            // THE HEARTBEAT (core/thread_beats.hpp): the sound driver is behind both the open and every write, and a driver that never returns would leave the tune stuck with the window
            // drawing; the open kind (budget three minutes) is the one a sound-card open is argued under.
            cascade::core::beats::Registration beat(cascade::core::beats::kThreadSoundCardOpen);
            beat.beat("tune-open");
            constexpr double kRate = 48000.0;
            if (!out_.open(device, kRate, 2)) { return; }
            const double notes[] = {523.25, 659.25, 783.99, 1046.50};
            std::vector<float> buf(2 * 2400);
            double phase = 0.0;
            while (!stop_.load()) {
                for (const double f : notes) {
                    const int blocks = 5;   // 5 x 50 ms
                    for (int b = 0; b < blocks && !stop_.load(); ++b) {
                        beat.beat("tune-block");
                        for (std::size_t i = 0; i < buf.size() / 2; ++i) {
                            phase += 2.0 * 3.14159265358979323846 * f / kRate;
                            const double env = 0.5 - 0.5 * std::cos(3.14159265358979323846 * static_cast<double>(i) / static_cast<double>(buf.size() / 2));
                            const float s = static_cast<float>(0.12 * std::sin(phase) * (b == 0 || b == blocks - 1 ? env : 1.0));
                            buf[2 * i] = s;
                            buf[2 * i + 1] = s;
                        }
                        std::size_t sent = 0;
                        const std::size_t frames = buf.size() / 2;
                        while (sent < frames && !stop_.load()) {
                            sent += out_.writeStereo(buf.data() + 2 * sent, frames - sent);
                            if (sent < frames) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
                        }
                    }
                }
                beat.beat("tune-rest");
                for (int i = 0; i < 8 && !stop_.load(); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); }   // a rest between rounds
            }
            out_.close();
        });
    }

    void stopTune() override {
        stop_ = true;
        if (thread_.joinable()) { thread_.join(); }
    }

private:
    cascade::sink::AudioOut out_;
    std::vector<cascade::sink::AudioDevice> devices_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
};

}  // namespace

std::unique_ptr<cascade::core::setup::SoundPort> makeDeviceSoundPort() { return std::make_unique<DeviceSoundPort>(); }

}  // namespace foxsdr::setupwin
