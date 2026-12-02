// transmitter.hpp - the thread between a microphone and a radio, and the
// rules about when it is allowed to run.
//
// ============================================================================
// THE HARD RULE
// ============================================================================
//
// TRANSMISSION HAPPENS ONLY WHILE AN OPERATOR IS ASKING FOR IT. Not at
// startup, not because a config file said the transmitter was on last time,
// not because a window was left open, and not because a plugin asked.
//
// WHO MAY ASK, AND FOR HOW LONG, IS DECIDED BY THE ENGINE API'S RULES, not
// here (engine extraction stage 4, the owner's decision of 2026-09-29: API
// 0.2's "THE KEY", implemented in core/tx_key_rules.hpp and applied by the
// engine's API host, engine/fox_engine_api.cpp, once a control pass). Every
// interface - the standard window included - keys through its own SESSION:
//
//   - TX_PTT 1 IS A HOLD, NOT A SWITCH: it keys, or extends the key, for 2 s
//     (FOXAPI_PTT_HOLD_MS) and no more; the interface re-asserts it while a
//     hand is on the key, and silence opens it. TX_PTT 0 opens it now.
//   - THE LATCH belongs to a PRINCIPAL (the operator at this machine, for
//     every LOCAL session), is refused to any remote session, opens itself 60
//     s after it closed, is never re-armed within 1 s of ANY latch ending,
//     and after any end but its owner's own release it MARKS the operator: no
//     session of theirs latches again until THAT session has sent LATCH 0.
//     An interface's latch key is edge-triggered (a press on a released key
//     sends LATCH 0 then LATCH 1 in one batch; on a latched key, LATCH 0).
//   - A REMOTE PTT (the app's web remote, and any remote session) needs the
//     local operator's standing consent - TX_REMOTE_ARM 1 from a LOCAL
//     session, the Transmit page's "Allow remote transmit" switch - which
//     lapses when that session withdraws it, closes, or stops answering.
//   - EVERY SESSION HAS A KEEP-ALIVE (1 s local, 2 s remote) and only its
//     heartbeat() counts; a session that stops answering, closes or is
//     detached loses any key it holds. A stop, a fault, and a transmitter
//     change or close each end any key.
//
// This class does what those rules decide - setPttHeld, setLatched and
// keyRemote/releaseRemote are the rules' levels, driven by the API host -
// and keeps, on its own thread, the protections that must hold even when
// the rules' own thread has stopped:
//
// 0.99.84 MERGE NOTE (2026-10-21, docs/engine-merge-0.99.84.md): master's 0.99.74 added a fourth key to this class, a plugin the
// operator has GRANTED and ARMED (setPluginKey, core/tx_audio.hpp). The class below carries it as master wrote it (the cap, the fault
// latch, the one-source rule). STUB CAMPAIGN B13 (2026-10-27, docs/engine-stage4.md 6.22) gave it a caller: the engine's txPluginStep
// (engine/engine_tx_plugin.cpp) is the ONE place that asks for a plugin's key, once a key drive, from the engine-held grant and arming
// window; every other call in the tree is setPluginKey(false) (tests/test_transmit_page.cpp section 10 scans for that). The code of
// this class was not touched by that batch - only this note.
//
//   - THE CONFIG CANNOT KEY IT. The mode, the power, the input and the split
//     are saved; the key is not, and there is no code path that could
//     restore it. core/config.hpp says the same thing from its side.
//
//   - TWO INDEPENDENT DEAD-MAN'S HANDLES, both watched by the TX thread itself
//     (kKeyAliveWait): tick(), stamped once a control pass by the thread that
//     applies the rules - ANY key opens if it goes stale, because the thing
//     that would release the key is the thing that has stopped - and
//     frontEndAlive(), stamped by the KEY HOLDER'S heartbeat (the API host
//     calls it for that session's heartbeat, and when it grants a key) - a
//     LOCAL key (PTT, LATCH) opens if it goes stale, however the control side
//     is doing. So a frozen window, and a wedged control thread, each release
//     the key within kKeyAliveWait on a thread neither of them can stop.
//
//   - A LATCH CANNOT BE FORGOTTEN. The rules end it after 60 s; this class
//     keeps its own kLatchTimeout as a second, independent deadline.
//
//   - A FAULT UNKEYS IT. A sink that faults mid-transmission stops the key
//     rather than being retried; the API host sees the key go and tells the
//     rules, which mark a latch's operator as for any other end.
//
//   - THE REMOTE KEY IS A DEAD-MAN'S HANDLE OF ITS OWN. keyRemote() buys
//     kRemotePttHoldMs and no more, enforced here as well as by the rules, so
//     a closed tab, a phone put in a pocket or a Wi-Fi link that drops all
//     open the key inside two seconds. THE REMOTE CANNOT LATCH.
//
//   - THE PLUGIN'S KEY IS EVERYTHING ABOVE AND MORE (0.99.74). setPluginKey() is
//     a request the frame loop rebuilds from nothing every frame, from
//     tx_audio.hpp's pluginMayKey(): the grant, the arming window, the page
//     live, the frame loop ticking, the plugin's own fresh active(), a radio that
//     has not faulted, no hand on the other keys. Any one false and the request is
//     withdrawn. The transmitter then adds two rules that do not depend on the
//     caller at all: THE CAP (a plugin's key is never held longer than
//     kLatchTimeout - the latch's own number, not a second one - and when the cap
//     fires the key is dead until the operator arms again), and THE FAULT LATCH
//     (a fault or the frozen-window handle cuts it the way it cuts every other
//     key, and a plugin's key stays cut until it is cleared). The plugin chooses
//     no frequency, no power and no mode: the page's frequency, the page's
//     power, the page's mode - or NFM with the pre-emphasis off when the
//     operator has ticked DATA (flat).
//
// ============================================================================
// THE RATE PROBLEM, AND WHY IT IS SOLVED IN TWO STAGES
// ============================================================================
//
// The modulator makes complex baseband at the AUDIO rate - 48 kHz - and an
// AD9361 cannot be clocked below about 2.08 MS/s. So something has to
// interpolate by roughly fifty, and the obvious tool is the wrong one:
// dsp::RationalResampler reduces L/M and builds L polyphase branches, so a
// board sitting at 2,083,333 S/s (a prime-ish number against 48000) would ask
// it for two million branches and hundreds of megabytes of taps.
//
// TxInterpolator below does it in two stages instead, and the split is chosen
// so the cheap stage only ever has an easy job:
//
//   1. an INTEGER interpolation by L = round(sinkRate / audioRate), through
//      RationalResampler(L, 1) - a real windowed-sinc anti-imaging filter,
//      L branches of 16 taps, which for L around 50 is a few thousand
//      coefficients. This is the stage that removes the images at multiples
//      of 48 kHz, and it is the stage that matters: they are what would be
//      transmitted either side of the carrier if it were skipped.
//
//   2. a LINEAR resample of the remainder, from audioRate*L to the board's
//      actual rate. That ratio is within about half a percent of 1 by
//      construction, and the signal arriving at this stage is oversampled L
//      times - a 3 kHz component against a 2.5 MHz rate - so linear
//      interpolation's error is of order (pi*f/fs)^2/2, which is about two
//      parts in a million. A linear interpolator straight from 48 kHz would
//      have been indefensible; after stage 1 it is not approximately right,
//      it is right to further decimal places than the DAC has bits.
//
// ============================================================================
//
// NOTHING HERE HAS BEEN RUN INTO AN ANTENNA. There is no Pluto on this bench
// and nothing on it may transmit. What is proven is the arithmetic and the
// rules: tests/test_transmitter.cpp drives the whole path into a sink that
// records what it was given, with no device anywhere.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_TRANSMITTER_HPP
#define CASCADE_CORE_TRANSMITTER_HPP

