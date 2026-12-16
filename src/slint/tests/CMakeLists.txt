# The Slint front end's tests (docs/engine-stage4.md 6.36): headless renders of every component specimen and
# of the main screen, probed against the artboards, plus the host's own logic. They need ONLY the Slint SDK -
# not the engine - so this directory configures on its own as well as under the root build:
#
#   cmake -S src/slint/tests -B build-ui -G "Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH=C:/Users/steve/slint-cpp-1.18.1
#   cmake --build build-ui --config Release --target test_slint_theme
#   ctest --test-dir build-ui -C Release -L slint
#
# Every test here carries the ctest label `slint`. Under the root build they are registered only when
# CASCADE_BUILD_SLINT is ON and the SDK was found, so the normal build never sees them.
#
# Registration is by name, so several people can add tests without editing this file:
#   test_slint_<family>.cpp     renders ../ui/specimens/<family>_specimen.slint (skipped, with a note, until the
#                               specimen exists)
#   test_slint_main_screen.cpp  renders ../ui/main.slint
#   test_slint_host_*.cpp       the host's pure logic (../host_logic.cpp), no Slint
#   test_slint_house_rules.cpp  scans ../ui for the house rules (no colour literals outside the theme, ...)
cmake_minimum_required(VERSION 3.21)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(foxsdr-slint-tests CXX)
    find_package(Slint REQUIRED)
    enable_testing()
    include("${CMAKE_CURRENT_SOURCE_DIR}/../SlintDll.cmake")
endif()

set(FOXSDR_SLINT_UI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../ui")
set(FOXSDR_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../..")

# The harness: the headless platform, pixel probes and the PNG writer (stb_image_write, public domain, as vendored
# with GLFW). The repo's own CHECK macros come from tests/test_check.hpp.
add_library(slint_render_harness STATIC render_harness.cpp)
target_compile_features(slint_render_harness PUBLIC cxx_std_20)
target_link_libraries(slint_render_harness PUBLIC Slint::Slint)
target_include_directories(slint_render_harness PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FOXSDR_REPO_ROOT}/tests"
    "${FOXSDR_REPO_ROOT}/third_party/glfw/deps")

# A render test: one executable, one .slint entry file (its specimen sheet or the main screen), label `slint`.
function(foxsdr_slint_ui_test name slint_file)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE slint_render_harness)
    set_property(TARGET ${name} PROPERTY SLINT_EMBED_RESOURCES embed-files)   # fonts and icons inside the test binary, as in the product
    # The TRANSMIT page's test finds its controls by their accessible labels through the element tree (as the window's scripted input does), which is empty unless the
    # compiler emitted the element debug info (src/slint/CMakeLists.txt says why the variable is handed over).
    if(name STREQUAL "test_slint_setup_window" OR name STREQUAL "test_slint_spectrum" OR name STREQUAL "test_slint_main_screen" OR name STREQUAL "test_slint_transmit" OR name STREQUAL "test_slint_radio_pane" OR name STREQUAL "test_slint_radio_workspace" OR name STREQUAL "test_slint_radio_strip" OR name STREQUAL "test_slint_radio_bar" OR name STREQUAL "test_slint_map_page" OR name STREQUAL "test_slint_photo_card" OR name STREQUAL "test_slint_gps_chooser" OR name STREQUAL "test_slint_fitted_show" OR name STREQUAL "test_slint_vehicle" OR name STREQUAL "test_slint_decode_drawer" OR name STREQUAL "test_slint_longlist" OR name STREQUAL "test_slint_kpanel" OR name STREQUAL "test_slint_simple_view" OR name STREQUAL "test_slint_simple_waterfall" OR name STREQUAL "test_slint_marker_sheet" OR name STREQUAL "test_slint_tab_strip" OR name STREQUAL "test_slint_dab_face" OR name STREQUAL "test_slint_checkbox_follow" OR name STREQUAL "test_slint_map")
        set(SLINT_COMPILER_ENV_VARS SLINT_EMIT_DEBUG_INFO=1)
    endif()
    slint_target_sources(${name} "${slint_file}")
    unset(SLINT_COMPILER_ENV_VARS)
    foxsdr_slint_copy_dll(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES LABELS "slint")
endfunction()

