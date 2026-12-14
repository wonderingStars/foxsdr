// plugin_ui.hpp - drives the plugin capabilities that contribute to the GUI.
//
// The counterpart to PluginRunner, and deliberately a separate class. The
// runner owns decoder instances and is driven from the DSP thread under a
// lock; everything here is created, polled and destroyed on the GUI thread and
// needs no synchronisation at all. Merging them would have put a mutex around
// per-frame UI polling to protect state the DSP thread never touches, and
// would have tied the lifetime of a satellite tracker - which consumes no
// signal - to the audio chain.
//
// WHOSE IT IS (the pump move's step P3). This object belongs to the FRONT END's thread: the window builds it over the engine's
// PluginApiCore (the half of the plugin system that IS thread-safe - grants, the stop set, request queues, settings, the
// request_tune records) and is the only thing that ever calls rebuild(), poll() or the instance-touching members. The engine
// never does: it posts a PluginDirective (core/plugin_directive.hpp) and the window applies it with apply(), at the head of its
// frame's poll. A front end with no window (the headless engine) lets the engine drive a PluginUi of its own through the same
// apply() on its own thread. Everything that a plugin's own thread may reach - tuneRequestFromPlugin, the host services - is
// guarded, because a plugin may call request_tune and the clock from a worker.
//
// IMAGE DECODERS ARE NOT HERE, and that is the same rule applied honestly:
// they consume samples, so they belong to PluginRunner with the other
// decoders. They were created here while nothing routed samples to them, which
// made a capability that could never produce anything look implemented.
//
// THE TUNE PERMISSION, which is the one security-shaped decision here:
// a plugin that can move the VFO can also fight the user for it, or sit on a
// frequency they did not choose. So the host answers request_tune with
// CASCADE_TUNE_DENIED unless the user has explicitly granted that plugin
// control, the grant is per-plugin, and it defaults to off.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#ifndef CASCADE_CORE_PLUGIN_UI_HPP
#define CASCADE_CORE_PLUGIN_UI_HPP

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <memory>

#include "core/plugin_abi.h"
#include "core/plugin_api.hpp"
#include "core/plugin_directive.hpp"
#include "core/plugin_host.hpp"
#include "core/plugin_ui_data.hpp"