#include <atomic>
#include <chrono>
#include <complex>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/tx_input.hpp"
#include "core/tx_audio.hpp"
#include "dsp/modulator.hpp"
#include "dsp/resampler.hpp"
#include "sink/audio_in.hpp"
#include "source/tx_sink.hpp"

namespace cascade::core {

// (TxInput, kTxInputCount, txInputName, txInputFromIndex and txInputFromName moved to core/tx_input.hpp with the fence;
// 0.99.74's TxInput::Plugin and kTxHandInputCount are there too.)

// --- the rate matcher --------------------------------------------------------
//
// See the file header for why it is two stages. Separated out and ImGui-free
// so tests can put a tone through it and measure what comes out the far end
// with no thread and no radio involved.
class TxInterpolator {
public:
    // audioRateHz is what the modulator produces; sinkRateHz is what the
    // radio is clocked at. Refuses (and reports 1:1) for a sink rate below
    // the audio rate, which is not a transmit path this product has.
    void configure(double audioRateHz, double sinkRateHz);

    double audioRateHz() const { return audioRateHz_; }
    double sinkRateHz() const { return sinkRateHz_; }
    // The integer factor stage 1 uses. 1 when nothing is needed.
    unsigned interpolation() const { return interp_; }

    // Tight upper bound on what process() will produce from nIn inputs, so a
    // caller can size its output buffer once instead of guessing. One spare
    // sample beyond the arithmetic, because the fractional phase can be
    // anywhere in a sample when the block starts.
    std::size_t maxOut(std::size_t nIn) const;

