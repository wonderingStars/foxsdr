// simple_waterfall_logic.hpp - THE SIMPLE VIEW'S WATERFALL, its rules (0.99.122, lane WF1; owner, 15 Dec 2026: "the simple radio should show a simple waterfal for tuning fm am radio" and "make sure it
// perfect"). Everything the page does is decided here: the bands and their channel grids, what part of a band the picture shows, where the radio's own centre goes, what a click, a drag, the wheel
// and the two band keys send to the engine, which stations are marked, what one line of the picture holds, and why a radio cannot receive AM. No Slint type and no engine call: the publisher
// (simple_waterfall_publish.cpp) feeds it the selected radio's state and frames and carries its acts out, so tests/test_slint_host_simple_waterfall.cpp runs all of it without a window.
//
// THE PICTURE IS NOT A SECOND RENDERER: the lines it holds are painted by the Standard view's scrollWaterfallRow (host_logic.hpp) from the frames the Standard view reads.
// NOTHING HERE IS SENT ANYWHERE.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "core/first_sound.hpp"
#include "core/freq_converter.hpp"

namespace foxsdr::swf {

// ---------------------------------------------------------------------------------------------------------------------------------
// the two broadcast bands of the place the computer is set to
// ---------------------------------------------------------------------------------------------------------------------------------
// FM: the first-run look's own band (core/first_sound.hpp: 87.5 to 108 MHz, 76 to 95 in Japan) on a 100 kHz grid. AM (medium wave): 10 kHz channels from 530 to 1700 kHz in the Americas (ITU
// region 2), 9 kHz channels from 531 to 1602 kHz everywhere else, and also when the computer does not say where it is.
struct Region {
    cascade::core::firstsound::Band fm;
    double amStepHz = 9000.0;
    double amLoHz = 531000.0;   // the lowest and highest channel
    double amHiHz = 1602000.0;
};
Region regionFor(std::string_view isoCountry);

enum class BandKind { None, Fm, Am };
BandKind bandAt(double hz, const Region& r);                       // which broadcast band a frequency is in (half a channel of slack at the ends)
double channelStep(BandKind b, const Region& r);                   // 100 kHz, 9 or 10 kHz; 25 kHz outside both bands
double snapChannel(double hz, BandKind b, const Region& r);        // the nearest channel, held inside the band; outside both bands: the nearest 5 kHz
double stepChannel(double hz, int steps, BandKind b, const Region& r);   // `steps` channels up (+) or down (-) from hz, held inside the band

// ---------------------------------------------------------------------------------------------------------------------------------
// what the connected radio can receive
// ---------------------------------------------------------------------------------------------------------------------------------
struct ReachIn {
    bool hasRange = false;             // the driver published its range (fact.radio.<n>.range): absent for the test radio, a recording, a network radio
    double rangeLoHz = 0.0, rangeHiHz = 0.0;   // the RADIO's centre range
    cascade::core::ConverterSetting converter;  // fact.converter.live: the converter in front of the radio
    int directChoice = -1;             // fact.radio.<n>.directSampling: -1 the radio has no such choice (a Blog V4, any other make), 0 automatic, 1 never, 2 the I branch, 3 the Q branch
};
struct Reach {
    bool known = false;                // false: nothing published, so nothing is refused
    double loHz = 0.0, hiHz = 0.0;     // ON THE AIR
    bool directSampling = false;       // medium wave is heard through the radio's direct-sampling input (an RTL-SDR that is not a Blog V4)
};
Reach reachOf(const ReachIn& in);
bool amReachable(const Reach& reach, const Region& r);             // at least 100 kHz of the AM band can be tuned
// "" when AM can be received, else the one sentence that says why (translated).
std::string amRefusal(const Reach& reach, const Region& r);

// ---------------------------------------------------------------------------------------------------------------------------------
// the part of the band the picture shows
// ---------------------------------------------------------------------------------------------------------------------------------
struct Window {
    double loHz = 0.0, hiHz = 0.0;
    double widthHz() const { return hiHz - loHz; }
    bool valid() const { return hiHz > loHz; }
    double fracOf(double hz) const { return valid() ? (hz - loHz) / (hiHz - loHz) : 0.0; }
    double hzAt(double frac) const { return loHz + frac * (hiHz - loHz); }
};
Window bandLimits(BandKind b, const Region& r, const Reach& reach);   // how far the picture may move; invalid (no limits) outside both bands
double windowWidth(BandKind b, double sampleRateHz, const Window& limits);
Window windowAround(double centreHz, double widthHz, const Window& limits);   // moved inside the limits, never narrowed unless the limits are narrower
Window followTuned(const Window& w, double tunedHz, const Window& limits);    // unchanged while hz is well inside; else moved along the band

// The radio's own centre for a tuned frequency and a picture: unchanged while it serves (the tuned channel inside the capture, away from the radio's centre spike, the picture inside the capture),
// else the nearest one that does, held inside the radio's own range.
double chooseCentre(double tunedHz, double centreHz, double sampleRateHz, const Window& w, BandKind b, const Region& r, const ReachIn& radio);

// ---------------------------------------------------------------------------------------------------------------------------------
// what the radio is told
// ---------------------------------------------------------------------------------------------------------------------------------
enum class ActKind { SetMode, SetBandwidth, SetCentre, SetOffset };
struct Act {
    ActKind kind = ActKind::SetOffset;
    double value = 0.0;   // SetMode: the FOXAPI_DEMOD_* number; the others: Hz
};
inline constexpr unsigned kDemodWfm = 2, kDemodAm = 3;   // FOXAPI_DEMOD_WFM, FOXAPI_DEMOD_AM (the publisher checks them against the header)
inline constexpr double kFmFilterHz = 180000.0;

// ---------------------------------------------------------------------------------------------------------------------------------
// the stations marked on the picture
// ---------------------------------------------------------------------------------------------------------------------------------
struct Known {
    double hz = 0.0;
    double snrDb = 0.0;
    std::string name;          // "" none: the mark says the frequency
    bool bookmark = false;     // the person's own
};
struct Mark {
    double pos = 0.0;          // 0..1 across the picture
    double hz = 0.0;
    std::string label;
    int row = -1;              // 0 or 1: the label's row; -1: no room, the line only
};
std::string frequencyLabel(double hz, BandKind b);   // "94.8" (MHz), "909" (kHz)
std::vector<Mark> layoutMarks(std::vector<Known> known, const Window& w, double widthPx, double charPx, BandKind b);

// AM STATIONS: the FM look's judge is for 150 kHz signals, so medium wave has its own. A station is a STEADY carrier that stands above ITS NEIGHBOURHOOD: each frequency's
// middle value over a second and a half is taken first (what comes and goes is not a station), and a channel is judged against the middle of the 40 kHz either side of it
// (one part of the band is often much noisier than another). Measured on a real Blog V4L, 16 Dec 2026: 909, 1089 and 1260 kHz stood 8 to 13 dB up; nothing else above 6.
class AmFinder {
public:
    static constexpr int kFrames = 45;   // frames judged together (30 a second)
    void addFrame(const float* bins, std::size_t n, double centreHz, double spanHz, const Region& r);
    void clear() { seen_.clear(); held_.clear(); frames_ = 0; }
    std::vector<Known> listed() const;
private:
    void judge(const Region& r);
    std::map<std::int64_t, double> seen_;   // frequency -> the most it has stood above its neighbourhood, dB
    std::vector<float> held_;               // the frames being listened to, the part of each that covers the band, one after another
    int frames_ = 0;
    double heldLoHz_ = 0.0, heldBinHz_ = 0.0, heldCentreHz_ = 0.0;
    long long heldBins_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------------------------
// one line of the picture
// ---------------------------------------------------------------------------------------------------------------------------------
inline constexpr float kNoData = -300.0f;
// `cols` columns across the window: the strongest of the frame's bins under each; kNoData where the radio does not capture; the radio's own centre spike bridged over.
void windowRow(const float* bins, std::size_t n, double centreHz, double spanHz, const Window& w, std::size_t cols, std::vector<float>& out);

// The floor and ceiling the colours span, followed slowly, so the noise is dark and a station bright whatever the gain.
struct Levels {
    double floorDb = -100.0, ceilDb = -60.0;
    bool have = false;
    void feed(const std::vector<float>& row);
    void reset() { *this = Levels(); }
};

// The picture's history moved sideways when the window moved: how many columns the content must move LEFT (negative: right).
int shiftColumns(const Window& before, const Window& after, int cols);
struct Pixel { std::uint8_t r, g, b, a; };
void shiftPicture(Pixel* px, int width, int height, int columns, Pixel fill);

// ---------------------------------------------------------------------------------------------------------------------------------
// the frequency marks under the picture
// ---------------------------------------------------------------------------------------------------------------------------------
struct Tick { double pos = 0.0; std::string label; bool major = false; };
std::vector<Tick> frequencyMarks(const Window& w, BandKind b, double widthPx = 1000.0);

// ---------------------------------------------------------------------------------------------------------------------------------
// the page
// ---------------------------------------------------------------------------------------------------------------------------------
struct Input {
    double nowS = 0.0;                 // a steady clock
    int radio = 0;                     // which radio (a change starts the page again)
    bool running = false;
    double tunedHz = 0.0, centreHz = 0.0, sampleRateHz = 0.0, bandwidthHz = 0.0;
    unsigned demod = 0;
    ReachIn reach;
    std::vector<Known> bookmarks;      // the person's bookmarks
    std::vector<Known> fmStations;     // what the FM look has found (names filled when heard)
    std::string heardName;             // the RDS name of the station being heard, "" none
    int source = 0;                    // which kind of source this is (a change forgets what was found on the last one)
    bool realStations = true;          // false: the built-in test signal. Nothing heard on it is a station (the person's own bookmarks stay)
    const float* bins = nullptr;       // a NEW frame only (else null)
    std::size_t binCount = 0;
    double frameCentreHz = 0.0, frameSpanHz = 0.0;
};

struct View {
    Window window;
    BandKind band = BandKind::None;    // the band the picture shows
    int lit = 0;                       // which key is lit: 0 none, 1 FM, 2 AM
    double vfoPos = 0.5, vfoHalf = 0.0;
    bool vfoShown = false;
    double tunedHz = 0.0;
    std::vector<Tick> ticks;
    std::vector<Mark> marks;
    std::string value;                 // "Tuned to 94.8 megahertz, FM": the screen reader's words
    std::string note;                  // "" or one plain sentence (why AM cannot be received; that AM comes through direct sampling)
    bool stopped = false;
    bool amOk = true;
    bool canDown = false, canUp = false;   // the arrow keys at the picture's sides: there is band left that way
};

class Controller {
public:
    explicit Controller(Region r) : region_(r) {}
    const Region& region() const { return region_; }

