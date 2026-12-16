// kit_publish.hpp - THE PLUGIN KIT'S PUBLISHER (docs/engine-stage4.md 6.37): the pages and the DECODE bank as Slint models, built from
// the kit's state (plugin_kit.hpp) once a tick and set only when they changed (signatures.hpp), and every callback of ui/pages.slint
// turned into one command on the kit. The map pages' pictures are composed here (map_compositor.hpp) into persistent pixel buffers.
//
// WHAT A PAGE IS. The window shows plugin windows as docked tabs after RECEIVER / PATCH / SCOPE (view-index 3 + i), and a torn-off page as
// an in-window TornWindow over the centre (an OS-level window is a later step). Nothing opens by itself (0.79.1): a page opens from its
// DECODE row, a preset (the engine's PRESET_APPLIED event) or a Fitted modules row, and closes from its tab's key or the window's chrome.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstdint>
#include <future>
#include <optional>
#include <set>
#include <map>
#include <memory>
#include <functional>
#include <string>
#include <vector>

#include <slint.h>

#include "main.h"
#include "core/track_list_columns.hpp"
#include "globe_publish.hpp"
#include "look_logic.hpp"
#include "map_compositor.hpp"
#include "mapj_state.hpp"
#include "notices_publish.hpp"
#include "object_faces_logic.hpp"
#include "plugin_kit.hpp"
#include "plugin_menus_logic.hpp"
#include "land_logic.hpp"
#include "signatures.hpp"
#include "strip_logic.hpp"

namespace foxsdr::slintkit {

class KitPublisher {
public:
    KitPublisher(MainWindow& ui, PluginKit& kit);
    ~KitPublisher();
    KitPublisher(const KitPublisher&) = delete;
    KitPublisher& operator=(const KitPublisher&) = delete;

