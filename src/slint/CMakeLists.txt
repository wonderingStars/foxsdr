# The Slint front end: a SECOND window over the same C API table the ImGui window uses (docs/engine-stage4.md
# 6.34 the spike, 6.36 phase 1 of the port). Built only when the root passes CASCADE_BUILD_SLINT=ON AND the
# prebuilt Slint SDK is found (-DCMAKE_PREFIX_PATH=<Slint-cpp install>). It links nothing of the ImGui/GLFW
# stack and never changes the normal build: with the option OFF, or the SDK absent, this directory is a no-op.
#
# Slint integration (docs.slint.dev/latest/docs/cpp/cmake, verified 2026-11-02): the binary packages need no
# Rust toolchain; CMake >= 3.21, a C++20 compiler; find_package(Slint) then slint_target_sources() compiles the
# .slint files ahead of time into generated C++.

find_package(Slint QUIET)
if(NOT Slint_FOUND)
    message(STATUS "foxsdr-slint: Slint SDK not found (set CMAKE_PREFIX_PATH to the Slint-cpp install) - not built")
    return()
endif()
message(STATUS "foxsdr-slint: Slint ${Slint_VERSION} at ${Slint_DIR}")
include("${CMAKE_CURRENT_SOURCE_DIR}/SlintDll.cmake")

# The Royalty-free licence's attribution: the AboutSlint widget in an About dialog reachable from the top-level
# menu (the window's brand menu > About FoxSDR). It is built into every build of this window - a distributed
# build without it would breach the licence - so it is not an option here.

# THE PLUGIN KIT (docs 6.37): kit_logic (the pure rules), plugin_kit (the port, the duties, the commands), map_compositor (the map's
# picture), kit_publish (the page models). The track-info cache is the ImGui window's own GL-free class, compiled in here rather than
# copied (src/gui/track_info_cache.cpp includes nothing of ImGui); the basemap client is the kit's, because BasemapCache calls GL.
# THE WINDOWS SUBSYSTEM AND THE ICON, as cascade.exe has them (the root CMakeLists.txt, "THE WINDOWS SUBSYSTEM (0.99.69)"):
# foxsdr-slint.exe is the application the installer ships (installer/cascade.iss, SlintIsApp), so a launch from the Start menu or
# the desktop must not bring a console window with it - the image is WIN32 (/SUBSYSTEM:WINDOWS) and keeps `int main` through
# /ENTRY:mainCRTStartup; the terminal comes back for --version, the tool modes and the bounded runs through the same bootProcess
# and its AttachConsole (core/console_owner.hpp), so a harness that reads pipes (ctest, Git Bash, release.ps1) sees every line.
# The icon resource is the one file cascade.exe embeds, so Explorer, the shortcuts and Add/Remove Programs show the fox.
set(foxsdr_slint_sources main.cpp host_logic.cpp host_duties.cpp kit_logic.cpp land_logic.cpp plugin_kit.cpp kit_publish.cpp map_compositor.cpp signal_logic.cpp signal_publish.cpp system_logic.cpp system_publish.cpp key_dispatch.cpp look_logic.cpp cjk_fonts.cpp tools_logic.cpp tools_publish.cpp extend_logic.cpp extend_publish.cpp notices_logic.cpp notices_publish.cpp patch_logic.cpp patch_quick.cpp patch_publish.cpp patch_faces.cpp transmit_logic.cpp transmit_publish.cpp scope_logic.cpp scope_compositor.cpp scope_publish.cpp radar_logic.cpp radar_compositor.cpp scene3d.cpp view3d_prefs.cpp waterfall3d_logic.cpp waterfall3d_compositor.cpp radar3d_logic.cpp radar3d_compositor.cpp tunnel3d_logic.cpp tunnel3d_compositor.cpp survey3d_logic.cpp survey3d_compositor.cpp sonde3d_logic.cpp sonde3d_compositor.cpp panewf3d_logic.cpp view3d_publish.cpp input_script.cpp
    "${CMAKE_SOURCE_DIR}/src/gui/track_info_cache.cpp"
    "${CMAKE_SOURCE_DIR}/src/gui/transmit_page.cpp"
    "${CMAKE_SOURCE_DIR}/src/gui/track_photo_cache.cpp"
    "${CMAKE_SOURCE_DIR}/src/gui/module_census.cpp"
    "${CMAKE_SOURCE_DIR}/src/gui/font_probe.cpp")
