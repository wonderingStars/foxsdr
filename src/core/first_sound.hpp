// first_sound.hpp - SOUND IN UNDER 30 SECONDS on a first run with a radio (FI4, "first impressions", 0.99.118).
//
// WHAT IT DOES, once, on a NEW profile only: finds the first radio on this computer that can hear FM broadcast, opens it, puts it at a safe sample rate, looks
// across the FM broadcast band (88-108 MHz, from 87.5; 76-95 MHz in Japan) one capture span at a time, tunes the strongest station it hears, plays it as WFM, and
// says so in one line: "Playing the strongest FM station found. Tune anywhere." With no station it says that plainly. With no radio it does nothing at all: the
// program's usual no-radio path is what shows.
//
// 0.99.121 (lane NS1): a LOOK IS NEVER THE LAST WORD. When the first look across the band finds no station, a second look is taken (a radio's gain, a busy computer's late
// frames, a first retune that was still settling have each made a first look come back empty on a working antenna). A band with no full station in it but a real signal
// somewhere is not "no station": the strongest signal is tuned and the line says only weak signals were heard. "No FM station was found" is said only when two looks heard
// nothing at all (core/signal_judge.hpp is that judge, and is what the first-run setup's radio check asks). A radio opened through SoapySDR (a USRP B200 is one) is a
// radio too, when no native radio hears FM and its tunable range covers the band.
//
// WHEN IT DOES NOTHING: a profile that has settings (so a saved radio is never touched), a bounded run that did not ask for it, a saved radio remembered for any
// other reason, or a radio already open (shouldStart()). And it lets go the moment the person takes over: a radio they open, close or tune themself ends it.
//
// THE CONTROLLER IS PURE. It is handed what the window can see (View) and answers with the commands a person's own keys would send (Action). No engine, no clock, no
// thread, so tests/test_first_sound.cpp drives every path with plain values; core/first_sound_host.cpp is the one place it meets the engine's command table, and both
// windows use it (0.99.119: the old window has the same first run as the new one).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_FIRST_SOUND_HPP
#define CASCADE_CORE_FIRST_SOUND_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/i18n.hpp"
#include "core/signal_judge.hpp"

