// The web server itself (P11): an HTTP listener that serves a browser client
// for the receiver, gated by net/web_policy.hpp's bind decision and
// net/web_auth.hpp's credentials.
//
// WHAT IT IS NOT COUPLED TO. This class knows nothing about Pipeline, the DSP
// chain, or the GUI. It obtains everything it serves through the two provider
// callbacks below, which the application fills in from the pipeline. That keeps
// the DSP headers out of every translation unit that touches the server, lets
// the tests drive it with stubs instead of a running radio, and means the
// server can never reach into the pipeline for something it was not explicitly
// given.
//
// THREADING. start() spawns one thread that owns the listener; the HTTP library
// serves each request on its own worker. The provider callbacks are therefore
// called from arbitrary threads and MUST be safe to call concurrently — the
// pipeline's own getters already are, which is why they can be wired straight
// in. stop() joins the listener thread before returning, so no handler can be
// running once it has.
//
// TRANSPORT SECURITY. Plain HTTP unless the user switches HTTPS on (WebServerConfig::tlsEnabled, OFF by default): this class never links
// OpenSSL (see third_party/THIRD_PARTY.md). With HTTPS on, net/web_tls.hpp owns the public port, speaks TLS with Windows' own Schannel and relays
// to this plain server, which is then bound to 127.0.0.1 on a private port. The design with plain HTTP drives the rest - the bind policy
// refuses an off-machine bind without a password, the session cookie is SameSite=Strict (and Secure while HTTPS is on) - and reaching this
// from beyond the LAN is documented as a risk the user takes on, never as "forward the port" without the warning (MANUAL.md).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net/metrics.hpp"   // wire-c
#include "net/receiver_listing.hpp"
#include "net/web_audio.hpp"
#include "net/web_auth.hpp"
#include "net/web_control.hpp"
#include "net/web_policy.hpp"
#include "net/web_session.hpp"
#include "net/web_tls.hpp"
#include "net/web_users.hpp"

// Forward-declared rather than included: httplib.h is 747 KB and belongs in
// exactly one translation unit.
namespace httplib {
class Server;
}

namespace cascade::net {

// Fixed display range for the spectrum sent to the browser. Fixed rather than
// per-frame min/max because a range recomputed each frame makes the waterfall
// breathe: the same signal changes colour as the noise floor wanders.
// HOW LONG A BROWSER MAY HOLD ONE REQUEST OPEN: the server's read and write timeout (a stalled peer must not hold a worker for ever). It is
// also the longest WebServer::stop() can WAIT - httplib joins its workers and cannot close a client's socket from outside - which is why it
// has a name: since stage 5b the engine stops the server in Engine::shutdownQuiesce, INSIDE the teardown's watchdog budget (the window used to
// stop it in its destructor, after the watchdog was). tests/test_shutdown_budget.cpp charges it once (docs/engine-stage4.md 6.10).
inline constexpr std::chrono::seconds kClientIoTimeout{10};

inline constexpr float kSpectrumDbMin = -140.0f;
inline constexpr float kSpectrumDbMax = 0.0f;

// One consistent snapshot of what the receiver is doing. Assembled by the
// application under whatever locking the pipeline needs, so the browser can
// never show two fields from different instants.
struct RadioStatus {
    bool running = false;
    bool faulted = false;
    std::string faultMessage;
    double centerHz = 0.0;
    double sampleRateHz = 0.0;
    double vfoOffsetHz = 0.0;
    double bandwidthHz = 0.0;
    std::string mode;
    std::string sourceName;
    float signalDb = -200.0f;
    bool stereoActive = false;
    // WHETHER THE RADIO IS TRANSMITTING, and (0.95.1) the two figures beside
    // it that the remote key needs.
    //
    // The key itself arrived in 0.95.1 with the authorisation, the failsafe
    // and the argument the first version of this comment said it would need:
    // the page is behind the same session gate as everything else here, the
    // key is a PTT that expires (core::Transmitter::kRemotePttHoldMs) rather
    // than a switch, and it can only be closed while the operator has a
    // transmitter open at the desk. What has NOT changed is that nothing in
    // a config, a startup or a stale queued request can close it.
    bool transmitting = false;
    // A transmitter the remote key may be closed on: the application has a
    // radio open AND the TRANSMIT page is on screen. The second half is the
    // deliberate one - it is what makes a remote key impossible unless
    // somebody at the machine has the transmitter in front of them.
    bool transmitAvailable = false;
    // Milliseconds left on the remote key's current hold; 0 when it is not
    // held. Published so the page can show what it is holding, and so that a
    // browser which has stopped being listened to can be seen to have
    // stopped.
    std::int64_t transmitRemoteHoldMs = 0;
    // Included so the browser's own controls can show where they currently
    // sit. Without them the page would have to remember what it last sent,
    // which goes wrong the moment the desktop window changes something.
    float squelchDb = 0.0f;
    float volume = 0.0f;
    // THE USER'S OWN MUTE (FOXAPI_RX_MUTED), so the page's MUTE button shows what the window's MUTE key set. Not the plugins' mute
    // (audioMutedBy, below): that one is not the user's to undo from here.
    bool muted = false;

