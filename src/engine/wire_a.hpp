// wire_a.hpp - WIRING LANE wire-a: the engine side of the tuning, recording and display models (docs/multi-radio-records/wire-a.md).
//
// ONE class, a friend of Engine, so that the lane's state and hooks live in new files and the shared engine files carry only a few bracketed lines:
//   engine.hpp            the friend declaration and the holder (`wireA_`),
//   engine.cpp            one dispatch line in applyCommand (every op 0x8800-0x88FF), one call per control pass (`pass`),
//   engine_api_lists.cpp  the facts and their fingerprint.
// Everything runs on the control thread (applyCommand, the pass, the facts), so nothing here is locked.
//
// PERSISTENCE: each feature keeps one small file in the per-user folder, beside markers.json (so a hermetic engine, which has no such folder, keeps memory only and never
// touches the disk). Writes go to a BackgroundSaver per file (never the control thread).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_ENGINE_WIRE_A_HPP
#define CASCADE_ENGINE_WIRE_A_HPP

#include <array>
#include <cmath>
#include <atomic>
#include <limits>
#include <utility>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/background_saver.hpp"
#include "core/band_memory.hpp"
#include "core/bookmark.hpp"
#include "core/bookmark_notes.hpp"
#include "core/channel_plans.hpp"
#include "core/csv_overlay.hpp"
#include "core/fft_scan.hpp"
#include "core/waterfall_history.hpp"
#include "core/disk_job.hpp"
#include "core/rec_daily.hpp"
#include "core/record_lock.hpp"
#include "core/recorder.hpp"
#include "core/favourite_state.hpp"
#include "core/scan_plan.hpp"
#include "core/scan_trigger.hpp"
#include "core/scanner_params.hpp"
#include "core/freq_history.hpp"
#include "core/airband_gate.hpp"
#include "core/patch_graph.hpp"
#include "core/rit_xit.hpp"
#include "foxsdr_api.h"

namespace cascade::engine {

class Engine;

class WireA {
public:
    explicit WireA(Engine& e) : e_(e) { lock_.setPolicy(lockPolicy_); }

    // The lane's state for one engine, made at first use.
    static WireA& of(Engine& e);

    // Applies one op of the block (the caller has checked the range, the grants and the radio). The result is `res` with the status, the applied values and
    // the refusal flag and message set.
    FoxCommandResult apply(const FoxCommand& c, const std::string& text, FoxCommandResult res);

    // Once per control pass, after the plugins and the scanner: records, ticks, saves.
    void pass();

    // Writes what is dirty and waits up to `bound` for the lane's writes (the engine's exit drain). False when a write was abandoned.
    bool drain(std::chrono::milliseconds bound);

    // The lane's facts (LOCAL: they can name a frequency), and the counter that moves when any of them does.
    void facts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    std::uint64_t version() const { return version_; }

private:
    friend class WireATestAccess;

    using Result = FoxCommandResult;
    static Result refused(Result r, std::int32_t status, const std::string& why);

    // ---- persistence (wire_a.cpp) ----
    // The per-user folder (beside markers.json); empty for a hermetic engine.
    std::string dir() const;
    // Writes `text` to <dir>/<name> on a worker; a no-op when there is no folder.
    void saveFile(const std::string& name, const std::string& text);
    // The file's text, or "" when there is none (or no folder).
    std::string readFile(const std::string& name) const;
    void drainSaves();
    void bump() { ++version_; }

    // ---- tuning (wire_a_tuning.cpp) ----
    Result historyStep(const FoxCommand& c, Result res);
    void historyPass();
    void historyFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;

    Result channelOp(const FoxCommand& c, const std::string& text, Result res);
    Result keyActionOp(const FoxCommand& c, const std::string& text, Result res);
    void channelFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    // fact.iqfile.<n>.centreFromHeader (the radio's own tune is in read_state, which follows every pass; the fact block follows changes of its own inputs and a retune is not one of them).
    void tunedFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;

    // ---- files of the user's choosing: markers, packs, notes ... (wire_a_files.cpp) ----
    Result markerIoOp(const FoxCommand& c, const std::string& text, Result res);
    void filesFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    std::string markerIoLast_;   // fact.markerio.last: what the last export / import did, in words (no path)
    std::string markerIoError_;