namespace cascade::core::firstsound {

// The two sentences it can say (translation keys).
inline constexpr char kPlayingEnglish[] = FOX_TR_NOOP("Playing the strongest FM station found. Tune anywhere.");
inline constexpr char kNoStationEnglish[] = FOX_TR_NOOP("No FM station was found. Check that an antenna is connected, then tune anywhere.");
// 0.99.121: no full station, but a real signal (never said when a station is playing, never said when nothing was heard)
inline constexpr char kWeakSignalEnglish[] = FOX_TR_NOOP("Only weak signals were found. Playing the strongest one. Tune anywhere.");

// Whether to run at all. `firstRun`: no settings file was loaded and no first-run marker exists (a new profile). `bounded`: a bounded (scripted, tested) run, which
// does it only when `optedIn` (FOXSDR_FIRST_SOUND=1). `savedRadioKept`: the engine remembers a radio (fact.source.keep). `radioOpen`: a radio is open already.
bool shouldStart(bool firstRun, bool bounded, bool optedIn, bool savedRadioKept, bool radioOpen);

// WHAT A WINDOW KNOWS ABOUT ITS START. Both windows fill this and neither decides anything itself.
struct Startup {
    bool owed = false;             // a new profile of an earlier start that has had no answer yet (setup_flow.hpp firstSoundOwed; startFirstSound asks)
    bool setupRan = false;         // the first-time setup was up before the window: what it chose itself is not the person taking over
    bool newProfile = false;       // EngineService::Restored::newProfile: no settings file, no copy of one and no first-run mark when the program started
    bool settingsLoaded = false;   // false in a hermetic run (no settings file named) and for a damaged file
    bool bounded = false;          // a --frames run
    bool testRun = false;          // not a person's own profile (core/report_send_guard.hpp): a test or a drive, which must never open the desk's radios
    const char* optIn = nullptr;   // FOXSDR_FIRST_SOUND as the environment has it: "1" asks for it in a bounded or test run, "0" switches it off
    bool savedRadioKept = false;
    bool radioOpen = false;
    bool setupPlays = false;       // the first-time setup was finished with a working radio: its last page says FoxSDR "plays the strongest station it finds"
};
bool runsHere(const Startup& s);
// Is the radio that is there (open, or remembered) the one to search, with nothing else opened? After a setup that left one, and at a later start that is still owed.
bool playsTheRadioThereIs(const Startup& s);

// --- where FM broadcast is ---------------------------------------------------------
struct Band {
    double loHz = 87.5e6;
    double hiHz = 108.0e6;
};
Band fmBandFor(std::string_view isoCountry);   // "JP" -> 76-95 MHz; anything else, "" included -> 87.5-108 MHz
std::string systemCountry();                   // the computer's own region as ISO 3166 alpha-2 ("GB"), "" when it does not say

// --- which radio, at which rate ---------------------------------------------------
// A native driver key whose radios receive the FM broadcast band over this computer's own ports. Network sources, files, sound cards and HF-only boxes are not.
bool hearsFmBroadcast(std::string_view driverKind);
// A radio opened through SoapySDR ("driver=uhd,serial=..."): the driver keys of the families this tree documents (core/device_scan_plan.hpp soapyModulesForFamily, plus uhd
// for a USRP) that are local USB radios. "audio" (sound cards), "remote" (a network source), "null" and every key not listed are not. Whether the radio's range covers the
// band is asked of the open radio (View::rangeKnown), never assumed from the key.
std::string soapyDriverKey(std::string_view soapyArgs);   // "driver=uhd,serial=1" -> "uhd"; "" when there is none
bool soapyHearsFm(std::string_view soapyArgs);
// The offered rates in the order to try them: the ones every USB 2 port carries comfortably first (about 2 MS/s), then the rest from 1 MS/s upward. Rates under
// 1 MS/s are not tried: the scan would take too long. Rates above maxHz (when it is above zero) are never tried: a USB 2 port carries a USRP B200 cleanly to 8 MS/s
// (core measurement, 2026-11-13) and no further. Empty when the radio offers none of use (its rate is then left as it opened).
std::vector<double> safeRateOrder(const std::vector<double>& offered, double maxHz = 0.0);
inline constexpr double kSoapyMaxRateHz = 8.0e6;

// --- the scan ---------------------------------------------------------------------
// The centres to visit so that the whole band is heard in the usable middle of a capture `spanHz` wide. Each centre lies between two 100 kHz channels, so the
// radio's own centre spike is on none of them.
std::vector<double> scanCentres(const Band& band, double spanHz);

struct Station {
    bool found = false;
    double hz = 0.0;        // on the 100 kHz grid
    double levelDb = 0.0;   // mean power across the station's channel
    double snrDb = 0.0;     // above the frame's own noise floor
};
// Looks at one frame (dB, lowest frequency first, covering centreHz +- spanHz/2) and keeps in `best` the strongest broadcast station seen so far. A station is a
// WIDE signal: its channel (+-75 kHz) stands well above the floor over much of its width, so a narrow spur, however strong, is not one.
void scoreFrame(const float* binsDb, std::size_t n, double centreHz, double spanHz, const Band& band, Station& best);

// --- the controller ----------------------------------------------------------------
struct View {
    double nowS = 0.0;               // a steady clock
    std::string radioId;             // SELECT_SOURCE's text for the first NATIVE radio that hears FM; "" while none is listed
    std::string soapyId;             // SELECT_SOURCE's text for the first SoapySDR radio that may hear FM ("soapy:driver=uhd,..."); "" while none is listed (0.99.121)
    bool rangeKnown = false;         // the open radio's tunable range is published (fact.radio.1.range) ...
    double rangeLoHz = 0.0;          // ... as these two numbers
    double rangeHiHz = 0.0;
    bool deviceOpen = false;
    bool opening = false;
    bool running = false;
    bool wfm = false;                // the mode is WFM
    double sampleRateHz = 0.0;
    double centreHz = 0.0;
    double tunedHz = 0.0;            // where the person is listening (a look asked for again goes back there)
    std::vector<double> rates;       // what the open radio offers
    std::uint64_t sourcePicks = 0;   // sources chosen since the engine started (fact.source.picks); our own open is one of them once sent
    bool openIsSoapy = false;        // the open radio is a SoapySDR one (fact.radio.1.source)
    // the newest spectrum frame (null bins: none newer than the last one seen)
    std::uint64_t frameSeq = 0;
    double frameCentreHz = 0.0;
    double frameSpanHz = 0.0;
    const float* bins = nullptr;
    std::size_t binCount = 0;
};

enum class Op { ScanDevices, ScanAll, OpenRadio, SetRate, Run, SetModeWfm, SetCentre, Tune };
struct Action {
    Op op = Op::Run;
    double hz = 0.0;
    std::string text;
};

// WeakSignal: no full station, a real signal (tuned, and the line says so). NotFmRadio: the radio opened is one whose range does not cover the band (nothing is said: it is
// not "no station", and the program's own pages say what the radio is for). NoSafeRate: a SoapySDR radio left on a sample rate above what USB 2 carries (8 MS/s) because it
// offers none below it: it is not scanned, and nothing is said. Undecided: the time bound ran out before every centre of the band had a settled frame, and nothing was
// heard at the ones that did: it is NOT "no station" (nothing is said; the dial goes to the middle of the band as for no station).
enum class Result { Pending, Playing, NoStation, NoRadio, OpenFailed, UserTookOver, WeakSignal, NotFmRadio, NoSafeRate, Undecided };
const char* resultName(Result r);

class Controller {
public:
    explicit Controller(Band band = Band{}) : band_(band) {}
    // "LOOK FOR STATIONS AGAIN" (0.99.122; the Simple view's key, pressed with a radio already open): this controller looks across the band with that radio at the rate it has, opens
    // and changes nothing else, and goes back to the station the person was on when it is done. Call before the first tick. With no radio open nothing is searched for or opened: refusal() says why.
    void lookAgain() { again_ = true; }
    std::vector<Action> tick(const View& v);
    // Play on the radio that is already open or opening (the one the setup chose); no other radio is ever opened in this mode.
    void playTheOpenRadio() { adopt_ = true; }
    void countPicksFromNow() { fromNow_ = true; }   // Before the first tick: sources chosen until now were not the person's (the setup's own)
    bool countsPicksFromNow() const { return fromNow_; }
    bool finished() const { return result_ != Result::Pending; }
    Result result() const { return result_; }
    const Station& station() const { return best_; }
    // Where the dial was left, when it ended playing or with a weak signal (0 otherwise), and what the signal judge heard across both looks.
    double tunedHz() const { return tunedHz_; }
    const cascade::core::signal::Finding& signal() const { return signal_; }
    int looksTaken() const { return looks_; }
    // Every frame the scan judged or threw away, for the one who asks why a look came back empty (a test; the host's trace file in a test run). Frequencies are in it:
    // it is never written in a person's run.
    struct FrameTrace {
        int look = 0;
        std::size_t step = 0;
        double sinceScanS = 0.0;
        double sinceCommandS = 0.0;
        double sinceReachedS = -1.0;
        double frameCentreHz = 0.0;
        double targetHz = 0.0;
        double spanHz = 0.0;
        bool accepted = false;
        const float* bins = nullptr;
        std::size_t binCount = 0;
    };
    void setTrace(std::function<void(const FrameTrace&)> f) { trace_ = std::move(f); }
    // The line to show, already translated; "" while there is none (before the end, and after a quiet end: no radio, a failed open, the person took over).
    const char* logText() const;   // how it ended, for the log: no frequency (the log travels in problem reports)
    std::string line() const;
    // why a look asked for again did not happen, as one sentence for the page that asked; "" for a look that ran and for the first run's own.
    std::string refusal() const;
    double elapsedS() const { return elapsed_; }   // from the first tick to the end