    // --- Display ---------------------------------------------------------
    // The dB range the desktop's spectrum axis and waterfall colormap share.
    // The browser needs it for the same reason: a waterfall drawn against a
    // different range from the one the window uses is a different picture of
    // the same signal.
    float dbMin = -110.0f;
    float dbMax = 0.0f;

    // WHICH FACE THE FREQUENCY READOUT WEARS: "nixie", "neon" or "plain"
    // (core/tune_control.hpp). The browser has a readout of its own - ten
    // spans, one per digit, carrying the same per-digit wheel gesture - and
    // GitHub issue #1 was about being able to READ the frequency, which is as
    // true of a phone propped beside the radio as it is of the desk. So the
    // choice made at the desk travels, the same way dbMin/dbMax do: a remote
    // that ignored it would be a second place to set the same preference.
    //
    // A NAME, never an index: it is the config file's own vocabulary, and a
    // page switching on a number would break silently if a style were ever
    // inserted into the middle of the list. The page falls back to the Nixie
    // look for any name it does not recognise, exactly as the desk does.
    std::string tunerDisplayStyle = "nixie";

    // --- Audio processing ------------------------------------------------
    int deemphasisIndex = 0;   // 0 = 50 us, 1 = 75 us, 2 = off
    bool nrEnabled = false;
    float nrStrength = 0.5f;
    bool notchEnabled = false;
    double notchFreqHz = 1000.0;
    double notchQ = 30.0;
    bool autoNotch = false;
    bool autoNotchEngaged = false;
    double autoNotchFreqHz = 0.0;

    // --- Broadcast FM ------------------------------------------------------
    bool stereoEnabled = true;
    bool pilotLocked = false;

    // --- RDS ---------------------------------------------------------------
    // Empty/zero when nothing is decoded, which is every mode but WFM and the
    // first seconds of most WFM stations.
    //
    // rdsPty is the RAW 5-bit programme-type CODE, not a name, because the
    // code-to-name table differs between RDS (Europe) and RBDS (North
    // America) — dsp/rds.hpp exposes the code for exactly that reason and the
    // browser must not invent one of the two tables.
    bool rdsSynced = false;
    bool rdsPiValid = false;
    unsigned rdsPi = 0;
    bool rdsPsValid = false;
    std::string rdsPs;           // the 8-character Programme Service name
    std::string rdsRadioText;
    unsigned rdsPty = 0;
    bool rdsTp = false;
    bool rdsTa = false;
    unsigned rdsGroups = 0;
    unsigned rdsErrors = 0;