# The interface-language lookup (src/core/i18n.cpp, the engine's own, with its compiled-in catalogues): the host's sentences go through
# cascade::i18n::tr(), which hands its argument back while English is in force, so the logic tests below keep comparing English.
# Built once as a library so the three host tests share one compile of the 35 MB catalogue header.
add_library(slint_i18n STATIC "${FOXSDR_REPO_ROOT}/src/core/i18n.cpp")
target_compile_features(slint_i18n PUBLIC cxx_std_20)
target_include_directories(slint_i18n PUBLIC "${FOXSDR_REPO_ROOT}/src")
target_include_directories(slint_i18n SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
if(MSVC)
    target_compile_options(slint_i18n PRIVATE /utf-8)
    target_compile_definitions(slint_i18n PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

# A logic test: no Slint at all - the host's pure functions, or a scan of the sources. Extra arguments after the
# name are more sources; FOXSDR_LOGIC_TEST_ARGS_<name> are its command-line arguments.
function(foxsdr_slint_logic_test name)
    add_executable(${name} ${name}.cpp ${ARGN})
    target_compile_features(${name} PRIVATE cxx_std_20)
    if(name MATCHES "^test_slint_host_")
        target_link_libraries(${name} PRIVATE slint_i18n)
    endif()
    target_include_directories(${name} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/.."
        "${FOXSDR_REPO_ROOT}/src"
        "${FOXSDR_REPO_ROOT}/tests"
        "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api"
        "${FOXSDR_REPO_ROOT}/third_party/imgui")   # header only: gui/scope_view.hpp includes imgui.h through gui/aircraft_icons.hpp (docs 6.57); nothing of ImGui is linked
    add_test(NAME ${name} COMMAND ${name} ${FOXSDR_LOGIC_TEST_ARGS_${name}})
    set_tests_properties(${name} PROPERTIES LABELS "slint")
endfunction()

set(FOXSDR_LOGIC_TEST_ARGS_test_slint_house_rules "${FOXSDR_SLINT_UI_DIR}")
set(FOXSDR_LOGIC_TEST_ARGS_test_slint_hc_palette "${FOXSDR_SLINT_UI_DIR}")
set(FOXSDR_LOGIC_TEST_ARGS_test_slint_themes_four "${FOXSDR_SLINT_UI_DIR}")
set(FOXSDR_LOGIC_TEST_ARGS_test_slint_tour_scan "${FOXSDR_SLINT_UI_DIR}")
# Vehicle mode (CV1c): its test also scans the sources, to hold that nothing about the notice is reported or logged.
set(FOXSDR_LOGIC_TEST_ARGS_test_slint_host_vehicle "${FOXSDR_REPO_ROOT}/src")
set(FOXSDR_LOGIC_TEST_ARGS_test_slint_host_strip "${FOXSDR_SLINT_UI_DIR}")   # lane E36: the page kinds the publisher builds are read from ../kit_publish.cpp beside the ui folder

file(GLOB _foxsdr_slint_test_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test_slint_*.cpp")
foreach(src ${_foxsdr_slint_test_sources})
    get_filename_component(name "${src}" NAME_WE)
    string(REGEX REPLACE "^test_slint_" "" family "${name}")
    if(family MATCHES "^host_")
        # test_slint_host_<x>.cpp compiles the host's logic and, when one exists, the kit unit of that name (the plugin kit,
        # docs 6.37): ../<x>_logic.cpp (kit_logic for host_kit) or ../<x>_compositor.cpp (map_compositor for host_map).
        string(REGEX REPLACE "^host_" "" unit "${family}")
        set(_extra "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../${unit}_logic.cpp")
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../${unit}_logic.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../${unit}_compositor.cpp")
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../${unit}_compositor.cpp")
        endif()
        if(unit STREQUAL "channels")
            # lane CH1: the padlock's rule and the help table, which the Channels control asks of the window.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../gaps_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../lanex_help.cpp")
        endif()
        if(unit STREQUAL "tour")
            # The first-launch tour's "a user with an existing profile never sees it" is asked of the REAL new-profile rule (core::sys::firstRunNeeded, the one main.cpp gives the tour).
            list(APPEND _extra "${FOXSDR_REPO_ROOT}/src/core/sys_first_run.cpp")
        endif()
        if(unit STREQUAL "system" OR unit STREQUAL "keydispatch")
            # The keyboard's dispatch (docs 6.56, ../key_dispatch.cpp) stands on the SYSTEM bank's key table, so both tests build the SYSTEM bank's logic with it.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../key_dispatch.cpp")
            # The window's look (docs 6.61, ../look_logic.cpp): the Display body's effects are read through the rules that apply them.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../look_logic.cpp")
            if(unit STREQUAL "keydispatch")
                list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../system_logic.cpp")
            endif()
            # The SYSTEM bank's logic (docs 6.39) quotes the core's pure units rather than copying them: the grants of the SIGNAL family's commands, the
            # country table, the feature-request and problem-report rules, the tester-code rules and the serial-port name rule. None of them includes ImGui.
            list(APPEND _extra
                "${CMAKE_CURRENT_SOURCE_DIR}/../signal_logic.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/countries.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/feature_request.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/problem_report.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/pasted_report.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/tester_usage.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/serial_port.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/plugin_repo_data.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/diag_log.cpp" "${FOXSDR_REPO_ROOT}/src/core/utf8_ansi.cpp"
                )
        endif()
        if(unit STREQUAL "tools")
            # The TOOLS bank's logic (docs 6.40) quotes the core's pure units: the SIGNAL family's commands and grants, the airport table (airband_data, with its compiled-in
            # 8 MB table), the frequency-list rules (freq_import: cleanImportPath) with the list manager and file reader they stand on, the markers' text rules, and
            # the module census that says why the radar scope would be empty.
            list(APPEND _extra
                "${CMAKE_CURRENT_SOURCE_DIR}/../signal_logic.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/airband_data.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/freq_import.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/freq_import_formats.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/freq_markers.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/freq_manager.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/file_read.cpp"
                "${FOXSDR_REPO_ROOT}/src/gui/module_census.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools_core_stubs.cpp")
        endif()
        if(unit STREQUAL "notices")
            # Plugins' notices (../notices_logic.cpp): pure; the site sentence of a legal notice names the site as the store does (plugin_repo_data).
            list(APPEND _extra "${FOXSDR_REPO_ROOT}/src/core/plugin_repo_data.cpp")
        endif()
        if(unit STREQUAL "extend")
            # The EXTEND bank's logic (phase 3, bank 4) quotes the core's pure units rather than copying them: the grants of the SIGNAL family's commands, the site-address validator and
            # labels (plugin_repo_data), the store's reasons (plugin_store_reasons: trStoredReason), with the add-all rule (add_all_plan.hpp), the first-open rule (store_first_open.hpp)
            # and the port range (server_ports.hpp) which are header-only. gui/plugin_store_view.cpp is NOT here: it draws with ImGui (extend_logic.hpp says what is mirrored).
            list(APPEND _extra
                "${CMAKE_CURRENT_SOURCE_DIR}/../signal_logic.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/plugin_repo_data.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/plugin_store_reasons.cpp")
        endif()
        if(unit STREQUAL "layouts")
            # One-click layouts (lane S1, ../layouts_prefs.cpp): the saved text lives in the 3D views' entry text (view3d_prefs, with scene3d) next to the workspace's (workspace_prefs).
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../layouts_prefs.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../view3d_prefs.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../workspace_prefs.cpp")
        endif()
        if(unit STREQUAL "extras")
            # The spectrum and waterfall extras of screen lane B (../spectrum_extras.cpp): the colour maps (core/colour_maps.hpp, header only), the line rate, the stamps, the peaks, A / B, SNR, tracker, history.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../spectrum_extras.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../export_logic.cpp")
        endif()
        if(unit STREQUAL "scope_analysis")
            # The scope analysis views of screen lane B (../scope_analysis.cpp): they paint with the demod scope's Canvas and read its feed, and draw their words with the export picture's 5 x 7 face.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../scope_analysis.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../scope_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../scope_compositor.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../spectrum_extras.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../export_logic.cpp")
        endif()
        if(unit STREQUAL "marks")
            # The names of plugin marks, decluttered (lane S1, ../mark_layout.cpp): pure.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../mark_layout.cpp")
        endif()
        if(unit STREQUAL "export")
            # The waterfall as a file (lane S1, ../export_logic.cpp): pure, and the repo's own PNG reader (stb_image) reads back what the encoder wrote.
            # (../export_logic.cpp is added by name above: the unit's own logic file)
            list(APPEND _extra "${FOXSDR_REPO_ROOT}/src/core/png_decode.cpp")
        endif()
        if(unit STREQUAL "mapj")
            # SCREEN LANE J (docs/multi-radio-records/screen-j.md): ../mapj_logic.cpp (added by name above) over the compositor it feeds (cells, grid, washed and thin trails).
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../map_compositor.cpp" "${FOXSDR_REPO_ROOT}/src/core/nmea.cpp")
        endif()
        if(unit STREQUAL "input")
            # The scripted input's parser and driver (docs 6.47): ../input_script.cpp, no Slint - the fake target in the test stands for the window.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../input_script.cpp")
        endif()
        if(unit STREQUAL "transmit")
            # The TRANSMIT page's logic (docs 6.58) quotes the classic's ImGui-free key rules rather than copying them: gui/transmit_page (the key's frame rules are inline in the header,
            # formatTxPower and txMeterFraction are the .cpp) and the mode table (dsp/modulator: the names and captions), with the SIGNAL family's commands and grants.
            list(APPEND _extra
                "${CMAKE_CURRENT_SOURCE_DIR}/../signal_logic.cpp"
                "${FOXSDR_REPO_ROOT}/src/gui/transmit_page.cpp"
                "${FOXSDR_REPO_ROOT}/src/dsp/modulator.cpp")
        endif()
        if(unit STREQUAL "radar")
            # The radar scope's painter draws with the demod scope's Canvas (scope_compositor.cpp), which paints the demod tube with scope_logic.cpp's state object.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../scope_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../scope_compositor.cpp")
        endif()
        if(unit STREQUAL "globe")
            # The globe views' rules (docs 6.65): globe_logic.cpp stands on the geometry (globe_scene.cpp, over the flat map's coastline rings in map_compositor.cpp) and the
            # planets (solar_ephemeris.cpp); nothing of Slint.
            list(APPEND _extra
                "${CMAKE_CURRENT_SOURCE_DIR}/../globe_scene.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../globe_draw.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../view3d_prefs.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../solar_ephemeris.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../map_compositor.cpp")
        endif()
        if(unit STREQUAL "glyphs")
            # The glyph coverage (docs 6.62): the CJK face chooser over the classic's scripts.cpp and its stb_truetype probe, against the catalogues the engine carries (slint_i18n) and the
            # typefaces the window embeds. Nothing of Slint.
            list(APPEND _extra
                "${CMAKE_CURRENT_SOURCE_DIR}/../cjk_fonts.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/scripts.cpp"
                "${FOXSDR_REPO_ROOT}/src/gui/font_probe.cpp")
        endif()
        if(unit STREQUAL "patch")
            # The PATCH page's logic (phase 3, the patch allowance) quotes the core's pure units rather than copying them: the grants of the SIGNAL family's commands, the airport table
            # (airband_data, for the tower blueprints), the presets' rules (patch_presets with the diagnostic log it reports a dropped entry to). patch_graph, patch_io, patch_plan,
            # patch_draft, patch_blueprints, patch_quickstart, patch_devices, patch_device_label, freq_converter and gui/patch_view_math.hpp are header-only and pure
            # (no imgui.h). patch_quick.cpp is the page's Quick Start half.
            list(APPEND _extra
                "${CMAKE_CURRENT_SOURCE_DIR}/../patch_quick.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../signal_logic.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/airband_data.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/patch_presets.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/diag_log.cpp" "${FOXSDR_REPO_ROOT}/src/core/utf8_ansi.cpp")
        endif()
        if(unit STREQUAL "patchfaces")
            # The PATCH page's Spectrum and Map faces (docs/multi-radio-records/patch-faces.md): ../patch_faces.cpp over the compositor it projects through, the kit's fitView and the receiver's painters
            # (host_logic.cpp, already in the list). patch_logic.hpp is quoted for its types only; no engine, no Slint.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../patch_faces.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../map_compositor.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../kit_logic.cpp")
        endif()
        if(unit STREQUAL "plugin_menus")
            # THE PLUGIN MENUS' TWO MODES (0.99.119): ../plugin_menus_logic.cpp (found above) over the kit's rows and the "land on" rule.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../kit_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../land_logic.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/plugin_run.cpp" "${FOXSDR_REPO_ROOT}/src/core/user_presets.cpp")
        endif()
        if(unit STREQUAL "mode_switch")
            # THE MODE CONTROL'S RULES (0.99.121, lane MS1): ../mode_switch_host.hpp over core/window_mode.cpp (the words and the plans) and lane SV1's own view switch (the Session of
            # ../simple_view_logic.cpp, so Simple <-> Standard is proved through the code that really switches), with what that file stands on.
            list(APPEND _extra "${FOXSDR_REPO_ROOT}/src/core/window_mode.cpp" "${FOXSDR_REPO_ROOT}/src/core/window_mode_store.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../simple_view_logic.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../kit_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../plugin_menus_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../land_logic.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/plugin_run.cpp" "${FOXSDR_REPO_ROOT}/src/core/user_presets.cpp" "${FOXSDR_REPO_ROOT}/src/core/first_sound.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/signal_judge.cpp")   # first_sound.cpp's any-signal look (lane NS1) is signal_judge.cpp: a merge consequence of NS1 + MS1/SV1 (INT3)
        endif()
        if(unit STREQUAL "simple_waterfall")
            # THE SIMPLE VIEW'S WATERFALL (0.99.122, lane WF1): ../simple_waterfall_logic.cpp (found above) over the first-run look's FM band and judge (core/first_sound.cpp).
            list(APPEND _extra "${FOXSDR_REPO_ROOT}/src/core/first_sound.cpp" "${FOXSDR_REPO_ROOT}/src/core/signal_judge.cpp")
        endif()
        if(unit STREQUAL "dab_face")
            # THE LCD RADIO OF THE SIMPLE VIEW (0.99.122, lane LR1): ../dab_face_logic.cpp (found above) over the kit's presets ("is the receiver on it").
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../kit_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/plugin_run.cpp" "${FOXSDR_REPO_ROOT}/src/core/user_presets.cpp")
        endif()
        if(unit STREQUAL "simple_view")
            # THE SIMPLE VIEW'S PURE RULES (0.99.121, lane SV1): ../simple_view_logic.cpp (found above) over the kit's rows, the plugin menus' sections and the first-run FM look's judge
            # (core/first_sound.cpp: scoreFrame), which it calls and never changes.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../kit_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../plugin_menus_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../land_logic.cpp"
                "${FOXSDR_REPO_ROOT}/src/core/plugin_run.cpp" "${FOXSDR_REPO_ROOT}/src/core/user_presets.cpp" "${FOXSDR_REPO_ROOT}/src/core/first_sound.cpp" "${FOXSDR_REPO_ROOT}/src/core/signal_judge.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/../view3d_prefs.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp")
        endif()
        if(unit STREQUAL "kit" OR unit STREQUAL "patchfaces" OR unit STREQUAL "strip")   # (strip: lane E36's unit also compiles kit_logic.cpp, which now holds E18's anyPluginCanRun)
            # kit_logic.cpp names which plugins have something to start (the running-plugins strip, lane E18) by the engine's own rule: core/plugin_run.cpp, over the run id of core/user_presets.cpp.
            list(APPEND _extra "${FOXSDR_REPO_ROOT}/src/core/plugin_run.cpp" "${FOXSDR_REPO_ROOT}/src/core/user_presets.cpp")
        endif()
        if(unit STREQUAL "strip")
            # THE PLUGIN STATUS STRIP (lane E36): ../strip_logic.cpp (found above) over the kit's row and list reader.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../kit_logic.cpp")
        endif()
        if(unit STREQUAL "perf3d")
            # the frame time of every 3D view (docs 6.64) runs every view's painter
            foreach(_v waterfall radar tunnel survey sonde)
                list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../${_v}3d_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../${_v}3d_compositor.cpp")
            endforeach()
        endif()
        if(unit STREQUAL "panewf3d")
            # THE RADIO PANES' 3D SURFACE (0.99.118 fix, ../panewf3d_logic.cpp found above) runs the waterfall surface's logic and painter, once per pane
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../waterfall3d_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../waterfall3d_compositor.cpp")
        endif()
        if(unit MATCHES "3d$")
            # THE 3D VIEWS (docs 6.64): test_slint_host_<view>3d.cpp and test_slint_host_view3d.cpp compile the shared renderer and the remembered-view text with the view's own
            # <view>3d_logic.cpp / <view>3d_compositor.cpp (found above). The renderer's ramps quote host_logic's heat(), which is already in the list.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../view3d_prefs.cpp")
        endif()
        if(unit STREQUAL "bandpalette")
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../bandplan_palette.cpp")
        endif()
        if(unit STREQUAL "sdrplaydiag")
            # The SDRplay diagnostic's dialog (window-gaps-2, ../sdrplaydiag_logic.cpp, added by name above) and the pointer ledger's line (../pointer_ledger.cpp); the probe's child is NOT linked: a stand-in stands for it.
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../pointer_ledger.cpp" "${FOXSDR_REPO_ROOT}/src/core/diag_log.cpp" "${FOXSDR_REPO_ROOT}/src/core/utf8_ansi.cpp")
        endif()
        if(unit STREQUAL "toneout")
            # The access lane's test tone (../lanek_audio.cpp): ALSA on Linux (the test writes its own ALSA configuration, a file over a null sink), the waveOut mapper on Windows (never opened by a test).
            list(APPEND _extra "${CMAKE_CURRENT_SOURCE_DIR}/../lanek_audio.cpp")
        endif()
        foxsdr_slint_logic_test(${name} ${_extra})
        if(unit STREQUAL "toneout" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
            find_package(ALSA REQUIRED)
            target_link_libraries(${name} PRIVATE ALSA::ALSA)
        endif()
        if(unit STREQUAL "export")
            target_include_directories(${name} PRIVATE "${FOXSDR_REPO_ROOT}/third_party")   # core/png_decode.cpp includes "stb/stb_image.h"
        endif()
        if(unit STREQUAL "glyphs")
            target_include_directories(${name} PRIVATE "${FOXSDR_REPO_ROOT}/third_party/imgui")
            target_compile_definitions(${name} PRIVATE FOXSDR_GLYPH_FONT_DIR="${FOXSDR_REPO_ROOT}/third_party/fonts")
        endif()
        if(unit STREQUAL "vehicle")
            target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
            if(MSVC)
                target_compile_options(${name} PRIVATE /utf-8)
                target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
            endif()
        endif()
        if(unit STREQUAL "tools")
            target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
            if(MSVC)
                target_compile_options(${name} PRIVATE /utf-8)
                target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
            endif()
        endif()
        if(unit STREQUAL "patch")
            target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
            if(MSVC)
                target_compile_options(${name} PRIVATE /utf-8)
                target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
            endif()
        endif()
        if(unit STREQUAL "extend")
            target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
            if(MSVC)
                target_compile_options(${name} PRIVATE /utf-8)
                target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
            endif()
        endif()
        if(unit STREQUAL "system" OR unit STREQUAL "keydispatch")
            target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
            if(MSVC)
                target_compile_options(${name} PRIVATE /utf-8)
                target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
            endif()
            if(WIN32)
                target_link_libraries(${name} PRIVATE winhttp)
            endif()
        endif()
    elseif(family STREQUAL "globe_scene")
        # The globe views' geometry (docs 6.65, ../globe_scene.cpp): pure maths over the flat map's coastline rings (../map_compositor.cpp), no Slint.
        foxsdr_slint_logic_test(${name} "${CMAKE_CURRENT_SOURCE_DIR}/../globe_scene.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../map_compositor.cpp")
    elseif(family STREQUAL "scene3d")
        # THE SHARED 3D SCENE FRAMEWORK (docs 6.64): the CPU renderer, headless. Its colour ramps quote host_logic's heat(), which speaks through i18n.
        foxsdr_slint_logic_test(${name} "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp")
        target_link_libraries(${name} PRIVATE slint_i18n)
    elseif(family STREQUAL "simple_waterfall")
        # THE SIMPLE VIEW'S WATERFALL on the screen (0.99.122, lane WF1): the component's specimen, the real publisher (simple_waterfall_publish.hpp), its rules and the Standard view's row renderer.
        foxsdr_slint_ui_test(${name} "${FOXSDR_SLINT_UI_DIR}/specimens/simple_waterfall_specimen.slint")
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../simple_waterfall_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp"
            "${FOXSDR_REPO_ROOT}/src/core/first_sound.cpp" "${FOXSDR_REPO_ROOT}/src/core/signal_judge.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_link_libraries(${name} PRIVATE slint_i18n cascade_engine)   # the engine library, for the diag_log that ../safe_text.hpp writes to (as test_slint_longlist does)
    elseif(family STREQUAL "dab_face")
        # THE LCD RADIO OF THE SIMPLE VIEW (0.99.122, lane LR1): the whole Simple view with face 6 on its specimen, fed by the face's own rules.
        foxsdr_slint_ui_test(${name} "${FOXSDR_SLINT_UI_DIR}/specimens/dab_face_specimen.slint")
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../dab_face_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../kit_logic.cpp"
            "${FOXSDR_REPO_ROOT}/src/core/plugin_run.cpp" "${FOXSDR_REPO_ROOT}/src/core/user_presets.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api" "${FOXSDR_REPO_ROOT}/third_party/imgui")
        target_link_libraries(${name} PRIVATE slint_i18n)
    elseif(family STREQUAL "scene3d_well")
        # The 3D well in a window (docs 6.64): the specimen sheet is the Slint half, the renderer and its adapter (scene3d_slint.hpp) the C++ half.
        foxsdr_slint_ui_test(${name} "${FOXSDR_SLINT_UI_DIR}/specimens/scene3d_well_specimen.slint")
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_link_libraries(${name} PRIVATE slint_i18n)
    elseif(family STREQUAL "house_rules" OR family STREQUAL "hc_palette" OR family STREQUAL "themes_four" OR family STREQUAL "tour_scan")
        foxsdr_slint_logic_test(${name})
    elseif(family STREQUAL "main_screen")
        foxsdr_slint_ui_test(${name} "${FOXSDR_SLINT_UI_DIR}/main.slint")
        # The first-launch tour's eight anchors on the real window (design G4) are in the SAME program: two targets of one directory cannot both compile main.slint (each would own the
        # generated main.h, and CMake refuses the second rule), and one compile of it is minutes enough. `test_slint_tour_main` is this program's second run.
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tour_main_checks.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../tour_publish.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../tour_logic.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_test(NAME test_slint_tour_main COMMAND ${name} --tour-anchors)
        set_tests_properties(test_slint_tour_main PROPERTIES LABELS "slint")
        # LANE D1 (0.99.118 fixes): the status bar's two notes ("Sound muted by", "Retuned for") and the receiver strip with several radios, on the real window, in this same program
        # (main.slint can be compiled once here). The strip run reads the German and French words, so the program bundles those two catalogues under its own name
        # (tools/slint-po.py, as src/slint/CMakeLists.txt does for the product) and the element debug info is on (the checks find the blocks by their ids and the keys by their labels).
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/main_notes_checks.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/main_slow_checks.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/main_pressure_checks.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/main_mode_checks.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/main_simple_checks.cpp")   # and the slow-radio strip (--slow, 0.99.119) and the "computer is short" offer (--pressure, lane TB1)
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            set(_d1_lang_dir "${CMAKE_CURRENT_BINARY_DIR}/d1-lang")
            set(_d1_po_dir "${CMAKE_CURRENT_BINARY_DIR}/d1-translations")
            set(_d1_po_stamp "${_d1_po_dir}/translations.stamp")
            file(GLOB _d1_catalogues CONFIGURE_DEPENDS "${FOXSDR_REPO_ROOT}/resources/lang/*.json")   # ALL the catalogues (lane VL1, 0.99.120): the strip run sweeps every language
            file(COPY ${_d1_catalogues} DESTINATION "${_d1_lang_dir}")
            file(GLOB_RECURSE _d1_ui_files CONFIGURE_DEPENDS "${FOXSDR_SLINT_UI_DIR}/*.slint")
            list(FILTER _d1_ui_files EXCLUDE REGEX "/ui/specimens/")
            add_custom_command(
                OUTPUT "${_d1_po_stamp}"
                COMMAND "${Python3_EXECUTABLE}" "${FOXSDR_REPO_ROOT}/tools/slint-po.py" "${FOXSDR_SLINT_UI_DIR}" "${_d1_lang_dir}" "${_d1_po_dir}" --domain ${name} --stamp "${_d1_po_stamp}" --quiet
                DEPENDS "${FOXSDR_REPO_ROOT}/tools/slint-po.py" ${_d1_catalogues} ${_d1_ui_files}
                COMMENT "${name}: every language's words for the strip checks"
                VERBATIM)
            add_custom_target(${name}-translations DEPENDS "${_d1_po_stamp}")
            add_dependencies(${name} ${name}-translations)
            set_property(TARGET ${name} PROPERTY SLINT_BUNDLE_TRANSLATIONS "${_d1_po_dir}")
            set_property(TARGET ${name} PROPERTY SLINT_NO_DEFAULT_TRANSLATION_CONTEXT ON)
            add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/main.h" APPEND DEPENDS "${_d1_po_stamp}")
        endif()
        add_test(NAME test_slint_main_notes COMMAND ${name} --notes)
        add_test(NAME test_slint_main_strip COMMAND ${name} --strip)
        add_test(NAME test_slint_main_slow COMMAND ${name} --slow)
        add_test(NAME test_slint_main_pressure COMMAND ${name} --pressure)
        add_test(NAME test_slint_main_mode COMMAND ${name} --mode)   # the mode control at the top left (0.99.121, lane MS1)
        # the pictures of the Simple view use its own rules (the short list, the names) over a made-up full set of plugins
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../simple_view_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../kit_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../plugin_menus_logic.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/../land_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/plugin_run.cpp" "${FOXSDR_REPO_ROOT}/src/core/user_presets.cpp" "${FOXSDR_REPO_ROOT}/src/core/first_sound.cpp"
            "${FOXSDR_REPO_ROOT}/src/core/signal_judge.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../view3d_prefs.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp")
        target_include_directories(${name} PRIVATE "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api" "${FOXSDR_REPO_ROOT}/third_party/imgui")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        target_link_libraries(${name} PRIVATE slint_i18n)
        add_test(NAME test_slint_main_simple COMMAND ${name} --simple)   # the Simple view on the real window (0.99.122, lane SV2)
        set_tests_properties(test_slint_main_notes test_slint_main_strip test_slint_main_slow test_slint_main_pressure test_slint_main_mode test_slint_main_simple PROPERTIES LABELS "slint" TIMEOUT 600)
        set_tests_properties(test_slint_main_strip PROPERTIES TIMEOUT 1800)   # all 34 languages: 377 s measured on a capped, busy PC (lane VL1, 0.99.120)
    elseif(family STREQUAL "cjk")
        # The CJK glyphs of the window (docs 6.62): the specimen's one line of text rendered per character, once per language (the registered faces accumulate in a process, so each
        # language is its own run). The unit chooses the system faces exactly as main.cpp does (cjk_fonts.cpp over the classic's scripts.cpp and the stb_truetype probe).
        add_executable(${name} ${name}.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../cjk_fonts.cpp" "${FOXSDR_REPO_ROOT}/src/core/scripts.cpp" "${FOXSDR_REPO_ROOT}/src/gui/font_probe.cpp" "${FOXSDR_REPO_ROOT}/src/core/utf8_ansi.cpp")
        target_link_libraries(${name} PRIVATE slint_render_harness slint_i18n)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/imgui")
        set_property(TARGET ${name} PROPERTY SLINT_EMBED_RESOURCES embed-files)
        slint_target_sources(${name} "${FOXSDR_SLINT_UI_DIR}/specimens/${family}_specimen.slint")
        foxsdr_slint_copy_dll(${name})
        foreach(lang ja ko zh-CN zh-TW)
            add_test(NAME ${name}_${lang} COMMAND ${name} ${lang})
            set_tests_properties(${name}_${lang} PROPERTIES LABELS "slint")
        endforeach()
    elseif(family STREQUAL "radio_mix_host")
        # The strip, audio mix, status chips and Add-a-radio card (docs/multi-radio-records/screen-s4.md, ../radio_mix_logic.cpp): it stands on the workspace's logic (EngineReads, the page sizes), and a RadioView owns Slint pixel buffers.
        add_executable(${name} ${name}.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../workspace_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../radio_mix_logic.cpp")
        target_link_libraries(${name} PRIVATE slint_render_harness slint_i18n)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        foxsdr_slint_copy_dll(${name})
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "radio_link_host")
        # Link tuning, the saved layout and the page keys (docs/multi-radio-records/screen-s5.md): link_logic, workspace_prefs (over the 3D views' text, view3d_prefs + scene3d) and the workspace's logic.
        add_executable(${name} ${name}.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../workspace_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../radio_mix_logic.cpp"
                       "${CMAKE_CURRENT_SOURCE_DIR}/../link_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../workspace_prefs.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../view3d_prefs.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp")
        target_link_libraries(${name} PRIVATE slint_render_harness slint_i18n)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        foxsdr_slint_copy_dll(${name})
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "gaps_prefs_host")
        # The digit grouping and the frequency lock in the workspace entry of the window half (docs/multi-radio-records/slint-gaps.md): workspace_prefs over the 3D views' text (view3d_prefs + scene3d).
        add_executable(${name} ${name}.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../workspace_prefs.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../view3d_prefs.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../scene3d.cpp")
        target_link_libraries(${name} PRIVATE slint_render_harness slint_i18n)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        foxsdr_slint_copy_dll(${name})
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "lanec_host")
        # SCREEN LANE C (docs/multi-radio-records/screen-c.md): ../lanec_logic.cpp over the key table (system_logic and the core units it quotes, as test_slint_host_keydispatch has them) and the airband channel names.
        set(_lc "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lc}/host_logic.cpp" "${_lc}/lanec_logic.cpp" "${_lc}/system_logic.cpp" "${_lc}/signal_logic.cpp" "${_lc}/key_dispatch.cpp" "${_lc}/look_logic.cpp"
                       "${FOXSDR_REPO_ROOT}/src/core/airband_data.cpp" "${FOXSDR_REPO_ROOT}/src/core/countries.cpp" "${FOXSDR_REPO_ROOT}/src/core/feature_request.cpp" "${FOXSDR_REPO_ROOT}/src/core/problem_report.cpp"
                       "${FOXSDR_REPO_ROOT}/src/core/pasted_report.cpp" "${FOXSDR_REPO_ROOT}/src/core/tester_usage.cpp" "${FOXSDR_REPO_ROOT}/src/core/serial_port.cpp" "${FOXSDR_REPO_ROOT}/src/core/plugin_repo_data.cpp"
                       "${FOXSDR_REPO_ROOT}/src/core/diag_log.cpp" "${FOXSDR_REPO_ROOT}/src/core/utf8_ansi.cpp" )
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lc}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api" "${FOXSDR_REPO_ROOT}/third_party/imgui")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        if(WIN32)
            target_link_libraries(${name} PRIVATE winhttp)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "lanek_host")
        # SCREEN LANE K (docs/multi-radio-records/screen-k.md): ../lanek_logic.cpp (the rows, the record, the settings keeper) over the sysmodels lane's bundle, profile, reset and hash models.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "lanek_spectrum_host")
        # SCREEN LANE K: ../lanek_spectrum.cpp (the detector reduction, the limit mask lines, the cursors) over the header-only models of the rfmon, dspmodels and sigmeas lanes.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/lanek_spectrum.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "setup_logic")
        # THE PLUGIN SETUP WALKTHROUGH (docs/setup-walkthrough.md): ../setup_logic.cpp (the four steps' rows) over the guide table (core/plugin_setup) and lane K's row builders.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/setup_logic.cpp" "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/plugin_setup.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "net_radio_setup_logic")
        # THE SETUP SCREEN OF A RADIO FOUND ON THE LOCAL NETWORK (lane F2 of 0.99.118): ../net_radio_setup_logic.cpp (the rows, the id Open sends) over lane K's row builders.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/net_radio_setup_logic.cpp" "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "lanel_host")
        # SCREEN LANE L (docs/multi-radio-records/screen-l.md): ../lanel_logic.cpp (typed fields, the engine operations' JSON texts, the readers, the needed-libraries panel) over lane K's row builders (../lanek_logic.cpp and the sysmodels models it stands on).
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/lanel_logic.cpp" "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "window_guard")
        # THE WINDOW GUARD (docs/multi-radio-records/outside-resize.md): ../window_guard_win.cpp over a real, never-shown window (run on the hidden desktop).
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/window_guard_win.cpp")
        if(WIN32)
            target_link_libraries(${name} PRIVATE user32 comctl32)
        endif()
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "gaps1_host")
        # WINDOW GAPS LANE 1 (docs/multi-radio-records/window-gaps-1.md): ../gaps1_logic.cpp, the diagnostics offer, the tester link prompt and the plugin fault cards (pure).
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/gaps1_logic.cpp" "${_lk}/sysmenu_win.cpp" "${_lk}/gaps_win.cpp" "${_lk}/desk_logic.cpp" "${_lk}/../gui/shell_open.cpp")
        if(WIN32)
            target_link_libraries(${name} PRIVATE ole32 shell32 user32)
        endif()
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "lanem_host")
        # SCREEN LANE M (docs/multi-radio-records/screen-m.md): ../lanem_logic.cpp (the typed fields and texts of the second passes' operations) over lane L's typed-field rules (../lanel_logic.cpp) and lane K's row builders.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/lanem_logic.cpp" "${_lk}/lanel_logic.cpp" "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "s1_host")
        # SCREEN LANE S1, wave 8 (docs/multi-radio-records/screen-s1-signal.md): ../s1_logic.cpp (the meter's words, the passband presets, the tone squelch's lists, the equaliser and notch rules) over lane L's typed-field rules (../lanel_logic.cpp) and lane K's row builders.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/s1_logic.cpp" "${_lk}/lanel_logic.cpp" "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "lanes2_host")
        # SCREEN LANE S2 (docs/multi-radio-records/screen-s2.md): ../lanes2_logic.cpp (the spectrum, zoom, autosave, log, band and VFO rules) over lane L's typed-field rules (../lanel_logic.cpp) and lane K's row builders.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/lanes2_logic.cpp" "${_lk}/lanel_logic.cpp" "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "s4_host")
        # SCREEN LANE S4 (docs/multi-radio-records/screen-s4-wave8.md): ../s4_logic.cpp, the pure rules of the scanner's saved hits, the TCI / UDP audio texts and the keyword line.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/s4_logic.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "s5_host" OR family STREQUAL "s5b_host")
        # SCREEN LANE S5 (docs/multi-radio-records/screen-s5-sources.md): ../s5_logic.cpp and ../s5_rows.cpp (the rows, over injected facts and commands) over lane L's typed-field rules and lane K's row builders.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/s5_logic.cpp" "${_lk}/s5_rows.cpp" "${_lk}/s5b_logic.cpp" "${_lk}/s5b_rows.cpp" "${_lk}/lanel_logic.cpp" "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "s4b_host")
        # SCREEN LANE S4b (docs/multi-radio-records/screen-s4b.md): ../s4b_logic.cpp, the pure rules of the locked-out frequencies and the output controls.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/s4b_logic.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "lanes3_host")
        # SCREEN LANE S3 (docs/multi-radio-records/screen-s3-recplay.md): ../lanes3_logic.cpp over lane L's typed-field rules (../lanel_logic.cpp) and lane K's row builders.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/lanes3_logic.cpp" "${_lk}/lanel_logic.cpp" "${_lk}/lanek_logic.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_bundle.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_profiles.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_reset.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_hash.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_manifest_sig.cpp" "${FOXSDR_REPO_ROOT}/src/core/sys_ed25519.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "lanex_host")
        # LANE X (docs/multi-radio-records/lane-x.md): ../lanex_help.cpp (the help topics and the search) and ../lanex_bench.cpp (the speed test's job), pure, over the string tables.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/lanex_help.cpp" "${_lk}/lanex_bench.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "find_table")
        # The words Ctrl+K and the Help search share (../find_table.cpp), pure, over the string tables. Its last part reads the window's own source: a section or a heading with no row fails.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/find_table.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE slint_i18n)
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name} "${FOXSDR_REPO_ROOT}/src")
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "tester_host")
        # LANE X, WG2-1492: ../tester_host.cpp (the Slint host's tester usage recorder) over the core's recorder and report (tester_usage_session.cpp), with no engine.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/tester_host.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        # the core's recorder, report, telemetry and version live in the engine library (they pull in the crash uploader and the health ledger): link it instead of listing its parts
        if(TARGET cascade_engine)
            target_link_libraries(${name} PRIVATE cascade_engine)
        endif()
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "knob_host")
        # LANE X, G5-16: ../knob_host.cpp (the consumer of the knob layer) over src/input's mapper and event queue, with made-up controllers: nothing is opened.
        set(_lk "${CMAKE_CURRENT_SOURCE_DIR}/..")
        add_executable(${name} ${name}.cpp "${_lk}/knob_host.cpp")
        target_compile_features(${name} PRIVATE cxx_std_20)
        target_link_libraries(${name} PRIVATE cascade_input)   # defined at the end of the root CMakeLists.txt: resolved by name when the project is generated
        target_include_directories(${name} PRIVATE "${_lk}" "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        if(MSVC)
            target_compile_options(${name} PRIVATE /utf-8)
            target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "workspace_host")
        # The radio workspace's host logic (docs/multi-radio-records/screen-s3.md, S3, ../workspace_logic.cpp) and the test seam's made-up radios (../workspace_testseam.cpp): no window, but a RadioView owns Slint pixel buffers.
        add_executable(${name} ${name}.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../workspace_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../workspace_testseam.cpp")
        target_link_libraries(${name} PRIVATE slint_render_harness slint_i18n)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        foxsdr_slint_copy_dll(${name})
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "safe_text")
        # The text boundary (../safe_text.hpp, 0.99.112 crash groups 6CCFD0C0E58FC30C and 104F425230C2A742): a real slint::SharedString, in a child process of its own for the abort.
        add_executable(${name} ${name}.cpp)
        target_link_libraries(${name} PRIVATE slint_render_harness cascade_engine)   # the engine library, for the real diag_log.cpp (defined in the root CMakeLists.txt: resolved by name at generation)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        foxsdr_slint_copy_dll(${name})
        add_test(NAME ${name} COMMAND ${name} "${CMAKE_CURRENT_SOURCE_DIR}/..")
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "radio_view")
        # The host's per-radio struct (docs/multi-radio-records/screen-s1-s2.md, S1, ../radio_view.hpp): header-only, but it owns Slint pixel buffers, so it links Slint (no .slint file).
        add_executable(${name} ${name}.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp")
        target_link_libraries(${name} PRIVATE slint_render_harness slint_i18n)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        foxsdr_slint_copy_dll(${name})
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES LABELS "slint")
    elseif(family STREQUAL "longlist")
        # The scripted input against a long dropdown (0.99.119): the product's own Source body on its specimen sheet, driven by the real ../input_script.cpp and ../input_target.hpp.
        foxsdr_slint_ui_test(${name} "${FOXSDR_SLINT_UI_DIR}/specimens/${family}_specimen.slint")
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../input_script.cpp")
        target_link_libraries(${name} PRIVATE cascade_engine)   # the engine library, for the diag_log that ../safe_text.hpp writes to (as test_slint_safe_text does)
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
    elseif(family STREQUAL "setup_window")
        # THE FIRST-RUN SETUP WINDOW (0.99.121, lane SW1): ui/setup_window.slint drawn from the real core/setup_host over stand-in radios; saves a PNG of every screen (FOXSDR_SETUP_PICTURES).
        foxsdr_slint_ui_test(${name} "${FOXSDR_SLINT_UI_DIR}/setup_window.slint")
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../setup_win_publish.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
        target_compile_definitions(${name} PRIVATE CASCADE_SOURCE_ROOT="${FOXSDR_REPO_ROOT}")
        target_link_libraries(${name} PRIVATE cascade_engine)
    elseif(family STREQUAL "setup_hooks")
        # THE FIRST-RUN SETUP'S REAL RADIO HOOKS (0.99.121, lane SW1): the listen joined to NS1's judge, over a stand-in engine (../setup_win_hooks.cpp); no window.
        foxsdr_slint_logic_test(${name} "${CMAKE_CURRENT_SOURCE_DIR}/../setup_win_hooks.cpp")
        target_link_libraries(${name} PRIVATE cascade_engine)
        target_include_directories(${name} SYSTEM PRIVATE "${FOXSDR_REPO_ROOT}/third_party/nlohmann_json/include")
    elseif(family STREQUAL "object_faces")
        # The object faces on their specimen sheet (0.99.121, lane OB1): the Slint half is ../ui/object_faces.slint and instruments.slint, the C++ half is what the host feeds them (../object_faces_logic.cpp).
        foxsdr_slint_ui_test(${name} "${FOXSDR_SLINT_UI_DIR}/specimens/${family}_specimen.slint")
        target_sources(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../object_faces_logic.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
        # GERMAN-FIT: the product's own bundled translations (the same tools/slint-po.py over ../ui and resources/lang) are compiled into this test, so the sheet can be drawn in German
        # (slint::select_bundled_translation("de")): the faces' labels are measured in the words the 33 catalogues really hold, not in English.
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            set(of_po_dir "${CMAKE_CURRENT_BINARY_DIR}/translations-object-faces")
            set(of_po_stamp "${of_po_dir}/translations.stamp")
            file(GLOB of_catalogues CONFIGURE_DEPENDS "${FOXSDR_REPO_ROOT}/resources/lang/*.json")
            file(GLOB_RECURSE of_ui_files CONFIGURE_DEPENDS "${FOXSDR_SLINT_UI_DIR}/*.slint")
            list(FILTER of_ui_files EXCLUDE REGEX "/specimens/")
            add_custom_command(OUTPUT "${of_po_stamp}"
                COMMAND "${Python3_EXECUTABLE}" "${FOXSDR_REPO_ROOT}/tools/slint-po.py" "${FOXSDR_SLINT_UI_DIR}" "${FOXSDR_REPO_ROOT}/resources/lang" "${of_po_dir}" --stamp "${of_po_stamp}" --quiet
                DEPENDS "${FOXSDR_REPO_ROOT}/tools/slint-po.py" ${of_catalogues} ${of_ui_files}
                COMMENT "${name}: translations from resources/lang" VERBATIM)
            add_custom_target(${name}-translations DEPENDS "${of_po_stamp}")
            add_dependencies(${name} ${name}-translations)
            set_property(TARGET ${name} PROPERTY SLINT_BUNDLE_TRANSLATIONS "${of_po_dir}")
            set_property(TARGET ${name} PROPERTY SLINT_TRANSLATION_DOMAIN "foxsdr-slint")
            set_property(TARGET ${name} PROPERTY SLINT_NO_DEFAULT_TRANSLATION_CONTEXT ON)
            target_compile_definitions(${name} PRIVATE FOXSDR_OB1_TRANSLATIONS=1)
        endif()
    elseif(family STREQUAL "setup_auto")
        # RADIO SETUP opening by itself when no usable radio is found (../setup_auto.hpp): the rule and its small file, header only, no Slint.
        foxsdr_slint_logic_test(${name})
    elseif(EXISTS "${FOXSDR_SLINT_UI_DIR}/specimens/${family}_specimen.slint")
        foxsdr_slint_ui_test(${name} "${FOXSDR_SLINT_UI_DIR}/specimens/${family}_specimen.slint")
    else()
        message(STATUS "foxsdr-slint tests: ${name} has no specimens/${family}_specimen.slint yet - not registered")
    endif()
    # The map page's toolbar and the Markers sheet's keys are measured in other languages too (0.99.122): the product's own bundled translations, built as for the object faces above.
    if((name STREQUAL "test_slint_map_page" OR name STREQUAL "test_slint_marker_sheet" OR name STREQUAL "test_slint_tab_strip") AND TARGET ${name})
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            set(mp_po_dir "${CMAKE_CURRENT_BINARY_DIR}/translations-map-page")
            set(mp_po_stamp "${mp_po_dir}/translations.stamp")
            file(GLOB mp_catalogues CONFIGURE_DEPENDS "${FOXSDR_REPO_ROOT}/resources/lang/*.json")
            file(GLOB_RECURSE mp_ui_files CONFIGURE_DEPENDS "${FOXSDR_SLINT_UI_DIR}/*.slint")
            list(FILTER mp_ui_files EXCLUDE REGEX "/specimens/")
            add_custom_command(OUTPUT "${mp_po_stamp}"
                COMMAND "${Python3_EXECUTABLE}" "${FOXSDR_REPO_ROOT}/tools/slint-po.py" "${FOXSDR_SLINT_UI_DIR}" "${FOXSDR_REPO_ROOT}/resources/lang" "${mp_po_dir}" --stamp "${mp_po_stamp}" --quiet
                DEPENDS "${FOXSDR_REPO_ROOT}/tools/slint-po.py" ${mp_catalogues} ${mp_ui_files}
                COMMENT "${name}: translations from resources/lang" VERBATIM)
            add_custom_target(${name}-translations DEPENDS "${mp_po_stamp}")
            add_dependencies(${name} ${name}-translations)
            set_property(TARGET ${name} PROPERTY SLINT_BUNDLE_TRANSLATIONS "${mp_po_dir}")
            set_property(TARGET ${name} PROPERTY SLINT_TRANSLATION_DOMAIN "foxsdr-slint")
            set_property(TARGET ${name} PROPERTY SLINT_NO_DEFAULT_TRANSLATION_CONTEXT ON)
        endif()
    endif()
    # diag_log.cpp (listed by name in these five tests) has called radioreport::pathsToToken since eae6cefc; radio_report.cpp pulls in the telemetry, the health ledger and the issue-report writer,
    # so, as tester_host does, the engine library supplies them instead of listing the chain by hand.
    if(name MATCHES "^test_slint_(host_keydispatch|lanec_host|host_patch|host_system|host_sdrplaydiag)$" AND TARGET cascade_engine)
        target_link_libraries(${name} PRIVATE cascade_engine)
    endif()
endforeach()

# THE HOST'S TICK AGAINST SLINT'S REAL EVENT LOOP (test_slint_hosttick.cpp, ../host_tick.hpp): the same program on Slint's default platform, no window. The test above it
# (registered by the loop) runs headless; this one answers for the real invoke_from_event_loop. It needs a display on Linux and skips (77) without one.
if(TARGET test_slint_hosttick)
    add_test(NAME test_slint_hosttick_real_loop COMMAND test_slint_hosttick --real-loop)
    set_tests_properties(test_slint_hosttick_real_loop PROPERTIES LABELS "slint" SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()

# SCREEN STAGE S0'S MEASURING HARNESS (docs/multi-radio-records/screen-s0.md): a real window with one to four RadioPanes fed new pictures every frame, printing the frame
# times. A tool, not a test: no add_test, so no ctest label runs it (it needs a window and is timed, and it is run by hand on the hidden desktop).
add_executable(measure_radio_panes measure_radio_panes.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp")
target_link_libraries(measure_radio_panes PRIVATE slint_render_harness slint_i18n)
target_include_directories(measure_radio_panes PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
set_property(TARGET measure_radio_panes PROPERTY SLINT_EMBED_RESOURCES embed-files)
slint_target_sources(measure_radio_panes "${FOXSDR_SLINT_UI_DIR}/specimens/radio_pane_s0.slint")
foxsdr_slint_copy_dll(measure_radio_panes)
if(MSVC)
    target_compile_options(measure_radio_panes PRIVATE /utf-8)
    target_compile_definitions(measure_radio_panes PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

# SCREEN STAGE S3'S MEASURING TOOL (docs/multi-radio-records/screen-s3.md): the same synchronous software-renderer measurement as measure_radio_panes, over the REAL workspace (ui/workspace.slint)
# with the pictures fitted by workspace_logic's Workspace::fitPictures. A tool, not a test: no add_test; run by hand on the hidden desktop.
add_executable(measure_radio_workspace measure_radio_workspace.cpp "${CMAKE_CURRENT_SOURCE_DIR}/../host_logic.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../workspace_logic.cpp")
target_link_libraries(measure_radio_workspace PRIVATE slint_render_harness slint_i18n)
target_include_directories(measure_radio_workspace PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
set_property(TARGET measure_radio_workspace PROPERTY SLINT_EMBED_RESOURCES embed-files)
slint_target_sources(measure_radio_workspace "${FOXSDR_SLINT_UI_DIR}/specimens/radio_workspace_s3.slint")
foxsdr_slint_copy_dll(measure_radio_workspace)
if(MSVC)
    target_compile_options(measure_radio_workspace PRIVATE /utf-8)
    target_compile_definitions(measure_radio_workspace PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

# NO TEST SENDS A REPORT OFF THIS COMPUTER (send-on lane): see cmake/NoOutsideReports.cmake.
cascade_forbid_outside_reports()

# The text-boundary scan (tools/slint_text_sites.py): every SharedString construction in src/slint is the boundary's own or in the script's allow-list.
find_program(FOXSDR_SLINT_SCAN_PYTHON NAMES python3 python)
if(FOXSDR_SLINT_SCAN_PYTHON)
    add_test(NAME slint_text_sites COMMAND ${FOXSDR_SLINT_SCAN_PYTHON} -I "${FOXSDR_REPO_ROOT}/tools/slint_text_sites.py" "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set_tests_properties(slint_text_sites PROPERTIES LABELS "slint")
endif()

# The compiler proof (tools/slint_implicit_text_probe.py): every src/slint file compiled against a Slint header in which every route from a std::string / const char*
# into a SharedString is closed but the boundary's friend. It needs the compiler's own environment and a built foxsdr-slint (its compile commands), and SKIPS (77)
# without them (printing "NOT CHECKED" loudly) - so it runs wherever the project is built with MSVC and never fails a machine that cannot. It carries its own positive
# control (tools/slint_probe_control.cpp, deliberately unguarded: the probe fails if the compiler does not refuse it) and reads the compile commands of the
# configuration under test ($<CONFIG>).
if(FOXSDR_SLINT_SCAN_PYTHON AND WIN32 AND TARGET foxsdr-slint)
    get_filename_component(_foxsdr_slint_inc "${Slint_DIR}/../../../include/slint" ABSOLUTE)
    add_test(NAME slint_implicit_text_probe COMMAND ${FOXSDR_SLINT_SCAN_PYTHON} -I "${FOXSDR_REPO_ROOT}/tools/slint_implicit_text_probe.py"
             "${_foxsdr_slint_inc}" "${CMAKE_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/probe" "${CMAKE_CXX_COMPILER}" --config $<CONFIG>)
    set_tests_properties(slint_implicit_text_probe PROPERTIES LABELS "slint" SKIP_RETURN_CODE 77 TIMEOUT 900)
endif()

# CF3, the slow-radio banner end to end: the real engine (with the window harness the engine tests use, hence cascade_gui) behind the real banner component.
if(TARGET cascade_gui)
    add_executable(test_slint_slow_radio test_slint_slow_radio.cpp)
    target_link_libraries(test_slint_slow_radio PRIVATE slint_render_harness cascade_gui)
    set_property(TARGET test_slint_slow_radio PROPERTY SLINT_EMBED_RESOURCES embed-files)
    set(SLINT_COMPILER_ENV_VARS SLINT_EMIT_DEBUG_INFO=1)
    slint_target_sources(test_slint_slow_radio "${CMAKE_CURRENT_SOURCE_DIR}/../ui/specimens/slow_radio_sheet.slint")
    unset(SLINT_COMPILER_ENV_VARS)
    target_include_directories(test_slint_slow_radio PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/.." "${FOXSDR_REPO_ROOT}/src" "${FOXSDR_REPO_ROOT}/tests" "${FOXSDR_REPO_ROOT}/third_party/foxsdr_api")
    if(MSVC)
        target_compile_options(test_slint_slow_radio PRIVATE /utf-8)
        target_compile_definitions(test_slint_slow_radio PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    endif()
    foxsdr_slint_copy_dll(test_slint_slow_radio)
    add_test(NAME test_slint_slow_radio COMMAND test_slint_slow_radio)
    set_tests_properties(test_slint_slow_radio PROPERTIES LABELS "slint" TIMEOUT 300)
endif()

# The spectrum test puts every language's header words over the peak reading.
if(TARGET test_slint_spectrum)
    target_link_libraries(test_slint_spectrum PRIVATE slint_i18n)
endif()

# The TRANSMIT page's captions are read in German, French and Russian (fault F, 0.99.122): those three catalogues, bundled under the test's own name as test_slint_main_notes does.
find_package(Python3 QUIET COMPONENTS Interpreter)
if(TARGET test_slint_transmit AND Python3_Interpreter_FOUND)
    set(_tx_lang_dir "${CMAKE_CURRENT_BINARY_DIR}/tx-lang")
    set(_tx_po_dir "${CMAKE_CURRENT_BINARY_DIR}/tx-translations")
    set(_tx_po_stamp "${_tx_po_dir}/translations.stamp")
    set(_tx_catalogues "${FOXSDR_REPO_ROOT}/resources/lang/de.json" "${FOXSDR_REPO_ROOT}/resources/lang/fr.json" "${FOXSDR_REPO_ROOT}/resources/lang/ru.json")
    file(COPY ${_tx_catalogues} DESTINATION "${_tx_lang_dir}")
    file(GLOB_RECURSE _tx_ui_files CONFIGURE_DEPENDS "${FOXSDR_SLINT_UI_DIR}/*.slint")
    add_custom_command(
        OUTPUT "${_tx_po_stamp}"
        COMMAND "${Python3_EXECUTABLE}" "${FOXSDR_REPO_ROOT}/tools/slint-po.py" "${FOXSDR_SLINT_UI_DIR}" "${_tx_lang_dir}" "${_tx_po_dir}" --domain test_slint_transmit --stamp "${_tx_po_stamp}" --quiet
        DEPENDS "${FOXSDR_REPO_ROOT}/tools/slint-po.py" ${_tx_catalogues} ${_tx_ui_files}
        COMMENT "test_slint_transmit: German, French and Russian words"
        VERBATIM)
    add_custom_target(test_slint_transmit-translations DEPENDS "${_tx_po_stamp}")
    add_dependencies(test_slint_transmit test_slint_transmit-translations)
    set_property(TARGET test_slint_transmit PROPERTY SLINT_BUNDLE_TRANSLATIONS "${_tx_po_dir}")
    set_property(TARGET test_slint_transmit PROPERTY SLINT_NO_DEFAULT_TRANSLATION_CONTEXT ON)
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/transmit_specimen.h" APPEND DEPENDS "${_tx_po_stamp}")
endif()
