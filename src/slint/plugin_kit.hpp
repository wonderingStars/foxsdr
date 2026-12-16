// plugin_kit.hpp - THE PLUGIN KIT'S HOST SIDE (docs/engine-stage4.md 6.37): the Slint window's half of the plugin UI plane. It owns the
// PluginUiPort the engine hands out through get_local_extension(FOXAPI_EXT_PLUGIN_UI), the GL-free basemap client and the track-info
// cache the directive's `after` step attaches, the pictures the engine accumulates, the plugin lists and the decoder-output tail read
// from the table, the map pages' book-keeping and the operator's choices (which windows are shown, which target is followed), and it
// performs the front end's obligations once a tick, in the ImGui frame's order (app_window.cpp drawUi 3173-3619): applyNewestDirective,
// poll, pollImages, the lists when listSeq moved, setFrontEnd (the counter's face, the basemap's figures, the track feed), serveTiles
// for the browser's map, the track-info plugin's status lines as FOXAPP_OP_TRACK_INFO_LINE, the plugin-use table as FOXAPP_OP_PLUGIN_USE
// when it changed, the two events the window subscribes to, and the answers to its tickets. Every command goes through the one table
// (submit / submit_text); nothing of a plugin is called except the basemap and track-info tables the port lent, through their guards.
//
// WHAT IS NOT HERE: Slint. The page models are built from this object's state by kit_publish.cpp; the pure rules are kit_logic.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "foxsdr_api.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/app_commands.hpp"
#include "core/plugin_fault.hpp"
#include "core/plugin_ui_port.hpp"
#include "gui/track_info_cache.hpp"
#include "photo_store.hpp"
#include "gui/track_metrics.hpp"
#include "kit_logic.hpp"

namespace foxsdr::slintkit {

// The basemap plugin's table as the Slint window holds it: BasemapCache (gui/basemap_cache.cpp) without the GL textures - the plugin is
// asked for packed RGB rows through its guard, and the compositor keeps its own CPU cache. Attached from the directive's `after` step,
// detached from a release, on the attaching thread.
class BasemapClient {
public:
    BasemapClient() = default;
    ~BasemapClient();
    BasemapClient(const BasemapClient&) = delete;
    BasemapClient& operator=(const BasemapClient&) = delete;
    void attach(const CascadeBasemapApi* api, const std::string& pluginKey);
    void detach();
    bool active() const { return api_ != nullptr && handle_ != nullptr; }
    const std::string& attribution() const { return attribution_; }
    std::uint32_t minZoom() const { return minZoom_; }
    std::uint32_t maxZoom() const { return maxZoom_; }
    std::uint32_t tileSize() const { return tileSize_; }
    // CASCADE_TILE_READY with `rgb` filled (tileSize * tileSize * 3), PENDING (asking started the fetch), MISSING.
    std::int32_t rawTile(std::uint32_t z, std::uint32_t x, std::uint32_t y, std::vector<std::uint8_t>& rgb);
    std::vector<std::string> drainText();
    // USER BUG B: the category of the last failed fetch the plugin reported (kind None before any, and again once a tile has arrived); never the address.
    const BasemapFailure& lastFailure() const { return lastFailure_; }
    // One text line of the plugin, seen at `nowMs` (a monotonic clock): a failure line is kept as the last failure and written to the diagnostics log (the category only) at most once a minute.
    void noteLine(const std::string& line, std::int64_t nowMs);

private:
    BasemapFailure lastFailure_;
    LogGate failureLog_{60000};
    const CascadeBasemapApi* api_ = nullptr;
    void* handle_ = nullptr;
    cascade::core::fault::Slot* slot_ = nullptr;
    std::string attribution_;
    std::uint32_t minZoom_ = 0, maxZoom_ = 19, tileSize_ = 256;
    std::vector<char> pollBuf_;
    std::string partial_;
};

// The table, live: the C API through the window's session.
class LiveTable : public TableReader {
public:
    LiveTable(const FoxEngineApi* api, FoxSession* session) : api_(api), session_(session) {}
    std::int32_t readList(std::uint32_t list, std::uint32_t index, FoxListItem* out) override;
    bool fact(const std::string& key, std::string& out) override;
    // The radio whose gains, antennas, sample rates and decoders EVERY live table reads (host_logic readListFor); 0 = the session's focus. One window per process, one selected radio: the host
    // sets it from the selection before the tick's readers run, so the SIGNAL bank, the DECODE bank and the rest show the selected radio's lists whatever the session's focus does.
    static void setListRadio(std::uint32_t radio);
    static std::uint32_t listRadio();

private:
    const FoxEngineApi* api_;
    FoxSession* session_;
};

// A plugin's preset was applied (the engine's event): which windows to open is decided by the publisher, which knows the pages.
struct KitEvents {
    std::vector<std::string> presetApplied;    // module files, in order
    std::map<std::string, std::uint32_t> presetFlags;   // the CASCADE_PRESET_* flags of each (the event's value[0]); one of them, SHOW_TEXT_OUTPUT, asks for the Decoder output page too (lane E35)
    bool muteTuneAway = false;                 // the "Sound is muted" question is to be asked
    std::vector<std::string> notices;          // the basemap's and the track-info plugin's status lines, for the log
};

class PluginKit {
public:
    struct Env {
        const FoxEngineApi* api = nullptr;
        FoxEngine* engine = nullptr;
        FoxSession* session = nullptr;
        std::string configPath;                // where the saved pictures go (beside the settings file)
    };
    explicit PluginKit(const Env& env);
    ~PluginKit();
    PluginKit(const PluginKit&) = delete;
    PluginKit& operator=(const PluginKit&) = delete;

