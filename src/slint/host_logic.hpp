// The Slint host's pure logic: everything the main screen shows is computed from the C API table's state by
// these functions, and every key the operator presses becomes one submit() through them. No Slint type and
// no engine header appears here - only foxsdr_api.h - so the host stays a table client and this file is
// tested without a window (tests/test_slint_host_logic.cpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "foxsdr_api.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include "core/access_number_format.hpp"
#include <deque>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace foxsdr::slinthost {

// ---- the counter's ten figures: GHz, MHz x3, kHz x3, Hz x3 ----
std::array<int, 10> digitsOf(double hz);                   // clamped to 0 .. 9 999 999 999
int leadingZeros(const std::array<int, 10>& digits);       // how many leading figures draw dim (at most 9)
double stepOfDigit(int index);                             // 0 = 1 GHz ... 9 = 1 Hz
const char* placeName(int index);                          // "GHz", "100 MHz", ... "1 Hz"; "" out of range

// ---- modes ----
const char* modeName(std::uint32_t demod);                 // FOXAPI_DEMOD_* -> "NFM" .. "RAW", else "?"
int modeIndex(std::uint32_t demod);                        // the strip's segment index 0..7, -1 unknown
std::uint32_t demodOfIndex(int index);                     // the segment's FOXAPI_DEMOD_*
// The tuning key's step (Ctrl+Up / Ctrl+Down, the "Tune step" picker's start value): the key table says "Tune up one step (10 kHz)" and the classic window steps the 10 kHz digit, so the Slint window
// starts at 10 kHz too (screen stage S6, B5: it started at 12.5 kHz, which the label never said).
constexpr double kDefaultTuneStepHz = 10000.0;
double modeStepHz(std::uint32_t demod);                    // the tuning step per mode (NFM 12.5 kHz, WFM 100 kHz, AM 9 kHz, else 1 kHz)

// ---- the four lists a radio has of its own (screen stage S6, B1) ----
// GAINS, ANTENNAS, SAMPLE_RATES and DECODERS differ from radio to radio; every other list is the engine's, one for all.
bool isPerRadioList(std::uint32_t list);
// One item of a list as RADIO `radio` (1-based) has it: the four per-radio lists are asked for that radio by read_radio_list (so the screen does not depend on where the session's focus is),
// anything else, an engine without FOXAPI_CAP_RADIOS and radio 0 by read_list (the focus). Same contract as read_list: the count, `out` filled below it, negative = refused.
std::int32_t readListFor(const FoxEngineApi* api, FoxSession* session, std::uint32_t radio, std::uint32_t list, std::uint32_t index, FoxListItem* out);