    // --- Source ------------------------------------------------------------
    struct SoapyDevice {
        std::string label;
        std::string args;
        // WHICH DRIVER OPENS THIS ROW: "soapy", or one of the eight native
        // driver keys (gui::isNativeSourceKind). The list is no longer all
        // SoapySDR - a native RTL-SDR and the same dongle through a vendor
        // module can both be in it, with the same serial in both args - so
        // the row has to carry the kind or the browser cannot say which of
        // the two it is asking for.
        std::string kind = "soapy";
    };
    struct GainStage {
        std::string name;
        double db = 0.0;
        // WHAT THAT NUMBER IS: "dB", or "step" for a gain the radio measures
        // in its own register steps (the native Airspy R2/Mini's five - see
        // source::GainUnit). The field is separate rather than folded into
        // the number because `db` is what every browser already reads: an
        // older page still finds its value where it always was and keeps
        // working, rather than losing the gain row entirely. (It will still
        // letter an Airspy's steps "dB" until it is reloaded - the number it
        // shows is right, the word beside it is stale.) "dB" by default,
        // which is what every driver but the Airspy R2/Mini reports.
        std::string unit = "dB";
    };

    // "siggen"|"file"|"soapy"|"rtlsdr"|"hackrf"|"airspy"|"airspyhf"|
    // "sdrplay"|"mirisdr"|"rx888"|"pluto"|"hydrasdr"|"rtltcp"
    std::string sourceKind = "siggen";
    std::string soapyArgs;               // args of the open device, if any
    std::string antenna;                 // RX port the DRIVER reports
    std::vector<std::string> antennas;   // ports it offers
    std::vector<SoapyDevice> devices;    // last enumeration, empty until asked
    std::vector<GainStage> gains;
    bool agcSupported = false;
    bool agc = false;
    // True while a device scan or open is in flight, so the page can say so
    // rather than looking as though the button did nothing — both take
    // seconds (a scan walks the USB bus; an open loads FPGA firmware).
    bool sourceBusy = false;
    // The application's own last source error, verbatim. Empty when fine.
    std::string sourceError;

    // --- Recorder ----------------------------------------------------------
    bool iqRecording = false;
    // WHO IS SILENCING THE AUDIO STREAM, or empty when nobody is. The mute is
    // applied in the pipeline, before the tap this server's audio is pumped
    // from, so a browser listening while a data decoder runs on its preset
    // receives real silence - which without this line is indistinguishable
    // from a broken stream. Names the plugins, exactly as the desktop's Sinks
    // panel does, so the two clients cannot tell different stories about the
    // same radio.
    std::string audioMutedBy;
    // WHICH OF THEM HAVE SOUND OF THEIR OWN (lane MU2, 0.99.120), by display name, in audioMutedBy's order: a plugin with CASCADE_CAP_AUDIO_OUT (a programme
    // decoder: DAB, DRM) and a data decoder (ADS-B, AIS), which has no sound to play. Both empty when nobody silences the audio; audioMutedBy is unchanged and
    // still names them all. A page that reads neither list treats every name as having sound of its own, as before.
    std::vector<std::string> audioMutedOwnSound;
    std::vector<std::string> audioMutedDataOnly;
    // Sink health, the same figures the desktop's AUDIO - UNDERRUNS card
    // shows: a cumulative starved-callback count, how many callbacks ran
    // while the ring was still building its priming lead (see AudioOut's
    // kPrimeFrames), and the ring's current level against its capacity in
    // milliseconds — the number the desktop side had to leave uninvented for
    // years because nothing measured it (see the card's own comment).
    std::uint64_t audioUnderruns = 0;
    std::uint64_t audioPrimingCallbacks = 0;
    double audioRingMs = 0.0;
    double audioRingCapacityMs = 0.0;
    // The lead the sink demands before it plays, in milliseconds (0.99.73): 120
    // to start with, deepened to 240, 480 or 960 when this computer falls behind,
    // or the fixed buffer the person chose in the Sinks rail. The same figure the
    // rail shows beside AUTOMATIC. 0 means an older build sent nothing.
    int audioLeadMs = 0;
    // WHAT THE STREAM IS CARRYING, when it is not the receiver's own audio.
    // A plugin holding CASCADE_CAP_AUDIO_OUT REPLACES the demodulated audio
    // above the sink, so a listener on this stream hears the decoder and not
    // the band the frequency readout names - and with nothing saying so, a
    // DAB programme coming out of a receiver tuned to a wideband OFDM carrier
    // is indistinguishable from the radio having drifted onto something else.
    // Empty means the receiver's own audio is playing. The plugin's DISPLAY
    // name, the same one the SINK card letters, because this is read by a
    // person.
    std::string audioSource;
    // The plugin audio path's own starvation figures, siblings of the two
    // above: blocks in which the playing plugin handed over less than a full
    // block, and the frames of silence that cost. A decoder that cannot keep
    // up sounds exactly like a device that is starving, and only these two
    // beside audioUnderruns say which of the two a listener is hearing. Both
    // stay 0 while the receiver's own audio plays.
    std::uint64_t audioPluginGaps = 0;
    std::uint64_t audioPluginGapFrames = 0;
    bool audioRecording = false;
    std::uint64_t iqBytes = 0;
    std::uint64_t audioBytes = 0;
    std::string recordDir;
    std::string recordError;
    // Why a take ended when nothing went wrong (the source was changed on
    // purpose). Shown beside the recorder, and deliberately NOT an error:
    // the page's FAIL lamp reads recordError and sourceError only.
    std::string recordNotice;