namespace cascade::core {

// (HostTrack, HostPath and the visibility rule they are drawn by - trackPresentation, pathPresentation, visibleTrackCount,
// the fade and drop ages - moved to core/plugin_ui_data.hpp, which the views include instead of this header.)

// --- Observed altitudes along a trail ---------------------------------------
//
// WHY THE HOST KEEPS THIS AT ALL. A CascadePathPoint carries a latitude and a
// longitude and nothing else (see the ABI), so the altitude at a trail vertex
// is genuinely not in the data a plugin hands over, and colouring a trail per
// segment from the path alone would mean inventing it. The way out is not to
// change the ABI - plugins are shipped binaries and the vertex type is fixed -
// but to notice that the host ALREADY SEES the missing number: poll() reads
// every track's latDeg, lonDeg and altM together on every frame. So the host
// records what it saw, and later answers "what altitude did this aircraft have
// when it was HERE" from its own observations.
//
// THAT IS RECORDED OBSERVATION, NOT INTERPOLATION, and the distinction is the
// whole justification. A vertex the host watched the aircraft pass through
// gets the altitude that was reported at that moment; a vertex it never
// observed - a trail that predates this session, a plugin that plots a
// predicted track - is reported honestly as "no altitude here" and draws in
// the owner's single colour, rather than borrowing a neighbouring vertex's
// number and inventing a climb that never happened.
//
// KEYED ON (PLUGIN, TRACK ID), which is the pairing pathPresentation already
// uses to match a trail to its owner and for the same reason: two sources may
// key on the same ICAO address or MMSI, and an id alone is not an identity
// across plugins.

// How many observations one track keeps. An ADS-B trail is 48 vertices spaced
// 200 m or more apart, so 256 covers five times the longest trail the shipped
// decoder can draw and still costs 6 KB for an aircraft - which is the point
// of a bound rather than a growing list: a target heard all day cannot turn
// into unbounded memory, and the oldest observation to fall off the end is by
// construction older than any vertex still being drawn.
inline constexpr std::size_t kAltObservationsPerTrack = 256;

// The most paths (trails, ground tracks, footprints) the host reads from ONE plugin per poll. It was 64, so a plugin with more aircraft than that (the ADS-B plugin
// follows over a hundred at a large airport) had a trail for the first 64 and none for the rest. It now sits just above kMaxTracksPerPlugin (4000, one trail per target
// and a few predicted tracks and footprints beside them), so every target that has a trail gets it. When a plugin reaches it the map says so (kit_publish_mapj.cpp).
inline constexpr std::uint32_t kMaxPathsPerPlugin = 4096;

// AND A TOTAL FOR THEIR POINTS (review R3, core-2 5). The per-path bound (kMaxPathPoints, 20000) times the path count above would let one plugin make the host copy 4096 x 20000
// points, over a gigabyte, in a single poll (and a failed allocation there was not caught). The old worst case, 64 paths of 20000 points (about 20 MB), is the budget: a plugin's
// paths are copied in the order it lists them until the points are spent, and the rest of that poll's paths are not read. A real trail is tens to a few hundred points.
inline constexpr std::size_t kMaxPathPointsPerPlugin = 64u * 20000u;

// AND THE AGGREGATE, which the per-track bound alone does not state: the store
// holds one ring per LIVE track, and kMaxTracksPerPlugin is 4000, so a single
// plugin saturating its own cap costs 4000 x 256 x 24 bytes, about 24 MB. That
// is the worst case a deliberately abusive plugin could reach, not anything
// real traffic produces (a busy ADS-B site tracks a few hundred aircraft, some
// 1.5 MB), and it is bounded and reclaimed - the per-frame eviction below
// releases a track's ring as soon as the track stops being published.

// How far a track must have moved since its last observation before another
// one is recorded, in metres.
//
// A CHURN GUARD, not a measurement. Without it a parked aircraft, or one whose
// source re-reports the same position twice a second, would push an identical
// observation every frame and flush every real position out of the ring within
// five seconds - so a trail with genuine history would answer "no altitude
// here" for every vertex of it. 50 m is comfortably below the 200 m minimum
// spacing of a trail vertex, so nothing a trail can draw is ever skipped, and
// comfortably above the metre-scale jitter a reported position carries.
inline constexpr double kAltObservationMinMoveM = 50.0;

// THE ALTITUDE OF A TRAIL VERTEX IS DECIDED ONCE, WHEN THE VERTEX IS FIRST SEEN, AND NEVER AGAIN (0.99.121, a tester on 0.99.120: "I saw ribbons changing
// color after the plane had passed"). The rule the owner set: a segment's colour is decided when it is flown and never changes afterwards, for as long as the
// segment is on the map. Looking each vertex up in the ring of observations at every frame broke it three ways: the ring holds the newest 256 observations, a
// trail of 48 vertices spaced further apart than five observations outlives it (a jet's trail is a minute and more of flight, the ring about fifty seconds) and the
// older vertices lost their altitude as the aircraft flew on; a track that missed one poll had its whole ring erased; and a trail that crosses itself within the
// tolerance took the altitude of whichever pass was nearer, which changed when the aircraft came back. The decision is remembered per (plugin, track id), keyed on
// the vertex's exact position (a plugin's trail keeps the vertices it published), for the newest kAltMemoVertices vertices of the trail; it lives while the trail is
// published, and for kAltMemoGracePolls polls after (a trail that flickers keeps its colours); at most kAltMemoTracks trails are kept.
//
// WORST CASE OF THE MEMORY: kAltMemoTracks x kAltMemoVertices x about 72 bytes (a hash node, its key and the order list), 4096 x 64 x 72 = 19 MB, below the 24 MB the
// observation store itself can reach. What real traffic costs: 500 aircraft x 48 vertices x 72 bytes = 1.7 MB.
inline constexpr std::size_t kAltMemoVertices = 64;
inline constexpr std::size_t kAltMemoTracks = 4096;
inline constexpr std::uint32_t kAltMemoGracePolls = 600;   // a poll is a frame: ten seconds at 60 a second, twenty at 30
// A trail vertex first seen together with at most this many others is one the aircraft has just flown: it takes the NEWEST observation within reach (where the
// aircraft is now). More than that at once (the first sight of a whole trail) there is no "now" to ask: the nearest observation answers.
inline constexpr std::size_t kAltMemoIncrementalMax = 4;

// How close an observation has to be to a queried position to answer for it,
// in metres.
//
// BOUNDED FROM BOTH SIDES. It must be UNDER half the 200 m minimum spacing
// between trail vertices, or a vertex could be handed its NEIGHBOUR's altitude
// - and a climbing aircraft's neighbouring vertices are deliberately different
// colours, so that error would draw a band boundary in the wrong place. It
// must also be OVER the difference between a trail vertex and the track
// position it was recorded from, which is zero when the plugin plots the
// positions it reported and a few tens of metres when it resamples them.
//
// 80 m, not 100 m, and the correction is worth recording: 100 m is EXACTLY
// half of 200 m, so it had no margin at all on the side that matters, and a
// vertex landing midway between two observations was decided by which was
// nearer by fractions of a metre. 80 m leaves a real 20 m of it.
//
// AND THE 200 m IS THE SHIPPED DECODER'S, not a rule the host enforces. A
// plugin is free to publish vertices closer together than that, and one that
// does can hand a vertex an observation from just beyond its neighbour. The
// failure is a segment drawn in an adjacent band's colour - a picture slightly
// wrong about where a climb crossed a boundary, never a wrong position and
// never invented data.
inline constexpr double kAltObservationToleranceM = 80.0;

// How much altitude change is worth an observation on its own, in metres.
// Roughly a hundred feet - below the height of any band boundary this store
// feeds, so a climb cannot cross a colour boundary without being recorded, and
// far above the metre-scale wobble a barometric altitude reports while parked.
inline constexpr double kAltObservationMinClimbM = 30.0;

// Slack on the cached bounding box used to reject a query before scanning the
// ring, in degrees. About 120 m of latitude - comfortably more than the
// tolerance above, so the cheap test can only ever admit a query the real
// distance test would then judge properly; it must never reject one the scan
// would have answered.
inline constexpr double kAltObservationBoundsPadDeg = 0.0011;

// Whether there is anything the map would actually DRAW - which is the only
// honest reason to open the map window on the user's behalf.
//
// Asking "are there any tracks at all" instead is a trap, and was one: a
// source that never evicts (the shipped ADS-B decoder does not) keeps
// reporting targets the staleness rule has dropped, so the window was demanded
// again on every single frame, opened itself over whatever the user was doing,
// showed "0 targets", and could not be closed - the close button cleared the
// flag and the next frame set it straight back. Measured on the application
// with a probe reporting one aircraft at ageMs = 3600000.
//
// Paths count too, and by the same rule: an orphan path with no owning track
// is drawn (see pathPresentation), so it is a real reason to open the window,
// while a trail whose owner has been dropped is not.
bool anyVisibleTarget(const std::vector<HostTrack>& tracks,
                      const std::vector<HostPath>& paths);

// Whether the host may open the map ON THE USER'S BEHALF this frame.
//
// A TRANSITION, not a state, and that is the whole of it: asking
// anyVisibleTarget() every frame and opening the window whenever it says yes
// makes the close button useless in the ORDINARY case, not just the stale one.
// A source that keeps hearing its targets - which is what an ADS-B receiver
// does all day - answers yes on every frame, so the click cleared mapOpen_ and
// the next frame set it straight back. Measured on the application with a
// probe reporting one aircraft at ageMs = 0: the map was still there 10 s
// after a close whose hover highlight was confirmed on the button.
//
// Firing only on nothing -> something keeps what the self-open is for (the
// first target of a session brings the map up without the user hunting for a
// menu) and gives up nothing else: a user who closes it stays closed until the
// air genuinely goes quiet and something new arrives.
//
// UNUSED BY THE HOST SINCE 0.79.1: the application no longer opens a map
// page on its first target - the user asked for it to start on the main
// screen alone and open nothing they did not open. The function and its
// tests stay as the record of what an edge-driven open has to look like,
// should a plugin ever want the behaviour behind a switch of its own.
inline bool mapSelfOpens(bool hadVisibleLastFrame, bool haveVisibleNow) {
    return haveVisibleNow && !hadVisibleLastFrame;
}

// (HostPanel, HostInstrument and PluginWindows moved to core/plugin_ui_data.hpp, with the other data the views draw.)

// (HostServices moved to core/plugin_directive.hpp, where a directive carries it.)

// ---------------------------------------------------------------------------
// The host bridges behind CascadeHostApi, counted
// ---------------------------------------------------------------------------
//
// THE HOST'S OWN ACCOUNTING OF A PROMISE IT MAKES IN THE ABI, and the only way
// to check that promise that is not itself undefined behaviour.
//
// plugin_abi.h (CascadeHostClientApi::attach) hands a plugin "a table that
// remains valid for as long as the plugin is loaded" and tells it to store the
// pointer. Every plugin that asks the host anything does, and one of them -
// Survey Engine - asks for the time from inside its decoder's destroy(), to
// timestamp the dwell it is finishing. The host used to free those tables in
// PluginUi::clear(), while every module was still mapped, and ~AppWindow
// destroyed the PluginUi they point at BEFORE the decoder instances that hold
// them. What the plugin then read was freed memory: an access violation on
// Windows, and on Android a surviving read followed by a lock of a destroyed
// mutex, which libc++ turns into an abort. Both were reported from the field
// on the same day, from the same plugin, at shutdown.
//
// A test cannot catch that by CALLING through a freed bridge - freed memory
// usually reads back intact, so such a test passes against the defect it is
// named for. It has to ask how many bridges EXIST, which is what these answer.
//
//   hostBridgeCount()          bridges handed out and not reclaimed. One per
//                              plugin that has ever attached, reused across
//                              rebuilds, and reclaimed only at process exit -
//                              after every module has been unmapped, which is
//                              the last moment a plugin's code can run.
//   attachedHostBridgeCount()  of those, how many still have a live PluginUi
//                              behind them. A detached bridge is safe to call
//                              and answers the ABI's "nothing".
std::size_t hostBridgeCount();
std::size_t attachedHostBridgeCount();

// ---------------------------------------------------------------------------
// Audio mute while a data decoder is running on its own frequency
// ---------------------------------------------------------------------------
//
// WHY THIS EXISTS. An I/Q decoder is handed the whole raw device band and does
// its own tuning inside it; the audio chain, meanwhile, keeps demodulating
// whatever the VFO happens to sit on. On ADS-B at 1090 MHz there is no
// modulation an FM discriminator can make sense of, so the speakers get full-
// scale hiss for as long as the decoder runs - measured on the real
// application at a WASAPI session peak of 0.35-0.44 while the map was tracking
// an aircraft. Turning the volume down is not the answer, because the volume
// is a setting the user has to remember to put back.
//
// WHY IT IS A POLICY AND NOT A FLAG. Three separate things have to agree about
// it - the pipeline (which silences), the Sinks panel and the browser (which
// have to SAY why), and the popup that offers to stop the plugin - and they
// have to agree frame by frame as the receiver moves. Computing it in three
// places is how they come to disagree, so it is computed once, here, from
// values with no ImGui, no pipeline and no plugin handles in them, which is
// also what makes it testable without a radio.
//
// EVERYTHING IN THESE TYPES IS A SNAPSHOT the caller has already gathered.
// Nothing here calls into a plugin: the preset API is the plugin's own code
// and must not be run once per frame per plugin from inside a mute decision.

// (MutePreset - one preset as the decoder surfaces read it - moved to core/plugin_ui_data.hpp; see the header comment there.)

// One plugin's contribution to the decision.
struct MutePlugin {
    std::string key;   // module file name (pluginKey)
    std::string name;  // display name - this is what the popup and banner say
    // ACTUALLY DECODING: not stopped (see PluginStopSet) AND being fed by the
    // runner (see PluginRunner::isFeeding). Both, because a plugin that
    // decodes nothing has no claim on the audio however it came to be idle -
    // the user switched it off, or the receiver is not producing the rate it
    // asked for and its own row says so in orange.
    bool running = false;
    // The EFFECTIVE per-plugin setting: the capability-derived default, with
    // the user's override applied. See muteDefaultForCaps.
    bool mutes = false;
    // The plugin declares CASCADE_CAP_AUDIO_OUT: it has sound of its own to play (lane MU2). A data decoder does not, and the windows word its silence
    // differently from the silence of a programme decoder that has nothing to play. Says nothing about whether it mutes.
    bool ownSound = false;
    std::vector<MutePreset> presets;
};

// Where the receiver is, in the two senses a preset can mean.
struct TunePoint {
    double deviceCentreHz = 0.0;  // what the tuner is on
    double tunedHz = 0.0;         // device centre + VFO offset: what is heard
};

// What the frame needs to know, computed in one pass.
struct MuteDecision {
    // At least one running, muting plugin is sitting on one of its presets.
    bool active = false;
    // Display names of exactly those plugins, in the order they were given.
    // Plural because several data decoders can legitimately run at once.
    std::vector<std::string> names;
    // Their module file names, same order - the popup's "stop them" button
    // needs the identity, not the label.
    std::vector<std::string> keys;
};

// How far off a preset still counts as being on it, when the preset declares
// no bandwidth of its own.
//
// THE NUMBER IS BOUNDED FROM BOTH SIDES, which is the only reason to prefer it
// to any other round number. It has to be WIDER than the error between the
// frequency asked for and the frequency a tuner actually lands on - the host
// reads the device back after every retune (see AppWindow::retuneSourceHz) and
// an R820T's synthesiser resolves well under 1 kHz - or the mute would drop
// out the instant it engaged. And it has to be NARROWER than the closest
// channel spacing a user could deliberately tune to, which is 12.5 kHz
// narrowband FM, or stepping one channel off the preset would leave them
// muted on a different signal with no explanation.
inline constexpr double kPresetToleranceHz = 5000.0;

// Whether `tune` is on `preset`.
//
// THE RULE: |f - preset| <= max(bandwidth/2, kPresetToleranceHz), where f is
// the device centre for a device-centre preset and the tuned frequency
// otherwise. The bandwidth half-width is what makes a preset that declares a
// passband mean its passband; the floor is what makes the common case (a
// preset with bandwidthHz == 0) mean anything at all.
//
// Deliberately NOT "can the decoder still work from here". An I/Q decoder
// handed 2.4 MHz of band would still hear 1090 MHz from 1 MHz away, but the
// user's model - the one the popup is written to - is the frequency in the
// readout, not the edge of the device's band.
bool onPreset(const MutePreset& preset, const TunePoint& tune);

// The default for a plugin that has never been overridden: ON for a plugin
// that consumes I/Q, OFF for everything else.
//
// I/Q IS THE LINE, and it is a statement about what the audio chain can
// possibly be doing. A CASCADE_CAP_IQ_DECODER plugin takes the raw band and
// tunes inside it, so the demodulated channel it leaves behind is by
// construction not the signal being decoded. An AUDIO decoder is the opposite
// case: it is fed the very audio the speakers get, so SSTV's warble and RTTY's
// diddle are the sound of it working, and some people tune by ear. Defaulting
// those to muted would take away a diagnostic.
//
// THE CAPABILITY BIT IS THE WHOLE RULE, and no list of plugin names belongs
// here beside it. An earlier draft of this comment and of the README named
// APRS and POCSAG among the I/Q decoders; measured on the running application
// with no overrides set, both come up CLEAR - they decode the demodulated
// channel, and at 2 MS/s it was AIS alone that complained about the raw I/Q
// rate. A user who read that list and then looked at the APRS row found the
// opposite of what it promised. What a plugin consumes is the plugin's own
// declaration, it changes with every release, and the checkbox on its row is
// the only statement of it that cannot go stale.
bool muteDefaultForCaps(std::uint32_t capabilities);

// The whole decision for one frame.
MuteDecision muteActive(const std::vector<MutePlugin>& plugins,
                        const TunePoint& tune);

// Whether ANY of `keys` is still a running, muting plugin.
//
// THIS IS WHAT TELLS A TUNE FROM A STOP, and it is not a detail. Both make the
// mute go away, and only one of them is worth a dialog. Asking instead whether
// any muting plugin is running at all gets it wrong the moment a second one
// exists: measured on the running application, stopping ADS-B from its own row
// while parked on 1090 MHz raised the tune-away dialog - "ADS-B is still
// running and is muting the audio" - about a plugin that had just been stopped,
// because AIS happened to be running 900 MHz from ITS preset and answered
// "yes, something mutes". The question has to be about the plugins that were
// actually holding the audio down.
bool anyStillRunning(const std::vector<MutePlugin>& plugins,
                     const std::vector<std::string>& keys);

// The EDGE the popup fires on: on-preset last frame, off-preset this frame.
//
// An edge and not a state, for the reason the map self-open is an edge (see
// mapSelfOpens): a modal re-opened from a level test would be re-opened every
// frame, which is not a dialog, it is a lock-up. Re-arming happens by the same
// token - the user has to come back to a preset before leaving one can ask
// again.
inline bool tuneAwayEdge(bool prevOnPreset, bool nowOnPreset) {
    return prevOnPreset && !nowOnPreset;
}

// WHAT THE TUNE-AWAY DIALOG IS ABOUT, captured when it opens.
//
// A dialog that re-reads the live decision every frame is a dialog that can
// change its own question after the user has read it, and this one did.
// Measured on the running application with AIS and ADS-B both loaded: tuning
// off 162 MHz opened it saying "AIS is still running and is muting the audio",
// and tuning on from there to 1090 MHz left the SAME open dialog saying
// "ADS-B is still running..." with a button offering to stop ADS-B - while the
// receiver sat exactly on ADS-B's own preset, the one place the design
// promises never to ask. The desktop's controls are behind the modal, but the
// web API, CAT, a plugin's request_tune and the scanner all move the receiver
// from outside it, and the scanner does it with nobody watching.
//
// So the names and the keys are COPIED here on the edge and the popup reads
// nothing else. Everything that can end the question - arriving on a preset,
// or the plugins it named being stopped from somewhere else - withdraws it,
// because a question whose answer no longer applies has to disappear rather
// than be re-aimed at a new target.
struct MutePopupSubject {
    bool open = false;
    std::vector<std::string> names;  // what the sentence says
    std::vector<std::string> keys;   // what the button acts on
};

// One frame of that state machine.
//
//   onPreset       - the receiver is on a muting plugin's preset right now
//                    (MuteDecision::active). Withdraws, always: on a preset
//                    the mute is explained by where the radio is pointed, the
//                    Sinks panel says so, and offering to stop the decoder the
//                    user has just tuned to would be worse than saying nothing.
//   tuneAway       - the falling edge (tuneAwayEdge). Captures `names`/`keys`.
//   subjectRunning - are the plugins the question is about still running and
//                    still muting (anyStillRunning over the CAPTURED keys).
//                    False withdraws: a stop is not a tune-away, and a button
//                    offering to stop something already stopped does nothing.
//
// Anything else leaves the state exactly as it was, which is what makes the
// captured names outlive a live decision that has moved on.
MutePopupSubject advanceMutePopup(const MutePopupSubject& prev, bool onPreset,
                                  bool tuneAway, bool subjectRunning,
                                  const std::vector<std::string>& names,
                                  const std::vector<std::string>& keys);

class PluginUi {
public:
    PluginUi() = default;
    // The application's: plugins read the ONE receiver snapshot it publishes
    // once a frame (core/receiver_snapshot.hpp), the same one the web server
    // and CAT read. The default constructor gives the API a private snapshot
    // nothing publishes.
    explicit PluginUi(std::shared_ptr<ReceiverSnapshot> snapshot)
        : api_(std::make_shared<PluginApiCore>(std::move(snapshot))) {}
    // Over an API core someone else owns (the pump move's step P3): the engine creates the core and the window's PluginUi is
    // built over it, so pluginUi.api() is the engine's pluginApi_. Null makes a private one.
    explicit PluginUi(std::shared_ptr<PluginApiCore> core)
        : api_(core != nullptr ? std::move(core) : std::make_shared<PluginApiCore>()) {}
    ~PluginUi();