// ---- readouts ----
// LANE K (access): the number format the readouts use: nullptr = today's text, a dot and no grouping, byte for byte (the default; every test sees it). Set from the Accessibility section
// ("Follow the Windows regional settings"); fmtMHz, fmtKHz, spanText and cursorText then write the decimal sign the symbols name (core/access_number_format.hpp formatNumber).
void setNumberLocale(const cascade::core::access::NumberSymbols* symbols, cascade::core::access::DigitPolicy policy = cascade::core::access::DigitPolicy::Latin);
std::string fmtNumber(double v, int decimals);                // lane X: a figure in the readouts' own number format (the Windows decimal sign when the person asked for it), `decimals` places
std::string fmtMHz(double hz);                             // "145.500000 MHz"
// A number as the person's Windows writes it (owner decision 73): the decimal sign the symbols name when the setting follows Windows, a dot otherwise. For what is DISPLAYED only: a file,
// a log, an export and anything a machine reads keeps the dot. `plus` writes a leading + on a value that is not negative.
std::string fmtNum(double v, int decimals, bool plus = false);
// `text` was made with the number `v` written "%.<decimals>f" (a dot): the same text with that number written the Windows way. Text that does not hold it is returned unchanged.
std::string localizeNumber(const std::string& text, double v, int decimals);
std::string fmtRate(double hz);                            // "2.400 MS/s", "--" when there is no rate
std::string fmtKHz(double hz);                             // "12.5 kHz"
// THE SMALLEST WINDOW a person can drag the window to (window strip lane, measured): 1024 x 640. The receiver strip folds to a second row (the STOP key with its lamps and the
// antenna-power key drop under the frequency, mode, gain, squelch and volume) and the spectrum toolbar folds under the tabs, so every control is in the window from 1024 px wide;
// 640 is the height at which the folded strip (104 + 81 px), the tab rows (32 + 32), the spectrum and the rail down to FOLD all fit (the window layout needs 626). The bounded drive
// runs may still ask for smaller sizes: they exist to look at narrow layouts. (The first value, 1480 x 560, cut the strip off below it and kept a 1366 x 768 laptop from a window it fits.)
constexpr float kMinWindowW = 1024.0f;
constexpr float kMinWindowH = 640.0f;
// LOOK REVIEW B2: the window toolkit can fault while painting a PICTURE of a window taller than any screen (an access violation inside its item-tree walk: 4 of 8 runs of the review's
// clips script at 4400 to 8000 px tall, none in 8 runs at 2200 px or less; docs/multi-radio-records/window-followups.md). A bounded run that takes a picture of a window taller than
// kMaxShotWindowH (an 8K screen is 4320 px) is told so in one plain sentence. It is a WARNING, not a refusal: about twenty committed drive scripts take their pictures of 4400 to 8000 px
// windows and pass; refusing them would fail the gates, so the open row is to shorten those windows. `sizeEnv` is FOXSDR_SLINT_SIZE ("<w>x<h>", may be null or empty); "" = nothing to say.
constexpr unsigned kMaxShotWindowH = 4320;
std::string tallShotWarning(const char* sizeEnv, bool scriptHasShot);
std::string wholeDbText(double db);                       // "-85 dB"; a value that rounds to zero reads "0 dB", never "-0 dB"
std::string spanValueText(double hz);                     // "2.400 MHz": the span with its unit and without the word SPAN (for a sentence that has its own word)
std::string spanText(double hz);                           // "SPAN 2.400 MHz" (GHz / MHz / kHz / Hz by size)
std::string cursorText(double hz, double db);              // "145.212 MHz · -78.4 dB"
std::string axisUnit(double spanHz);                       // the frequency axis's unit word
// The typed editor's entry: "145.5", "145.5 MHz", "145500 kHz", "145500000", "7,074" -> Hz. A bare number under
// 100 000 is MHz, else Hz. False for anything that is not a frequency.
bool parseFrequencyHz(const std::string& text, double& hz);
// The same; `ambiguousComma` is set (and the text refused) when the text has ONE comma and exactly three digits after it on a computer whose decimal sign is a dot ("14,200").
bool parseFrequencyHz(const std::string& text, double& hz, bool* ambiguousComma);
// The plain sentence that says why such a text was refused (translated).
std::string typedCommaSentence();
// The click-to-tune snap: the nearest multiple of the mode's step (no snap when shift is held or step <= 0).
double snapToStep(double hz, double stepHz, bool shift);
// The zoom window: a new span about a fixed point (the pointer's fraction), kept inside the full span.
struct ViewWindow { double centreHz; double spanHz; };
ViewWindow zoomAbout(ViewWindow view, double fullCentreHz, double fullSpanHz, double factor, double aboutFrac, double minSpanHz);
ViewWindow panBy(ViewWindow view, double fullCentreHz, double fullSpanHz, double dFrac);

// ---- the strip's dials as sliders ----
double squelchNorm(double squelchDb);                      // -120..0 dB -> 0..1; the table's -200 (always open) sits at 0
double squelchDbFromNorm(double norm);
bool squelchAuto(double squelchDb);
double levelNorm(double audioLevelDb);                     // the VOLUME meter's -60 dB floor -> 0, 0 dBFS -> 1
std::string levelText(double audioLevelDb, bool haveAudio); // "-12.4 dB", "-60 dB" at or below the floor, "--" with no audio
std::string gainText(bool haveStage, bool agcOn, double value, const std::string& unit); // "N/A", "AUTO", "32 dB"
// The words beside the gain slider (user bug A, 2026-11-23): under automatic gain the slider is off, and these say why instead of leaving a dead control:
// "Automatic gain is on. Switch it off to set the gain by hand."; otherwise "<stage> stage . <radio>" (the stage the slider sets, and the radio).
std::string gainHintText(bool agcOn, const std::string& stage, const std::string& device);

// ---- the spectrum's axes (positions as fractions 0..1 of the plot: Slint floats are 32-bit) ----
struct Tick {
    double frac;
    std::string label;
};
// Nice 1-2-5 steps about `targetPx` apart; labels in MHz with the decimals the step needs. Empty for a
// degenerate span or width.
std::vector<Tick> frequencyTicks(double centreHz, double spanHz, double widthPx, double targetPx = 80.0);
// A line every 10 dB from the ceiling down; labels at 20 dB multiples when the pitch is under 40 px.
std::vector<Tick> dbTicks(double dbMin, double dbMax, double heightPx);
double fracOf(double hz, double centreHz, double spanHz);
double hzAt(double frac, double centreHz, double spanHz);
// The waterfall's age strip: "now" at the top, then the smallest nice step (1, 2, 5, 10, 15, 30 s, 1, 2, 5, 10,
// 30, 60 min) whose labels sit at least `minPitchPx` apart over the history the picture holds.
std::vector<Tick> ageTicks(double historySeconds, double heightPx, double minPitchPx = 48.0);