# THE GLOBE VIEWS (docs 6.65): the geometry, the planets, the rules, what each view draws, its picture and its publisher. Their tests are registered by tests/CMakeLists.txt.
# THE RADIO WORKSPACE (docs/multi-radio-records/screen-s3.md): the logic, the publisher into ui/workspace.slint, and the test seam (made-up radios for a bounded run only)
list(APPEND foxsdr_slint_sources workspace_logic.cpp workspace_publish.cpp workspace_testseam.cpp)
# THE STRIP, THE AUDIO MIX, THE STATUS CHIPS AND THE ADD-A-RADIO CARD (docs/multi-radio-records/screen-s4.md): their logic and their publisher into the window
list(APPEND foxsdr_slint_sources radio_mix_logic.cpp radio_mix_publish.cpp)
# SCREEN STAGE S5 (docs/multi-radio-records/screen-s5.md): Link tuning (link_logic) and what the screen remembers of the workspace (workspace_prefs, in the setting the 3D views use)
list(APPEND foxsdr_slint_sources link_logic.cpp workspace_prefs.cpp)
# LANE S1 (docs/multi-radio-records/screen-s1.md): one-click layouts, the waterfall as a file, the names of plugin marks decluttered
list(APPEND foxsdr_slint_sources layouts_prefs.cpp export_logic.cpp mark_layout.cpp)
# What the screen remembers of the spectrum and waterfall choices across a restart (screenlook_logic: pure)
list(APPEND foxsdr_slint_sources screenlook_logic.cpp)
# LANE B (docs/multi-radio-records/screen-b.md): the spectrum and waterfall extras (colour maps, line rate, stamps, peaks, A/B, SNR, tracker, history)
list(APPEND foxsdr_slint_sources spectrum_extras.cpp scope_analysis.cpp)
list(APPEND foxsdr_slint_sources globe_scene.cpp solar_ephemeris.cpp globe_logic.cpp globe_draw.cpp globe_compositor.cpp globe_publish.cpp)
# THE CLASSIC-WINDOW GAPS (docs/multi-radio-records/slint-gaps.md): the frequency lock, the digit grouping, the file drop, the help entry (gaps_logic: pure; gaps_win: Win32)
list(APPEND foxsdr_slint_sources desk_logic.cpp gaps_logic.cpp gaps_win.cpp diag_copy.cpp bandplan_palette.cpp sdrplaydiag_logic.cpp sdrplaydiag_child.cpp pointer_ledger.cpp)
# SCREEN LANE C (docs/multi-radio-records/screen-c.md): the scanner block, the memories, the delta lock, the clock and the two sheets (lanec_logic: pure; lanec_publish: the LaneC global)
list(APPEND foxsdr_slint_sources lanec_logic.cpp lanec_publish.cpp)
# SCREEN LANE J (docs/multi-radio-records/screen-j.md): the map page's layers, replay, filter and units, the Sky and Antenna pages (mapj_logic: pure; kit_publish_mapj: KitPublisher members; ui/mapj.slint)
list(APPEND foxsdr_slint_sources mapj_logic.cpp kit_publish_mapj.cpp)
# LANE E36: the plugin status strip (strip_logic: pure; ui/plugin_strip.slint draws it at the top of every plugin page)
list(APPEND foxsdr_slint_sources strip_logic.cpp)
# THE PLUGIN MENUS' TWO MODES (core/plugin_menus.hpp): the pure rules of Simple mode and the publisher's half of both (kit_publish_menus: KitPublisher members; ui/plugin_menus.slint)
list(APPEND foxsdr_slint_sources plugin_menus_logic.cpp kit_publish_menus.cpp)
# THE SIMPLE VIEW (0.99.121, lane SV1): the pure rules, the publisher and the kit publisher's half (ui/simple_view.slint; the rules are tested by test_slint_host_simple_view)
list(APPEND foxsdr_slint_sources simple_view_logic.cpp simple_view_publish.cpp simple_view_kit.cpp mode_switch_publish.cpp)
# THE LCD RADIO OF THE SIMPLE VIEW (0.99.122, lane LR1; ui/dab_radio_face.slint): its rules (test_slint_host_dab_face) and its publisher (test_slint_dab_face draws the face)
list(APPEND foxsdr_slint_sources dab_face_logic.cpp dab_face_publish.cpp)
# THE SIMPLE VIEW'S WATERFALL (0.99.122, lane WF1): the rules (test_slint_host_simple_waterfall); the publisher is a header (test_slint_simple_waterfall)
list(APPEND foxsdr_slint_sources simple_waterfall_logic.cpp)
# THE OBJECT FACES (0.99.121, lane OB1; ui/object_faces.slint): what the host works out from a plugin reading for the counter, the Morse tape, the strip chart and the tuner (pure; the strip chart's history is kept in kit_publish)
list(APPEND foxsdr_slint_sources object_faces_logic.cpp)
# SCREEN LANE K (docs/multi-radio-records/screen-k.md): the rows lane K adds to the SYSTEM bank, the sheets, the Matrix (lanek_logic: pure; lanek_publish: the LaneK and LaneKMatrix globals)
list(APPEND foxsdr_slint_sources lanek_logic.cpp lanek_spectrum.cpp lanek_audio.cpp lanek_publish.cpp)
# SCREEN LANE L (docs/multi-radio-records/screen-l.md): eleven more SYSTEM sections over the wiring lanes' operations and facts (lanel_logic: pure; lanel_publish: the LaneL global)
list(APPEND foxsdr_slint_sources lanel_logic.cpp lanel_publish.cpp)
# lane CH1: the "Channels" control of the receiver strip (rules: ../core/channel_ui.hpp)
list(APPEND foxsdr_slint_sources channels_publish.cpp)
# THE PLUGIN SETUP WALKTHROUGH (docs/setup-walkthrough.md): the four steps over core/plugin_setup (setup_logic: pure; setup_publish: the SetupGuide global; ui/setup_guide.slint)
list(APPEND foxsdr_slint_sources setup_logic.cpp setup_publish.cpp)
# THE FIRST-RUN SETUP WINDOW (0.99.121, lane SW1): the radio check's real hooks, the test tune, the picture, and the run (ui/setup_window.slint over core/setup_host)
list(APPEND foxsdr_slint_sources setup_win_hooks.cpp setup_win_sound.cpp setup_win_publish.cpp setup_win_run.cpp)
# THE SETUP SCREEN OF A RADIO FOUND ON THE LOCAL NETWORK (lane F2 of 0.99.118; docs/MANUAL.md "Finding a Hermes Lite automatically"): net_radio_setup_logic: pure; net_radio_setup_publish: the NetRadioSetup global; ui/net_radio_setup.slint
list(APPEND foxsdr_slint_sources net_radio_setup_logic.cpp net_radio_setup_publish.cpp)
# SCREEN LANE M (docs/multi-radio-records/screen-m.md): the controls of the wiring second passes, each in the section the person looks in (lanem_logic: pure; lanem_publish: the LaneM global)
list(APPEND foxsdr_slint_sources lanem_logic.cpp lanem_publish.cpp)
# SCREEN LANE S1, wave 8 (docs/multi-radio-records/screen-s1-signal.md): the receive controls the engine had commands for (s1_logic: pure; s1_publish: the LaneS1 global; ui/s1_signal.slint)
list(APPEND foxsdr_slint_sources s1_logic.cpp s1_publish.cpp)
# SCREEN LANE S2 (docs/multi-radio-records/screen-s2.md): the spectrum and tuning controls (lanes2_logic: pure; lanes2_publish: the LaneS2 global; ui/lane_s2.slint)
list(APPEND foxsdr_slint_sources lanes2_logic.cpp lanes2_publish.cpp lanes2_folder.cpp)
# SCREEN LANE S4 (docs/multi-radio-records/screen-s4-wave8.md): the scanner's saved hits, the TCI / UDP audio / MQTT / web address / keyword alert controls (s4_logic: pure; s4_publish: the LaneS4 global; ui/s4_bank.slint)
list(APPEND foxsdr_slint_sources s4_logic.cpp s4_publish.cpp)
# SCREEN LANE S5 (docs/multi-radio-records/screen-s5-sources.md): radios and sources a user could not reach or set (s5_logic: pure; s5_rows: the rows over injected facts and commands; s5_publish: the LaneS5 global; ui/s5_bank.slint)
list(APPEND foxsdr_slint_sources s5_logic.cpp s5_rows.cpp s5_publish.cpp s5b_logic.cpp s5b_rows.cpp)
# SCREEN LANE S3 (docs/multi-radio-records/screen-s3-recplay.md): recording and playback controls (lanes3_logic: pure; lanes3_publish: the LaneS3 global)
list(APPEND foxsdr_slint_sources lanes3_logic.cpp lanes3_publish.cpp)
# VEHICLE MODE (CV1c): the rules (vehicle_logic: pure), the engine's side of it (vehicle_drive: the C table alone), the screen (vehicle_publish: the VehicleModel global,
# ui/vehicle.slint) and the "start with Windows" entry (vehicle_win)
list(APPEND foxsdr_slint_sources vehicle_logic.cpp vehicle_drive.cpp vehicle_publish.cpp vehicle_win.cpp)
# LANE X (docs/multi-radio-records/lane-x.md): the in-window help (lanex_help: the topics and the search, pure), the DSP speed test (lanex_bench: the job, pure), lanex_publish: the LaneX global; ui/lane_x.slint
# THE FIRST-LAUNCH TOUR (LANE UI, prep/TOUR-DESIGN-2026-11-24.md): tour_logic (the rules, pure), tour_publish (the Tour global); ui/tour.slint, ui/tour_anchor.slint
list(APPEND foxsdr_slint_sources tour_logic.cpp tour_publish.cpp)
list(APPEND foxsdr_slint_sources find_table.cpp find_publish.cpp)   # the words Ctrl+K and Help share, and the way to the control a row names
list(APPEND foxsdr_slint_sources lanex_help.cpp lanex_bench.cpp lanex_publish.cpp tester_host.cpp knob_host.cpp knob_host_win.cpp)
# SCREEN LANE S4b (docs/multi-radio-records/screen-s4b.md): the locked-out frequencies and the servers other programs connect to (s4b_logic: pure; s4b_publish: the LaneS4b global; ui/s4b_bank.slint)
list(APPEND foxsdr_slint_sources s4b_logic.cpp s4b_publish.cpp s4b_macro_rec.cpp)
# WINDOW GAPS LANE 1 (docs/multi-radio-records/window-gaps-1.md): the start-up questions and fault cards (gaps1_logic: pure; gaps1_publish: the Gaps1 global; ui/gaps1.slint)
list(APPEND foxsdr_slint_sources gaps1_logic.cpp gaps1_publish.cpp sysmenu_win.cpp)
# THE WINDOW GUARD (docs/multi-radio-records/outside-resize.md): a size asked of the window from outside is kept under the graphics limit
list(APPEND foxsdr_slint_sources window_guard_win.cpp)
# THE START-UP GUARD (0.99.118, first_frame_guard.hpp): a start that dies before the window is up is made once more, without the graphics card
list(APPEND foxsdr_slint_sources first_frame_guard.cpp)
# WINDOW GAPS LANE 4 (docs/multi-radio-records/window-gaps-4.md): the waterfall's row log (gap break, key coverage, range rail) and the Airband monitor's marks on the spectrum
list(APPEND foxsdr_slint_sources wfrows_logic.cpp airmarks_logic.cpp mapicons_logic.cpp)
# the window thread's freeze watchdog, and the classic window's bracket for a wait on a person (a dialog, a link handed to the shell)
list(APPEND foxsdr_slint_sources window_watch.cpp ../gui/shell_open.cpp)
if(WIN32)
    enable_language(RC)
    add_executable(foxsdr-slint WIN32 ${foxsdr_slint_sources} "${CMAKE_SOURCE_DIR}/resources/icon/foxsdr.rc")
    if(MSVC)
        target_link_options(foxsdr-slint PRIVATE /ENTRY:mainCRTStartup)
    endif()