    PluginUi(const PluginUi&) = delete;
    PluginUi& operator=(const PluginUi&) = delete;

    // Installs the callbacks the host offers plugins. Call before rebuild():
    // a plugin's attach() runs during rebuild and may read the receiver
    // immediately.
    void setServices(HostServices services);

    // Creates instances for every loaded plugin that declares a UI or
    // host-client capability. Destroys whatever existed before.
    void rebuild(const std::vector<LoadedPlugin>& plugins);

    // APPLIES ONE DIRECTIVE (core/plugin_directive.hpp): the host services, the local stop set, and a rebuild over the plugin
    // list it carries - over nothing at all for a release, which is how the engine has the instances destroyed before it
    // unmaps the modules. What it does NOT do is touch the core's grants, stop set or request_tune records: those are the
    // engine's and go straight to the core (thread-safe), so applying a directive is never what changes a permission. The
    // basemap and track-info tables the directive names are the window's to attach (they are its caches). GUI thread.
    void apply(const PluginDirective& d);

    // DEMONSTRATION INSTRUMENTS, for designing faces without a radio. `spec`
    // is a comma-separated list of kind names (pager, teleprinter, tone,
    // bearing, fax, beacon, meter, weather, generic) or "all"; each named
    // kind gets a HostInstrument fed with plausible, plainly-labelled sample
    // state that poll() advances every few seconds so the NEW and ALERT
    // lamps can be seen working. rebuild() calls this with the value of the
    // FOXSDR_DEMO_INSTRUMENT environment variable, so a developer runs
    //   FOXSDR_DEMO_INSTRUMENT=pager cascade.exe
    // and gets a pager window on the rail with nothing plugged in. Unknown
    // names are ignored. Never set in a release, and the window title says
    // DEMO so a screenshot cannot pass for a reading.
    void addDemoInstruments(const std::string& spec);
    static std::uint32_t demoKindByName(const std::string& name);  // ~0u = unknown