    // how long each wait may be (seconds)
    static constexpr double kRadioWaitS = 10.0;    // for a radio to be listed
    static constexpr double kAskScanAfterS = 0.5;  // ask for a device scan if none is listed yet
    static constexpr double kOpenWaitS = 25.0;     // a busy computer has taken 15 s; a failed open is seen at once (the opening flag drops)
    static constexpr double kRateWaitS = 1.5;      // a rate not in force by then was refused
    static constexpr double kSettleS = 0.2;        // after the radio reaches a centre
    static constexpr double kStepWaitS = 1.5;      // a step that gives no frame is left out
    static constexpr double kScanBudgetS = 18.0;   // one look; what has been heard by then goes to the second look or the answer
    static constexpr double kAskSoapyAfterS = 3.0; // no native radio that hears FM is listed by now: ask for the SoapySDR search (once)
    static constexpr double kSoapyWaitS = 15.0;    // after the whole search was asked for, a SoapySDR radio is waited for this long (the vendor search of a USRP takes several seconds)
    static constexpr double kRangeWaitS = 1.5;     // a SoapySDR radio's range is waited for this long; one that never says is scanned as before
    static constexpr int kMaxLooks = 2;
    static constexpr double kScanTotalBudgetS = 45.0;   // every look together: the longest the scan runs, whatever else is left to look at
    static constexpr int kFramesPerStep = 3;
    static constexpr double kCentreToleranceHz = 2000.0;
    static constexpr double kForeignTuneS = 0.6;   // a centre that is not one of ours for this long is the person's

private:
    enum class Phase { Find, Open, Range, Rate, StartScan, Scan, Done };
    void startLook(std::vector<Action>& out, const View& v);
    void finishLook(std::vector<Action>& out, const View& v);
    void end(Result r, const View& v);
    bool tookOver(const View& v);
    void command(std::vector<Action>& out, double centreHz, const View& v);