    // --- Bookmarks ---------------------------------------------------------
    struct Bookmark {
        std::string name;
        double freqHz = 0.0;
        std::string mode;
        double bandwidthHz = 0.0;
    };
    std::vector<Bookmark> bookmarks;

    // --- Scanner -----------------------------------------------------------
    bool scannerActive = false;
    std::string scannerState;   // "idle" | "scanning" | "paused" | "holding"
    double scanStartHz = 0.0;
    double scanStopHz = 0.0;
    double scanStepHz = 0.0;

    // --- Decoder output ----------------------------------------------------
    // The tail of what the loaded plugins have decoded. A TAIL, not an
    // archive: the recorder is where a permanent copy belongs, and shipping
    // the whole log on every status poll would grow without bound.
    struct DecodedLine {
        std::string plugin;
        std::string text;
    };
    std::vector<DecodedLine> decoded;

    // --- Tracks ------------------------------------------------------------
    // Decoded targets — aircraft, vessels, stations, satellites — as the map
    // and the track list show them. altM/courseDeg/speedMps are NaN when the
    // source does not report them (0 is a real altitude and a real course), and
    // the JSON carries null for those rather than a number that would put every
    // unknown-altitude aircraft on the ground.
    struct Track {
        std::string id;
        std::string label;
        std::string plugin;
        double latDeg = 0.0;
        double lonDeg = 0.0;
        double altM = 0.0;
        double courseDeg = 0.0;
        double speedMps = 0.0;
        std::uint64_t ageMs = 0;
        unsigned kind = 0;
        unsigned flags = 0;
        // Who this is, when a track-info plugin has answered: 0 = no answer
        // yet (or no plugin), 1 = known, 2 = the source does not have it.
        // Separate states because "still looking" and "will never know" read
        // differently to a person.
        unsigned infoState = 0;
        std::string registration;
        std::string acType;      // "Airbus A319-111", or the type code
        std::string acOperator;
        std::string acCountry;
    };
    std::vector<Track> tracks;

    // WHERE THE ANTENNA IS. Published because a range-and-bearing display -
    // the native radar scope is one - cannot draw a single ring without it,
    // and because "the user has not told us" and "the user is at 0N 0E" are
    // different answers that must not look the same. rxPositionSet is the
    // one that decides; the two degrees mean nothing while it is false.
    bool rxPositionSet = false;
    double rxLatDeg = 0.0;
    double rxLonDeg = 0.0;