else()
    add_executable(foxsdr-slint ${foxsdr_slint_sources})
endif()
target_compile_features(foxsdr-slint PRIVATE cxx_std_20)
# The engine (EngineService, the C API table) is the same library the ImGui window and foxsdr-engine use; the
# window itself only ever talks to the table.
target_link_libraries(foxsdr-slint PRIVATE Slint::Slint cascade_engine cascade_input)   # lane X, G5-16: the knob layer (src/input)
# TrackInfoCache owns a TrackPhotoCache (the target photos, 0.99.98), whose default texture hooks are OpenGL calls: this window never asks the
# plugin for a photo, so none runs, but the class links them.
if(WIN32)
    target_link_libraries(foxsdr-slint PRIVATE opengl32 ole32 shell32 uuid comctl32)
else()
    find_package(OpenGL QUIET)
    if(OpenGL_FOUND)
        target_link_libraries(foxsdr-slint PRIVATE OpenGL::GL)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # the access lane's test tone goes out through ALSA (lanek_audio.cpp)
        find_package(ALSA REQUIRED)
        target_link_libraries(foxsdr-slint PRIVATE ALSA::ALSA)
    endif()
endif()
target_include_directories(foxsdr-slint PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api"
    "${CMAKE_SOURCE_DIR}/third_party/glfw/deps"     # stb_image_write for the screenshot key
    "${CMAKE_SOURCE_DIR}/third_party/imgui")        # HEADER ONLY: gui/scope_view.hpp (the radar scope's pure maths, docs 6.57) includes gui/aircraft_icons.hpp which includes imgui.h; nothing of ImGui is linked