    // Wires every page and DECODE bank callback of the window to the kit (once, after the window is created).
    void wire();
    // THE PLUGIN MENUS' TWO MODES (core/plugin_menus.hpp; kit_publish_menus.cpp). setMenus: the mode the window opens in (no tab is moved); the sink is told when the person
    // changes it with the switch, so the host can save it. switchMenus: what the switch does - the open tabs become the other mode's; nothing is started, stopped or tuned.
    void setMenus(bool simple);
    void setMenusSink(std::function<void(bool)> f) { menusSink_ = std::move(f); }
    void switchMenus(bool simple);
    bool simpleMenus() const { return simpleMenus_; }
    std::string menusListLine() const;   // "Land Text=Stopped/Start; ..." ("" in Expert), for the bounded run's `state kit.list`
    // Builds and publishes the models from the kit's state (after kit.tick()).
    void publish(const FoxReceiverState& state);
    // THE DISPLAY SETTINGS THE MAPS APPLY (SYSTEM > Display: Aircraft icons, Trail width, the trail style), already bounded (slintmap::mapLookOf) from the interface
    // half's aircraftIconPx, mapTrailWidthPx and mapTrailStyle: handed in every tick, applied to every map page's compositor and targets at the next publish.
    void setMapLook(const slintmap::MapLook& look) { look_ = look; }
    // The radios that are open (bit n-1 = radio n), handed in every tick: the DECODE bank's entries offer the Runs-on picker when more than one is (screen stage S6, design 3.7).
    void setRadios(std::uint32_t openMask) { radioMask_ = openMask; }
    // slint-gaps.md item 5: the map pages' Line / Ribbon keys ask the host to save mapTrailStyle (0 | 1) in the interface half; the look follows from the next setMapLook
    void setTrailStyleSink(std::function<void(int)> f) { trailStyleSink_ = std::move(f); }
    // THE MAP LIST'S COLUMNS (0.99.118): the interface half's mapListColumns, handed in every tick (read again only when the text changed); the
    // list's Columns menu changes the layout here and asks the host to save the new text through the sink (core/track_list_columns.hpp).
    void setListColumns(const std::string& text) {
        if (text == listLayoutText_) { return; }
        listLayoutText_ = text;
        listLayout_ = cascade::core::tracklist::parseLayout(text);
    }
    void setListColumnsSink(std::function<void(const std::string&)> f) { listColumnsSink_ = std::move(f); }
    const cascade::core::tracklist::Layout& listColumns() const { return listLayout_; }
    // slint-gaps.md item 7: a bounded run's answer for the BROWSE FILES key (FOXSDR_FILE_PICK): no dialog, the answer is this path (empty = a cancel)
    void setFilePickSeam(const std::string& path) { filePickSeam_ = path; }
    // A bounded (scripted) run counts the map's tile folders on the spot: its scripts expect the line at once.
    void setInlineFolderReads(bool on) { inlineFolderReads_ = on; }
    // the plugin setup walkthrough (docs/setup-walkthrough.md): with a sink set, a module that has a guide gets "Set up what it needs" above its panel and among its page's keys
    void setSetupSink(std::function<void(const std::string&)> f) { setupSink_ = std::move(f); }
    // PLUGINS' NOTICES (0.99.118; notices_publish.hpp): the "Notices" heading of a module's page, and the notices sheet before a retired module's UPDATE.
    void setNotices(foxsdr::slintnotices::NoticesPublisher* notices) { notices_ = notices; }
    // Opens and shows the page of the module `file` (the search box's notice rows). False: no such module is fitted.
    bool openModulePage(const std::string& file);
    bool offersSetup(const PluginRow* r) const;
    void runSetup(const std::string& file) { if (setupSink_) { setupSink_(file); } }   // the same "Set up what it needs" (the Simple view's LCD radio)
    // slint-gaps.md item 4, a bounded run only (FOXSDR_SLINT_SAVE_DELAY_MS): the picture save's worker waits this long, so the Saving... state can be seen; and the note of the page that saved last
    void setSaveDelayForTest(int ms) { saveDelayMs_ = ms; }
    // screen lane C, W16c: where the Decoder output page's Copy key sends the text (the host's clipboard, or its stand-in in a bounded run), and what the key last did (the drive scripts read them)
    // WINDOW GAPS LANE 1: the "Sound is muted" question for a bounded run (FOXSDR_SLINT_MUTE_QUESTION=<name>;<key>): the question is asked of that plugin though none really mutes, and stays up
    // until answered; the answer is read back with muteState (`state mute.<open|text|stop|action>`). Never called in a real session.
    void forceMuteQuestion(const std::string& name, const std::string& key);
    std::string muteState(const std::string& what, std::string& out) const;
    void setClipboardSink(std::function<void(const std::string&)> sink) { clipboardSink_ = std::move(sink); }
    // The photo card's link opener (default: the system's browser); a test replaces it. It is handed the plugin's link UNCHANGED, only after photoLinkIsSafe.
    void setLinkOpener(std::function<void(const std::string&)> f) { linkOpener_ = std::move(f); }
    void photoClickedForTest() { openPhoto(); }
    std::size_t photoHeldForTest() const { return kit_.photosHeld(); }
    int copyCount() const { return copies_; }
    const std::string& lastCopy() const { return lastCopy_; }
    std::string lastSaveNote() const;
    // A bounded run's self-capture (FOXSDR_SLINT_DECODE_DRAWER=1): the DECODE bank's "Turn on and off plugins" drawer open, whatever language the row's label is in.
    void openPluginDrawerForCapture() { decodeOpen_["plugins"] = true; }
    const slintmap::MapLook& mapLook() const { return look_; }
    // THE 3D VIEWS (globe_publish.hpp, docs 6.65): the state the drive scripts read ("globe.<propagation|ft8|goes|solar|satellites>", "globe.status").
    std::string globeState(const std::string& what) const;
    // The two ends of the framework's view3d setting, for what the globe views remember (main.cpp gives them the interface half).
    void setViewPrefsHooks(std::function<std::string()> load, std::function<void(const std::string&)> save);
    // The count of open pages (for the bounded run's evidence).
    std::size_t pageCount() const { return pages_.size(); }
    std::size_t openMapPages() const;
    std::string pagesLine() const;   // "pages: output, APT image(torn)" for the bounded run
    // The search box's PLUGIN row (lane E29): shows that module - what its SHOW key does, or its module page when it has no page of its own. Never retunes.
    void pickModule(const std::string& name);
    // The search box's DECODE rows in Expert (find_table's row numbers): shows what a click on the panel's row would show. It never closes anything and never retunes.
    void openDecodeRow(int row);
    // THE STATUS STRIPS (lane E36), for the bounded run's `state kit.strip`: "strips: <page title>=<reason name>[ key <label>]; ..." over the pages that carry one
    std::string stripsLine() const;
    std::string stripTextsLine() const;   // the same pages' sentences (and each plugin's own latest line), for `state kit.stripText`
    std::string tilesNoteLine() const;   // user bug B: the note a map page shows while its tiles are missing ("" none), for the bounded run's `state kit.tilesNote`
    // A bounded run's self-capture (FOXSDR_SLINT_OPEN="output,fitted,panel:<name>,instrument:<name>|<title>,image:<name>,map:<name>,module:<file>"):
    // the pages named are opened on the first publish that knows the plugins, the last one named is shown. Never set in a release.
    void openFromEnv(const std::string& spec);
    // LANE E35 - the bounded run's read-only states: what is in front ("receiver", "patch", or the page's title), the lines the front page shows of its own plugin (joined by " | "),
    // the plugin the Decoder output is filtered to ("" = every plugin), and the DECODE bank's sentence about why it has no map ("" = it has one).
    std::string frontLine() const;
    std::string stripLine() const;
    std::string outputFilterLine() const;
    std::string mapNoteLine() const { return mapNote_; }