    // The plugins the user has STOPPED, by module file name (see
    // PluginStopSet). Applied by the next rebuild(): a stopped plugin is not
    // attached, gets no track source and no panel, and its targets, trails and
    // rows leave the map and the list with the instances that produced them.
    //
    // IT ALSO CLOSES THE TUNE PATH, which is the half that is not obvious. A
    // host bridge outlives the instance that was handed it — a plugin may keep
    // the pointer, and this class only frees the bridges at clear() — so a
    // stopped plugin with a stale bridge could still call request_tune and
    // move the receiver. tuneRequestFromPlugin refuses a stopped plugin
    // outright for that reason.
    //
    // The set SURVIVES clear(), unlike the tune grants beside it, and the
    // difference is deliberate: a grant is re-applied from the config after
    // every rescan (see AppWindow::applyPluginTuneGrants), whereas a stop must
    // hold from the moment the module is scanned, before anything can be
    // re-applied. A stop that evaporated in clear() would let a stopped plugin
    // run for one rebuild after every rescan.
    //
    // The level-1 API is told too (PluginApiCore::setStopped), so a stopped
    // plugin's marks and commands leave the screen at once and its queued
    // requests are refused rather than applied.
    //
    // KEYED ON THE PLUGIN'S ID (core/plugin_run.hpp): what is handed in may be
    // file names or ids, and a stop outlives an update of the module.
    void setStopped(std::vector<std::string> keys) {
        api_->setStopped(keys);
        stopped_.set(std::move(keys));
    }
    bool isStopped(const std::string& pluginKey) const {
        return stopped_.contains(pluginKey);
    }