    // ---- bookmarks: notes and tags (wire_a_bookmarks.cpp) ----
    Result bookmarkNoteOp(const FoxCommand& c, const std::string& text, Result res);
    Result bookmarkFindOp(const FoxCommand& c, const std::string& text, Result res);
    Result bookmarkFieldsOp(const FoxCommand& c, const std::string& text, Result res);
    struct BmFields {
        double squelchDb = std::numeric_limits<double>::quiet_NaN();
        double thresholdDb = std::numeric_limits<double>::quiet_NaN();
        double offsetKhz = std::numeric_limits<double>::quiet_NaN();
        double toneHz = std::numeric_limits<double>::quiet_NaN();
        bool empty() const { return std::isnan(squelchDb) && std::isnan(thresholdDb) && std::isnan(offsetKhz) && std::isnan(toneHz); }
    };
    std::map<cascade::core::tuning::BookmarkNotes::Key, BmFields> fields_;
    bool fieldsDirty_ = false;
    double fieldsDueS_ = 0.0;
    std::string fieldsLast_, fieldsLastId_;
    const BmFields* fieldsFor(double hz, const std::string& mode) const;

public:
    // The engine's hook at the end of tuneToBookmark: the bookmark's squelch and tone are applied (not while a scan runs).
    void afterBookmarkTune(const cascade::core::Bookmark& b);
    void bookmarksPass();
    void bookmarkFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    void bookmarksLoadOnce();
    void notesChanged();
    // The bookmark with this id (nullptr when there is none).
    const cascade::core::Bookmark* bookmarkById(std::uint64_t id) const;
    cascade::core::tuning::BookmarkNotes notes_;
    bool bookmarksLoaded_ = false;
    bool notesDirty_ = false;
    double notesDueS_ = 0.0;
    unsigned bookmarksSeenVersion_ = 0;
    std::map<std::uint64_t, cascade::core::tuning::BookmarkNotes::Key> bookmarkKeys_;   // id -> the key its note is under, as of the last look
    std::string noteLast_, noteLastId_, findLast_;
    std::string notesError_;

    // ---- packs (wire_a_bookmarks.cpp) ----
    Result packOp(const FoxCommand& c, const std::string& text, Result res);
    std::string packLast_;

    // ---- favourites (wire_a_bookmarks.cpp) ----
    Result favouriteOp(const FoxCommand& c, const std::string& text, Result res);
    void favouritesChanged();
    cascade::core::tuning::FavouriteStore favourites_;
    bool favouritesDirty_ = false;
    double favouritesDueS_ = 0.0;
    std::string favouriteRecalled_, favouritesError_;

    // ---- the one background job (wire_a_jobs.cpp) ----
public:
    struct JobResult {
        bool ok = false;
        bool cancelled = false;
        std::string message;   // words, never a path
        std::string json;      // the job's own numbers
        std::function<void()> onDone;   // run on the control thread when the result is collected (a successful job hands its product over here)
        std::function<void()> onFinish; // wire-a second pass: run on the control thread when ANY result is collected, success or not (before onDone), for the facts of a feature that reads or writes a user's file
    };
    struct JobCtl {
        std::atomic<bool> cancel{false};
        std::atomic<double> progress{0.0};
    };
    ~WireA();   // (wire_a_jobs.cpp)

private:
    Result jobOp(const FoxCommand& c, const std::string& text, Result res);
    // Starts `work` on the worker; BUSY while a job is out. `name` is a fixed English word.
    Result startJob(Result res, const char* name, std::function<JobResult(JobCtl&)> work);
    void jobPass();
    void jobFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    cascade::core::DiskJob<JobResult> job_{"wire-a job"};
    std::shared_ptr<JobCtl> jobCtl_;
    std::string jobName_, jobState_ = "idle", jobMessage_, jobJson_;

    // ---- records: analyser project, attachments, SigMF annotations (wire_a_records.cpp) ----
    Result recordsOp(const FoxCommand& c, const std::string& text, Result res);