    void reset();

    // nIn complex samples at audioRateHz -> up to outCap complex samples at
    // sinkRateHz. Returns how many were produced. Stream state (both filter
    // histories and the fractional phase) carries across calls, so any block
    // split of a stream produces the same output as one big call.
    std::size_t process(const std::complex<float>* in, std::size_t nIn,
                        std::complex<float>* out, std::size_t outCap);

private:
    double audioRateHz_ = 48000.0;
    double sinkRateHz_ = 48000.0;
    unsigned interp_ = 1;
    // Output samples per input sample of stage 2 - sinkRate / (audioRate*L),
    // which is within about half a percent of 1 by construction.
    double step_ = 1.0;
    double phase_ = 0.0;  // fractional position inside stage 1's output
    std::complex<float> last_{0.0f, 0.0f};
    bool primed_ = false;

    std::unique_ptr<dsp::RationalResampler> upI_;
    std::unique_ptr<dsp::RationalResampler> upQ_;
    std::vector<float> inI_, inQ_, midI_, midQ_;
};

// --- the transmitter ---------------------------------------------------------

class Transmitter {
public:
    // --- the bounded waits ---------------------------------------------------
    //
    // Named because tests/test_shutdown_budget.cpp discovers every
    // `constexpr std::chrono` constant under src/ and refuses to go green
    // until each one is classified in its kKnownWaits table.

    // The bound on joining the TX thread, and the first half of the transmit
    // column of the shutdown budget (the second half is
    // PlutoTx::kWriterJoinWait). The TX thread's longest legitimate stall is
    // one kAudioPollWait plus one sink write, both of which are milliseconds;
    // half a second is that with a wide margin, and a thread that has not
    // come back by then is abandoned rather than waited for.
    static constexpr std::chrono::milliseconds kThreadJoinWait{500};

    // How long the TX thread waits for a block of audio to exist before it
    // gives up and modulates silence for that block. Spent on the TX thread
    // only. Short, because this thread is also the one that has to notice the
    // key has been released.
    static constexpr std::chrono::milliseconds kAudioPollWait{5};

    // A MICROPHONE THAT STOPS ENDS A VOICE TRANSMISSION (lane E14, 2026-11-30; shipped 0.99.117 padded silence under the live carrier for as long as the
    // key was held). With the microphone as the source of a voice mode (not CW), this long with not one new sample is a microphone that is gone. Not a
    // wait: nothing sleeps on it, it is a staleness bound the TX thread checks each block. (A device that goes on delivering zeros is not caught.)
    static constexpr std::chrono::milliseconds kMicSilentWait{500};

    // THE DEAD-MAN'S HANDLE. If the control side has not called tick()
    // within this long - or, with a local key held, the front end has not
    // called frontEndAlive() - the TX thread unkeys itself - see the hard
    // rule at the top of this file. Not a wait: nothing sleeps or blocks on it, it is a
    // staleness bound on a timestamp.
    static constexpr std::chrono::milliseconds kKeyAliveWait{1000};

    // How long a LATCHED key stays closed before it opens itself. Not a wait
    // either: it is a deadline the tick compares against.
    static constexpr std::chrono::milliseconds kLatchTimeout{60000};

    // HOW LONG ONE ASSERTION FROM THE WEB REMOTE IS WORTH. Not a wait either:
    // it is a deadline stamped by keyRemote() and compared against once a
    // frame, exactly like the latch's - and it is the reason a remote PTT can
    // exist at all (see the hard rule at the top of this file).
    //
    // TWO SECONDS, AGAINST A BROWSER THAT RE-ASSERTS EVERY 500 ms. The page
    // repeats while the key is held, so the hold is four missed repeats deep:
    // long enough that one dropped packet, one garbage-collection pause or
    // one slow frame on a phone does not chop the transmission into
    // fragments, and short enough that a link which has genuinely gone costs
    // two seconds of carrier rather than a minute. Shorter would make the
    // product unusable on the exact networks it is for; longer would make the
    // failure a report rather than an embarrassment.
    static constexpr std::chrono::milliseconds kRemotePttHoldMs{2000};

    Transmitter();
    ~Transmitter();