    // Every tick while the page is shown. The acts are what keeps the picture whole (the radio's centre moved under the same tuned frequency).
    std::vector<Act> tick(const Input& in, double widthPx);
    // The page went away: a drag ends; nothing else is forgotten.
    void hidden();

    std::vector<Act> chooseBand(BandKind b);              // the FM and AM keys
    std::vector<Act> click(double frac, double widthPx);
    std::vector<Act> drag(double frac, double widthPx);
    void dragEnd();
    std::vector<Act> step(int steps);                     // the wheel and the up and down keys
    std::vector<Act> page(int dir);                       // the arrow keys: half of what the picture shows, down (-1) or up (+1)

    // THE PAGE'S STATION KEYS ON AM: the stations the picture marks, lowest first. On another band there are none and the keys stay the page's own (FM).
    bool onAm() const { return view_.band == BandKind::Am; }
    std::vector<Known> amStations() const;

    const View& view() const { return view_; }
    double askedTunedHz() const;                          // what was last asked for, until the radio says so itself

    // WHAT IS REMEMBERED ON THIS PC: the last frequency heard in each band ("f=94800000,a=909000"), read leniently. Nothing of it is sent.
    std::string memory() const;
    void loadMemory(const std::string& text);
    double lastFmHz() const { return lastFm_; }
    double lastAmHz() const { return lastAm_; }

private:
    std::vector<Act> tuneTo(double hz, BandKind b);       // mode and filter when they differ, the radio's centre when needed, the offset
    std::vector<Known> knownNow(BandKind b) const;
    void rebuild(double widthPx);
    void placeWindow(bool force);
    double pageTarget(int dir) const;                     // where an arrow key takes the tuning (where it is: nowhere to go)
    double firstFrequency(BandKind b) const;