    // ---- display: the published spectrum frame (wire_a_frames.cpp) ----
public:
    struct FrameChain;   // per radio: the averager, the smoother, the de-comb
    // The engine's tap (fox_engine_api.cpp endPass, once for each radio's newly published frame): the chain of DISPLAY_AVERAGE applied to the frame in place, then the line kept for the waterfall history.
    void displayFrame(std::size_t slot, std::vector<float>& bins, double centreHz, double spanHz, double nowS);
    // The host's read of a radio's waterfall history: up to `rows` lines of the view, oldest first, one byte a bin (`bins` returned). Returns the number of lines (0 when the history is off or empty).
    std::size_t waterfallCopy(std::size_t slot, std::size_t rows, std::vector<std::uint8_t>& out, std::size_t& bins, std::vector<cascade::core::wfhistory::LineMeta>* meta = nullptr);

private:
    // ---- the level store of every open radio (wire_a_levels.cpp) ----
public:
    // The newest `rows` rows of radio `slot`'s level store, oldest first, one byte a bin (`bins` returned), with each row's time / centre / span. Same-process; 0 rows when the store is off or empty.
    std::size_t levelCopy(std::size_t slot, std::size_t rows, std::vector<std::uint8_t>& out, std::size_t& bins, std::vector<cascade::core::wfhistory::LineMeta>* meta = nullptr);
private:
    struct Lv;
    Result levelOp(const FoxCommand& c, Result res);
    void levelFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    void levelFeed(std::size_t slot, const std::vector<float>& bins, double centreHz, double spanHz, double nowS);
    std::array<std::shared_ptr<Lv>, 8> lv_;
    std::array<bool, 8> levelStats_{};
    bool levelOn_ = false;
    std::size_t levelCapMb_ = 16;

    // ---- the airband monitor's per-channel settings (wire_a_airband.cpp) ----
public:
    // The gate factory for the set the monitor is about to build (null function when no channel has settings of its own).
    cascade::core::MonitorGateFactory airbandGates();
private:
    Result airbandChannelOp(const FoxCommand& c, const std::string& text, Result res);
    void airbandChannelFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    void airbandChannelLoadOnce();
    void airbandReap();
    void airbandChannelSave();
    cascade::core::airband::ChannelTable airbandTable_;
    bool airbandTableLoaded_ = false;

    // ---- the patch page's edit history, selection, copy / paste and bypass (wire_a_patchedit.cpp) ----
    Result patchEditOp(const FoxCommand& c, const std::string& text, Result res);
    void patchHistoryPass();
    void patchEditFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    static constexpr std::size_t kPatchHistoryDepth = 100;
    std::vector<cascade::core::patch::Graph> patchUndo_, patchRedo_;
    cascade::core::patch::Graph patchCur_;        // the graph as the history last saw it
    std::uint64_t patchSeenVersion_ = 0;
    bool patchHistInit_ = false;
    std::vector<cascade::core::patch::NodeId> patchSel_;
    struct PatchClip {
        std::vector<cascade::core::patch::Node> nodes;   // positions relative to the top-left of the set
        std::vector<cascade::core::patch::Wire> wires;   // by the nodes' old ids
    } patchClip_;
    void patchApply(cascade::core::patch::Graph g);   // the graph becomes `g` as a new version, without a history step

    // ---- CW surround (wire_a_rit.cpp, beside the clarifier: both live in the audio / oscillator stage) ----
    Result surroundOp(const FoxCommand& c, const std::string& text, Result res);
    void surroundFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;

    // ---- the receive clarifier (wire_a_rit.cpp) ----
    Result ritOp(const FoxCommand& c, Result res);
    void ritPass();
    void ritFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    struct Rit {
        cascade::core::tuning::RitXit model;
        double seenHz = 0.0;
        bool seen = false;
    };
    std::array<Rit, 8> rit_;

    // ---- the I/Q file transport: speed, pause, step (wire_a_transport.cpp) ----
    Result transportOp(const FoxCommand& c, Result res);
    void transportFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;

    Result framesOp(const FoxCommand& c, const std::string& text, Result res);
    Result traceModeOp(const std::string& text, Result res);
    std::string traceMode_ = "normal", traceError_;
    Result wfOp(const FoxCommand& c, Result res);
    Result fftOp(const FoxCommand& c, const std::string& text, Result res);
    struct Fft {
        bool on = false;
        cascade::core::tuning::FftScanGrid grid;
        cascade::core::tuning::FftScanOptions opt;
        double nextS = 0.0;
        std::string last;            // the result as JSON
        std::size_t hits = 0;
        bool have = false;
    };
    std::array<Fft, 8> fft_;
    std::vector<double> fftScratch_;
    std::array<std::string, 8> fftResults_;
    void framesFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    void framesLoadOnce();
    std::string averageJson() const;
    struct AverageCfg {
        int mode = 0;               // dsp::AvgMode
        long long frames = 8;
        double tauS = 0.5;
        int smoothing = 0;          // 0 none, 1 moving, 2 savgol
        long long width = 9, order = 2;
        bool comb = false;
        long long period = 0, dcBins = 0;
        double strength = 1.0, memory = 0.0;
        bool active() const { return mode != 0 || smoothing != 0 || comb; }
    };
    AverageCfg avgCfg_;
    bool framesLoaded_ = false;
    std::array<std::shared_ptr<FrameChain>, 8> chains_;
    struct Wf;
    std::array<std::shared_ptr<Wf>, 8> wf_;