    // --- Per-plugin start and stop (0.99.73) -----------------------------------
    //
    // A FITTED PLUGIN RUNS ONLY WHILE IT IS USED (core/plugin_run.hpp), and these
    // make that real for ONE plugin without the wholesale rebuild: startPlugin
    // attaches its host client and creates its track source, panel and
    // instrument instances; stopPlugin destroys exactly those, takes its
    // targets, trails and rows off the map and the lists, and puts its level-1
    // client to sleep (its marks and commands leave the screen). Every other
    // plugin's instances, panels, instruments and altitude history are left as
    // they are. rebuild() stays for the wholesale cases.
    //
    // THE DORMANT SET works as the stop set does for rebuild() - a dormant
    // plugin is given nothing - and survives clear(). startPlugin takes its
    // plugin out of it and stopPlugin puts it in, so a later rebuild() keeps the
    // state the per-plugin calls left. Keyed on id, like the stop set.
    //
    // startPlugin returns false, and creates nothing, for a plugin that did not
    // load, is STOPPED, or already has instances here.
    bool startPlugin(const LoadedPlugin& lp);
    void stopPlugin(const std::string& pluginKey);
    void setDormant(std::vector<std::string> keys) { dormant_.set(std::move(keys)); }
    bool isDormant(const std::string& pluginKey) const { return dormant_.contains(pluginKey); }
    // Whether this plugin (by module file name) has any UI instance now.
    bool hasInstances(const std::string& pluginKey) const;