    // SCREEN LANE J (docs/multi-radio-records/screen-j.md): the Sky page (kind 12, id "sky") and the Antenna page (kind 13, id "antenna"), and the seams a wiring lane fills.
    void openSkyPage();
    void openAntennaPage();
    // SESSIONS (0.99.121, RB1): the engine's session facts are read through `fact` (a name such as "session.play" -> its text, "" when there is none) and the player's operations leave
    // through `play` (the JSON text of FOXAPP_OP_SESSION_PLAY). Without them the map pages have no session bar content. While a session is open the pages' targets are its recorded objects.
    void setSessionHooks(std::function<std::string(const std::string&)> fact, std::function<void(const std::string&)> play) { sessionFact_ = std::move(fact); sessionPlay_ = std::move(play); }
    foxsdr::slintmapj::MapJShared& mapJ() { return mj_; }
    const foxsdr::slintmapj::MapJShared& mapJ() const { return mj_; }
    // the state the drive scripts read ("mapj.layers", "mapj.replay", "mapj.filter", "mapj.units", "mapj.cells", "mapj.grid", "mapj.antenna", "mapj.sky"): "" for what is not known
    std::string mapJState(const std::string& what) const;

    // THE ONE "OPEN" (lane E34, kit_logic.hpp openTargetOf): brings a fitted plugin's own page to the front, from wherever the plugin is shown; it retunes nothing, starts nothing and accepts
    // nothing. `overPatch`: the press came from the Patch page, which the engine runs only while it shows - so the plugin's page opens as a window over it (torn off), never as a tab that
    // would take the view and stop the patch. `notTheMap`: the press came from a map that is empty, so the plugin's map is not the page wanted.
    void openPlugin(const std::string& file, bool overPatch, bool notTheMap = false);
    // THE SIMPLE VIEW (0.99.121, simple_view_kit.cpp): the page that holds `s` of the plugin, built every tick although it is not the page in front, and the Standard view's own front page never
    // changed. faceIndex: its index in the pages model, -1 when it is not open; faceOpen: opens it (nearestFirst: the map list sorted by distance until faceRelease) and returns the index, -1 when the
    // plugin has no such page; faceRelease: puts back the sort and the section it moved, and with `leaving` closes the pages it opened. faceSelectedId: the target the map page has chosen ("" none).
    int faceIndex(const std::string& file, foxsdr::slintkit::Section s);
    int faceOpen(const std::string& file, foxsdr::slintkit::Section s, bool nearestFirst);
    void faceRelease(bool leaving);
    // How the Aircraft face's map opens (lane SV2, 0.99.122): with a saved position around it, without one around what has been heard, never closer than a few degrees; once per opening
    // (faceRelease forgets). The owner's 0.99.121 screen opened on the whole world.
    void faceFrameMap(const std::string& file, bool haveHome, double latDeg, double lonDeg);
    std::string faceSelectedId(const std::string& file);
    cascade::core::access::UnitSystem faceUnits(const std::string& file);   // the units the plugin's map page is set to (Automatic when it has none yet)
    // One key of a fitted plugin's plate (the keys its own page draws, a row-only command left out), pressed from anywhere: what pressing it on the plugin's page does.
    void pressPlateKey(const std::string& file, int index);
    // The plate's key labels for a loaded, started plugin (what pressPlateKey's index counts), empty otherwise.
    std::vector<std::string> plateKeysOf(const std::string& file) const;

