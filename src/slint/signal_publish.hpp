// signal_publish.hpp - THE SIGNAL BANK'S PUBLISHER (docs/engine-stage4.md, the Slint port, phase 3 bank 1): the UI family's models (ui/signal_bank.slint:
// SourceModel, RadioExtrasModel, AudioFiltersModel, SinksModel, TransmitModel, RecorderModel, RadioSetupModel, ImportDialogModel) filled once a tick from
// the host's pure logic (signal_logic.hpp: readSignal over the C API table) and set only when a model's content signature changed (signatures.hpp), and
// every callback of the SignalEvents global turned into the exact command the ImGui drawer sends (signal_logic.hpp's op* builders, submitted through the
// plugin kit's one submit) or into a local change of what this object owns - the drafts (the I/Q path, the converter LO text), the Radio-setup page and
// the import dialog (their open flags, the probe, the driver install, the lookup of a path with no root), the clocks of the disk-wait lines.
//
// THE PATTERN IS kit_publish.hpp's: the constructor takes the window and the kit, wire() registers the callbacks once, publish(state) runs after the
// kit's tick. Lists are kept as persistent VectorModels updated IN PLACE (a replaced list model recreates every row behind it and closes an open
// dropdown); a struct is set only when its signature moved.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <slint.h>

#include "main.h"
#include "core/plugin_pressure.hpp"
#include "plugin_kit.hpp"
#include "signal_logic.hpp"
#include "slow_radio.hpp"
#include "signatures.hpp"

namespace foxsdr::slintsignal {

class SignalPublisher {
public:
    SignalPublisher(MainWindow& ui, foxsdr::slintkit::PluginKit& kit, const FoxEngineApi* api, FoxSession* session);
    ~SignalPublisher();
    SignalPublisher(const SignalPublisher&) = delete;
    SignalPublisher& operator=(const SignalPublisher&) = delete;

    // Registers every SignalEvents callback and the two bias-tee callbacks of the window (once, after the window is created).
    void wire();
    // Reads the models and sets the ones whose content changed (after kit.tick()).
    void publish(const FoxReceiverState& state);
    // The radio the window's controls follow (1 to 8): the Source list's selected row is read from that radio's own facts (drive fixes 2, item 3).
    void setSelectedRadio(int radio);
    // E39: where the folded advisory's signature is kept (the interface half's sourceAdvisoryFolded): a reader and a writer, both null in the tests that need none.
    void setAdvisoryFoldStore(std::function<std::string()> get, std::function<void(const std::string&)> set) { advisoryFoldGet_ = std::move(get); advisoryFoldSet_ = std::move(set); }

    // The chip a SIGNAL PATH row of bank 0 shows, from the host's models (rows 1 Source, 3 Audio filters, 4 Sinks, 5 Transmit, 6 Recorder, 7 Frequency
    // correction); `valid` is false for the other rows and before the first publish.
    struct RowFace {
        bool valid = false;
        std::string chip;
        ::ChipTone tone = ::ChipTone::Neutral;
    };
    RowFace face(int row) const;

    // A bounded run's evidence: the Source chip, the device count, the sink device, the recorder label, the commands sent.
    std::string summaryLine() const;
    // The model the last publish read (for the bounded run and the tests).
    const SignalModels& models() const { return last_; }
    std::size_t commandsSent() const { return sent_; }

    // A REFUSED RADIO CHOICE SAYS WHY (0.99.113, core/radio_refusal.hpp): every SELECT_SOURCE this bank sends is reported to the host with its ticket and the label of the row the person clicked
    // (empty for a choice that is not a row), so the host can match the engine's answer to THIS window's own click and raise its popup. The bank itself shows the engine's sentence on the
    // Source error line, as it always read fact.status.sourceError.
    // lane F2 of 0.99.118: a click on a radio the local-network search found opens its setup screen instead of sending SELECT_SOURCE; the sink takes the row id and says whether it did
    void setNetworkSetupSink(std::function<bool(const std::string& rowId)> fn) { networkSetup_ = std::move(fn); }
    void setChoiceNoted(std::function<void(std::uint64_t ticket, const std::string& radioLabel)> fn) { choiceNoted_ = std::move(fn); }

    // A BOUNDED RUN'S FILE SEAMS (docs 6.63; the classic's FOXSDR_FILE_PICK): FOXSDR_FILE_PICK=<path> is the file the I/Q row's file dialog "chooses" (set and empty = cancelled),
    // FOXSDR_FILE_CLIPBOARD=<path> the file Ctrl+V finds on the clipboard (set and empty = none). A native dialog cannot be pressed from a test, and the desk's clipboard is
    // never the test's. Read only when the run is bounded, so a release can never be steered by them; call once, after construction and before wire().
    void setBounded(bool bounded);