    // --- HOST API LEVEL 1 ---------------------------------------------------
    //
    // Everything behind the level-1 functions of CascadeHostApi lives in the
    // PluginApiCore this object owns; see core/plugin_api.hpp. AppWindow
    // publishes the receiver snapshot into it and drains its queues once a
    // frame. Shared, because every host bridge handed to a plugin holds it
    // too and outlives this object (see hostBridgeCount).
    PluginApiCore& api() { return *api_; }
    const PluginApiCore& api() const { return *api_; }
    const std::shared_ptr<PluginApiCore>& apiShared() const { return api_; }

    // THE SETTINGS GRANT - the second per-plugin permission, separate from
    // the tune grant so that a grant a user already gave keeps meaning exactly
    // what it meant (plugin_abi.h, PERMISSION). Keyed on tuneKey(), off by
    // default, cleared by clear() and re-applied by the owner like the tune
    // grant is.
    void setSettingsAllowed(const std::string& pluginKey, bool allowed) {
        api_->setSettingsGranted(pluginKey, allowed);
    }
    bool settingsAllowed(const std::string& pluginKey) const {
        return api_->settingsGranted(pluginKey);
    }

    // THE TRANSMIT GRANT (host API level 2) - the third per-plugin permission, and
    // the one that is worth nothing on its own: the operator's arming window has to
    // be open as well (core/tx_audio.hpp). Keyed on tuneKey(), off by default,
    // cleared by clear() and re-applied by the owner from its config, like the other
    // two.
    void setTxAllowed(const std::string& pluginKey, bool allowed) {
        api_->setTxGranted(pluginKey, allowed);
    }
    bool txAllowed(const std::string& pluginKey) const { return api_->txGranted(pluginKey); }

    // Destroys every instance. Must run BEFORE the plugin host unloads the
    // modules, for the same reason PluginRunner::clear must.
    void clear();

    // Per-frame. Refreshes tracks, paths and panel rows from the plugins.
    void poll();

    // --- Notices (CASCADE_CAP_NOTICES, 0.99.118; plugin_abi.h "Notices") ---------
    //
    // The loaded modules that declare notices, each notice with what the module's own record says of it. NOTHING IS CREATED OR ATTACHED to ask: a module that is
    // asleep or stopped is listed and asked like any other, through the narrow CascadeNoticeHost (its own settings, the time, the version - nothing else). Held
    // from rebuild() until the next release, which is the lifetime of every other pointer into a module. The states are asked again after a rebuild, after an
    // answer, and otherwise no more often than every kNoticeRefreshMs.
    static constexpr std::int64_t kNoticeRefreshMs = 500;
    const std::vector<HostNoticeModule>& noticeModules(std::int64_t nowMs);
    // Moves whenever noticeModules() or noticeFiles() has changed.
    std::uint64_t noticeRevision() const { return noticeRevision_; }
    // Every loaded module of the last rebuild(), by file name, with notices or without; empty after a release. How a reader knows the modules a transfer
    // brought are in place.
    const std::vector<std::string>& noticeFiles() const { return noticeFiles_; }
    // THE USER'S ANSWER, passed to the module: accept (the user ticked that notice's box) or withdraw. True when the module recorded it. Only ever called from a
    // control the user pressed - nothing in the host answers a notice on its own.
    bool answerNotice(const std::string& file, const std::string& id, bool accept);

    // WHETHER THE WINDOW THAT HOSTS THE PLUGIN UI SHOWS NOTICES: sets CASCADE_CAP_NOTICES in the host table's knownCapabilities, for the tables already handed out
    // and every later one. Off by default - a headless engine and a window with no notices leave a plugin showing its notice in its own page.
    void setShowsNotices(bool shows);

    // The targets the map can draw: every one has a position. Everything that
    // draws, fits, follows, hit-tests, plots coverage or serialises a position
    // reads THIS, so a target without one cannot reach it.
    const std::vector<HostTrack>& tracks() const { return tracks_; }
    // The targets a source hears and cannot place yet (0.99.75,
    // CASCADE_TRACK_FLAG_NO_POSITION, or coordinates that are not finite), kept
    // APART from tracks() so that none of the above can see one. Listed in the
    // target list after the placed rows; every one has the flag set and NaN
    // coordinates, whatever the plugin sent. Subject to the same staleness rule
    // (trackPresentation) as a placed target of its kind, and to the same
    // per-plugin cap, which counts both lists together.
    const std::vector<HostTrack>& unplacedTracks() const { return unplaced_; }
    const std::vector<HostPath>& paths() const { return paths_; }
    const std::vector<HostPanel>& panels() const { return panels_; }
    const std::vector<HostInstrument>& instruments() const { return instruments_; }

    // THE ALTITUDE THIS HOST OBSERVED AT A POSITION, for the track `id`
    // published by `plugin`. True and `outAltM` filled when an observation
    // within kAltObservationToleranceM exists (the NEAREST one, so a query
    // that lands between two takes the closer rather than the first found);
    // false, and `outAltM` untouched, when there is none.
    //
    // FALSE IS AN ANSWER, not a failure. It means "this host never saw this
    // aircraft here" - the vertex predates the session, or belongs to a
    // predicted track that was never flown - and the caller must draw it as
    // unknown rather than reach for a neighbouring vertex's number.
    //
    // Const and cheap, because it is called once per trail vertex per frame:
    // no allocation, no transcendental per observation, and a binary search
    // for the track rather than a scan - a linear one would have made drawing
    // the trails quadratic in the number of live tracks, and the host's own
    // cap allows four thousand of them per plugin.
    bool altitudeNear(const std::string& plugin, const std::string& id, double latDeg,
                      double lonDeg, double& outAltM) const;

    // The plugins that currently HAVE a track instance, by display name (the
    // same name every HostTrack::plugin carries), in load order. This is what
    // gives each track-capable plugin a map page of its own: CAPABILITY, not
    // content — an ADS-B page with no aircraft decoded yet still exists,
    // because "the page is there but empty" answers "where is my map" and
    // "the page is missing" does not.
    const std::vector<std::string>& trackPluginNames() const {
        return trackPluginNames_;
    }