    // --- Plugins -----------------------------------------------------------
    // What is installed, and for anything refused, why. Read-only: this page
    // deliberately cannot install or remove a plugin — that moves NATIVE CODE
    // onto the machine, which is a different question from tuning a radio and
    // one the owner should answer at the application, not over HTTP.
    struct Plugin {
        std::string name;
        std::string version;
        std::string licence;
        std::string fileName;   // what pluginRemove names
        bool loaded = false;
        std::string error;      // empty iff loaded
        std::string idleReason; // why it is loaded but not being fed, if so
        // STOPPED BY THE USER: loaded, listed, and deliberately running
        // nothing. Reported because the browser would otherwise show a stopped
        // plugin exactly like a running one and claim it was working - which
        // is the same "installed and silent with no explanation" the desktop's
        // idle reasons exist to prevent.
        bool stopped = false;
        // Declares CASCADE_CAP_HOST_CLIENT, i.e. it can ASK to move the
        // receiver — and whether the user has said yes.
        bool canRequestTune = false;
        bool tuneAllowed = false;
        // Where this decoder listens, as it declares through
        // CASCADE_CAP_PRESET. One click each: a decoder knows its own
        // frequency and the user usually does not, and making somebody find
        // out that ADS-B is at 1090 MHz wanting 2 MS/s of raw band is the
        // difference between a plugin that works when you click it and one
        // that appears to do nothing.
        struct Preset {
            std::string label;
            double frequencyHz = 0.0;
            double bandwidthHz = 0.0;
            double sampleRateHz = 0.0;
        };
        std::vector<Preset> presets;
    };
    std::vector<Plugin> plugins;

    // --- Plugin catalogue --------------------------------------------------
    // Empty until someone presses Browse. NOTHING here causes a fetch: the
    // published catalogue's promise is that the application does not contact
    // the origin unasked, and a status poll must not become the thing that
    // breaks it.
    struct CatalogEntry {
        std::string id;
        std::string name;
        std::string version;
        std::string licence;
        std::string summary;
        std::string legalNotice;   // must be acknowledged before Install
        bool installed = false;
        // Empty when Install may be pressed; otherwise the reason it may not,
        // from the SAME predicate the desktop's button uses.
        std::string blockedReason;
    };
    std::vector<CatalogEntry> catalogue;
    std::string catalogueStatus;
    std::string catalogueError;
    bool catalogueBusy = false;    // a fetch or a download is in flight
    std::string installReport;     // last success, verbatim
    std::string installError;      // last failure, verbatim

    // --- Basemap -----------------------------------------------------------
    // Whether a basemap plugin is supplying map imagery, and what the browser
    // needs to draw it: the zoom range and tile size to plan fetches, and the
    // attribution it is REQUIRED to show while any tile is on screen — the
    // same ODbL obligation the desktop enforces at plugin load, which must not
    // be lost in transit to a different renderer.
    struct Basemap {
        bool active = false;
        std::string attribution;
        unsigned minZoom = 0;
        unsigned maxZoom = 19;
        unsigned tileSize = 256;
    };
    Basemap basemap;