    // THE PLUGIN STORE PAGE (kind 9, id "store"; docs 6.42). The KIT OWNS THE PAGE - its PageTab, its place in the tab row, its tear-off, the DECODE bank's row that opens
    // it - and the EXTEND publisher (extend_publish.*) owns what the page SHOWS: it computes the whole ::StoreModel from extend_logic's read and hands it over here
    // (setStoreModel), reads whether the page is up (storeView) so it reads the store's lists only while someone can see them, and hands over the DECODE row's chip
    // (setStoreRail: BUSY / IDLE / "N UPD" / OK, extend_logic.hpp readStoreChip). The kit never reads the store's facts and the EXTEND publisher never touches a Page.
    enum class StoreView { Closed, Docked, Shown };   // not open; open as a tab that is not the one showing; showing (the current tab or torn off)
    StoreView storeView() const;
    void setStoreModel(const ::StoreModel& model);
    void setStoreRail(const std::string& word, ::ChipTone tone, bool lit);
    const std::string& storeChipWord() const { return storeChip_; }   // what the DECODE row says (a drive script reads it back)
    bool storeChipLit() const { return storeLit_; }
    // Opens the store page and shows it (the DECODE row's key, a bounded run's FOXSDR_SLINT_OPEN=store).
    void openStorePage();

    // THE CATALOGUE BODY OF A FITTED MODULE'S PAGE (window gaps 3): the EXTEND publisher builds it from the catalogue (the store's page and a module's page are one renderer in
    // the old window) and hands it over by catalogue key; the kit says which keys its shown module pages need, and shows the CLEAN UP OLD VERSIONS foot the store's facts give.
    std::vector<std::string> moduleCatalogueKeys() const;                                  // the keys of the module pages that are showing (the current tab, or torn off)
    void setModuleBodies(const std::map<std::string, ::PluginBodyModel>& bodies, const std::string& sig);
    struct CleanupFoot {
        std::string label, note, report, yes;
        std::vector<std::string> lines;
        bool open = false;
    };
    void setCleanupFoot(const CleanupFoot& foot);

    // THE PATCH PRESETS PAGE (kind 10, id "patch-presets"; docs 6.44), the same seam as the store's. The KIT owns the page - its PageTab, its tab, its tear-off; the PATCH publisher
    // (patch_publish.*) computes the whole ::PatchPresetsModel and hands it over (setPatchPresetsModel), reads whether the page is up (patchPresetsView) and opens and closes it
    // from the band's PRESETS key. The ImGui window keeps this page a floating window (440 x 460, app_window_patch_presets.cpp), so it OPENS TORN OFF: the patch view stays the one
    // showing (a docked page would take the centre, and the engine stops a running patch the moment the patch view is not showing). Dock it from its chrome to make it a tab.
    enum class PatchPresetsView { Closed, Docked, Shown };
    PatchPresetsView patchPresetsView() const;
    void setPatchPresetsModel(const ::PatchPresetsModel& model);
    void openPatchPresetsPage();
    void closePatchPresetsPage();