    Transmitter(const Transmitter&) = delete;
    Transmitter& operator=(const Transmitter&) = delete;

    // --- the radio -----------------------------------------------------------

    // Takes ownership. Any sink already installed is stopped (which silences
    // it) and destroyed first. Passing nullptr is how a radio is removed.
    void setSink(std::unique_ptr<source::IqSink> sink);
    bool haveSink() const;
    // Borrowed, and only valid while no other thread is changing the sink -
    // i.e. from the GUI thread, between frames. For the panel's readouts.
    source::IqSink* sink();
    const source::IqSink* sink() const;

    // --- the settings --------------------------------------------------------
    // All of these are safe to change while transmitting; the ones the radio
    // has to be told about are written through to it.

    // The PAGE'S mode. What the modulator actually runs in is effectiveMode(): the
    // same, except while a plugin's audio is being sent with DATA (flat) ticked, when
    // it is NFM with the pre-emphasis off.
    void setMode(dsp::TxMode m);
    dsp::TxMode mode() const;
    dsp::TxMode effectiveMode() const;
    bool preemphasis() const;

    // DATA (flat), for a plugin's audio only (0.99.74). Ticked, a plugin's audio goes
    // out as NFM with the pre-emphasis OFF whatever mode the page shows - a data
    // modem's tones must reach the far receiver flat, and the pre-emphasis that
    // makes a voice sound right would tilt them. The microphone and the tone are
    // never affected: their pre-emphasis stays on. On by default, because the plugin
    // is a data modem; the operator who wants a plugin on USB unticks it.
    void setDataFlat(bool on);
    bool dataFlat() const;

    // The input a HAND chose: MIC or TONE. setInput(Plugin) lands on TONE, for the
    // reason txInputFromIndex does - nothing may point a transmitter at a plugin
    // except the plugin's own key, below.
    void setInput(TxInput in);
    TxInput input() const;
    // What the audio is being read from RIGHT NOW: PLUGIN while the plugin's key is
    // the only key down, otherwise input().
    TxInput activeInput() const;

    // The transmit attenuation, in the board's own negative decibels. See
    // source/tx_sink.hpp for why the direction is stated so loudly. A radio
    // that refuses it WHILE KEYED is un-keyed, and lastAutoUnkeyReason() says
    // why.
    void setPowerDb(double db);
    double powerDb() const;

    // THE FREQUENCY IS FROZEN WHILE KEYED (the owner's decision of 2026-11-02, deep review of engine/stage4 batch A; docs/engine-stage4.md 6.31).
    // From the moment the radio is keyed - by the PTT, the latch, the web remote's hold or a plugin's key, whichever - until it has been un-keyed, THE
    // TRANSMIT FREQUENCY DOES NOT MOVE, whatever moves the receiver: a scanner stepping, an airband monitor, a plugin's tune, a web page's centre, the
    // operator's own dial. The receiver stays free to tune; the transmitter keeps the frequency it had at key-down, and follows the dial again once the
    // key is up. (It used to follow the dial every pass - Engine::followTransmitFrequency - and a scanner or a plugin could walk a keyed carrier across the
    // band, off the frequency the operator keyed on and into somebody else's.) The tail counts as keyed: the ramp is played on the frequency it began on,
    // and the freeze ends when the key-up has been acknowledged (the thread ended AND tick() has seen it), not a block before.
    //
    // It is implemented HERE, once, because this is the one place the sink's frequency is changed: a caller cannot forget it.
    //   Done    the sink was retuned, or was already within kOnFrequencyHz (then nothing is written - except after a Failed, when it is written again)
    //   Held    the transmitter is keyed: nothing was changed, and nothing is wrong (no lastError()) - a caller that FOLLOWS (the engine's pass) holds
    //           silently; a caller that was ASKED to set the frequency (an explicit operation) says why it did not
    //   Failed  the sink refused (lastError() says why), or there is no sink
    //
    // AND A RADIO THAT IS NOT WHERE IT WAS LAST ASKED TO BE IS NOT KEYED (lane E14, 2026-11-30). The frequency given here is
    // what is WANTED, whatever the answer. While the last retune Failed, or the sink's own frequency is kOnFrequencyHz or more from the wanted one, every
    // key-down is refused before the sink is started - PTT, latch, remote and plugin alike - with offFrequencyReason(). A retune that succeeds clears it.
    enum class Retune { Done, Held, Failed };
    static constexpr double kOnFrequencyHz = 1.0;
    static const char* offFrequencyReason();   // translated; the refusal's one sentence
    Retune retuneHz(double hz);
    // AFTER A FAILED WRITE THE SAME FREQUENCY IS NOT WRITTEN AGAIN FOR A WHILE (lane E44, review core-2 finding 2). The engine says what is wanted once a pass, on the
    // control thread, and a radio that fails to answer (a Pluto that hangs: each write can wait the driver's whole reply time) was written to on every pass. A different
    // frequency is written at once, and the same one again once this long has passed since the failure - at least kRetuneRetryMs, and five times as long as the failed
    // write itself took (a board that makes the control thread wait its whole reply time for a failure is not asked again for ten times that; one that refuses at once is
    // asked again within a tenth of a second, so a radio that recovers is keyed again at once). Until then the answer is Failed, with the error kept, and the key stays
    // refused (retuneFailed_ is untouched). The figure is also a test seam.
    static constexpr int kRetuneRetryMs = 100;
    void setRetuneRetryMsForTest(int ms);
    // As above, for a caller that only asks "did it move": true is Done.
    bool setFrequencyHz(double hz);
    // Whether the frequency is held now: the radio is keyed (tail included). Cheap; any thread.
    bool frequencyHeld() const;
    double frequencyHz() const;