    Region region_;
    Input in_;                        // the last tick's (bins not kept)
    View view_;
    AmFinder am_;
    std::map<std::int64_t, std::string> names_;   // names heard, by 100 kHz channel
    double lastFm_ = 0.0, lastAm_ = 0.0;
    double lastSeenTuned_ = 0.0;
    double askedTuned_ = 0.0, askedCentre_ = 0.0, askedAt_ = -1.0e9;
    unsigned askedDemod_ = 0;
    double steadySince_ = 0.0, steadyHz_ = 0.0, rideSince_ = -1.0e9;
    bool dragging_ = false;
    double dragFrac_ = 0.0, widthPx_ = 1000.0, edgeAt_ = 0.0, holdHz_ = 0.0;
    // A radio whose centre does not move when told (a sound card: the engine moves its VFO instead): seen by asking once, then only the offset is sent.
    bool centreFixed_ = false, checkCentre_ = false;
    double centreBefore_ = 0.0, offsetBefore_ = 0.0;
    BandKind seek_ = BandKind::None;  // a band key with nothing to go by: take the strongest found, once
    double seekUntil_ = 0.0;
    BandKind pressedBand_ = BandKind::None;   // the key just pressed, until the radio is in that band
    bool amRefused_ = false;          // the AM key was pressed on a radio that cannot
};

}  // namespace foxsdr::swf