    // THE TRANSMIT PAGE (kind 11, id "transmit"; docs 6.58), the same seam. The KIT owns the page - its PageTab, its tab, its tear-off; the TRANSMIT publisher (transmit_publish.*)
    // computes the whole ::TransmitPageModel and hands it over (setTransmitModel), and reads whether the page is up. THE PAGE IS LIVE (its controls are on screen, so the key may be
    // held) only while it is Shown and not rolled up (transmitLive): a page that is closed, a tab that is not the one showing, or a torn page rolled up holds nothing. The ImGui
    // window keeps this page a floating 560 x 640 window (app_window.cpp drawTransmitPage), so it OPENS TORN OFF at that size and leaves the view showing as it was.
    enum class TransmitView { Closed, Docked, Shown };
    TransmitView transmitView() const;
    bool transmitLive() const;
    void setTransmitModel(const ::TransmitPageModel& model, const std::string& chip, ::ChipTone tone);
    void openTransmitPage();
    void closeTransmitPage();

private:
    struct Page {
        std::string id;            // "output", "image:<name>", "panel:<name>", "instrument:<name>|<title>", "map:<name>", "fitted", "module:<file>", "details"
        int kind = 0;
        std::string plugin;        // the display name (the window rows and the map pages carry it)
        std::string file;          // the module file
        std::string title;
        bool torn = false;
        float tx = 80.f, ty = 60.f, tw = 720.f, th = 520.f;
        bool rolled = false;
        foxsdr::slintlook::EdgeDrag edgeDrag;   // the torn-off window's resize (the main window's rule: size from the press and the pointer)
        float moveBaseX = 0.f, moveBaseY = 0.f;   // where the window was at the press of a move
        bool settingsOpen = false;
        bool follow = true;
        std::string saveNote;
        std::vector<float> widths;
        int obsCourse = 90;
        bool simple = false;                                            // a Simple-mode plugin page ("plugin:<file>"): kind and title are the shown section's
        foxsdr::slintkit::Section section = foxsdr::slintkit::Section::About;
    };
    struct PictureBuffer {
        slint::SharedPixelBuffer<slint::Rgba8Pixel> buffer;
        std::uint64_t revision = ~std::uint64_t{0};
        std::uint32_t w = 0, h = 0;
    };
    struct MapSurface {
        slintmap::TileCompositor comp;
        std::array<slint::SharedPixelBuffer<slint::Rgba8Pixel>, 2> buffers;
        int which = 0;
        int w = 0, h = 0;
        bool coverageOn = false, trailsOn = true, altColours = true, onScreenOnly = false, pickArmed = false;
        int sortKey = 0;
        bool sortAscending = true;
        std::string hoverText;
        std::vector<std::string> targetIds;         // the i-th MapTarget's id
        std::vector<std::string> listIds;           // the i-th list row's id
        bool sourceSet = false;
        std::string sourceAttribution;
        std::string tilesNote;                      // user bug B: what the page last showed over the map while its tiles were missing
        TilesNoteWatch tilesWatch;                  // user bug B: when the note shows (3 s after the last view change or painted tile)
        foxsdr::slintmapj::MapJSurface j;           // screen lane J: the layers, the replay, the filter, the units
        bool colsOpen = false;                      // the list's Columns menu is open on this page
        std::string listShown;                      // the columns the last publish gave the list, by key ("callsign,id,note"): the drive scripts' read-back
        std::string listCells;                      // the cell text of every list row the last publish gave it, "id=cell|cell|cell;" in the shown columns' order (0.99.121: the drive scripts' read-back of the values)
    };

    // pages
    Page* findPage(const std::string& id);
    Page& openPage(const std::string& id, int kind, const std::string& plugin, const std::string& file, const std::string& title);
    void closePage(const std::string& id);
    void closeTornPage(const std::string& id);   // 0.99.120 PW1: the close key of a torn-off window (a plugin's main window stops the plugin)
    void showPage(const std::string& id);
    void openWindowsFor(const PluginRow& r, bool withOutput);
    void showModule(const PluginRow& r);               // the Fitted modules SHOW key
    std::string mapNote_;                              // the DECODE bank's "why there is no map" sentence of the last publish
    // LANE E35: A PRESET OR START THE PERSON PRESSED LEAVES THEM ON THE PLUGIN'S OWN PAGE (land_logic.hpp). Only a press of the person's is entered in the ledger (the preset keys, the START
    // keys); a plugin started by a saved session, a schedule, a patch or another plugin never is, so nothing is brought to the front for it.
    foxsdr::slintkit::LandLedger land_;
    std::uint32_t openFlags_ = 0u;                     // the CASCADE_PRESET_* flags of the preset openWindowsFor is opening the windows of (0 for any other caller)
    std::string outputFilter_;                         // the plugin the Decoder output page shows alone ("" = every plugin)
    void landOn(const PluginRow& r, bool withOutput);  // open the plugin's pages and leave the person on its main one
    void showOutputFor(const std::string& name);       // the Decoder output page, filtered to one plugin, in front
    void frontPageById(const std::string& id);         // an open page to the front (a torn-off one is unrolled, not moved over other windows)
    void processLanding();                             // once a tick: the pressed plugins that now run are landed on
    bool frontIsOwn(const PluginRow& r) const;         // what is in front is already a page of this plugin's own: a press there leaves the person where they are
    std::set<std::string> showPending_;                // SHOW pressed on a stopped module, by file
    void syncOpenSet();
    int currentPage() const;