    Band band_;
    Phase phase_ = Phase::Find;
    Result result_ = Result::Pending;
    Station best_;
    bool started_ = false;
    double startS_ = 0.0;
    double elapsed_ = 0.0;
    double phaseS_ = 0.0;
    bool askedScan_ = false;
    bool openAsked_ = false;
    bool adopt_ = false;             // play the radio that is already open (the setup chose it)
    bool sawOpening_ = false;
    std::vector<double> rates_;
    std::size_t rateIndex_ = 0;
    bool rateAsked_ = false;
    std::vector<double> centres_;
    std::vector<double> ours_;       // every centre this radio has been at by our doing (and the one it opened on)
    double foreignSinceS_ = -1.0;
    std::size_t step_ = 0;
    double stepS_ = 0.0;
    double reachedS_ = -1.0;
    std::uint64_t lastSeq_ = 0;
    std::vector<double> sum_;        // linear power, summed over this step's frames
    int frames_ = 0;
    double spanHz_ = 0.0;
    double scanStartS_ = 0.0;
    // 0.99.121
    bool fromNow_ = false;           // countPicksFromNow
    bool wentBack_ = false;          // ...and whether it ended back there
    bool again_ = false;             // a look asked for again (lookAgain)
    double returnHz_ = 0.0;          // ...the frequency the person was on when they asked
    std::uint64_t picksBase_ = 0;    // ...and the sources they had chosen by then
    bool soapy_ = false;             // the radio being opened is a SoapySDR one
    bool askedSoapy_ = false;
    double soapyAskedS_ = 0.0;
    int looks_ = 0;                  // looks started (1 or 2)
    double lookStartS_ = 0.0;
    std::vector<std::size_t> order_; // the centres of this look, by index into centres_
    std::size_t pos_ = 0;
    std::vector<char> heard_;        // per centre: at least one frame was judged, in any look
    std::size_t framesJudged_ = 0;
    cascade::core::signal::SignalLook look_;
    cascade::core::signal::Finding signal_;
    double tunedHz_ = 0.0;
    std::function<void(const FrameTrace&)> trace_;
};

}  // namespace cascade::core::firstsound

#endif  // CASCADE_CORE_FIRST_SOUND_HPP