    // THE FIRST-RUN RADIO CHECK, AUTOMATIC (mustfix-b item 6 finding): the USB probe starts once, on its own worker, at the first tick of a real window - not only when the Radio
    // setup page is opened - so the setup.* count and the radio_found events come from every install, as in the Legacy window. It never raises the page. A bounded run does it only
    // with FOXSDR_SETUP_AUTO=1 (the drives; with FOXSDR_FAKE_RADIO_SETUP the bus is not read). autoSetupStarted() is what the drive state "setup.autoChecked" reads.
    // RADIO SETUP BY ITSELF (setup_auto.hpp): the start-up check found no usable radio, and nothing has turned up since (the device search landed, nothing listed, nothing open)
    bool setupFoundNoRadio();
    bool setupNoRadioOnUsb() const { return autoNoRadioOnUsb_; }   // ...and that check found not one radio on the USB ports
    unsigned long long programLaunches();          // the engine's own count of starts ("fact.diag.launches"); 0 when it keeps none
    bool setupDontShow() const;                    // the page's "Don't show this again"
    void setSetupDontShow(bool on);
    bool autoSetupStarted() const;

    // THE FIRST-LAUNCH TOUR's RADIO CHECK reads these, and only reads (tour_logic.hpp RadioInputs): the start-up scan op has gone out, a scan or open is still in progress, the radio-setup probe
    // holds an answer, how many device rows there are beyond the fixed ones (signal generator, I/Q file, sound card), and whether the probe saw an RTL-SDR bound to the wrong driver.
    struct TourFacts { bool scanSent = false; bool busy = false; bool setupDone = false; int deviceRows = 0; bool rtlWrongDriver = false; };
    TourFacts tourFacts();

    // A bounded run's self-capture (FOXSDR_SLINT_SETUP=1, FOXSDR_SLINT_IMPORT=1): raises the Radio-setup page / the import dialog. Never set in a release.
    void raiseSetupForCapture();
    void raiseImportForCapture();
    // The import dialog opened for an Airband preset (docs 6.61), and what a path typed in it does: the host hands it to the TOOLS bank's preset import.
    void openImportForPreset(const std::string& preset);
    void setPresetImport(std::function<void(const std::string& path, const std::string& preset)> fn) { presetImport_ = std::move(fn); }
    // A FILE DROPPED ON THE WINDOW (slint-gaps.md item 8; the classic's submitPendingDrop): a recording is opened as the I/Q file (the Source row moves to the I/Q file, the file is opened as Open would
    // open it); a frequency list goes to the import, as the Import key's box would send it. The caller has already told which it is (gaps_logic classifyDrop).
    void openDroppedRecording(const std::string& path);
    void importDroppedList(const std::string& path);
    // RESTART SDRPLAY SERVICE (slint-gaps.md item 9; the classic's app_window_sdrplay.cpp). The key asks Windows for elevation (a UAC prompt) and restarts the service on a worker; a TEST replaces
    // the elevated launcher with a stand-in so nothing is ever asked of Windows (the real call is only reached by pressing the key on a machine that shows it).
    void setSdrPlayLauncherForTest(std::function<void()> standIn);
    // The last restart's phase word for the drive scripts ("idle", "running", "done", "failed", "cancelled", "timedout", "notstarted") and how many times the key reached the launcher.
    std::string sdrPlayRestartState() const;
    int sdrPlayRestartCalls() const;
    // TESTS ONLY: makes the key appear as if the driver had trouble reaching the service (the machine here has no SDRplay service to show it for).
    void forceSdrPlayKeyForTest(const std::string& serviceName);

private:
    // A list model kept between publishes and updated row by row.
    template <class T>
    struct Synced {
        std::shared_ptr<slint::VectorModel<T>> model = std::make_shared<slint::VectorModel<T>>();
        std::shared_ptr<slint::Model<T>> set(const std::vector<T>& rows);
    };

    // ---- commands ----
    void send(const Command& c);
    void sendAll(const std::vector<Command>& cs);
    std::string fact(const std::string& key);