    // models
    PageTab pageModel(const Page& p, const FoxReceiverState& state, std::string& sig);
    void fillPrelude(const Page& p, PageTab& t, std::string& sig);
    // THE STATUS STRIP (lane E36): the plugin's feed state and why not, from what the program already knows (strip_logic.hpp); the key presses the same answer again, never the stale model
    StripInput stripInputFor(const Page& p) const;
    StripModel stripOf(const Page& p) const;
    bool pluginHasOutput(const PluginRow& r) const;
    void fillStrip(const Page& p, PageTab& t, std::string& sig);
    void pressStripKey(const Page& p);
    void trackFed(const FoxReceiverState& state);
    void fillOutput(PageTab& t, const std::string& filter, bool bars, std::string& sig);
    // Simple mode (kit_publish_menus.cpp)
    std::vector<PluginRow> rowsWithTitles() const;                     // the rows with every instrument's title filled in (the window ids carry it)
    bool hasSettingsFor(const PluginRow& r) const;                     // whether its page has a Settings tab
    void selectSection(Page& p, foxsdr::slintkit::Section s);
    Page* pluginPage(const std::string& file);                         // the plugin's one page, opened if it is not
    void openSimple(const std::string& file, foxsdr::slintkit::Section s);   // ...on this tab, in front
    std::string aim(const std::string& id);                            // today's window id as the plugin page's, its tab chosen; anything else unchanged
    std::string pageWord(const Page& p) const;                         // the read-back seams' name of a page
    bool dockSimple(int index);                                        // docking a part torn off in Simple puts it back in its page
    void fillSimple(const Page& p, PageTab& t, const FoxReceiverState& state, std::string& sig);
    void publishSimpleList(const FoxReceiverState& state, bool outputOffered);
    void wireMenus();
    bool linesStripOf(const Page& p, std::vector<DecoderLine>& out, std::string& name) const;   // lane E35: the page's own plugin's newest lines
    void fillLinesStrip(const Page& p, PageTab& t, std::string& sig);
    void fillPicture(const Page& p, PageTab& t, std::string& sig);
    void fillPanel(const Page& p, PageTab& t, std::string& sig);
    void fillInstrument(const Page& p, PageTab& t, std::string& sig);
    void fillMap(const Page& p, PageTab& t, const FoxReceiverState& state, std::string& sig);
    void fillFitted(PageTab& t, const FoxReceiverState& state, std::string& sig);
    void fillModule(const Page& p, PageTab& t, const FoxReceiverState& state, std::string& sig);
    void fillDetails(PageTab& t, const FoxReceiverState& state, std::string& sig);
    void fillStore(PageTab& t, std::string& sig);
    void fillPatchPresets(PageTab& t, std::string& sig);
    void fillTransmit(PageTab& t, std::string& sig);
    DetailsModel detailsModel(const FoxReceiverState& state, std::string& sig, bool wantPhoto = false);   // wantPhoto: this surface draws the photo now, so it asks for it
    void publishDecodeBank(const FoxReceiverState& state);
    void publishRunning();   // the running plugins' strip (lane E18)
    void publishPages(const FoxReceiverState& state);
    void publishMuteQuestion();
    std::shared_ptr<slint::Model<PresetKeyModel>> presetModel(const PluginRow& r, const FoxReceiverState& state, bool mine, std::string& sig);
    std::shared_ptr<slint::Model<SettingField>> fieldsModel(const std::string& file, std::string& sig);
    slint::Image pictureImage(const std::string& plugin);
    MapSurface& surfaceFor(const std::string& plugin);
    const PluginRow* rowOf(const Page& p) const;