// ---- paint only on a new frame ----
bool isNewFrame(std::uint64_t seq, std::uint64_t lastSeq);

// ---- the painters: they work on a caller-owned RGBA buffer, so nothing is allocated per frame ----
struct Rgba {
    std::uint8_t r = 0, g = 0, b = 0, a = 0;
};
Rgba heat(float t);                                        // the strength key's ramp, t clamped to 0..1
enum class TraceMode { Normal, PeakHold, Average, Persistence, MinHold };
struct TraceState {
    std::vector<float> peak;                               // the highest level each column has reached
    // WHAT IS HELD BELONGS TO A FREQUENCY (0.99.122). When paintTrace is told which frequencies its bins cover, the held values are also kept by frequency (`byHz`, one value a bin-wide cell,
    // NaN = never heard) and the column arrays above are rebuilt from them whenever the shown view moves: zoom, pan, Full span, retune. A change of bin width starts them again.
    std::vector<float> byHz;
    double cellHz = 0.0;
    long long firstCell = 0;
    int heldMode = -1;
    double shownLoHz = 0.0, shownHiHz = 0.0;
    std::uint32_t shownW = 0;
    std::vector<float> average;                            // the running power average per column
    float averageAlpha = 0.1f;
    // PERSISTENCE (lane S1, docs/multi-radio-records/screen-s1.md): how much of the picture's history each cell keeps. `density` is one float a pixel of the trace picture: every frame it is multiplied by
    // `decay` (the fraction kept, 0.5 .. 0.999) and the frame's trace adds 1 to the cells it passes through; a cell that the trace visits on every frame settles at 1 / (1 - decay) and is drawn
    // fully lit, one it visits on a third of them a third as bright. The decay per frame is the host's (exp(-1 / (tau * frames per second))): Fast tau 0.3 s, Medium 1 s, Slow 3 s.
    std::vector<float> density;
    float decay = 0.93f;
    // LANE B (docs/multi-radio-records/screen-b.md): MinHold's lowest level each column has reached (S5); the SHAPE of the live trace, 0 line, 1 filled (the area under it), 2 bars (a histogram: bars of 4 columns, S6);
    // and the REFERENCE trace (S22): one level in dBFS per column of the picture, NaN where the saved trace does not reach, drawn behind the live one when `showReference`.
    std::vector<float> minHold;
    int shape = 0;
    std::vector<float> reference;
    bool showReference = false;
};
void resetTrace(TraceState& state);
// Clears the buffer to transparent and draws the live trace, and in PeakHold / Average the bold held trace
// over it. `bins` are dBFS, `dbMin..dbMax` the display range.
void paintTrace(Rgba* px, std::uint32_t width, std::uint32_t height, const float* bins, std::size_t binCount,
                double dbMin, double dbMax, TraceState& state, TraceMode mode, Rgba live, Rgba held, Rgba average, double loHz = 0.0, double hiHz = 0.0);
// Scrolls the picture down one row and paints the frame along row 0 through heat().
// `lut` (lane B, S7): 256 colours to paint with instead of heat(); nullptr = the classic map.
// THE WATERFALL'S HISTORY UNDER A MOVING VIEW (0.99.122). Every line is kept as it was first painted, with the frequencies it covers, and a view that moves (pan, zoom, Full span, retune) is drawn
// again from those: a line is only ever resampled once from its original, so any number of small steps or zooms cannot make it creep, and Full span brings back what zooming in had put outside.
// Zoomed out, the brightest of the columns that fall together is shown, so a narrow line is not lost; what a line never covered is `fill`. Nothing is shown under a scale that is not its own.
struct WaterfallHistory {
    std::vector<Rgba> rows;                                  // a ring of h lines of w, as painted
    std::vector<std::pair<double, double>> span;             // the frequencies of each
    std::uint32_t w = 0, h = 0, head = 0, count = 0;
    double shownLoHz = 0.0, shownHiHz = 0.0;                 // the view the picture on screen is drawn for
    void clear() { *this = WaterfallHistory(); }
};
// after scrollWaterfallRow painted a new line into the picture's top row: keep it
void keepRow(WaterfallHistory& s, const Rgba* picture, std::uint32_t w, std::uint32_t h, double loHz, double hiHz);
// every painted frame, before any new line: redraw the picture when the view moved by half a column or more. True when it did.
bool showRows(WaterfallHistory& s, Rgba* picture, std::uint32_t w, std::uint32_t h, double loHz, double hiHz, Rgba fill);
void scrollWaterfallRow(Rgba* px, std::uint32_t width, std::uint32_t height, const float* bins, std::size_t binCount,
                        double dbMin, double dbMax, const Rgba* lut = nullptr);