target_include_directories(foxsdr-slint SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/nlohmann_json/include")   # vehicle_logic.cpp reads vehicle.json
# The CJK face probe (docs 6.62) is the classic window's own stb_truetype reader, which includes the vendored header by its bare name.
set_source_files_properties("${CMAKE_SOURCE_DIR}/src/gui/font_probe.cpp" PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/third_party/imgui")
# Fonts and icons are compiled INTO the executable (the SDK default would embed a path on this machine).
set_property(TARGET foxsdr-slint PROPERTY SLINT_EMBED_RESOURCES embed-files)

# THE 33 LANGUAGES, through Slint's bundled translations. The ImGui window's catalogues (resources/lang/<code>.json, keyed by the
# English text) are the one source of the words: tools/slint-po.py reads every @tr(...) in ui/ (not the specimens' test sheets), looks
# each one up in each catalogue and writes <build>/translations/<code>/LC_MESSAGES/foxsdr-slint.po, and the Slint compiler bundles those
# into the executable (--bundle-translations), so a translation is compiled in exactly as the ImGui window's catalogues are and no
# packager has a loose file to leave out. SLINT_NO_DEFAULT_TRANSLATION_CONTEXT is ON because the .po files carry no msgctxt: the
# compiler would otherwise key every string on its component name and no catalogue entry would ever match. The domain is the target's
# own name, foxsdr-slint, which is the file name the generator writes. Without Python the window is built English-only (the bundle
# property is left unset; select_bundled_translation then answers "not bundled"), said once here at configure time.
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    set(foxsdr_slint_po_dir "${CMAKE_CURRENT_BINARY_DIR}/translations")
    set(foxsdr_slint_po_stamp "${foxsdr_slint_po_dir}/translations.stamp")
    # CONFIGURE_DEPENDS: a catalogue or a .slint file added later re-runs the glob (and so this command's DEPENDS) at the next build.
    file(GLOB foxsdr_slint_catalogues CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/resources/lang/*.json")
    file(GLOB_RECURSE foxsdr_slint_ui_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ui/*.slint")
    list(FILTER foxsdr_slint_ui_files EXCLUDE REGEX "/ui/specimens/")
    # The generator touches the stamp only when a .po's bytes changed (or the stamp is missing), so an edit to a catalogue or a .slint
    # file that changes no foxsdr-slint string leaves the stamp alone and the Slint compiler below does not run again.
    add_custom_command(
        OUTPUT "${foxsdr_slint_po_stamp}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/slint-po.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/ui" "${CMAKE_SOURCE_DIR}/resources/lang" "${foxsdr_slint_po_dir}"
                --stamp "${foxsdr_slint_po_stamp}" --quiet
        DEPENDS "${CMAKE_SOURCE_DIR}/tools/slint-po.py" ${foxsdr_slint_catalogues} ${foxsdr_slint_ui_files}
        COMMENT "foxsdr-slint: translations from resources/lang"
        VERBATIM)
    add_custom_target(foxsdr-slint-translations DEPENDS "${foxsdr_slint_po_stamp}")
    add_dependencies(foxsdr-slint foxsdr-slint-translations)
    set_property(TARGET foxsdr-slint PROPERTY SLINT_BUNDLE_TRANSLATIONS "${foxsdr_slint_po_dir}")
    set_property(TARGET foxsdr-slint PROPERTY SLINT_NO_DEFAULT_TRANSLATION_CONTEXT ON)
else()
    message(STATUS "foxsdr-slint: Python 3 not found - the window is built English-only (no bundled translations)")
endif()

# THE ELEMENT DEBUG INFO (docs 6.47). The scripted input (input_target.hpp) finds a control by its accessible label through the
# testing API's element tree, and that tree is EMPTY unless the Slint compiler emitted the element debug info (the runtime's
# collect_elements counts 0 elements per item and logs "The use of the ElementHandle API requires the presence of debug info").
# SlintMacro.cmake sets SLINT_EMIT_DEBUG_INFO=1 only for an SDK built with SYSTEM_TESTING, which this one is not (its features:
# TESTING without SYSTEM_TESTING), so the variable is handed to the macro here: it reads the caller's SLINT_COMPILER_ENV_VARS.
# The cost is the element names and counts in the generated code; nothing of the window's behaviour changes.
set(SLINT_COMPILER_ENV_VARS SLINT_EMIT_DEBUG_INFO=1)
slint_target_sources(foxsdr-slint ui/main.slint)
unset(SLINT_COMPILER_ENV_VARS)
if(Python3_Interpreter_FOUND)
    # THE LIMIT. slint_target_sources registers the generated header's command with DEPENDS on the compiler and main.slint only (its
    # depfile adds the imported .slint files, never the .po files it bundles) and the macro offers no hook for more. A changed
    # translation would therefore not re-run the compiler. add_custom_command(... APPEND DEPENDS) may add inputs to a command made
    # earlier in the SAME directory scope, which this is, so main.h also depends on the stamp. What it cannot do: the compiler is
    # still run on ALL of main.slint when a single word changes (the header is one unit), and the dependency exists only for a
    # build through this CMake - running slint-compiler by hand knows nothing of it.
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/main.h" APPEND DEPENDS "${foxsdr_slint_po_stamp}")
endif()
foxsdr_slint_copy_dll(foxsdr-slint)
if(UNIX AND NOT APPLE)
    # LINUX: the toolkit's library sits BESIDE the program, in the build tree, the tarball and the AppImage alike, and the program finds it there: RUNPATH is $ORIGIN and nothing else (no
    # SDK folder of the build machine is baked in, so an unpacked copy can never run against a different library by accident). The build-tree copy is what ctest's drive runs execute.
    set_target_properties(foxsdr-slint PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "\$ORIGIN")
    set(_slint_so "${Slint_DIR}/../../libslint_cpp.so")
    if(EXISTS "${_slint_so}")
        add_custom_command(TARGET foxsdr-slint POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_slint_so}" "$<TARGET_FILE_DIR:foxsdr-slint>/libslint_cpp.so"
            COMMENT "foxsdr-slint: libslint_cpp.so beside the program")
    else()
        message(WARNING "foxsdr-slint: libslint_cpp.so not found at ${_slint_so}; the program will not start from the build tree")
    endif()
    # THE SYMBOLS, archived by the action that links the program, as cascade's and foxsdr-engine's are (root CMakeLists.txt): the DWARF goes to symbols/ keyed by the build id, and the binary that ships
    # is stripped of it (1.16 GB with it, 65 MB without). Never fails the build; the assertion that the archive resolves a line is tools/check-symbol-archive-linux.sh foxsdr-slint main.cpp.
    add_custom_command(TARGET foxsdr-slint POST_BUILD
        COMMAND bash "${CMAKE_SOURCE_DIR}/tools/archive-symbols-linux.sh"
                --binary "$<TARGET_FILE:foxsdr-slint>"
                --archive-root "${CASCADE_SYMBOL_ARCHIVE}"
                --version "${CASCADE_VERSION_STRING}"
                --commit-header "${CASCADE_COMMIT_HEADER}"
                --module "$<TARGET_FILE_BASE_NAME:foxsdr-slint>"
                --config "$<CONFIG>"
        VERBATIM)
endif()

# THE ENGINE'S BAND PLANS BESIDE THIS EXECUTABLE TOO (2026-11-09). BandPlan::defaultDir() is executable-relative and foxsdr-slint
# is built into its own directory, so the root's cascade_stage_resources (beside cascade and foxsdr-engine) never reached it: a
# build-tree foxsdr-slint ran with NO band plan - the Display section's plan picker empty and nothing for "Follow the band plan's
# mode" to follow (found by src/slint/tests/drive_retune_run.cpp). The installer puts every executable in one folder, so a release
# was never short. One target, as the root's is (two copies into one place by a parallel build would race).
add_custom_target(foxsdr_slint_stage_resources ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/resources/bandplans"
            "$<TARGET_FILE_DIR:foxsdr-slint>/resources/bandplans"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/resources/setup"
            "$<TARGET_FILE_DIR:foxsdr-slint>/resources/setup"
    COMMENT "Staging resources/bandplans and resources/setup beside foxsdr-slint"
    VERBATIM)
add_dependencies(foxsdr-slint foxsdr_slint_stage_resources)

# THE CLIP PROBE (docs 6.62), on request only: cmake -DFOXSDR_SLINT_CLIP_PROBE=ON adds the target foxsdr-slint-probe (never part of ALL); see probe/CMakeLists.txt.
option(FOXSDR_SLINT_CLIP_PROBE "Also configure foxsdr-slint-probe, the window built from a copy of ui/ whose Text elements report an overflow (tools/slint_clip_sweep.py)" OFF)
if(FOXSDR_SLINT_CLIP_PROBE AND Python3_Interpreter_FOUND)
    add_subdirectory(probe)
endif()

# The render and host-logic tests (ctest label `slint`); see tests/CMakeLists.txt.
add_subdirectory(tests)

# The host's housekeeping (host_duties.*): tested without Slint, a window, a network or the user's profile, so it is built and
# registered HERE, against the engine library, and not in tests/CMakeLists.txt, whose glob registers only the tests that need
# nothing but the Slint SDK (it skips test_slint_duties.cpp by name: there is no duties specimen sheet). It also reads main.cpp's
# text, to hold the order of the host's calls (the same way tests/test_engine_service_order.cpp holds src/main.cpp's).
add_executable(test_slint_duties tests/test_slint_duties.cpp host_duties.cpp desk_logic.cpp ../gui/shell_open.cpp)   # desk_logic: the system's opener (openAddress); shell_open: user_wait.hpp
target_compile_features(test_slint_duties PRIVATE cxx_std_20)
target_link_libraries(test_slint_duties PRIVATE cascade_engine)
target_include_directories(test_slint_duties PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api")
target_compile_definitions(test_slint_duties PRIVATE FOXSDR_SLINT_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_slint_duties COMMAND test_slint_duties)
set_tests_properties(test_slint_duties PROPERTIES LABELS "slint" TIMEOUT 120)

# CLOSING THE SETUP (0.99.122), in a folder of its own: its build writes setup_window.h, which the program's own folder must never hold (setup_win_publish.hpp takes that header in place of main.h).
add_subdirectory(tests/setup_close)

# THE SCREEN'S LISTS ARE THE SELECTED RADIO'S (screen stage S6, B1; docs/multi-radio-records/screen-s6.md): the real engine, a fake RTL-SDR as radio 2, and the host's own list reader (host_logic.cpp
# readListFor), without a window. Built here for the reason test_slint_duties is: it needs the engine library, and tests/CMakeLists.txt registers only what needs nothing but the Slint SDK.
add_executable(test_slint_lists_engine tests/test_slint_lists_engine.cpp host_logic.cpp)
target_compile_features(test_slint_lists_engine PRIVATE cxx_std_20)
target_link_libraries(test_slint_lists_engine PRIVATE cascade_engine)
target_include_directories(test_slint_lists_engine PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api/reference/tests")
add_test(NAME test_slint_lists_engine COMMAND test_slint_lists_engine)
set_tests_properties(test_slint_lists_engine PROPERTIES LABELS "slint" TIMEOUT 180)

# SOUND ON A FIRST RUN, end to end (FI4): the real engine, a fixture RTL-SDR that makes real FM stations, and the adapter both windows use (core/first_sound_host.cpp).
add_executable(test_slint_first_sound tests/test_slint_first_sound.cpp)
target_compile_features(test_slint_first_sound PRIVATE cxx_std_20)
target_link_libraries(test_slint_first_sound PRIVATE cascade_engine)
target_include_directories(test_slint_first_sound PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api/reference/tests")
add_test(NAME test_slint_first_sound COMMAND test_slint_first_sound)
set_tests_properties(test_slint_first_sound PROPERTIES LABELS "slint" TIMEOUT 240)

# THE SCRIPTED INPUT'S DRIVEN RUNS (input_script.hpp, docs 6.47): test_slint_drive_run spawns foxsdr-slint itself on a scratch profile
# with FOXSDR_INPUT_SCRIPT, so it is built after the window and carries the gui label (it opens a window: the hidden-desktop pass) next to
# drive (so the drive suite can be run on its own: ctest -L drive - not "slint-drive", which ctest -L slint would match and open windows). Each script of tests/drive/*.txt is one more test,
# slint_drive_<name>, run by the same program; a script added later is picked up at the next build (CONFIGURE_DEPENDS).
add_executable(test_slint_drive_run tests/test_slint_drive_run.cpp)
target_compile_features(test_slint_drive_run PRIVATE cxx_std_20)
target_include_directories(test_slint_drive_run PRIVATE "${CMAKE_SOURCE_DIR}/tests")
target_compile_definitions(test_slint_drive_run PRIVATE FOXSDR_SLINT_EXE="$<TARGET_FILE:foxsdr-slint>" FOXSDR_DRIVE_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/drive/fixtures")
target_link_libraries(test_slint_drive_run PRIVATE cascade_json)   # tests/silent_run.hpp: the settings file of every run is rewritten to volume 0
if(Python3_Interpreter_FOUND)
    target_compile_definitions(test_slint_drive_run PRIVATE FOXSDR_DRIVE_PYTHON="${Python3_EXECUTABLE}")   # makes a missing fixture WAV from its make_<name>.py
else()
    target_compile_definitions(test_slint_drive_run PRIVATE FOXSDR_DRIVE_PYTHON="python3")
endif()
add_dependencies(test_slint_drive_run foxsdr-slint)
# hl2sim= (lane HF1): the stand-in openHPSDR radio a script may have beside the window (tests/tool_hl2_sim, loopback only)
target_compile_definitions(test_slint_drive_run PRIVATE FOXSDR_DRIVE_HL2_SIM="$<TARGET_FILE:tool_hl2_sim>")
add_dependencies(test_slint_drive_run tool_hl2_sim)
# THE PLUGIN STORE OF THE NOTICES SCRIPTS (tests/fixtures/make_notices_store.cmake, made by tests/CMakeLists.txt notices_store): a header's FOXSDR_STORE_FIXTURES={notices-store}
target_compile_definitions(test_slint_drive_run PRIVATE FOXSDR_DRIVE_NOTICES_STORE_DIR="${CMAKE_BINARY_DIR}/tests/notices_store")
if(TARGET notices_store)
    add_dependencies(test_slint_drive_run notices_store)
endif()
# A fixture plugins folder for scripts that say pluginsdir=fixture (window gaps 3, wg3-module-page): tests/CMakeLists.txt builds it from the settings
# fixture plugin, so a fitted module's page is proved inside the gate and never from the user's own folder.
target_compile_definitions(test_slint_drive_run PRIVATE FOXSDR_DRIVE_FIXTURE_PLUGINS_DIR="${CMAKE_BINARY_DIR}/tests/wg3_plugins")
# pluginsdir=journey (lane E34): the stand-in decoders of the "Open this plugin" journeys, built by tests/CMakeLists.txt journey_plugins into a folder of their own
target_compile_definitions(test_slint_drive_run PRIVATE FOXSDR_DRIVE_JOURNEY_PLUGINS_DIR="${CMAKE_BINARY_DIR}/tests/journey_plugins")
if(NOT CMAKE_VERSION VERSION_LESS 3.0)
    add_dependencies(test_slint_drive_run wg3_plugins journey_plugins strip_plugins land_plugins)
endif()
# LANE E35: the five plugins of the "a preset or START lands on the plugin's page" scripts (pluginsdir=land; tests/CMakeLists.txt land_plugins).
target_compile_definitions(test_slint_drive_run PRIVATE FOXSDR_DRIVE_LAND_PLUGINS_DIR="${CMAKE_BINARY_DIR}/tests/land_plugins")
# Every gui test here requires the fixture gui_desktop (tests/CMakeLists.txt, "THE DESKTOP GUARD"): none starts on the visible desktop.
add_test(NAME test_slint_drive_run COMMAND test_slint_drive_run)
set_tests_properties(test_slint_drive_run PROPERTIES LABELS "gui;drive" FIXTURES_REQUIRED gui_desktop TIMEOUT 300)
# THE REFUSAL (tests/silent_run.hpp): a seed that cannot be made silent (it does not parse, so the program would run on its defaults, volume 0.5) stops the
# run before the program starts. The script is under drive/refused/ so that the glob below does not register it as one that must pass.
add_test(NAME slint_drive_refused_loud_settings COMMAND test_slint_drive_run "${CMAKE_CURRENT_SOURCE_DIR}/tests/drive/refused/silent-refused.txt")
set_tests_properties(slint_drive_refused_loud_settings PROPERTIES LABELS "gui;drive" FIXTURES_REQUIRED gui_desktop TIMEOUT 120
    PASS_REGULAR_EXPRESSION "REFUSED to start the program" FAIL_REGULAR_EXPRESSION "frames painted;A REAL SOUND OUTPUT")
file(GLOB _foxsdr_slint_drive_scripts CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/drive/*.txt")
foreach(_script ${_foxsdr_slint_drive_scripts})
    get_filename_component(_drive_name "${_script}" NAME_WE)
    add_test(NAME slint_drive_${_drive_name} COMMAND test_slint_drive_run "${_script}")
    # a script whose declared modules (or window size) the run cannot be given is NOT RUN with the reason the runner prints (tests/drive_modules.hpp), shown by ctest
    # as Skipped, never as a pass; so is a Windows-only script on Linux
    set_tests_properties(slint_drive_${_drive_name} PROPERTIES LABELS "gui;drive" FIXTURES_REQUIRED gui_desktop TIMEOUT 600 SKIP_REGULAR_EXPRESSION "NOT RUN \\(;SKIP \\(linux\\)")
endforeach()
# THE RULE'S OWN PROOF (lane E30; the scripts are under drive/runner/ so that the glob above never registers them as ones that must pass): a declared module the
# named source does not hold, and a run with no source named, are NOT RUN; a script that drives a module it does not declare, or says "all", fails. In none of the
# four is the program started - "frames painted" or a step count in the output fails the proof.
function(foxsdr_drive_rule_proof _name _script _source _expect)
    add_test(NAME slint_drive_rule_${_name} COMMAND test_slint_drive_run "${CMAKE_CURRENT_SOURCE_DIR}/tests/drive/runner/${_script}.txt")
    set_tests_properties(slint_drive_rule_${_name} PROPERTIES LABELS "gui;drive" FIXTURES_REQUIRED gui_desktop TIMEOUT 120
        ENVIRONMENT "FOXSDR_DRIVE_PLUGINS_DIR=${_source}"
        PASS_REGULAR_EXPRESSION "${_expect}" FAIL_REGULAR_EXPRESSION "frames painted;input script: ")
endfunction()
foxsdr_drive_rule_proof(missing_module missing-module "${CMAKE_BINARY_DIR}/tests/wg3_plugins" "NOT RUN \\(plugin modules\\): missing-module: the source .* does not hold e30-no-such-module 9\\.9\\.9")
foxsdr_drive_rule_proof(no_source missing-module "" "NOT RUN \\(plugin modules\\): missing-module: .* no module source is named")
foxsdr_drive_rule_proof(undeclared undeclared-module "" "undeclared-module names the module e30-undeclared 1\\.0\\.0, which its header does not declare")
foxsdr_drive_rule_proof(all_refused all-is-no-declaration "" "plugins entry .all. is not <id>@<x\\.y\\.z>")
if(WIN32)   # the stand-in window is a batch file
    foxsdr_drive_rule_proof(window_short short-window "" "NOT RUN \\(window size\\): short-window needs a window of 1600x2600 and this desktop gave 1600x1040")
    set_property(TEST slint_drive_rule_window_short APPEND PROPERTY ENVIRONMENT "FOXSDR_DRIVE_EXE=${CMAKE_CURRENT_SOURCE_DIR}/tests/drive/runner/short-window.bat")
endif()

# EVERY DRIVE SCRIPT DECLARES WHAT IT NEEDS (tools/slint_drive_declarations.py): no "all", no bare id, no module file the header does not declare, no module
# count that is not the declared one, no setting read by its number among all plugins. The second test proves that each of those rules refuses a script.
if(Python3_Interpreter_FOUND)
    add_test(NAME slint_drive_declarations COMMAND Python3::Interpreter -I "${CMAKE_SOURCE_DIR}/tools/slint_drive_declarations.py" --check)
    add_test(NAME slint_drive_declarations_selftest COMMAND Python3::Interpreter -I "${CMAKE_SOURCE_DIR}/tools/slint_drive_declarations.py" --selftest)
    set_tests_properties(slint_drive_declarations slint_drive_declarations_selftest PROPERTIES LABELS "headless;slint" TIMEOUT 60)
    # THE SOURCE FOLDER'S GATHERER (tools/slint_drive_modules.py): a declared module a later publish removed from the catalogue comes back from its history
    find_package(Git QUIET)
    if(Git_FOUND)
        add_test(NAME slint_drive_modules_selftest COMMAND Python3::Interpreter -I "${CMAKE_SOURCE_DIR}/tools/slint_drive_modules.py" --selftest)
        set_tests_properties(slint_drive_modules_selftest PROPERTIES LABELS "headless;slint" TIMEOUT 60)
    endif()
endif()

# THE COVERAGE LEDGER (tools/slint_drive_ledger.py, docs 6.47): every row of docs/slint-port-tick.md classified from tests/drive/coverage.tsv
# into docs/slint-drive-coverage.md; the check fails when the committed ledger is stale or a control row is unclassified - no silent gaps.
if(Python3_Interpreter_FOUND)
    add_test(NAME slint_drive_ledger COMMAND Python3::Interpreter -I "${CMAKE_SOURCE_DIR}/tools/slint_drive_ledger.py" --check)
    set_tests_properties(slint_drive_ledger PROPERTIES LABELS "headless;slint" TIMEOUT 60)
endif()

# THE SETTINGS ROUND TRIP (tests/test_slint_config_roundtrip.cpp, docs 6.48): a real-shaped profile through foxsdr-slint and cascade for one
# bounded run each, untouched and with one scripted change, compared field by field. It builds the seed with ConfigStore (the engine library)
# and compares the documents with the JSON library; it starts both windows, so it is a gui test (the hidden-desktop pass).
add_executable(test_slint_config_roundtrip tests/test_slint_config_roundtrip.cpp)
target_compile_features(test_slint_config_roundtrip PRIVATE cxx_std_20)
target_include_directories(test_slint_config_roundtrip PRIVATE "${CMAKE_SOURCE_DIR}/tests" "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(test_slint_config_roundtrip PRIVATE cascade_engine cascade_json)
target_compile_definitions(test_slint_config_roundtrip PRIVATE FOXSDR_SLINT_EXE="$<TARGET_FILE:foxsdr-slint>")
add_dependencies(test_slint_config_roundtrip foxsdr-slint)
if(TARGET cascade)
    target_compile_definitions(test_slint_config_roundtrip PRIVATE FOXSDR_CASCADE_EXE="$<TARGET_FILE:cascade>")
    add_dependencies(test_slint_config_roundtrip cascade)
endif()
add_test(NAME test_slint_config_roundtrip COMMAND test_slint_config_roundtrip)
set_tests_properties(test_slint_config_roundtrip PROPERTIES LABELS "gui" FIXTURES_REQUIRED gui_desktop TIMEOUT 600)

# WHAT THE SCREEN REMEMBERS (a tester, 0.99.117: settings lost at every restart; src/slint/tests/drive_screenlook_run.cpp): foxsdr-slint bounded on one scratch profile several times over -
# the Display choices, the Tune step and the RANGE switch are made through their own controls, and a new run reads them back. A window is opened: the GUI gate's label, hidden desktop.
add_executable(test_slint_screenlook_run tests/drive_screenlook_run.cpp)
target_compile_features(test_slint_screenlook_run PRIVATE cxx_std_20)
target_link_libraries(test_slint_screenlook_run PRIVATE cascade_engine)
target_include_directories(test_slint_screenlook_run PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api")
target_compile_definitions(test_slint_screenlook_run PRIVATE FOXSDR_SLINT_EXE="$<TARGET_FILE:foxsdr-slint>")
add_dependencies(test_slint_screenlook_run foxsdr-slint)
add_test(NAME test_slint_screenlook_run COMMAND test_slint_screenlook_run)
set_tests_properties(test_slint_screenlook_run PROPERTIES LABELS "gui" FIXTURES_REQUIRED gui_desktop TIMEOUT 600)

# NOTHING MOVES THE RADIO BEHIND THE USER'S BACK (lane E18, testers on 0.99.117; src/slint/tests/drive_noretune_run.cpp): foxsdr-slint bounded on one scratch profile with the
# three PAGE PROBE plugins (tests/CMakeLists.txt: a page, a preset and a decoder each) in a plugins folder of its own. A window is opened: the GUI gate's label, hidden desktop.
add_executable(test_slint_noretune_run tests/drive_noretune_run.cpp)
target_compile_features(test_slint_noretune_run PRIVATE cxx_std_20)
target_link_libraries(test_slint_noretune_run PRIVATE cascade_engine)
target_include_directories(test_slint_noretune_run PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api")
target_compile_definitions(test_slint_noretune_run PRIVATE FOXSDR_SLINT_EXE="$<TARGET_FILE:foxsdr-slint>"
    FOXSDR_PAGE_PROBES_DIR="${CMAKE_BINARY_DIR}/tests/fixture_pages/$<CONFIG>")
add_dependencies(test_slint_noretune_run foxsdr-slint page_probe_a page_probe_b page_probe_c)
add_test(NAME test_slint_noretune_run COMMAND test_slint_noretune_run)
set_tests_properties(test_slint_noretune_run PROPERTIES LABELS "gui" FIXTURES_REQUIRED gui_desktop TIMEOUT 600)

# THE RETUNE DRIVE (2026-11-09, a tester's band switch; src/slint/tests/drive_retune_run.cpp): spawns foxsdr-slint bounded on a
# scratch profile with FOXSDR_SLINT_RETUNE_PROBE and reads its summary line - a zoomed picture follows a typed retune into another
# band at its width, and the mode follows the band plan, or stays when the Radio body's checkbox is off. A window is opened, so it
# carries the GUI gate's label (`gui`, run on the hidden desktop), never `slint`. Named outside the test_slint_*.cpp glob above on
# purpose: that glob builds render tests against the specimen sheets.
add_executable(test_slint_retune_run tests/drive_retune_run.cpp)
target_compile_features(test_slint_retune_run PRIVATE cxx_std_20)
target_link_libraries(test_slint_retune_run PRIVATE cascade_engine cascade_json)
target_include_directories(test_slint_retune_run PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api")
target_compile_definitions(test_slint_retune_run PRIVATE FOXSDR_SLINT_EXE="$<TARGET_FILE:foxsdr-slint>")
add_dependencies(test_slint_retune_run foxsdr-slint)
add_test(NAME test_slint_retune_run COMMAND test_slint_retune_run)
set_tests_properties(test_slint_retune_run PROPERTIES LABELS "gui" FIXTURES_REQUIRED gui_desktop TIMEOUT 300)

# THE HAND-OVER DRIVE (engine fixes 7; src/slint/tests/drive_handover_run.cpp): Legacy as a choice inside the new window, through the real programs on a scratch profile - the record
# seam in both directions, the settings lock let go before the launch, the remembered choice, the missing program, and one REAL hand-over each way (the second window comes up on the
# first one's settings). Windows are opened: the GUI gate's label, run on the hidden desktop. It needs the classic program beside the build, so it depends on it.
add_executable(test_slint_handover_run tests/drive_handover_run.cpp)
target_compile_features(test_slint_handover_run PRIVATE cxx_std_20)
target_link_libraries(test_slint_handover_run PRIVATE cascade_engine cascade_json)
target_include_directories(test_slint_handover_run PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api")
target_compile_definitions(test_slint_handover_run PRIVATE FOXSDR_SLINT_EXE="$<TARGET_FILE:foxsdr-slint>" FOXSDR_LEGACY_EXE="$<TARGET_FILE:cascade>")
add_dependencies(test_slint_handover_run foxsdr-slint cascade)
add_test(NAME test_slint_handover_run COMMAND test_slint_handover_run)
set_tests_properties(test_slint_handover_run PROPERTIES LABELS "gui" FIXTURES_REQUIRED gui_desktop TIMEOUT 600)

# THE START-UP GUARD'S RULES (0.99.118, first_frame_guard.hpp): which endings are started again, no loop, the mark, the renderer's choice, and main.cpp's order from its text. No
# window; built here because it links the engine library (core::isCrashLikeExitCode, tr()). Named without a specimen sheet, so tests/CMakeLists.txt's glob leaves it alone.
add_executable(test_slint_first_frame_guard tests/test_slint_first_frame_guard.cpp first_frame_guard.cpp)
target_compile_features(test_slint_first_frame_guard PRIVATE cxx_std_20)
target_link_libraries(test_slint_first_frame_guard PRIVATE cascade_engine)
target_include_directories(test_slint_first_frame_guard PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests")
target_compile_definitions(test_slint_first_frame_guard PRIVATE FOXSDR_SLINT_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME test_slint_first_frame_guard COMMAND test_slint_first_frame_guard)
set_tests_properties(test_slint_first_frame_guard PROPERTIES LABELS "slint" TIMEOUT 120)

# THE GRAPHICS-FAULT DRIVE (0.99.118, lane CF1; src/slint/tests/drive_gfx_fallback_run.cpp): a copy of foxsdr-slint in a scratch folder with the test's own opengl32.dll beside it - a
# driver that fails the OpenGL context as a field PC's did - through the whole chain: the fault, the one restart on the software renderer, the notice, and the end when that fails too.
# THE FAKE DRIVER IS BUILT INTO A FOLDER OF ITS OWN: an opengl32.dll beside any other executable of the build would replace the real one for it. Windows only (the guard is).
if(WIN32)
    add_library(foxsdr_fake_gl SHARED tests/fake_gl/fake_opengl32.cpp tests/fake_gl/fake_opengl32.def)
    set_target_properties(foxsdr_fake_gl PROPERTIES
        OUTPUT_NAME opengl32
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake_gl/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake_gl/$<CONFIG>"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake_gl/$<CONFIG>")
    add_executable(test_slint_gfx_fallback_run tests/drive_gfx_fallback_run.cpp)
    target_compile_features(test_slint_gfx_fallback_run PRIVATE cxx_std_20)
    target_include_directories(test_slint_gfx_fallback_run PRIVATE "${CMAKE_SOURCE_DIR}/tests")
    target_compile_definitions(test_slint_gfx_fallback_run PRIVATE FOXSDR_SLINT_EXE="$<TARGET_FILE:foxsdr-slint>" FOXSDR_FAKE_GL_DLL="$<TARGET_FILE:foxsdr_fake_gl>")
    add_dependencies(test_slint_gfx_fallback_run foxsdr-slint foxsdr_fake_gl)
    add_test(NAME test_slint_gfx_fallback_run COMMAND test_slint_gfx_fallback_run)
    set_tests_properties(test_slint_gfx_fallback_run PROPERTIES LABELS "gui" FIXTURES_REQUIRED gui_desktop TIMEOUT 300)
endif()

# The translation generator's own tests (tools/test_slint_po.py): temp-dir fixtures, nothing of the build tree. -I keeps the
# interpreter out of the current directory and the user's site-packages (the script is standard-library only).
if(Python3_Interpreter_FOUND)
    add_test(NAME test_slint_po COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/test_slint_po.py")
    set_tests_properties(test_slint_po PROPERTIES LABELS "slint" TIMEOUT 60)
    # The clip probe's source transform and the sweep's line parser (docs 6.62; tools/test_slint_clip_probe.py), the same way.
    add_test(NAME test_slint_clip_probe COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/test_slint_clip_probe.py")
    set_tests_properties(test_slint_clip_probe PROPERTIES LABELS "slint" TIMEOUT 60)
endif()

# NO TEST SENDS A REPORT OFF THIS COMPUTER (send-on lane): see cmake/NoOutsideReports.cmake.
cascade_forbid_outside_reports()

# THE WINDOW THREAD'S FREEZE WATCHDOG (lane SW1; src/slint/tests/drive_watchdog_run.cpp): spawns foxsdr-slint bounded on a scratch profile and reads what a
# held window thread, an ordinary run, a debugger, a stopped process and a slow GPU counter leave in the reports folder. A window is opened: label `gui`.
add_executable(test_slint_watchdog_run tests/drive_watchdog_run.cpp)
target_compile_features(test_slint_watchdog_run PRIVATE cxx_std_20)
target_link_libraries(test_slint_watchdog_run PRIVATE cascade_engine cascade_json)
target_include_directories(test_slint_watchdog_run PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api")
target_compile_definitions(test_slint_watchdog_run PRIVATE FOXSDR_SLINT_EXE="$<TARGET_FILE:foxsdr-slint>")
add_dependencies(test_slint_watchdog_run foxsdr-slint)
add_test(NAME test_slint_watchdog_run COMMAND test_slint_watchdog_run)
set_tests_properties(test_slint_watchdog_run PROPERTIES LABELS "gui" FIXTURES_REQUIRED gui_desktop TIMEOUT 600 SKIP_REGULAR_EXPRESSION "SKIP: test_slint_watchdog_run")

# ...and the watch itself on a window of the test's own, thresholds shortened (src/slint/tests/drive_window_watch.cpp): what it reports and, case by case, what it
# does not (a dialog, a link being opened, the window being sized, start-up, shutdown, a display change, minimised, Diagnostics off). Windows only.
add_executable(test_slint_window_watch tests/drive_window_watch.cpp window_watch.cpp ../gui/shell_open.cpp)
target_compile_features(test_slint_window_watch PRIVATE cxx_std_20)
target_link_libraries(test_slint_window_watch PRIVATE cascade_engine)
if(WIN32)
    target_link_libraries(test_slint_window_watch PRIVATE comctl32 ole32 shell32)
endif()
target_include_directories(test_slint_window_watch PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests")
add_test(NAME test_slint_window_watch COMMAND test_slint_window_watch)
set_tests_properties(test_slint_window_watch PROPERTIES LABELS "gui" FIXTURES_REQUIRED gui_desktop TIMEOUT 300 SKIP_REGULAR_EXPRESSION "SKIP: test_slint_window_watch")