    MainWindow& ui_;
    PluginKit& kit_;
    std::uint32_t radioMask_ = 1u;                    // the open radios (setRadios)
    slintmap::MapLook look_;                          // what the maps are drawn with: the classic window's standard until the first setMapLook
    std::function<void(int)> trailStyleSink_;
    cascade::core::tracklist::Layout listLayout_ = cascade::core::tracklist::defaultLayout();   // the map list's columns (setListColumns)
    std::string listLayoutText_;                       // the saved text listLayout_ was read from (or last saved as)
    std::function<void(const std::string&)> listColumnsSink_;
    std::optional<std::string> filePickSeam_;
    std::function<void(const std::string&)> setupSink_;
    foxsdr::slintnotices::NoticesPublisher* notices_ = nullptr;
    std::future<std::string> saveJob_;                // item 4: the picture being written on a worker (one at a time); its sentence is the page's note when it is back
    std::string savePlugin_;
    int saveDelayMs_ = 0;
    std::function<void(const std::string&)> clipboardSink_;
    int copies_ = 0;
    std::string lastCopy_;
    std::set<std::string> browsed_;   // the settings (file + 0x1F + key) whose last edit came from BROWSE FILES
    void pollSave();
    void browseSetting(const std::string& file, int id);
    foxsdr::slinthost::Signatures sigs_;
    std::unique_ptr<GlobePublisher> globe_;               // the 3D views of the plugin pages that offer one (docs 6.65)
    std::vector<Page> pages_;
    // THE SIMPLE VIEW'S PAGE (simple_view_kit.cpp): the one built although it is not in front, what the face moved and the pages it opened
    struct FaceSort { bool held = false; std::string plugin; int key = 0; bool ascending = true; };
    std::string facePage_;
    std::set<std::string> faceOpened_;
    std::map<std::string, foxsdr::slintkit::Section> faceSection_;
    FaceSort faceSort_;
    foxsdr::slintkit::FaceMapView faceMap_;               // this opening's framing of a map, and its view kept across Stop and Start
    std::shared_ptr<slint::VectorModel<PageTab>> pagesModel_;
    std::string pagesSig_;
    std::map<std::string, PictureBuffer> pictures_;
    std::map<std::string, std::shared_ptr<slint::VectorModel<SettingField>>> fieldModels_;   // one per form, updated IN PLACE: a replaced model recreates the fields and loses what is being typed
    std::map<std::string, std::unique_ptr<MapSurface>> surfaces_;
    std::map<std::string, bool> entrySettingsOpen_;   // the rail entries' settings folds, by file
    std::map<std::string, bool> decodeOpen_{{"plugins", false}, {"details", false}};
    std::set<int> fittedHidden_;                     // the state chips switched off (by fittedStateIndex)
    std::string fittedSearch_;
    std::string armedRemove_;                         // the Fitted row whose REMOVE was pressed once
    std::int64_t armedAtMs_ = 0;
    std::string detailsId_;                           // the target the details show
    // the photo of the target the details show (TRACK_PHOTO), asked once a tick by whoever draws it (photoFor), let go by publish() when nobody did
    struct PhotoNow { int state = 0; std::string credit, link; unsigned int texture = 0u; };   // state: 0 none offered, 1 fetching, 2 ready
    PhotoNow photoNow(const cascade::core::HostTrack& t);
    void fillPhoto(DetailsModel& d, const cascade::core::HostTrack& t, std::string& sig);
    void openPhoto();
    std::function<void(const std::string&)> linkOpener_;
    std::string photoLink_;                           // the link of the photo drawn this tick, "" when none (the shown picture's own link, unchanged)
    unsigned int photoImageTex_ = 0u;
    slint::Image photoImage_;
    std::string presetNote_;                          // the rail's preset result note
    std::string catalogueRefusal_;                    // the sentence under the Catalogue field when the last address typed was refused (drive fixes 3, item 8)
    std::string presetNoteFile_;                      // the module file the note is about: the drawer shows it under that plugin only (drive fixes 3, item 9)
    std::vector<std::string> muteNames_, muteKeys_;   // the "Sound is muted" question's subject
    bool muteQuestionOpen_ = false;
    bool muteForced_ = false;                         // a bounded run's seam (forceMuteQuestion): the question stays up though no plugin really mutes
    std::string muteAction_;                          // what the person's last answer was: "stop:<keys>" or "keep" (`state mute.action`)
    std::string catalogueUrl_;
    std::map<std::string, NewHold> newHold_;
    std::map<std::string, StripHistory> stripHistory_;   // the strip chart faces' traces, one per page (key as newHold_): bounded (720 samples), on nowMs_, cleared when the plugin stops or has nothing
    std::map<std::string, ::PluginBodyModel> moduleBodies_;
    std::string moduleBodiesSig_;
    CleanupFoot cleanup_;
    ::StoreModel storeModel_{};                       // what the EXTEND publisher last handed over for the page of kind 9
    ::PatchPresetsModel patchPresetsModel_{};         // what the PATCH publisher last handed over for the page of kind 10
    std::uint64_t patchPresetsRevision_ = 0;
    ::TransmitPageModel transmitModel_{};             // what the TRANSMIT publisher last handed over for the page of kind 11
    std::uint64_t transmitRevision_ = 0;
    std::string transmitChip_;
    ::ChipTone transmitChipTone_ = ::ChipTone::Neutral;
    std::uint64_t storeRevision_ = 0;                 // moves with each handed-over model: the page's signature
    std::string storeChip_;                           // the DECODE row's chip ("" until the EXTEND publisher's first read: the row says IDLE, the word nothing has been asked)
    ::ChipTone storeChipTone_ = ::ChipTone::Neutral;
    bool storeLit_ = false;
    foxsdr::slintmapj::MapJShared mj_;                 // screen lane J
    bool inlineFolderReads_ = false;
    std::function<std::string(const std::string&)> sessionFact_;   // sessions (RB1)
    std::function<void(const std::string&)> sessionPlay_;
    std::vector<cascade::core::HostTrack> sessionTracks_;          // the open session's objects at its position, from the fact session.tracks
    void refreshSession();
    // the tracks the map pages act on (hover, click, fit): the open session's while one is open, the plugins' own otherwise
    const std::vector<cascade::core::HostTrack>& shownTracks() const { return mj_.session.open ? sessionTracks_ : kit_.tracks(); }
    void feedMapSurfaces(const FoxReceiverState& state);
    std::vector<cascade::core::HostTrack> replayTracks(MapSurface& s, const std::string& plugin) const;
    void applyFilter(MapSurface& s, std::vector<const cascade::core::HostTrack*>& mine) const;
    std::string drawMapLayers(MapSurface& s, MapPage* pg, bool trailsOn, const std::string& plugin, std::vector<slintmap::Trail>& trails, std::vector<::GridLabel>& labels, std::string& sig);
    void fillMapJModel(MapSurface& s, MapPage* pg, const std::string& status, std::vector<::GridLabel>& labels, const std::string& baseCredit, ::MapModel& m, std::string& sig);
    void fillSky(PageTab& t, const FoxReceiverState& state, std::string& sig);
    void fillAntenna(PageTab& t, std::string& sig);
    void mapJAct(int page, const std::string& op, const std::string& arg);
    FoxReceiverState state_{};
    std::int64_t nowMs_ = 0;
    std::map<std::string, std::int64_t> fedSince_;      // lane E36: by module file, the tick (nowMs_) from which the window has seen it fed without a break; erased when it is not fed
    std::string envSpec_;
    bool envApplied_ = false;
    slintkit::FilterLoan outputLoan_;                                 // the decoder output's own filter while Simple borrows the page
    std::string faceNewestFirst_;                                     // Simple's text page: the plugin whose lines it lists newest on top ("" none)
    bool simpleMenus_ = false;                                        // setMenus; false until the host says (Expert is what the publisher always did)
    std::function<void(bool)> menusSink_;
    std::string simpleSearch_;
    std::map<std::string, foxsdr::slintkit::Section> lastSection_;     // by module file: the tab its page was last on, this session
    std::vector<std::string> listFiles_;                              // the i-th row of "Your plugins"
};

}  // namespace foxsdr::slintkit