    // --- Decoded images ----------------------------------------------------
    // METADATA only. The pixels are fetched separately from /api/image/<n>,
    // because a decoded picture is hundreds of kilobytes and the status poll
    // runs four times a second — inlining one would make the whole readout
    // stall behind it. `revision` is what tells a browser the picture changed,
    // so it refetches once per CHANGE rather than once per poll.
    struct Image {
        std::string plugin;
        unsigned width = 0;
        unsigned height = 0;
        bool complete = false;
        std::uint64_t revision = 0;
    };
    std::vector<Image> images;
};

// The body GET /api/status answers for `s`, byte for byte: every field, in
// nlohmann's key order, dumped with error_handler_t::replace. `havePicture(i)`
// says whether the server holds a picture for images[i] (the route asks its
// own served set). A free function so the golden test renders what the route
// renders (docs/engine-stage2.md).
std::string statusJson(const RadioStatus& s, const std::function<bool(std::size_t)>& havePicture);

// One decoded picture, already encoded as a 24-bit BMP, ready to serve.
struct WebImage {
    std::string plugin;
    unsigned width = 0;
    unsigned height = 0;
    bool complete = false;
    std::uint64_t revision = 0;
    std::vector<std::uint8_t> bmp;
};

// (SpectrumSnapshot is in net/web_session.hpp since stage 5e: the web server reads the spectrum through its engine session.)

// This machine's own IPv4 addresses, so the settings panel can say "open
// http://192.168.1.20:8073 on your phone" instead of leaving the user to find
// it. Loopback is excluded; an empty result means enumeration failed and the
// caller should simply omit the hint.
//
// It lives here rather than in the GUI because every line of socket code in
// this product belongs in the one translation unit that already owns the
// socket headers and their initialisation.
std::vector<std::string> localInterfaceAddresses();

class WebServer {
public:
    using StatusProvider = std::function<RadioStatus()>;
    using Clock = std::function<std::int64_t()>;  // seconds since the epoch

    WebServer();
    ~WebServer();  // stops if running

    WebServer(const WebServer&) = delete;
    WebServer& operator=(const WebServer&) = delete;

    // Must be set before start(); calling them while running is a no-op that
    // returns false, because a handler could be reading the old one.
    bool setStatusProvider(StatusProvider fn);
    // THE ENGINE SESSION (engine stage 5d; net/web_session.hpp). Must be set before start(). start() opens ONE session through it once the
    // bind has succeeded - shared by every browser - and stop() closes it once the last thread of the server has ended, so a stopped server
    // holds none (and a key the browser held is let go by the close, at the engine's next pass). The session is the browser's way to the
    // radio: POST /api/control is handed to it, and every authorised GET /api/status is its heartbeat (the page's own poll, four times a
    // second, and nothing else: a PTT re-assertion is never mistaken for one - API 0.2, only the interface's own heartbeat counts). With
    // no opener the server still serves everything else and answers a control request 503. A start the engine could not give a session for
    // (its session limits are reached) is refused, as a port that cannot be bound is.
    bool setSessionOpener(WebSessionOpener fn);

    // Overrides the wall clock, for tests that need session expiry and login
    // throttling to be deterministic. Must be set before start().
    bool setClock(Clock fn);

    // Fired once per request served (answered with anything but 404 or 401), on
    // whatever thread served it. The engine's ServerHost installs a counter here
    // (fact.web.served; shell retirement R3) - what the beta-tester usage
    // record's "browser" mark is read from. Must be set before start(); the
    // callback must be safe to call from any thread and must never block.
    bool setUsageCallback(std::function<void()> fn);

    // Evaluates the bind policy and, if it allows, binds and starts serving.
    //
    // Returns false with `error` set when the policy refuses (error is the
    // policy's own reason text, suitable for showing verbatim) or when the
    // socket cannot be bound (address already in use, permission denied). The
    // two are distinguishable through decision(): a policy refusal leaves a
    // non-Allowed verdict, a bind failure leaves Allowed.
    //
    // Idempotent in the sense that starting an already-running server stops it
    // first, so applying new settings is one call rather than a stop/start
    // dance the caller has to get right.
    bool start(const WebServerConfig& cfg, std::string& error);

    void stop();
    bool running() const;

    // The port actually bound, which is the configured one unless the config
    // asked for 0. -1 when not running.
    int boundPort() const;

    // The most recent policy verdict, including reachableOffMachine for the
    // "remote access is live" indicator.
    BindDecision decision() const;

    // Live session count (owner sessions and listeners), for the settings panel ("2 browsers connected").
    std::size_t sessionCount() const;

    // --- Listeners and HTTPS (feat/web-secure) ---------------------------------------------------------------------------------------
    // The room: the owner's moderation (kick, ban by name or address, the note) and the listener list, for a settings panel or a test. The
    // page's own routes call the same object. Its state (sessions, bans, chat, note, audit) is emptied at every start and stop.
    WebRoom& room();
    // Listeners signed in right now: the number the host publishes as a fact (fact.web.listeners).
    std::size_t listenerCount() const;