    void setToneHz(double hz);
    double toneHz() const;

    // The microphone. Owned here because the transmitter is the only thing
    // that reads it, and because opening a microphone is itself something
    // that should not happen until somebody asks for a transmitter.
    //
    // HELD BY shared_ptr for the reason Pipeline holds its AudioOut that way:
    // opening a device is a blocking driver call (Pa_OpenStream on WMME is
    // waveInOpen, with no timeout), so the GUI runs it on a gui::AudioOpen
    // worker and abandons that worker at quit rather than joining it - and an
    // abandoned worker can still be inside the driver after this Transmitter is
    // gone. Do not call audioIn().open() from the frame loop; use
    // microphoneOpener().
    sink::AudioIn& audioIn() { return *audioIn_; }
    const sink::AudioIn& audioIn() const { return *audioIn_; }

    // The open, packaged to run on a worker that may outlive this object: the
    // callable owns a reference to the microphone and touches nothing else of
    // the transmitter. Takes the PortAudio input index (-1 = the system
    // default) and opens it at the modulator's 48 kHz.
    std::function<bool(int)> microphoneOpener();

    // TEST-ONLY: how many owners the microphone has - 1 for this object, plus
    // one per live opener. It is how tests/test_transmitter.cpp proves the
    // opener holds the microphone rather than a pointer back into here.
    long microphoneOwners() const { return audioIn_.use_count(); }

    // --- the key -------------------------------------------------------------
    //
    // DRIVEN BY THE ENGINE'S KEY RULES (core/tx_key_rules.hpp), once a control
    // pass, by the engine API's host - never by an interface directly.

    // A LOCAL session's PTT, held: true while the rules say a local session
    // holds the key on a PTT whose hold has not run out; false is the resting
    // state. The TX thread opens it if the holder's frontEndAlive() stamp goes
    // stale.
    void setPttHeld(bool held);
    bool pttHeld() const;

    // The LATCH, as the rules hold it. Also releases itself after
    // kLatchTimeout (a second deadline beside the rules' own), and is cleared
    // by every stop, every fault and every sink change - a latch that survived
    // a radio being swapped would key the new one.
    void setLatched(bool on);
    bool latched() const;

    // --- A REMOTE SESSION'S KEY (the web remote's since 0.95.1) --------------
    //
    // Keyed only when the rules grant a REMOTE session's PTT - which needs the
    // local operator's consent (TX_REMOTE_ARM) - and released the moment
    // they end it.
    //
    // Deliberately NOT a setter taking a bool, which is what every other
    // control here is. A bool setter is a switch, and a switch left on by a
    // client that then disappears is a keyed radio nobody is holding; these
    // two are a key that has to be re-pressed instead.

    // Asserts the remote key, or extends an assertion already made, for
    // kRemotePttHoldMs from now. The caller is expected to have checked that
    // a transmitter is open - but this is not the place that decides, and a
    // key asserted with no radio behind it is refused by tick() like any
    // other and cleared rather than left pending.
    void keyRemote();

    // Opens the remote key at once, with a sentence for the log naming what
    // did it. A no-op - and silent - when the remote key is not held, so
    // every caller that releases "just in case" costs nothing.
    void releaseRemote(const char* why);

    bool remoteKeyed() const;