    // --- Tune permission -------------------------------------------------
    // WHAT A GRANT IS KEYED ON: the plugin's MODULE FILE NAME, which the host
    // reads off disk, and NOT its display name. The display name comes out of
    // the plugin's own descriptor, so keying on it lets any plugin inherit
    // another's permission simply by claiming its name; the file name it
    // cannot change without replacing the granted file itself, which needs
    // write access to the plugins directory and is already game over.
    //
    // The scan produces one record per file in one directory, so the file name
    // is unique across a scan. Empty when the record has no path, and an empty
    // key never matches a grant.
    static std::string tuneKey(const LoadedPlugin& p);

    // Which plugins have asked to control the receiver at least once, so the
    // GUI can offer the toggle only where it means something. A plugin that
    // never asks never appears. These are tuneKey() values, not display names.
    // (Kept in the API core, under its lock, since step P3: a plugin's own thread writes it. A copy.)
    std::vector<std::string> tuneRequesters() const { return api_->tuneRequesters(); }
    bool tuneAllowed(const std::string& pluginKey) const;
    void setTuneAllowed(const std::string& pluginKey, bool allowed);

    // The last refusal, for display: "X asked to tune and was not allowed" is
    // the message that turns a mysteriously idle tracker into an obvious
    // one-click fix. (A copy, for the same reason.)
    std::string lastDeniedPlugin() const { return api_->lastDeniedPlugin(); }

    std::size_t trackCount() const { return tracks_.size(); }

    // How many tracks the altitude store is holding rings for. Exposed for
    // one reason: a test that only checks "the lookup stops answering" cannot
    // tell an entry that was RELEASED from one whose ring was merely emptied,
    // and the second still leaks a little memory for every track ever heard.
    // An adversarial reviewer demonstrated exactly that mutant surviving.
    std::size_t altitudeTrackCount() const { return altTrails_.size(); }
    // How many trails the decided-vertex memory (kAltMemoVertices above) holds, and how many vertices in all: for the tests of its bounds.
    std::size_t altitudeMemoCount() const { return altMemos_.size(); }
    std::size_t altitudeMemoVertexCount() const {
        std::size_t n = 0;
        for (const AltMemo& m : altMemos_) { n += m.decided.size(); }
        return n;
    }

    // --- Called by the C trampolines behind CascadeHostApi ----------------
    // Public because the trampolines are free functions in the .cpp (they must
    // be, to have C linkage-compatible signatures) and cannot reach private
    // members. They are not part of the interface the GUI uses.
    bool hasServices() const;
    double servicesCentreHz() const;
    double servicesRateHz() const;
    std::int64_t servicesUnixTimeMs() const;
    // Applies the per-plugin permission, then forwards. Returns a
    // CASCADE_TUNE_* code.
    std::int32_t tuneRequestFromPlugin(const std::string& plugin, double centreHz);

private:
    // `key` on all three is the module file name (tuneKey), which is what
    // stopPlugin() takes out by - the display name is the plugin's own to
    // choose and two modules may share one.
    struct TrackInstance {
        const CascadeTrackSourceApi* api = nullptr;
        const CascadeTrackExtraApi* extraApi = nullptr;   // CASCADE_CAP_TRACK_EXTRA (0.99.121): the same instance's extra facts, or null
        void* handle = nullptr;
        fault::Slot* slot = nullptr;   // the containment's slot for this instance's plugin (core/plugin_fault.hpp)
        std::string name;
        std::string key;
    };
    // COLUMN HEADINGS THE PLUGIN SAYS CHANGED (0.99.118, panel_columns_changed): the plugin's own client carries the counter (null for a
    // plugin without the host table, which has no way to say it), and each table remembers the count its headings were read at.
    struct HeadingsWatch {
        const PluginApiClient* client = nullptr;
        std::uint64_t seen = 0;
        // True once for each move of the counter.
        bool moved() {
            if (client == nullptr) { return false; }
            const std::uint64_t now = client->columnsSeq.load(std::memory_order_acquire);
            if (now == seen) { return false; }
            seen = now;
            return true;
        }
    };
    struct PanelInstance {
        const CascadePanelApi* api = nullptr;
        void* handle = nullptr;
        fault::Slot* slot = nullptr;
        std::string name;
        std::string key;
        std::size_t panelIndex = 0;  // into panels_
        HeadingsWatch headings;
    };
    struct InstrumentInstance {
        const CascadeInstrumentApi* api = nullptr;
        void* handle = nullptr;
        fault::Slot* slot = nullptr;
        std::string name;
        std::string key;
        std::size_t index = 0;  // into instruments_
        HeadingsWatch headings;
    };

    // One thing the host saw, exactly as the plugin reported it.
    struct AltObservation {
        double latDeg = 0.0;
        double lonDeg = 0.0;
        double altM = 0.0;
    };
    // One track's history. The ring is a vector rather than a fixed array so
    // an entry stays cheap to move when the store is compacted: a live-track
    // list is erased from every frame, and 6 KB of by-value ring per element
    // would make that shuffle the whole store around.
    struct AltTrail {
        std::string plugin;
        std::string id;
        std::vector<AltObservation> ring;  // grows to the cap, then overwrites
        std::size_t next = 0;              // oldest slot, once the ring is full
        // The ring's bounding box, so a vertex nowhere near this track can be
        // refused without walking 256 observations - see altitudeNear. Grown
        // on append and never shrunk: too large merely costs a scan that finds
        // nothing, too small would refuse a vertex that has an answer.
        double minLat = 0.0, maxLat = 0.0, minLon = 0.0, maxLon = 0.0;
        // Set by poll() for every track the plugins reported THIS frame; the
        // entries still clear at the end of it are tracks that have gone, and
        // they are dropped. That is what bounds the store by LIVE tracks
        // rather than by everything ever heard.
        bool seenThisPoll = false;
    };

    // Records one observation for (plugin, id), applying the NaN rule and the
    // movement guard. Called from poll() only.
    void noteAltitude(const std::string& plugin, const CascadeTrack& t);