    // ---- display: station overlay, gradient (wire_a_display.cpp) ----
    Result displayOp(const FoxCommand& c, const std::string& text, Result res);
    void displayFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    void gradientLoadOnce();
    std::shared_ptr<cascade::core::tuning::StationOverlay> overlay_;
    std::string overlayLookup_;
    std::string gradientText_, gradientError_;
    bool gradientLoaded_ = false;

    // ---- recording: the lock while recording (wire_a_recording.cpp) ----
    Result lockOp(const FoxCommand& c, const std::string& text, Result res);
    void lockLoadOnce();
    void lockSync(std::size_t slot);
    cascade::core::reclock::RecordLock lock_;
    bool lockLoaded_ = false;
    // DEFAULT OFF: today a source change during an I/Q take ENDS the take with a notice (tests/test_stop_ends_recordings.cpp holds it); the lock would refuse it instead. The owner's call.
    cascade::core::reclock::Policy lockPolicy_ = [] { cascade::core::reclock::Policy p; p.lockWhileRecording = false; return p; }();
    std::string lockReason_;

public:
    // The engine's hook in applyCommand: true (with the model's sentence) when this command would change a setting a take that is open on the radio it names has frozen.
    bool recordGuard(const FoxCommand& c, std::string& why);

private:
    // ---- per-band memory (wire_a_band.cpp) ----
    Result bandOp(const FoxCommand& c, const std::string& text, Result res);
    void bandPass();
    void bandFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    void bandLoadOnce();
    void bandSave();
    cascade::core::tuning::BandMemory bandMem_;
    bool bandOn_ = false, bandLoaded_ = false, bandDirty_ = false;
    double bandDueS_ = 0.0;
    std::array<std::string, 8> bandLast_;
    std::array<bool, 8> bandSeen_{};
    struct BandView { double top = std::numeric_limits<double>::quiet_NaN(), range = std::numeric_limits<double>::quiet_NaN(), zoom = std::numeric_limits<double>::quiet_NaN(); };
    std::array<BandView, 8> bandView_;
    std::string bandApply_;
    long long bandApplySeq_ = 0;

    // ---- the recordings browser (wire_a_recordings.cpp) ----
    struct Browser;
    Result recordingsOp(const FoxCommand& c, const std::string& text, Result res);
    void recordingsPass();
    void recordingsFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    std::shared_ptr<Browser> browser_;
    std::string recordingsState_ = "idle", recordingsList_, recordingsError_;
    std::size_t recordingsCount_ = 0, recordingsProbed_ = 0, recordingsBroken_ = 0;
    bool recordingsTruncated_ = false;
    std::uint64_t recordingsScanId_ = 0;

    // ---- recording: FLAC for audio takes (wire_a_container.cpp) ----
    Result containerOp(const FoxCommand& c, Result res);
    void containerPass();
    void containerLoadOnce();
    int container_ = 0;           // 0 wav, 1 flac
    bool containerKeep_ = false;
    bool containerLoaded_ = false;
    // ---- recording: the container of I/Q takes, RF64 and SigMF (wire_a_container.cpp, second pass) ----
    Result iqContainerOp(const FoxCommand& c, Result res);
    void iqContainerPass();
    int iqContainer_ = 0;         // 0 wav, 1 rf64, 2 sigmf
    bool iqContainerLoaded_ = false;
    std::array<std::string, 8> takePath_;   // the audio take open on each radio (its path), "" when none
    std::vector<std::string> convertQueue_;