    // Milliseconds left on the current hold; 0 when the remote key is not
    // held. Published to the browser so the page can show what it is
    // holding, and read by nothing that decides anything.
    std::int64_t remoteHoldRemainingMs() const;

    // --- THE PLUGIN'S KEY (0.99.74, CASCADE_CAP_TX_AUDIO) ---------------------
    //
    // Like setPttHeld a REQUEST rebuilt every frame - and unlike it, one the
    // transmitter will not simply believe. See the hard rule at the top and
    // core/tx_audio.hpp for what the caller checks before asking. What THIS object
    // adds is below the caller:
    //
    //   - THE CAP. A plugin's key held for kLatchTimeout (the latch's number) is
    //     dropped, the reason is recorded, and the fault latch below is set. The
    //     cap is measured from the moment the request went from false to true.
    //   - THE FAULT LATCH. The cap, a fault, the frozen-window handle and a radio
    //     that would not key each cut the plugin's key AND set pluginFault(); while
    //     it is set setPluginKey(true) is ignored. The caller clears it (clearPluginFault)
    //     when the operator arms a new window - never itself, and never on a timer.
    //   - THE LINK. The audio comes from the TxAudioLink the plugin runner writes;
    //     with none installed a plugin's key keys a radio that sends silence.
    //   - ONE SOURCE. Plugin audio goes out only while the plugin's key is the ONLY
    //     key down; a PTT, the LATCH or the web remote taking the key takes the audio
    //     with it (activeInput()).
    void setPluginLink(std::shared_ptr<TxAudioLink> link);
    void setPluginKey(bool on);
    // The request as it stands now: false once the cap or a fault has cut it.
    bool pluginKeyRequested() const;
    // The radio is keyed AND the plugin's key is the only reason: the moment the runner
    // may be asked for audio, and what the plugin is told by CASCADE_STATE_TRANSMITTING.
    bool pluginKeyed() const;
    bool pluginFault() const;
    std::string pluginFaultReason() const;
    void clearPluginFault();
    // Frames of plugin audio sent since the last key down, and the 10 ms blocks that
    // had less than a block of it queued (silence was sent for the rest).
    std::uint64_t pluginFramesSent() const;
    std::uint64_t pluginUnderruns() const;
    // Milliseconds since the frame loop last ticked: the dead-man's handle's own
    // measure, exposed so the caller's "tick fresh" is the transmit thread's.
    std::int64_t msSinceTick() const;
    // How many times the transmitter has let go ON ITS OWN - a fault, the frozen-window
    // handle, a radio that would not key - since it was made. The caller closes the
    // plugins' arming window when this moves: "any fault" is its rule, and this is the
    // one place every fault passes through.
    std::uint64_t faultCount() const;

    // What is actually happening, as against what was asked for. False
    // whenever there is no sink, the sink refused to start, or a fault has
    // been seen.
    bool transmitting() const;

    // ONCE A CONTROL PASS, FROM THE THREAD THAT APPLIES THE KEY RULES (the
    // engine API's host, on the engine's control thread - or the window's
    // frame while it still pumps the engine itself). Applies the key the
    // rules left, enforces the latch timeout, and - the part that matters -
    // stamps the control liveness the TX thread watches. A loop that stops running stops calling
    // this, and the key opens. The remote key's hold is enforced by the TX
    // thread; this only drops an assertion gone stale with nothing
    // transmitting, before it could key for it. A TX thread that played the
    // key down itself (the key let go) is tidied up without wiping a key
    // asked for since; one that broke off (a fault, a dead-man's handle)
    // takes every key with it.
    void tick();

    // THE KEY HOLDER'S HEARTBEAT: one atomic store saying "the session that
    // holds the local key is alive", made by the engine API's host for that
    // session's heartbeat() (and when it grants the key). With a PTT or
    // LATCH asserted, the TX thread opens the key when this has not been
    // called for kKeyAliveWait - however the control side is doing.
    void frontEndAlive();
    // The same stamp, at a given steady-clock millisecond count (the key
    // holder's last heartbeat, when a key is granted): so a grant - a PTT
    // re-assertion included - never counts as a heartbeat of its own.
    void frontEndAliveAt(std::int64_t steadyMs);

    // Unkeys and stops everything, bounded (kThreadJoinWait plus whatever the
    // sink's own stop costs). Idempotent; safe before any sink is installed;
    // called by the destructor.
    void stop();

