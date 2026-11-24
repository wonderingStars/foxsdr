// patch_radio.hpp - one of a patch's radios, running on its own (0.99.17).
//
// UP TO FIVE AT ONCE (owner, 2026-09-23). Before this the patch had one radio:
// the receiver's, fed from the receiver's DSP thread. Now each Radio node opens
// its OWN device and this object runs it - the source, a reader thread, the
// patch Runner holding that radio's channels, decoders and speaker taps, and a
// spectrum of what it is receiving for the node's display.
//
// THE READER THREAD is the whole of the DSP for this radio: read a block, hand
// it to the runner (which demodulates, decodes and writes each speaker's
// output), and every ~50 ms fold a block into the spectrum. It is the "DSP
// thread" of patch_runner.hpp's rules: the GUI builds sets and publishes them,
// this thread adopts them, and retired sets die on the GUI thread through
// runner().reap().
//
// PACING follows the receiver's own rule (Pipeline::sourceThreadBody): a device
// paces itself - read() blocks until samples arrive - while the generator is
// free-running and is paced here by the wall clock, or it would produce a
// minute of signal a second.
//
// STOPPING is bounded. stop() asks the source to stop (which is what lets a
// device's blocking read return) and waits up to kStopWaitMs for the thread. A
// driver that does not honour the abort is ABANDONED rather than waited on
// forever: the thread keeps a reference to everything it touches, so it can
// finish whenever the driver lets it go without reading freed memory - the
// same policy the receiver applies to a wedged vendor stack. Its DECODERS are
// not abandoned with it: stop() flushes the runner first, so every plugin
// handle is destroyed on the calling thread before stop() returns, never
// later on the abandoned one (by which time a rescan may have unmapped the
// plugin's module).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/freq_converter.hpp"
#include "core/patch_runner.hpp"
#include "source/converter_view.hpp"
#include "source/iq_source.hpp"

namespace cascade::core::patch {

class PatchRadio {
public:
    // Takes an already OPEN source (a device opened on a worker, or the
    // generator). The label is what the node's face names it by.
    PatchRadio(NodeId node, std::unique_ptr<cascade::source::IqSource> source,
               std::string label);
    ~PatchRadio();   // stop()
    PatchRadio(const PatchRadio&) = delete;
    PatchRadio& operator=(const PatchRadio&) = delete;

    // Starts the source and the reader thread. False with a reason.
    bool start(std::string& error);

    // Stops and joins (or, past kStopWaitMs, abandons) the reader. Idempotent.
    // After it returns no further process() runs on this radio's runner, and
    // on the abandon path every decoder handle it held is already destroyed.
    void stop();

    static constexpr int kStopWaitMs = 3000;

    NodeId node() const { return node_; }
    const std::string& label() const { return label_; }
    bool running() const;

    // The device's own readback. GUI thread.
    double rateHz() const;
    // The AIR frequency the radio is hearing: its readback seen through the
    // converter (0.99.36; exactly the readback when there is none).
    double centreHz() const;
    // Retunes the device to the AIR frequency `hz` - the radio is told the
    // converted one. GUI thread; sources accept a retune while their reader
    // is inside read(), as the receiver's own retune relies on.
    bool setCentreHz(double hz);

    // The up- or down-converter in front of this radio (core/freq_converter.hpp),
    // the same per-radio setting the receiver uses for this device. OFF until
    // set. Does not retune: the readback is read through the new setting, and
    // an inverting converter's mirror applies from the next block read.
    void setConverter(const cascade::core::ConverterSetting& s);
    cascade::core::ConverterSetting converter() const { return view_.converter(); }

    // THE CRYSTAL CORRECTION (0.99.56, core/ppm_correction.hpp), the same
    // per-radio value the receiver uses for this device, applied the same way:
    //   radioCorrects()   the radio trims its own crystal (a native RTL-SDR, a
    //                     SoapySDR device reporting hasFrequencyCorrection);
    //                     setRadioPpm() sends it the value, radioPpm() is what
    //                     it last accepted - noteRadioPpm() records one the
    //                     opening worker sent before this object existed.
    //   otherwise         setSoftwarePpm() corrects the centre frequency by
    //                     retuning, in the view (like setConverter it does not
    //                     retune by itself; `memo` is the worker's own first
    //                     tune at this correction, so its readback is exact).
    // GUI thread, like every other control call here.
    bool radioCorrects() const;
    bool setRadioPpm(double ppm);
    void noteRadioPpm(double ppm) { radioPpm_ = ppm; }
    double radioPpm() const { return radioPpm_; }
    void setSoftwarePpm(double ppm, const cascade::core::PpmMemo& memo = {});
    double softwarePpm() const { return view_.ppm(); }

    // The runner holding this radio's strips. publish() and reap() from the
    // GUI thread; the reader thread is its DSP thread.
    Runner& runner();

    // The newest spectrum, dB per bin in frequency order (fftshifted), across
    // the whole capture. Returns false when nothing newer than `seq` exists.
    bool spectrum(std::vector<float>& db, std::uint64_t& seq) const;

    // Non-empty once the source has faulted or stopped on its own.
    std::string fault() const;

    // Blocks read from the source since start - a liveness figure for tests
    // and the log.
    std::uint64_t blocksRead() const;
    // Samples the reader has taken from the source since start (an atomic the reader adds to after each block: nothing is allocated or locked on the
    // reader's side). The radio reports' stream windows (engine/engine_radio_reports.cpp, patchJournalPass) are the difference of two readings.
    std::uint64_t samplesRead() const;

    // The state the reader thread shares with this object. Opaque: defined in
    // patch_radio.cpp, named here only so the reader can hold a reference.
    struct Shared;

private:
    NodeId node_;
    std::string label_;
    std::shared_ptr<Shared> sh_;
    // sh_->src seen through the converter: centreHz()/setCentreHz() go through
    // it. The reader thread reads the raw source and asks Shared::mirror.
    cascade::source::ConverterView view_;
    std::thread thread_;
    bool started_ = false;
    double radioPpm_ = 0.0;
};

}  // namespace cascade::core::patch