    // ---- the page and dialog logic ----
    void startProbe();
    void pollSetup();
    void startInstall(const std::string& target);
    void openLink(const std::string& url);
    void pollImport();
    std::function<void(const std::string&, const std::string&)> presetImport_;
    void importPath(const std::string& typed);
    void importBrowse();
    // The I/Q file row (docs 6.63): Open (the box cleaned; an empty box is the dialog), Browse (the dialog; a choice is opened) and Ctrl+V with a copied file.
    void iqOpen();
    void iqBrowse();
    bool iqPaste();
    void updateClocks();
    double nowS() const;
    void pollSdrPlay();
    void sdrPlayRestartPressed();
    // CF3, the slow-radio banner: its rows from the engine's facts, every tick; the user's answer to one.
    void publishSlowRadios();
    void slowRadioChosen(int radio, int choice, int serial);
    // (lane TB1) "This computer is short of processor time.": the offer's strip, from fact.pluginPressure every tick; its three answers. The ticks are the user's, by plugin id,
    // and start again from the engine's pre-ticks only for a new offer (a new serial). Nothing here closes a plugin: "Close these" sends the ticked ids to the engine.
    void publishPressure();
    void pressureTick(const std::string& id);
    void pressureClose();
    void pressureKeep();
    cascade::core::WireOffer pressureOffer_;
    std::map<std::string, bool> pressureTicks_;
    std::uint64_t pressureTickSerial_ = 0;
    std::string pressureSig_;
    int slowSeam_ = 0;   // a bounded run's made-up slow rows (FOXSDR_SLINT_TEST_SLOW, setBounded); 0 = the engine's facts
    std::vector<foxsdr::slintslow::Row> slowRows_;
    std::vector<bool> slowRestarting_;
    foxsdr::slintslow::RestartFollowUp slowRestart_;
    struct SdrState;
    std::unique_ptr<SdrState> sdr_;

    // ---- the models ----
    ::SourceModel mapSource(const SourceModel& m);
    ::RadioExtrasModel mapRadio(const RadioExtrasModel& m);
    ::AudioFiltersModel mapFilters(const AudioFiltersModel& m);
    ::SinksModel mapSinks(const SinksModel& m);
    ::TransmitModel mapTransmit(const TransmitModel& m);
    ::RecorderModel mapRecorder(const RecorderModel& m);
    ::RadioSetupModel mapSetup(const RadioSetupModel& m);
    ::ImportDialogModel mapImport(const ImportDialogModel& m);

    MainWindow& ui_;
    foxsdr::slintkit::PluginKit& kit_;
    const FoxEngineApi* api_;
    FoxSession* session_;
    foxsdr::slintkit::LiveTable table_;
    foxsdr::slinthost::Signatures sigs_;
    std::function<std::string()> advisoryFoldGet_;
    std::function<void(const std::string&)> advisoryFoldSet_;

    ReadOptions opts_;
    SignalModels last_;
    bool haveModels_ = false;
    FoxReceiverState state_{};
    std::size_t sent_ = 0;
    std::function<void(std::uint64_t, const std::string&)> choiceNoted_;
    std::function<bool(const std::string&)> networkSetup_;   // lane F2
    std::string clickedRowLabel_;          // the label of the Source row being sent (set around that one send)
    std::int64_t lastReadMs_ = 0;
    bool forceRead_ = true;
    bool txPageOpen_ = false;
    bool bounded_ = false;
    bool setupAnswered_ = false;           // the tour: the radio-setup probe has been assessed once
    bool setupRtlWrongDriver_ = false;     // the tour: that assessment holds a wrong-driver finding for an RTL-SDR
    bool scanAsked_ = false;               // the window's one search for radios after start (scanOnStartDue)
    bool autoNoRadio_ = false;             // the start-up radio check found no radio the program can use (setup_auto.hpp)
    bool autoNoRadioOnUsb_ = false;
    std::int64_t firstPublishMs_ = -1;
    std::optional<std::string> filePickSeam_, fileClipboardSeam_;   // the bounded run's seams (setBounded)
    bool plutoDraftSet_ = false, rtltcpDraftSet_ = false;
    std::string plutoDraft_, rtltcpDraft_;

    // the clocks of the disk-wait lines (seconds on nowS(), < 0 none out)
    double iqOpenSince_ = -1.0, iqStartSince_ = -1.0, audioStartSince_ = -1.0, importSince_ = -1.0;

    // the Radio-setup page
    struct SetupState;
    std::unique_ptr<SetupState> setup_;
    // the import dialog
    struct ImportState;
    std::unique_ptr<ImportState> import_;

    // persistent list models, one per list (the generated structs hold them by pointer)
    struct Models;
    std::unique_ptr<Models> lists_;
};

}  // namespace foxsdr::slintsignal