    // What the HTTPS terminator is doing. active is false with HTTPS off (and always on a platform without it).
    struct TlsInfo {
        bool active = false;
        int port = -1;                  // the public port
        int privatePort = -1;           // the plain server's loopback-only port
        std::string fingerprintSha256;  // 64 hex digits of the certificate: what the page's user compares with the browser's warning
        std::string thumbprintSha1;     // 40 hex digits, as Windows' certificate manager shows it
        std::vector<std::string> names; // subject alternative names of a self-signed certificate
        std::int64_t notAfter = 0;
        bool selfSigned = false;
        bool keyExportable = true;
        TlsStats stats;
    };
    TlsInfo tlsInfo() const;
    // Timeouts and connection caps of the terminator. Before start(); false while running. The defaults are the product's; tests shorten them.
    bool setTlsLimits(const TlsTimeouts& t, std::size_t total, std::size_t perAddress);

    // Ends every session without stopping the server. The settings UI calls
    // this on a password change.
    void revokeAllSessions();

    // --- Control -------------------------------------------------------------
    // POST /api/control validates a request (net/web_control.hpp, strictly), refuses a key press the status says cannot be closed (409), and
    // hands the rest to the engine session (net/web_session.hpp: translated on the HTTP thread, submitted in one batch). It never touches
    // the radio, and holds no queue of its own: a request waits in the session, which holds at most 256 outstanding commands and answers
    // the NEWEST BUSY past that (a result the server does not surface: the 202 means accepted, not carried out). The session's results
    // are collected around every request that touches it and, while the server runs, on a 200 ms idle tick of its own. Since stage 5d there is no
    // takePendingControls and no stop-time release: stopping the server closes its session.

    // --- Audio ---------------------------------------------------------------
    // GET /api/audio streams the engine's audio (mono, kWebAudioRateHz, 16-bit little-endian, chunked) from the session's readAudio: one
    // cursor per listener, joined LIVE. Since stage 5e the server holds no ring of its own and nothing pushes audio into it (the window's
    // publishWebAudio is gone): a server with no session answers 503.

    // Browsers currently streaming audio, for the settings panel.
    std::size_t audioListeners() const;

    // How many browsers hold the live-update stream (GET /api/events) open right now.
    std::size_t eventListeners() const;

    // Replaces the served set of decoded pictures (already BMP-encoded). The engine's image feed (engine/image_feed.hpp) calls this from
    // its worker, only when a decoder's picture actually changed - re-encoding a megapixel BMP every poll would cost more than the whole
    // rest of the server.
    void setImages(std::vector<WebImage> images);

    // --- Public receiver listing (oss-net item 4; net/receiver_listing.hpp) ------------------------------------------------------------
    // GET /status.json: the public document a receiver directory (Receiverbook) reads to list this page. OFF until a listing with
    // enabled == true and a valid set of fields is given; until then the route answers 404 as if it did not exist. The route is deliberately
    // NOT behind the sign-in (a crawler has no cookie) and serves ONLY the fields the user typed (name, location text, optional position,
    // bands) plus the version and the listener limit; it reads nothing from the receiver. It is reachable only where the bind policy lets
    // anyone reach the page at all (loopback by default). Callable at any time, from any thread, running or not. Returns false with `error`
    // (a sentence for the settings panel) when the listing is enabled but invalid; the previous listing then stays in force.
    bool setReceiverListing(const ReceiverListing& listing, std::string& error);