    // get_local_extension on the attaching thread, after restore() and before start(). False: no plugin UI (a null port stands in).
    bool attach();
    bool attached() const { return attached_; }
    // The tick's duties, in the frame's order. `tunerFace` is the counter's face word for the web page ("plain", "neon", "nixie").
    void tick(const FoxReceiverState& state, bool listSeqMoved, const std::string& tunerFace);
    // The interface's own release of everything borrowed from the modules, before the service stops.
    void release();

    // ---- what the publisher reads ----
    const KitLists& lists() const { return lists_; }
    const std::vector<cascade::core::HostTrack>& tracks() const { return port_->tracks(); }
    const std::vector<cascade::core::HostTrack>& unplacedTracks() const { return port_->unplacedTracks(); }
    const std::vector<cascade::core::HostPath>& paths() const { return port_->paths(); }
    const std::vector<cascade::core::HostPanel>& panels() const { return port_->panels(); }
    const std::vector<cascade::core::HostInstrument>& instruments() const { return port_->instruments(); }
    const std::vector<std::string>& trackPluginNames() const { return port_->trackPluginNames(); }
    bool altitudeNear(const std::string& plugin, const std::string& id, double latDeg, double lonDeg, double& outAltM) { return port_->altitudeNear(plugin, id, latDeg, lonDeg, outAltM); }
    const std::vector<cascade::core::HostImage>& images() const { return images_; }
    const cascade::core::HostImage* imageOf(const std::string& plugin) const;
    const cascade::core::HostPanel* panelOf(const std::string& plugin, const std::string& title) const;
    const cascade::core::HostInstrument* instrumentOf(const std::string& plugin, const std::string& title) const;
    const std::deque<DecoderLine>& decoderLines() const { return lines_; }
    // lane E34: how many lines a plugin has decoded since this window started reading them (by its display name): what a map page with no marker says
    std::size_t decoderLineCount(const std::string& plugin) const { const auto it = linesBy_.find(plugin); return it == linesBy_.end() ? 0u : it->second; }
    std::uint64_t decoderLinesRead() const { return linesSeenTotal_; }
    void clearDecoderLines() { lines_.clear(); }
    std::vector<MapPage>& mapPages() { return pages_; }
    BasemapClient& basemap() { return basemap_; }
    cascade::gui::TrackInfoCache& trackInfo() { return trackInfo_; }
    // The target photos' pixels, MEMORY ONLY: the photo cache's "texture" here is an id into this store (its upload / release hooks, set in the constructor), so a photo is
    // held exactly while the cache holds it (while a surface asks for it every tick), and nothing is written to disk. An id the cache released is gone from here.
    using PhotoPixels = PhotoStore::Pixels;
    const PhotoPixels* photoPixels(unsigned int id) const { return photoStore_.find(id); }
    std::size_t photosHeld() const { return photoStore_.size(); }
    cascade::gui::CoverageMap& coverage() { return coverage_; }
    OpenWindows& open() { return open_; }
    SettingsEdits& edits() { return edits_; }
    KitEvents takeEvents();                           // drained once a tick by the publisher
    // The answers the kit's own poll took that are not its settings edits' (a graph commit's, the radio scan's): main.cpp polls first each tick, but an answer that lands between
    // that poll and the kit's is taken here, and the patch publisher's draft machine waits for exactly such an answer, so they are kept (the newest 64) and handed on.
    std::vector<FoxCommandResult> takeUnclaimedResults();
    const FoxReceiverState& state() const { return state_; }
    std::uint64_t instrumentSeen(const std::string& key) const;
    void markInstrumentSeen(const std::string& key, std::uint32_t seq);