    // --- the PC going to sleep (lane E14, 2026-11-30) ------------------------
    //
    // A SLEEP ENDS EVERY KEY, AND IT DOES SO BEFORE THE NOTICE IS ANSWERED: shipped 0.99.117 watched only the wake, so a PC could go to sleep with the
    // radio keyed. cutForSleep() is called on the operating system's own callback thread (any thread is safe): when it returns the sink has been stopped.
    // From then on nothing keys until the PC has said it is awake (sleepOver()) AND the thread that applies the key rules has seen the cut
    // (takeSleepCut()), so that no key the rules still hold comes back by itself.
    void cutForSleep();
    void sleepOver();
    // The control pass's: true once for each cutForSleep() it has not yet seen.
    bool takeSleepCut();
    // Asleep, or a cut the control pass has not taken yet. Any thread.
    bool sleeping() const;
    static const char* sleepReason();   // translated
    // The two other reasons the transmitter ends a carrier ITSELF (lane E44): a microphone that stopped delivering, and a power change the radio refused while keyed. The
    // engine ends the key rules' hold for these, as for the sleep, with "the hand must let go first" - by these sentences (fox_engine_api.cpp, txPass).
    static const char* micStoppedReason();    // translated
    static const char* powerRefusedReason();  // translated

    // --- what happened -------------------------------------------------------

    // Blocks of modulation actually handed to the radio since the last key
    // down. Zero is how "the PTT is down and nothing is going out" is told
    // apart from "the PTT is not down".
    std::uint64_t blocksSent() const;
    // Blocks the sink would not take in full. A climbing count is the radio
    // not keeping up with the modulator.
    std::uint64_t blocksShort() const;
    // The microphone's peak since the last read, in [0, 1] - straight through
    // from AudioIn::takePeak, and cleared by asking.
    float takeInputPeak();

    // Empty when nothing has gone wrong. Set from the TX thread, read from
    // the GUI thread, so it is snapshotted rather than handed out by pointer.
    std::string lastError() const;
    // The same text copied into a caller's buffer (cut on a character, never
    // in the middle of one; always NUL-terminated; nothing written with no
    // room), under the same lock and without allocating - for the engine's
    // per-pass publish, where lastError()'s std::string copy would be a heap
    // allocation every pass.
    void lastErrorInto(char* out, std::size_t cap) const;

    // Why the key last opened on its own, for the panel to letter: empty when
    // the operator opened it themselves.
    std::string lastAutoUnkeyReason() const;

    // Tests only: shorten the latch's own deadline so the failsafe can be
    // watched working without a test that takes a minute. The same device
    // PlutoSource::setStreamHealthWindowForTest uses, and for the same
    // reason - a safety property nobody can afford to exercise is one nobody
    // exercises.
    void setLatchTimeoutForTest(std::chrono::milliseconds t);

private:
    void startThread();
    // Stops and joins the TX thread, bounded by kThreadJoinWait. playTail
    // lowers the key and lets the thread play the modulator's ramp down and
    // silence the radio itself (every key-up the operator makes); without it
    // the thread is told to stop at once (a thread that already let go).
    // stateMutex_ must NOT be held.
    void stopThread(bool playTail);
    bool keyDownLocked();   // stateMutex_ held
    bool onFrequencyLocked(double hz) const;   // stateMutex_ held, sink_ not null
    // Ends the carrier that is up, at once and without a ramp, for a reason that is not the operator's: the sink is stopped here and the TX thread told to
    // leave; the next tick() does the rest (as for a fault). stateMutex_ held; callable from any thread.
    void cutCarrierLocked(const char* why);
    void keyUpLocked(const char* reason);
    void threadBody();
    void setError(std::string msg);
    // The plugin's key is the only key down. Atomics only, so the TX thread and the
    // GUI thread both ask it without a lock.
    bool pluginOnlyKey() const;
    // Points the modulator at what the audio source needs: the page's mode and the
    // pre-emphasis on, or NFM with it off for a plugin's data audio. stateMutex_ held.
    void applySourceLocked(bool plugin);
    // Cuts the plugin's key and latches why. Any thread.
    void cutPluginKey(const char* why);

    // The audio block the whole chain is quantised to. 10 ms at 48 kHz: short
    // enough that releasing the PTT stops the modulation inside a syllable,
    // long enough that the resampler is not called ten thousand times a
    // second.
    static constexpr std::size_t kAudioBlock = 480;

    mutable std::mutex stateMutex_;
    std::unique_ptr<source::IqSink> sink_;