    // wire-c begin (wiring lane C, row W7a; net/web_wire_c.hpp): the cross-origin allow-list. An empty list is off (the default: no header is ever added). Callable at any time, from any
    // thread. False with `error` when an origin is not acceptable; the previous list then stays. Credentials are never allowed.
    bool setCors(const std::vector<std::string>& origins, std::string& error);
    // R1 (security review 2): a server with NO password is READ-ONLY - the page, the status and the audio are served, and every route that changes
    // anything (control, bookmarks) is refused with a sentence. THIS SWITCH IS FOR TESTS ONLY: it lifts that rule so a test of what a control
    // does need not sign in first. The program never calls it; nothing in the settings can reach it.
    void allowOpenControlForTests(bool on);
    // FOR TESTS ONLY: how many threads the computer is taken to have when the page's workers are sized (0, the default: ask the computer). Before start().
    void setWorkerBaseForTests(std::size_t base);
    // FOR TESTS ONLY: the names under which the page's "my bookmarks" sets are held.
    std::vector<std::string> bookmarkViewersForTests() const;
    // The metrics page (row L3): off by default; the engine publishes a snapshot about once a second while it is on. Signed-in browsers only.
    void setMetricsEnabled(bool on);
    void publishMetrics(const cascade::net::metrics::EngineSnapshot& snapshot);
    // wire-c end

    // --- Basemap tiles -------------------------------------------------------
    // GET /api/tile/{z}/{x}/{y} is demand-driven by the BROWSER's viewport,
    // which this process cannot predict — but the plugin that has the tiles
    // may only be called on the GUI thread (the ABI promises nothing about any
    // other). So the route never calls the plugin: a request for a tile the
    // server does not hold is RECORDED and answered 202, the application
    // drains the recordings once per frame, fetches from the plugin on the
    // thread the ABI requires, and publishes the result here; the browser
    // simply asks again. A tile that is held is served as image/bmp; one
    // published as missing answers 404 and the browser stops asking.

    struct TileRequest {
        std::uint32_t z = 0;
        std::uint32_t x = 0;
        std::uint32_t y = 0;
    };

    // Tiles browsers asked for that the server could not serve, deduplicated,
    // oldest first; empties the queue. GUI thread, once per frame.
    std::vector<TileRequest> takePendingTileRequests();

    // Publishes one tile. An EMPTY body records "missing", which is a real
    // answer (the plugin said the tile will never exist) and not an absence —
    // it is what stops the browser retrying a tile nobody can produce.
    void setTile(std::uint32_t z, std::uint32_t x, std::uint32_t y,
                 std::vector<std::uint8_t> bmp);

    // Drops every stored tile AND every pending request. The application calls
    // this when the basemap plugin changes or goes away: tiles from the old
    // source must not be served as if the new one produced them.
    void clearTiles();

    // Bounds. Requests beyond the queue cap are dropped rather than queued —
    // the browser retries, so a lost recording costs a round trip, not a tile.
    // The store cap evicts the least recently SERVED tile; at 256 tiles of
    // 192 KB the store tops out near 50 MB.
    static constexpr std::size_t kMaxQueuedTileRequests = 64;
    static constexpr std::size_t kMaxStoredTiles = 256;

    // Each listener holds one HTTP worker thread for as long as it listens, so
    // this is capped well below the library's pool. Past the cap the request is
    // refused with 503 rather than being accepted and starving the rest of the
    // API — a page that cannot fetch its own status is a worse failure than one
    // that cannot play audio.
    static constexpr std::size_t kMaxAudioListeners = 4;

    // The cap on live-update streams (GET /api/events). Each one parks an HTTP worker for as long as it is open, like an audio listener,
    // so it has a cap of its own; the one over it is answered 503 and the page falls back to polling.
    static constexpr std::size_t kMaxEventListeners = 4;
    // How often an open stream looks for a change, and how long it may be silent before it sends a comment line (a keep-alive that also
    // finds a dead peer: the write fails).
    static constexpr std::chrono::milliseconds kEventTick{250};
    static constexpr std::chrono::seconds kEventHeartbeat{15};

private:
    class Impl;  // holds the httplib::Server and the route handlers

    std::unique_ptr<Impl> impl_;
};

}  // namespace cascade::net
