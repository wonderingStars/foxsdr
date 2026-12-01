// engine_wire_b.hpp - the state of the wire-b lane's engine operations (operation block 0x8900-0x89FF; docs/multi-radio-records/wire-b.md).
//
// ONE struct holds what the lane's ops keep between commands, so the Engine class carries a single member for all of them (engine.hpp: `wireB_`).
// Each group of ops adds its members here, in its own commit. Everything is touched on the engine's control pass (a command is applied there, the
// facts are built there); the mutex is for the tests that read a member through the friend.
//
// THE RESULT FACTS. A read operation answers in a fact (LOCAL sessions only: a measurement of the signal is the operator's), keyed
// "radio.<n>.<block>" for a per-radio op and "<block>" for a global one, and in the command result's `message` (one short line) and `applied[]`.
// The fact is replaced by the next call of the same op; nothing is written to disk by any read op.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include <array>

#include "core/field_strength.hpp"
#include "core/radio_matrix_model.hpp"
#include "core/track_store.hpp"
#include "core/adsb_coverage.hpp"
#include "core/spectrum_mask.hpp"
#include "engine/wire_b_needed_libs.hpp"
#include "engine/wire_b_sweep.hpp"
#include "core/pipeline.hpp"
#include "net/aircraft_out.hpp"
#include "net/iq_out.hpp"
#include "engine/wire_b_bits.hpp"
#include "engine/wire_b_framelog.hpp"
#include "engine/wire_b_stitch.hpp"
#include "core/spectrum_frame.hpp"

namespace cascade::engine {

struct WireBState {
    std::mutex mutex;
    // The result facts (key without the "fact." prefix -> value).
    std::map<std::string, std::string> facts;

    // --- rfmon: field strength (FIELD_TABLE / FIELD_CONFIG / FIELD_READ) ---
    cascade::core::LossTable antennaFactor;   // dB(1/m) against frequency
    cascade::core::LossTable cableLoss;       // dB against frequency
    double preampGainDb = 0.0;
    double impedanceOhm = 50.0;
    bool showField = false;

    // --- bitview: one ring of kept bursts and the last decoded frames per radio ---
    std::array<wireb::BitsRadio, 8> bits;

    // --- sigmeas: the one frame log ---
    std::unique_ptr<cascade::sigmeas::FrameLog> frameLog = std::make_unique<cascade::sigmeas::FrameLog>(256);

    // --- rfmon: the limit mask (one mask, one evaluator and monitor per radio) ---
    struct MaskRadio {
        cascade::core::MaskEvaluator ev;
        cascade::core::MaskMonitor mon;
        double centre = 0.0, span = 0.0;
        std::size_t bins = 0;
        std::uint64_t seq = 0;
        bool pass = true;
        bool anyLimited = false;
        double margin = 0.0, marginFreq = 0.0;
        double captureStartS = -1.0;
        std::size_t captures = 0;
        std::size_t lastLogged = 0;
        std::string captureNote;
    };
    cascade::core::Mask mask;
    bool maskLoaded = false;
    bool maskEnabled = false;
    bool maskCapture = false;
    double maskPostRollS = 2.0;
    cascade::core::MaskMonitorConfig maskCfg;
    std::array<MaskRadio, 8> maskRadios;

    // --- sweepsrc: the sweep device host (one device) and the way its link is made (the tests give a stand-in: no test opens a COM port) ---
    wireb::SweepHost sweep;

    // --- net-outputs: network I/Q out, one per radio (the sink is what the pipeline is given; it forwards to the output) ---
    struct IqOutRadio {
        std::unique_ptr<cascade::net::IqOut> out;
        struct Sink final : cascade::core::Pipeline::IqSink {
            cascade::net::IqOut* target = nullptr;
            void submit(const float* iq, std::size_t n) noexcept override { if (target != nullptr) { (void)target->submit(iq, n); } }
        };
        Sink sink;
        bool udp = false, header = false;
        int format = 1;
        cascade::net::IqFraming framing = cascade::net::IqFraming::Raw;
        double rateHz = 0.0;
    };
    std::array<IqOutRadio, 8> iqOut;

    // --- rfmon: radios that follow a master (indices are the radios' 0-based slots) ---
    // --- net-outputs: SBS text out of the aircraft tracks (one server) ---
    struct SbsLast { double lat = 0, lon = 0, alt = 0, course = 0, speed = 0; };
    std::unique_ptr<cascade::net::SbsOut> sbs;
    std::map<std::string, SbsLast> sbsLast;
    std::uint64_t sbsLines = 0, sbsSeen = 0, sbsLinesReported = 0;

    // --- net-map-models: the track store (memory only) fed from the same track feed ---
    std::unique_ptr<cascade::core::tracks::TrackStore> trackStore;
    bool tracksEnabled = false;
    double tracksRetentionS = 6 * 3600.0;
    struct TrackLast { double lat = 0, lon = 0, alt = 0; };
    std::map<std::string, TrackLast> trackLast;
    std::uint64_t tracksChanged = 0;

    // --- net-map-models: the ADS-B coverage grid (memory only; the receiver position is the caller's) ---
    std::unique_ptr<cascade::core::adsbcov::AdsbCoverage> coverage;
    bool coverageEnabled = false;
    double coverageLat = 0.0, coverageLon = 0.0, coverageCell = 0.05, coverageHalfLife = 3.0 * 86400.0;
    std::map<std::string, TrackLast> coverageLast;

    cascade::core::FollowSet follow;
    std::array<double, 8> followLastHz{};
    std::array<bool, 8> followHaveLast{};
    std::array<std::string, 8> followNote;
    wireb::SerialLinkFactory sweepFactory = wireb::defaultSerialLinkFactory();
    wireb::HackRfFactory hackrfFactory = wireb::defaultHackRfFactory();
    wireb::RfeLinkFactory rfeFactory = wireb::defaultRfeLinkFactory();   // radio-bridges: the RF Explorer
    // the needed-libraries check: what it may touch (a test gives a fabricated machine) and the last answer per library id (JSON text)
    cascade::source::needed::Env neededEnv = cascade::source::needed::defaultEnv();
    std::map<std::string, std::string> neededChecks;
    // second pass: the stitched sweep of an ordinary radio (SWEEP_OPEN kind "radio"; engine_wire_b_stitch.cpp)
    wireb::StitchRun stitch;
    std::string sweepHistoryNote;   // the last save / load / clear of the sweep history, in words (never a path)
    std::size_t stitchSlot = 0;
    double stitchOrigCentreHz = 0.0;
    bool stitchRetuned = false;
    cascade::core::SpectrumFrame stitchFrame;
    // second pass: the GPU spectrum's counters move without any command: the facts are republished (at most twice a second) when one did
    std::array<std::uint64_t, 8> gpuSeen{};
    std::chrono::steady_clock::time_point gpuSeenAt{};
};

}  // namespace cascade::engine