    // WHAT THE LAST retuneHz() ASKED FOR AND HOW IT WENT - all under stateMutex_. retuneError_ is the sink's own words for the failure, kept so that a
    // later success takes back exactly what was said (offFrequencyStanding_: something of that kind may still be in lastError_).
    double wantedHz_ = 0.0;
    bool wantedKnown_ = false;
    bool retuneFailed_ = false;
    double retuneFailedHz_ = 0.0;   // what that failed write was for
    std::chrono::steady_clock::time_point retuneFailedAt_{};
    std::chrono::milliseconds retuneFailedTook_{0};   // how long that failed write took
    std::atomic<int> retuneRetryMs_{kRetuneRetryMs};
    bool offFrequencyStanding_ = false;
    std::string retuneError_;

    dsp::Modulator modulator_;
    dsp::ToneGenerator tone_;
    std::shared_ptr<sink::AudioIn> audioIn_ = std::make_shared<sink::AudioIn>();
    TxInterpolator interp_;
    TxInput input_ = TxInput::Tone;

    // THE DEFAULT INPUT IS THE TONE, AND IT IS NOT AN ACCIDENT. A
    // transmitter that comes up pointed at a microphone is one that would put
    // a room on the air the first time somebody pressed the big key to see
    // what it did. The tone is a signal the operator chose; the room is not.

    // The page's mode, kept apart from the modulator's: while a plugin's data audio
    // is on the air the modulator runs NFM whatever this says, and this is what the
    // modulator goes back to.
    dsp::TxMode pageMode_ = dsp::TxMode::CW;
    bool dataFlat_ = true;
    bool sourceIsPlugin_ = false;  // what applySourceLocked last set; stateMutex_
    std::shared_ptr<TxAudioLink> link_;  // stateMutex_

    std::thread thread_;
    std::atomic<bool> run_{false};
    // Set by the TX thread as it ends: true when it ended by playing the key
    // down because nothing asserted it any more (a key let go - key-up needs
    // no tick), false when it broke off (a dead-man's handle, a fault). tick()
    // tidies up the first without wiping a key asked for since.
    std::atomic<bool> endedReleased_{false};
    std::atomic<bool> transmitting_{false};
    std::atomic<bool> asleep_{false};
    std::atomic<bool> sleepCutPending_{false};
    std::atomic<bool> pttHeld_{false};
    std::atomic<bool> latched_{false};
    // The plugin's key, when its carrier began (for the cap), and the fault latch.
    std::atomic<bool> pluginKey_{false};
    std::atomic<bool> pluginFault_{false};
    // THE CAP IS ON THE CARRIER (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). The stamp of the plugin's episode, in steady-clock
    // milliseconds, as a plain atomic so that taking it never waits for a lock the TX thread holds: setPluginKey is called between two stores of the request
    // (down, up), and a wait for stateMutex_ in the middle of a block made the gap long enough for the TX thread to see - the carrier then really dropped.
    // `pluginInCarrier_` says that the carrier now up (or about to come up) is the one the stamp began: a request that blips low and back while the radio
    // stays keyed is the same episode, and does not restart the cap. Cleared when the carrier ends and when the key is cut.
    std::atomic<std::int64_t> pluginKeyedAtMs_{0};
    std::atomic<bool> pluginInCarrier_{false};
    std::atomic<std::uint64_t> faults_{0};
    std::atomic<std::uint64_t> pluginFrames_{0};
    std::atomic<std::uint64_t> pluginUnderruns_{0};
    std::string pluginFaultReason_;  // errorMutex_
    // The web remote's key, and when it was last asserted. Steady-clock
    // milliseconds as a plain count, like controlAliveMs_, so tick() can compare
    // it without taking anything.
    std::atomic<bool> remoteKeyed_{false};
    std::atomic<std::int64_t> remoteKeyedAtMs_{0};
    std::atomic<std::uint64_t> blocks_{0};
    std::atomic<std::uint64_t> shortBlocks_{0};

    // Steady-clock milliseconds, stored as a count so the TX thread can read
    // it without a lock. Stamped by tick() (the control side) and by
    // frontEndAlive() (the window); both watched by the TX thread.
    std::atomic<std::int64_t> controlAliveMs_{0};
    std::atomic<std::int64_t> frontEndAliveMs_{0};
    std::chrono::steady_clock::time_point latchedAt_{};
    std::chrono::milliseconds latchTimeout_ = kLatchTimeout;

    std::mutex waitMutex_;
    std::condition_variable waitCv_;
    bool exited_ = false;

    mutable std::mutex errorMutex_;
    std::string lastError_;
    std::string autoUnkeyReason_;
};

}  // namespace cascade::core

#endif  // CASCADE_CORE_TRANSMITTER_HPP