    // ---- commands, each one submit through the table (the ticket, 0 when the session refused it) ----
    // LANE E35 (a bounded run's read-back, `state kit.tuneops`): how many of the kit's own ops START, STOP or RETUNE something (a start or stop of a plugin or the receiver, a preset, a
    // frequency): showing or fronting a page must never add one.
    std::size_t tuneOps() const { return tuneOps_; }
    std::uint64_t submit(const cascade::core::cmd::QueuedCommand& q);
    std::uint64_t submit(const FoxCommand& c) { return submit(cascade::core::cmd::QueuedCommand{c, std::string()}); }
    void startStop(const std::string& file, bool stop);
    void setPluginRadio(const std::string& file, int radio, bool start);   // FOXAPI_OP_PLUGIN_RADIO: put a decoder on a radio (start: also start it / clear its stop)
    void stopList(const std::vector<std::string>& files, bool endMute);
    // Tells the engine which plugins the window shows now (sent on change; each tick does it too). A switch in the Simple view calls it between closing a page and handing the plugin back.
    void reportPluginUse();
    void applyPreset(const std::string& file, const Preset& p);        // FOXAPI_OP_PLUGIN_PRESET or FOXAPP_OP_USER_PRESET_APPLY
    void forgetPreset(const std::string& file, const Preset& p);       // FOXAPP_OP_USER_PRESET_FORGET_AT
    void savePreset(const std::string& file);                          // FOXAPI_OP_USER_PRESET_SAVE
    void setMute(const std::string& file, bool mutes);
    void setGrant(const std::string& file, int kind, bool on);         // 1 tune, 2 settings (FOXAPI_OP_PLUGIN_GRANT), 3 transmit (FOXAPP_OP_PLUGIN_TX_GRANT)
    void pressCommand(const std::string& file, std::uint32_t id);      // FOXAPI_OP_PLUGIN_COMMAND
    void setRunMode(const std::string& file, int mode);                // FOXAPP_OP_PLUGIN_RUN_MODE 0 auto 1 always 2 stopped
    void reenable(const std::string& file);
    void rescan();
    void removeBlocked(const std::string& file);
    void updateBlocked(const std::string& catalogueId, bool listInHand = false);   // listInHand: num[0] 1, the person chose to go on with a list that could not be read again
    // PLUGINS' NOTICES (0.99.118): the port's feed (good until the next call) and the user's own answer passed to the module (true: it recorded it).
    const cascade::core::PluginNoticeFeed& noticeFeed() { return port_->noticeFeed(); }
    bool answerNotice(const std::string& file, const std::string& id, bool accept) { return port_->answerNotice(file, id, accept); }
    void imagePress(const std::string& plugin, int x, int y);
    void keepMuteRunning();                                            // the question's "Keep it running"
    void setCatalogueUrl(const std::string& url);
    // The settings form: the edit sent with its ticket; the answer lands in edits() by that ticket.
    void editSetting(const std::string& file, const SettingSpec& f, const std::string& typed);
    // Saves the plugin's newest picture as a BMP beside the settings file; the sentence for the save note.
    std::string savePicture(const std::string& plugin);
    // THE SAME SAVE ON A WORKER (slint-gaps.md item 4; the classic's AppWindow::saveImageBmp): everything on the window's thread is a copy of the picture and the two paths; the returned job does the
    // disk work (the folder, a name that is taken atomically, the BMP) and answers the sentence the note shows. An empty job: `refusal` says why (nothing to save yet).
    std::function<std::string()> prepareSavePicture(const std::string& plugin, std::string& refusal);

private:
    void directiveBefore(const cascade::core::PluginDirectiveFacts& d);
    void directiveAfter(const cascade::core::PluginDirectiveFacts& d);
    void handFrontEnd(const std::string& tunerFace);
    void serveWebTiles();
    void sendTrackInfoLines();
    void pollEvents();
    void pollResults();
    bool fillTrackFeed(cascade::core::TrackFeed& out);

    Env env_;
    LiveTable table_;
    std::unique_ptr<cascade::core::PluginUiPort> port_;
    bool attached_ = false;
    BasemapClient basemap_;
    PhotoStore photoStore_;   // BEFORE trackInfo_: the cache's release hooks run in its destructor
    cascade::gui::TrackInfoCache trackInfo_;
    cascade::gui::CoverageMap coverage_;
    std::vector<cascade::core::HostImage> images_;
    KitLists lists_;
    std::deque<DecoderLine> lines_;
    std::map<std::string, std::size_t> linesBy_;   // decoderLineCount
    std::size_t tuneOps_ = 0;     // lane E35: see tuneOps()
    std::uint64_t linesLastId_ = 0, linesSeenTotal_ = 0;
    bool rereadLists_ = false;   // a settings edit was answered (tick re-reads the lists once)
    std::vector<MapPage> pages_;
    OpenWindows open_;
    SettingsEdits edits_;
    KitEvents events_;
    std::vector<FoxCommandResult> unclaimed_;
    FoxReceiverState state_{};
    cascade::core::PluginUiFrontEnd frontEnd_;
    std::string useSent_;
    bool webTilesActive_ = false;
    std::string webTileAttribution_;
    std::deque<std::string> trackInfoLines_;
    std::size_t trackInfoLinesLost_ = 0;
    std::map<std::string, std::uint32_t> instrumentSeen_;
    int busyDrops_ = 0;
};

}  // namespace foxsdr::slintkit