// ---- the status bar: the IA's seven cards, in order, from the table's state ----
enum class CardTone { Neutral, Good, Warn, Err };
struct StatusCardModel {
    std::string key;
    std::string value;
    std::string detail;                                    // the one-line detail beside the value
    CardTone tone = CardTone::Neutral;
    bool lampShown = false;
    bool lampLit = false;
    bool lampRed = false;
    std::vector<std::string> lines;                        // the detail lines a click expands
};
// What the status cards need beyond FoxReceiverState: read from the table's lists by the host.
struct HostExtras {
    std::string gainText;                                  // "32 dB", "AUTO", "N/A"
    std::string antenna;                                   // "" when the radio has one antenna
    double ppm = 0.0;
    bool havePpm = false;                                  // the table does not publish the correction yet: shown only when known
    int webPort = 0;
    std::string webBind;
    std::string webRefused;                                // the refusal sentence, "" none
    double outputRate = 0.0;                               // decoder output lines per second
    double outputMeanS = 0.0;
    bool outputMeasured = false;
    std::string recorderValue;                             // "IQ + AUDIO", "FULL", "STALLED"; "" = derive from the flags
    std::string recorderDetail;
    std::string standInSentence;                           // "" none; else the sentence saying the signal generator stands in for a radio that did not open (hw-findings item 4)
    std::string dropSentence;                              // "" none; else the sentence of the "samples are being dropped" warning of the first radio that has one (core/drop_warning.hpp; lane KM1, 0.99.121)
    std::string muteOwnSoundFact;                          // fact.mute.ownSound / fact.mute.dataOnly (lane MU2): the holders of the sound that have sound of their own / are data decoders ("" both = every holder is called as before)
    std::string muteDataOnlyFact;
    std::string faultSentence;                             // "" none; else a stopped stream's whole sentence, written for the person (an HPSDR radio's): shown beside the FAULT chip
};
std::vector<StatusCardModel> statusCards(const FoxReceiverState& state, const HostExtras& extras);

// HostExtras::standInSentence and faultSentence for the SELECTED radio, as the engine words them (lane RF2). `fact` reads one fact.* key. The first radio's are the status facts (fact.source.standin
// says the generator stands in; its sentence is the source line, or the sound card's "not connected" line); a later radio's are its own refusal and stop reason, never the first radio's.
struct RadioTrouble {
    std::string standIn, fault;
};
RadioTrouble selectedRadioTrouble(int radio, const std::function<bool(const char* key, std::string& value)>& fact);

// The decoder output rate over a window of at least two seconds, "measuring" until the window has filled.
class OutputRate {
public:
    void add(std::uint64_t linesTotal, std::int64_t nowMs);
    bool measured() const;
    double perSecond() const;
    double meanSeconds() const;
    void reset();

private:
    struct Sample { std::uint64_t total; std::int64_t ms; };
    std::deque<Sample> samples_;
    static constexpr std::int64_t kWindowMs = 2000;
};

// ---- lines and hints the main screen shows ----
std::string rateLine(const FoxReceiverState& state);                 // "2.400 MS/s · ch 12.5 kHz · underruns 0"
std::string sourceLine(const FoxReceiverState& state, const std::string& band);  // "RTL-SDR Blog V4 · 2 m amateur"
std::string modeHint(const FoxReceiverState& state);                 // "Passband 12.5 kHz · step 12.5 kHz · more in Signal › Radio"
// ---- the bookmark names on the spectrum (docs 6.52) ----
// The row each bookmark's name lands on, or -1 for a name left off (its tick still shows). The classic window's rule
// (gui/bookmark_marker_geometry.hpp, 0.99.54): favourites are placed first so they win whichever row they land on;
// a name's extent runs from 3 px right of its tick for charPx a character, must clear 6 px of every name already on
// a row, and tries the rows from the top; a name that would run off the right edge, or an empty one, is not placed.
// `rows` is the budget: 1 with "Stack close names" off, 3 (kBookmarkNameMaxRows) with it on. One answer per mark,
// in the marks' own order.
struct BookmarkName { double pos = 0.0; std::string label; bool favourite = false; };   // pos 0..1 of the plot width
constexpr int kBookmarkNameMaxRows = 3;
constexpr double kBookmarkNameGapPx = 6.0;
std::vector<int> bookmarkNameRows(const std::vector<BookmarkName>& marks, double widthPx, double charPx, int rows);

std::string tuneHint(bool converterActive);
std::string biasHint(bool present, bool on);
std::string waterfallFootRight(const FoxReceiverState& state, const std::string& decoder);  // "NFM · decoding: APRS", "STOPPED"

}  // namespace foxsdr::slinthost