    // ---- recording: daily folders (wire_a_recording.cpp) ----
    Result dailyOp(const FoxCommand& c, const std::string& text, Result res);
    void recordingFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    void dailyLoadOnce();
    std::string dailyJson() const;
    cascade::core::recdaily::Options daily_ = [] { cascade::core::recdaily::Options o; o.style = cascade::core::recdaily::Style::None; return o; }();
    bool dailyLoaded_ = false;

public:
    // The take's place: its folder is the day's folder below the recordings folder (engine.cpp's applyRecordName calls it first). `req` is renamed here (text only);
    // `open` is wrapped so that the folder is made on the worker that opens the file.
    void applyDaily(cascade::core::Recorder::OpenRequest& req, cascade::core::Recorder::Opener& open);

private:
    // ---- the scanner (wire_a_scan.cpp) ----
    Result scanOp(const FoxCommand& c, const std::string& text, Result res);
    Result scanPlanOp(const FoxCommand& c, const std::string& text, Result res);
    Result scanExtrasOp(const FoxCommand& c, const std::string& text, Result res);
    void scanPass();
    void scanFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    void scanLoadOnce();
    void scanSave();
    bool scanLoaded_ = false;
    bool scanDirty_ = false;
    double scanDueS_ = 0.0;
    cascade::core::tuning::ScanPlan plan_;
    cascade::core::tuning::ScanTrigger trigger_;
    cascade::core::tuning::ScanCursor cursor_;
    bool planOn_ = false;           // the running (or last started) scan is the plan's
    bool triggerOn_ = false;
    double rotateToHz_ = 0.0;       // SCAN_BACK: the next configure starts the list at this point
    std::vector<double> priorityHz_, lockedHz_;
    double priorityIntervalMs_ = 0.0;
    bool muteWhileScanning_ = false;
    std::vector<std::pair<double, double>> thresholds_;   // (Hz, dB)
    std::vector<std::pair<double, double>> memThresholds_;   // (Hz, dB) the window's per-memory thresholds (SCANNER_EXTRAS 6); thresholds_ wins on the same frequency
    std::string scanError_;

public:
    // The engine's hooks into the scanner (each a bracketed line in engine.cpp / engine_airband.cpp):
    // the parameters the scanner is configured with, adjusted for the plan and the extras;
    void adjustScannerParams(cascade::core::ScannerParams& p);
    // whether the signal counts as present: the squelch's answer, or the trigger's when it is on;
    bool scanOpen(bool squelchOpen, long long slot, double levelDb);
    // the scanner's own retune (a plan scan tunes the mode and bandwidth of the range it is in);
    void scanTune(double hz);
    // another kind of scan was started: plan mode ends;
    void planOff() { planOn_ = false; }
    // an I/Q file was installed as radio `slot`'s source (0-based); whether its centre came from its own header.
    void iqFileOpened(std::size_t slot, bool centreFromHeader) { if (slot < fileHeaderCentre_.size()) { fileHeaderCentre_[slot] = centreFromHeader; bump(); } }
    // the trigger's floors belong to the scan that was configured: a new configuration starts them again.
    void scanConfigured() { trigger_.reset(); }

private:
    // ---- shared helpers (wire_a.cpp) ----
    // Applies an engine op to the selected radio as a sub-command (the clamping and the bookkeeping of the op itself); the caller is inside the radio's RadioWork.
    Result subCommand(std::uint32_t op, double n0, long long i0, long long i1 = 0, double n1 = 0.0);
    // A full path the user typed (absolute, no control characters, under 1024 bytes). False with `why` when it is not.
    static bool fullPath(const std::string& p, std::string& why);
    // Reads a user's file up to maxBytes (a bigger one, a directory, a device, a missing one: false with `why`; never throws).
    void packImportApply(const std::string& body);   // (second pass: the control thread's half of PACK_IMPORT)
    static bool readUserFile(const std::string& path, std::size_t maxBytes, std::string& text, std::string& why);
    // Writes a new file (temp + rename, directory made); a file that exists is refused.
    static bool writeNewFile(const std::string& path, const std::string& text, std::string& why);
    // Tunes the selected radio (the caller is inside its RadioWork): the mode by name (""/unknown = keep), then the absolute frequency, then the bandwidth (0 = keep).
    void tuneTo(double hz, const std::string& mode, double bandwidthHz);

    Engine& e_;
    std::uint64_t version_ = 1;
    std::map<std::string, std::unique_ptr<cascade::gui::BackgroundSaver>> savers_;

    struct History {
        cascade::core::tuning::FreqHistory list;
        double seenHz = 0.0;   // the frequency the pass last looked at: a change from it is a retune
        bool seen = false;
    };
    std::array<History, 8> history_;
    std::array<bool, 8> fileHeaderCentre_{};
    std::array<cascade::core::tuning::ChannelCursor, 8> channel_;
};

}  // namespace cascade::engine

#endif  // CASCADE_ENGINE_WIRE_A_HPP