    // THE DECIDED VERTICES (see kAltMemoVertices): the exact position of a trail vertex, as two bit patterns, and the altitude decided for it (NaN: none, and
    // for good: the vertex was flown without an altitude, or in an emergency, and is drawn in the plain colour).
    struct AltVertexKey {
        std::uint64_t lat = 0;
        std::uint64_t lon = 0;
        bool operator==(const AltVertexKey& o) const { return lat == o.lat && lon == o.lon; }
    };
    struct AltVertexKeyHash {
        std::size_t operator()(const AltVertexKey& k) const noexcept {
            std::uint64_t h = k.lat * 0x9E3779B97F4A7C15ull;
            h ^= (k.lon + 0x7F4A7C159E3779B9ull) + (h << 6) + (h >> 2);
            return static_cast<std::size_t>(h);
        }
    };
    struct AltMemo {
        std::string plugin;
        std::string id;
        std::unordered_map<AltVertexKey, double, AltVertexKeyHash> decided;
        std::deque<AltVertexKey> order;     // oldest decision first: what goes when the trail's memory is full
        std::uint64_t lastSeenPoll = 0;     // the last poll the trail was published in
    };
    static AltVertexKey vertexKey(double latDeg, double lonDeg);
    const AltMemo* findMemo(const std::string& plugin, std::string_view id) const;
    // Called from poll() once the paths are final: decides every vertex of every aircraft trail that has not been decided, and lets go of the trails that are gone.
    void decideTrailVertices();

    // Bounds on what one plugin may put on screen in a frame. A plugin is
    // third-party code; without a cap a buggy one could ask the host to draw
    // an unbounded number of targets and take the frame rate with it.
    static constexpr std::uint32_t kMaxTracksPerPlugin = 4000;
    static constexpr std::uint32_t kMaxRowsPerPanel = 2000;
    static constexpr std::uint32_t kMaxPathPoints = 20000;

    void destroyInstances();
    // Attaches and creates what ONE plugin declares - the body rebuild() runs
    // for each plugin, and what startPlugin() runs for one. Appends to the
    // instance vectors; demonstration instruments stay last.
    void buildPluginLocked(const LoadedPlugin& lp);

    std::vector<TrackInstance> trackInstances_;
    std::vector<PanelInstance> panelInstances_;
    std::vector<InstrumentInstance> instrumentInstances_;
    std::vector<HostInstrument> instruments_;
    // Demonstration entries sit at the END of instruments_ (after every real
    // one, whose instances index into it); this many of them.
    std::size_t demoCount_ = 0;
    double demoLastStepSec_ = 0.0;
    void stepDemos(double nowSec);
    // Mirror of trackInstances_'s names, kept so trackPluginNames() can hand
    // out a reference every frame instead of building a vector per call.
    std::vector<std::string> trackPluginNames_;
    std::vector<HostTrack> tracks_;
    std::vector<HostTrack> unplaced_;
    std::vector<HostPath> paths_;
    std::vector<HostPanel> panels_;

    // THE NOTICES (0.99.118): what each loaded module declared and the table it is asked through - filled by rebuild(), emptied with the instances, so no
    // pointer into a module outlives a release - and what the modules last said.
    struct NoticeSource {
        const CascadeNoticesApi* api = nullptr;
        fault::Slot* slot = nullptr;
        std::string key;   // the module file name
        std::string name;  // the declared name: what its settings are kept under
        std::vector<PluginNoticeSpec> specs;
    };
    std::vector<NoticeSource> noticeSources_;
    std::vector<std::string> noticeFiles_;
    std::vector<HostNoticeModule> noticeModules_;
    std::uint64_t noticeRevision_ = 0;
    bool noticesStale_ = true;
    std::int64_t noticesAskedMs_ = 0;
    bool showsNotices_ = false;
    void askNotices();

    // GUARDED, because a plugin does not only call these from the GUI thread.
    // The ABI documents the host table for the GUI thread, but Satellites
    // 1.0.1 read the clock from its own background worker, and the GUI thread
    // replaces this struct on every rescan and source change
    // (refreshPluginRunner). A std::function torn mid-move on one thread and
    // called on another is undefined behaviour, and undefined behaviour
    // inside a plugin's noexcept thread entry ends in abort(). The trampolines
    // copy what they need under this lock and call it after releasing it.
    mutable std::mutex servicesMutex_;
    HostServices services_;
    // The stop set rebuild() skips by: this object's own copy, set on its thread (by setStopped, or by a directive).
    // tuneRequestFromPlugin does NOT read it - a plugin's thread asks the core's.
    PluginStopSet stopped_;
    // The plugins put to sleep (AUTO and not wanted); see setDormant().
    PluginStopSet dormant_;
    // A life-only directive: single plugins woken or put to sleep over the state it carries (apply()).
    void applyLife(const PluginDirective& d);
    // Shared with every bridge, and (since step P3) with the engine that created it. See api(). The tune grant, the
    // requesters and the last refusal are the core's.
    std::shared_ptr<PluginApiCore> api_ = std::make_shared<PluginApiCore>();

    // What the host has watched each live track do. Bounded twice over: by the
    // number of tracks the plugins are reporting right now (see
    // AltTrail::seenThisPoll), and by kAltObservationsPerTrack within each.
    //
    // KEPT SORTED BY (plugin, id) - see altKeyLess in the .cpp, which also
    // says why, and which every mutation of this vector has to preserve.
    std::vector<AltTrail> altTrails_;
    // The decided vertices, kept sorted by (plugin, id) as altTrails_ is, and what the poll counter says "the last poll" is.
    std::vector<AltMemo> altMemos_;
    std::uint64_t pollCount_ = 0;

    // Scratch, reused so a per-frame poll allocates nothing.
    std::vector<CascadeTrack> trackScratch_;
    std::vector<CascadeTrackExtra> extraScratch_;
    std::vector<CascadePath> pathScratch_;
    std::vector<CascadePanelRow> rowScratch_;
};

}  // namespace cascade::core

#endif  // CASCADE_CORE_PLUGIN_UI_HPP
