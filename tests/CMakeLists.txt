# One executable per test_*.cpp, discovered by glob. Agents add test files
# only; this file itself almost never needs editing for a new test — the one
# exception is a test that needs a command-line argument, handled below by
# name for test_json_dump_policy.
file(GLOB CASCADE_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp")
# THE ERROR-PATH GATE reads source text and links nothing: it is registered by hand further down (so it builds without the engine).
list(FILTER CASCADE_TESTS EXCLUDE REGEX "/test_error_paths\\.cpp$")

# Tests whose subject is a Windows facility (an ExtIO DLL host, the Win32 desktop guard, DLL loading, the Windows process API) stay Windows-only:
# they are not built or registered elsewhere. Nothing is removed on Windows.
if(NOT WIN32)
    set(CASCADE_WINDOWS_ONLY_TESTS
        test_extio                   # the ExtIO helper process and its stand-in DLLs
        test_gui_desktop_guard       # the Win32 desktop guard
        test_vendor_lib test_g33ddc_source test_g39ddc_source test_sdriq_d2xx test_fobos_source    # stand-in vendor DLLs loaded by path (tests/eol_fixture.hpp)
        test_engine_api_wireb_ftdi test_engine_api_wireb_winradio test_engine_api_wireb_neededlibs
        test_hardware_guard
        test_rtl_tcp_realpeer        # starts the installed rtl_tcp.exe with CreateProcessA (<windows.h>); it skips itself when FOXSDR_RTLTCP_REAL_EXE is unset anyway
        # Hot-plug detection (core/sys_device_watch.cpp) is a hidden window that receives WM_DEVICECHANGE; off Windows DeviceArrivalWatcher::start()
        # and inject() return false, so there is no watcher to test (a Linux one would listen to udev/netlink uevents: an open row in
        # docs/multi-radio-records/linux-local.md, section "The 30 reds").
        test_engine_api_hotplug
        # The hand-off holder is a second process started with CreateProcessA and ended with TerminateProcess (PROCESS_INFORMATION, GetModuleFileNameA,
        # GetCurrentProcessId, __declspec(noinline)): arm64 run 45272697461 stopped on exactly these. A POSIX holder (fork/exec, kill, getpid) is a rewrite.
        test_radio_reports_engine
        # The Windows exit record (core/exit_record.hpp, 0.99.119): exit(), ExitProcess() and TerminateProcess() of real processes, with DLLs loaded.
        test_win_exit_record)
    foreach(_t ${CASCADE_WINDOWS_ONLY_TESTS})
        list(REMOVE_ITEM CASCADE_TESTS "${CMAKE_CURRENT_SOURCE_DIR}/${_t}.cpp")
    endforeach()
endif()

# A REAL plugin module for test_plugin_settings_ui (CASCADE_CAP_SETTINGS_UI):
# built as a MODULE exactly as a third-party plugin is - plugin_abi.h only,
# never linked against cascade_lib - into a directory of its own, so the test
# can hand that directory to PluginHost::scan and nothing else is found there.
add_library(settings_ui_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/settings_ui_plugin.cpp")
target_include_directories(settings_ui_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(settings_ui_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_plugins/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_plugins/$<CONFIG>")
# THE NOTICES FIXTURE (CASCADE_CAP_NOTICES, 0.99.118): one source, several builds - the declared name, the version and the words of the waiting notice - for
# test_engine_api_notices and the new window's notices drives. Beside it the settings fixture built against the 0.99.117 header
# (tests/fixtures/abi_0_99_117/plugin_abi.h, `git show v0.99.117:src/core/plugin_abi.h`): the older plugin that must load as it always did.
function(cascade_notices_fixture target name version words)
    add_library(${target} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/notices_plugin.cpp")
    target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    target_compile_definitions(${target} PRIVATE NOTICES_FIXTURE_NAME="${name}" NOTICES_FIXTURE_VERSION="${version}" NOTICES_FIXTURE_WORDS="${words}")
    set_target_properties(${target} PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_notices/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_notices/$<CONFIG>")
endfunction()
cascade_notices_fixture(notices_fixture_v1 "Notice Fixture" "1.0.0" "ZZNOTICE first words.")
cascade_notices_fixture(notices_fixture_v11 "Notice Fixture" "1.1.0" "ZZNOTICE first words.")
cascade_notices_fixture(notices_fixture_v2 "Notice Fixture" "2.0.0" "ZZNOTICE second words, changed.")
cascade_notices_fixture(notices_fixture_two "Notice Fixture Two" "1.0.0" "ZZNOTICE the second plugin.")
cascade_notices_fixture(notices_fixture_two_v11 "Notice Fixture Two" "1.1.0" "ZZNOTICE the second plugin.")
add_library(settings_ui_fixture_0117 MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/settings_ui_plugin.cpp")
target_include_directories(settings_ui_fixture_0117 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/abi_0_99_117")
set_target_properties(settings_ui_fixture_0117 PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_notices/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_notices/$<CONFIG>")

# The catalogues of the notices drive scripts, made from those modules: two versions of a fixture plugin store, served to a bounded run as https://fixtures.invalid/.
add_custom_target(notices_store ALL
    COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/notices_store -DV1=$<TARGET_FILE:notices_fixture_v1> -DV2=$<TARGET_FILE:notices_fixture_v2>
            -DTWO=$<TARGET_FILE:notices_fixture_two> -DPLAIN=$<TARGET_FILE:settings_ui_fixture>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/make_notices_store.cmake
    DEPENDS notices_fixture_v1 notices_fixture_v2 notices_fixture_two settings_ui_fixture ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/make_notices_store.cmake
    COMMENT "notices_store: the fixture plugin store for the notices drive scripts")

# A FITTED MODULE for the new window's drive scripts (window gaps 3): the settings fixture copied under the file name of a catalogued plugin
# (aprs-decoder-1.0.3) beside an installed.json naming it, in a folder of its own, so a script that says pluginsdir=fixture fits it and the user's real
# plugins folder is never read. Nothing is built from the plugins repository and nothing is fetched.
# The module is named for the platform the host runs on (<id>-<version>-abi3-<os>-<arch>.<ext>): the drive runner maps the scripts' Windows name to it off Windows.
if(WIN32)
    set(_wg3_module "aprs-decoder-1.0.3-abi3-win-x64.dll")
    set(_wg3_installed "installed.json")
    set(_wg3_tail "-abi3-win-x64.dll")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(_wg3_module "aprs-decoder-1.0.3-abi3-linux-arm64.so")
    set(_wg3_installed "installed-linux-arm64.json")
    set(_wg3_tail "-abi3-linux-arm64.so")
else()
    set(_wg3_module "aprs-decoder-1.0.3-abi3-linux-x64.so")
    set(_wg3_installed "installed-linux-x64.json")
    set(_wg3_tail "-abi3-linux-x64.so")
endif()
add_custom_target(wg3_plugins ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:settings_ui_fixture>" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/${_wg3_module}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/src/slint/tests/drive/fixtures/wg3-plugins/${_wg3_installed}" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/installed.json"
    # A SECOND MODULE, ONE WITH NO PAGE OF ITS OWN (lane E29, palette-plugin-row): the programme-audio fixture (an I/Q decoder with a preset and
    # sound; no panel, picture, instrument or map). A script fits it only when its plugins= line names programme-audio.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:programme_audio_fixture>" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/programme-audio-1.0.0${_wg3_tail}"
    # A THIRD MODULE, A TRACK SOURCE THAT SAYS CLIMB RATE AND AUTOPILOT SETTINGS (lane VR1, 0.99.121; tests/fixtures/track_extra_plugin.cpp): fitted only when a script's plugins= line names track-extra.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:track_extra_fixture>" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/track-extra-1.0.0${_wg3_tail}"
    DEPENDS settings_ui_fixture programme_audio_fixture track_extra_fixture
    COMMENT "wg3_plugins: the fixture plugins folder for the module-page drive")
# THE TABLE DRIVE'S TWO DECODERS (lane E32; src/slint/tests/drive/patch-table.txt): the pager probe built twice (tests/fixtures/pager_probe_plugin.cpp, below), copied into the same folder under module names of their
# own. Windows only: the script names the Windows file names, as the wg3 module does, and a platform without them skips it.
if(WIN32)
    add_custom_command(TARGET wg3_plugins POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:pager_probe_fixture_open>" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/line-open-probe-1.0.0-abi3-win-x64.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:pager_probe_fixture_private>" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/pager-private-probe-1.0.0-abi3-win-x64.dll")
endif()

# THE STATUS STRIP'S FIXTURE PLUGINS (lane E36): one source (fixtures/strip_plugin.cpp) built five times - STRIP_VARIANT 1 RATE, 2 QUIET, 3 TALK, 4 TUNE, 5 PANEL - into the same
# folder the module-page drive uses (wg3_plugins), under file names of their own (stripfix-<variant>-1.0.0-abi3-<os>-<arch>), so a script that says `pluginsdir=fixture plugins=stripfix-rate`
# fits exactly that module. They are not in installed.json (an orphan module is what the strip's drive wants). Nothing is built from the plugins repository and nothing is fetched.
if(WIN32)
    set(_strip_suffix "-abi3-win-x64.dll")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(_strip_suffix "-abi3-linux-arm64.so")
else()
    set(_strip_suffix "-abi3-linux-x64.so")
endif()
set(_strip_copy_commands)
foreach(_pair "1:rate" "2:quiet" "3:talk" "4:tune" "5:panel")
    string(REPLACE ":" ";" _parts "${_pair}")
    list(GET _parts 0 _vn)
    list(GET _parts 1 _vname)
    add_library(stripfix_${_vname} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/strip_plugin.cpp")
    target_include_directories(stripfix_${_vname} PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    target_compile_definitions(stripfix_${_vname} PRIVATE STRIP_VARIANT=${_vn})
    set_target_properties(stripfix_${_vname} PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_strip/${_vname}/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_strip/${_vname}/$<CONFIG>")
    list(APPEND _strip_copy_commands
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:stripfix_${_vname}>" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/stripfix-${_vname}-1.0.0${_strip_suffix}")
endforeach()
add_custom_target(strip_plugins ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins"
    ${_strip_copy_commands}
    DEPENDS stripfix_rate stripfix_quiet stripfix_talk stripfix_tune stripfix_panel
    COMMENT "strip_plugins: the status strip's fixture modules beside the module-page drive's")

# A PLUGIN THAT ASKS TO OPEN A PAGE AND ITS FOLDER (0.99.119; fixtures/open_ask_plugin.cpp): a panel whose rows are keys. For test_open_ask_app (the legacy window) and, copied
# into the module-page drive's folder under a catalogue-style name, for the open-ask drive scripts of the Slint window.
add_library(open_ask_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/open_ask_plugin.cpp")
target_include_directories(open_ask_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(open_ask_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_openask/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_openask/$<CONFIG>")
add_custom_command(TARGET wg3_plugins POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:open_ask_fixture>" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/openask-probe-1.0.0${_strip_suffix}"
    COMMENT "wg3_plugins: the open-request fixture")
add_dependencies(wg3_plugins open_ask_fixture)

# LANE E35: FIVE SMALL PLUGINS, ONE OF EACH KIND, for the drive scripts that say pluginsdir=land (a preset or START lands the person on the plugin's own page with
# its latest lines beside it): tests/fixtures/land_probe_plugin.cpp built five times, LAND_VARIANT 1..5 (text decoder, raw-signal decoder, text decoder with a map,
# text decoder with no preset, panel with nothing to start). They sit in a folder of their own, named as catalogue modules are (<id>-<version>-abi3-<os>-<arch>).
if(WIN32)
    set(_land_suffix "abi3-win-x64.dll")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(_land_suffix "abi3-linux-arm64.so")
else()
    set(_land_suffix "abi3-linux-x64.so")
endif()
set(_land_ids land-text land-iq land-map land-nopreset land-nostart)
set(_land_copy_commands COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/land_plugins")
set(_land_targets "")
set(_land_n 0)
foreach(_land_id ${_land_ids})
    math(EXPR _land_n "${_land_n} + 1")
    set(_land_target "land_probe_${_land_n}")
    add_library(${_land_target} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/land_probe_plugin.cpp")
    target_include_directories(${_land_target} PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    target_compile_definitions(${_land_target} PRIVATE LAND_VARIANT=${_land_n})
    set_target_properties(${_land_target} PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_land/${_land_id}/$<CONFIG>" RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_land/${_land_id}/$<CONFIG>")
    list(APPEND _land_copy_commands COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:${_land_target}>" "${CMAKE_CURRENT_BINARY_DIR}/land_plugins/${_land_id}-1.0.0-${_land_suffix}")
    list(APPEND _land_targets ${_land_target})
endforeach()
add_custom_target(land_plugins ALL ${_land_copy_commands} DEPENDS ${_land_targets} COMMENT "land_plugins: the five plugins of lane E35's drive scripts")

# THE FAULT PROBE (plugin containment P1, docs/engine-stage4.md 6.28): a REAL plugin module that misbehaves on demand - an access violation in
# create / destroy / a poll, a C++ exception across the C boundary, a poll that does not return, a fault in DllMain or in the descriptor query -
# for the tests that stage the faults. IT CRASHES ON PURPOSE, so it is built into a directory of its own (fixture_fault/) and never staged
# beside anything a person runs; the tests copy it into scratch plugin folders under names of their own. Batch P2 widens it into the
# hostile-plugin fixture.
add_library(fault_probe_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fault_probe_plugin.cpp")
target_include_directories(fault_probe_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
target_link_libraries(fault_probe_fixture PRIVATE ${CMAKE_DL_LIBS})   # (dladdr, for the declared name: empty on Windows)
set_target_properties(fault_probe_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_fault/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_fault/$<CONFIG>")
# THE HOSTILE-PLUGIN FIXTURE (plugin containment P2, docs/engine-stage4.md 6.29): the probe widened to the whole ABI - a fault, a throw, a loop or a
# death in EVERY guarded entry point, abuse of the host API on any thread, lies in what it hands back, a thread that outlives destroy(), and a
# referee that records every rule the HOST breaks towards it (tests/fixtures/hostile_plugin.cpp). Same rules as the probe: it misbehaves on purpose,
# is built into a directory of its own and is only ever copied into scratch plugin folders by the tests.
find_package(Threads REQUIRED)
add_library(hostile_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/hostile_plugin.cpp")
target_include_directories(hostile_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
target_link_libraries(hostile_fixture PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)   # (dladdr for the declared name; a thread that outlives destroy())
if(MSVC)
    # /EHa: a structured exception unwinds the fixture's frames and runs their destructors (the referee's counters are released by them).
    target_compile_options(hostile_fixture PRIVATE /EHa)
endif()
set_target_properties(hostile_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_hostile/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_hostile/$<CONFIG>")
# THE RADIO PROBE (multi-radio engine, stage 6): a REAL I/Q decoder that says which radio it runs on by what it is fed and what the host tells it; the plugins-per-radio test
# copies it under several names (each a plugin of its own). It faults on purpose when told to (command key 2), so it is built into a directory of its own.
add_library(radio_probe_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/radio_probe_plugin.cpp")
target_include_directories(radio_probe_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
target_link_libraries(radio_probe_fixture PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(radio_probe_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_radio_probe/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_radio_probe/$<CONFIG>")
# THE EXTIO HELPER AND ITS STAND-IN DRIVERS (row R8, docs/feature-records/unblocked-desk.md): the helper process that loads an ExtIO DLL for FoxSDR, and one
# stand-in driver DLL per behaviour (a tone, a crash, a hang, a flood, nonsense sizes ...) written for tests/test_extio.cpp. The stand-ins misbehave on
# purpose and live in a directory of their own (fixture_extio/). Windows only.
if(WIN32)
    add_subdirectory("${CMAKE_SOURCE_DIR}/tools/extio_helper" "${CMAKE_CURRENT_BINARY_DIR}/extio_helper")
    set(CASCADE_EXTIO_MODES tone:0 crashcb:1 crashlo:2 hangstart:3 hanglo:4 flood:5 sizeodd:6 sizehuge:7 sizeneg:8 sizezero:9 badptr:10 noexports:11
        initfalse:12 soundcard:13 silent:14 floatbad:15 status:16 badtype:17)
    foreach(_m ${CASCADE_EXTIO_MODES})
        string(REPLACE ":" ";" _p "${_m}")
        list(GET _p 0 _n)
        list(GET _p 1 _v)
        add_library(extio_standin_${_n} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/extio_standin.cpp")
        target_compile_definitions(extio_standin_${_n} PRIVATE STANDIN_MODE=${_v})
        set_target_properties(extio_standin_${_n} PROPERTIES
            PREFIX "" OUTPUT_NAME "ExtIO_${_n}"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_extio/$<CONFIG>"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_extio/$<CONFIG>")
        list(APPEND CASCADE_EXTIO_STANDINS extio_standin_${_n})
    endforeach()
endif()
# The tests that are handed the hostile fixture's path as their first argument (and need it built first).
set(CASCADE_HOSTILE_TESTS
    test_plugin_hostile
    test_plugin_misuse
    test_plugin_hostile_loop
    test_engine_api_plugin_hostile)
# The tests that are handed the probe's path as their first argument (and need it built first).
set(CASCADE_FAULT_PROBE_TESTS
    test_plugin_fault
    test_plugin_containment
    test_plugin_crashloop
    test_engine_api_plugin_fault
    test_plugin_fault_notice_app
    test_plugin_validate)

# TWO REAL plugin modules for test_plugin_rescan_skip, from one source
# (tests/fixtures/rescan_probe_plugin.cpp): each writes a line to a file when
# the host maps it, unmaps it, creates a decoder and destroys one, so the test
# can prove that a skipped rescan tore nothing down and a full one tore it all
# down. Two, with different declared names, so one is never an old copy of the
# other. Output file names are the targets' own ("rescan_probe_a", "..._b").
foreach(probe a b)
    add_library(rescan_probe_${probe} MODULE
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/rescan_probe_plugin.cpp")
    target_include_directories(rescan_probe_${probe} PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    target_compile_definitions(rescan_probe_${probe} PRIVATE PROBE_ID="${probe}")
    set_target_properties(rescan_probe_${probe} PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_rescan_${probe}/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_rescan_${probe}/$<CONFIG>")
endforeach()

# THE NEXT RELEASE OF PROBE "a" (0.99.72), for test_plugin_update_cleanup_app: the same
# source and the same declared name as rescan_probe_a, but version 1.1.0. An update from the
# one to the other is "a plugin updated", and the older file is what the update must take with
# it - with the same declared name the host takes the older for an old copy of the newer.
add_library(rescan_probe_a_newer MODULE
    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/rescan_probe_plugin.cpp")
target_include_directories(rescan_probe_a_newer PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
target_compile_definitions(rescan_probe_a_newer PRIVATE PROBE_ID="a" PROBE_VERSION="1.1.0")
set_target_properties(rescan_probe_a_newer PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_rescan_a_newer/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_rescan_a_newer/$<CONFIG>")

# A REAL PLUGIN MODULE WHOSE OUTPUT IS A PICTURE, for test_decoder_window_app: an image decoder
# (CASCADE_CAP_IMAGE_DECODER) that never offers a picture, so the host opens the plugin's image
# window and that window says it is waiting. Its own directory, like the probes above.
add_library(image_probe_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/image_probe_plugin.cpp")
target_include_directories(image_probe_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(image_probe_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_image/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_image/$<CONFIG>")

# THE SAME, UNDER TWO OF THE LONGEST NAMES IN THE CATALOGUE, for test_patch_info_pane: a decoder key wider than the room beside the Patch page's
# help box, and a picture row too long for one line of the rail.
set(_longnames "tv|Analogue TV (EXPERIMENTAL, luminance)" "hf|HF telegraphy: ARQ-E, SITOR, CIS 36-50, CROWD36 - OnAir companion")
foreach(_long IN LISTS _longnames)
    string(REPLACE "|" ";" _p "${_long}")
    list(GET _p 0 _id)
    list(GET _p 1 _name)
    add_library(longname_${_id}_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/image_probe_plugin.cpp")
    target_include_directories(longname_${_id}_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    target_compile_definitions(longname_${_id}_fixture PRIVATE "FIXTURE_NAME=\"${_name}\"")
    set_target_properties(longname_${_id}_fixture PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_longname/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_longname/$<CONFIG>")
endforeach()

# AND ONCE MORE, NAMED AFTER ITS FILE: test_patch_info_pane copies it a hundred times for a page with a hundred decoders installed.
add_library(manyname_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/image_probe_plugin.cpp")
target_include_directories(manyname_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
target_compile_definitions(manyname_fixture PRIVATE FIXTURE_NAME_FROM_FILE)
target_link_libraries(manyname_fixture PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(manyname_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_longname/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_longname/$<CONFIG>")

# A REAL PLUGIN MODULE WITH A PRESET, for test_plugin_inuse_app (0.99.73): a text decoder with one
# preset, so that the two gestures that tune a plugin - pressing the preset (which pins the plugin)
# and merely opening its window (which must not) - both have something to apply. Its own directory.
add_library(preset_probe_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/preset_probe_plugin.cpp")
target_include_directories(preset_probe_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(preset_probe_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_preset/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_preset/$<CONFIG>")

# A PLUG-IN THAT NEEDS ONE I/Q RATE, with a preset asking for it (test_engine_preset_rate, 0.99.122). Its own directory.
add_library(required_rate_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/required_rate_plugin.cpp")
target_include_directories(required_rate_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(required_rate_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_required_rate/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_required_rate/$<CONFIG>")
add_library(floor_rate_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/required_rate_plugin.cpp")
target_include_directories(floor_rate_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
target_compile_definitions(floor_rate_fixture PRIVATE FIXTURE_AS_ADSB)
set_target_properties(floor_rate_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_required_rate/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_required_rate/$<CONFIG>")

# THE PAGE PROBES (lane E18; src/slint/tests/drive_noretune_run.cpp, tests/test_engine_api_retune_undo.cpp): one source built three times, each a module with a PAGE
# (a panel), one PRESET of its own and a decoder, so that looking at three plugins' pages has three different retunes it must NOT make. All three in one directory.
set(_page_probes
    "a|Page Probe A|Probe page A|Probe A 144.800|144800000.0|CASCADE_DEMOD_NFM|12000.0"
    "b|Page Probe B|Probe page B|Probe B 446.000|446000000.0|CASCADE_DEMOD_NFM|12500.0"
    "c|Page Probe C|Probe page C|Probe C 225.648|225648000.0|CASCADE_DEMOD_RAW|200000.0")
foreach(_probe IN LISTS _page_probes)
    string(REPLACE "|" ";" _p "${_probe}")
    list(GET _p 0 _id)
    list(GET _p 1 _name)
    list(GET _p 2 _title)
    list(GET _p 3 _preset)
    list(GET _p 4 _hz)
    list(GET _p 5 _demod)
    list(GET _p 6 _bw)
    add_library(page_probe_${_id} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/page_probe_plugin.cpp")
    target_include_directories(page_probe_${_id} PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    target_compile_definitions(page_probe_${_id} PRIVATE
        "PAGE_PROBE_NAME=\"${_name}\"" "PAGE_PROBE_TITLE=\"${_title}\"" "PAGE_PROBE_PRESET=\"${_preset}\""
        PAGE_PROBE_HZ=${_hz} PAGE_PROBE_DEMOD=${_demod} PAGE_PROBE_BW=${_bw})
    set_target_properties(page_probe_${_id} PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_pages/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_pages/$<CONFIG>")
endforeach()

# A REAL PLUGIN MODULE THAT TRANSMITS (0.99.74, CASCADE_CAP_TX_AUDIO), for test_tx_audio_app: a
# decoder that asks for the transmitter whenever its settings say so and hands over a 1 kHz tone
# when it is keyed, and counts every call the host makes to it. Its own directory, like the
# others, so nothing else is found there.
add_library(tx_audio_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tx_audio_plugin.cpp")
target_include_directories(tx_audio_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(tx_audio_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_txaudio/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_txaudio/$<CONFIG>")

# A real I/Q decoder with decoded PCM, for the automatic demod-mute regression.
add_library(programme_audio_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/programme_audio_plugin.cpp")
target_include_directories(programme_audio_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(programme_audio_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_programme_audio/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_programme_audio/$<CONFIG>")

# A REAL PLUGIN MODULE THAT IS A TRACK SOURCE (0.99.75), for test_unplaced_list_app: an aircraft
# source that keeps the ADS-B plugin 1.9.0's contract - it asks the host's get_state for
# CASCADE_STATE_LISTS_UNPLACED_TRACKS and publishes aircraft it has heard without a position
# (CASCADE_TRACK_FLAG_NO_POSITION) only when the host says it understands. Its own directory.
add_library(track_probe_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/track_probe_plugin.cpp")
target_include_directories(track_probe_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(track_probe_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_track/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_track/$<CONFIG>")

# A REAL PLUGIN MODULE THAT IS A TRACK SOURCE WITH EXTRA FACTS (CASCADE_CAP_TRACK_EXTRA, 0.99.121): vertical rate, selected altitude and selected heading for
# known aircraft, for test_track_extra (in process) and test_track_extra_app (the classic window). Built TWICE from one source, each in a folder of its own so a
# scan finds one: against this tree's header, and against the frozen 0.99.117 header (tests/fixtures/abi_0_99_117), which has no such capability - the older
# plugin that must load as it always did, its rows showing empty cells.
add_library(track_extra_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/track_extra_plugin.cpp")
target_include_directories(track_extra_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(track_extra_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_track_extra/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_track_extra/$<CONFIG>")
add_library(track_extra_fixture_0117 MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/track_extra_plugin.cpp")
target_include_directories(track_extra_fixture_0117 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/abi_0_99_117")
target_compile_definitions(track_extra_fixture_0117 PRIVATE TRACK_EXTRA_FIXTURE_FROZEN_ABI=1)
set_target_properties(track_extra_fixture_0117 PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_track_extra_0117/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_track_extra_0117/$<CONFIG>")

# A REAL PLUGIN MODULE THAT LOOKS TARGETS UP AND HAS THEIR PHOTOS (0.99.98), for
# test_track_photo_app: CASCADE_CAP_TRACK_INFO with CASCADE_CAP_TRACK_PHOTO on its instance, a
# picture made in memory, and every photo call written to PHOTO_PROBE_LOG. Its own directory.
add_library(photo_probe_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/photo_probe_plugin.cpp")
target_include_directories(photo_probe_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(photo_probe_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_photo/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_photo/$<CONFIG>")

# A REAL PLUGIN MODULE WHOSE PANEL ROWS ARE KEYS (0.99.77), for test_row_keys_app: a programme
# chooser that marks its rows CASCADE_ROW_FLAG_KEY only when get_state says the host draws them
# (CASCADE_STATE_ROW_KEYS), registers its commands with add_command, and writes every press it is
# handed by poll_command to a file. Its own directory.
add_library(row_keys_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/row_keys_plugin.cpp")
target_include_directories(row_keys_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(row_keys_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_rowkeys/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_rowkeys/$<CONFIG>")

# A REAL PLUGIN MODULE THAT IS A RADIOFAX MACHINE, for test_fax_picture_app: an image decoder that
# has received a complete 400 x 100 picture, a fax instrument (the recorder) with a memory holding
# one pressable key row, and an image input that writes every click it is handed (and every key
# press) to a file. The recorder draws the picture inside itself and forwards a click on it. Its
# own directory.
add_library(fax_picture_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fax_picture_plugin.cpp")
target_include_directories(fax_picture_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(fax_picture_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_faxpicture/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_faxpicture/$<CONFIG>")

# THE "OPEN THIS PLUGIN" JOURNEYS (lane E34): one source built four times (fixtures/open_journey_plugin.cpp: a pager-shaped decoder with a map output and a switch of its own, an
# aircraft decoder with a map output, a decoder with no map output, a text-only decoder) and, with the fax picture module above for a picture decoder, copied into a plugins folder of
# their own (journey_plugins/, with its installed.json) that the new window's drive scripts fit with pluginsdir=journey. Nothing is fetched and the user's plugins are never read.
set(_journey_outputs "")
set(_journey_deps fax_picture_fixture)
if(WIN32)
    set(_journey_tag "abi3-win-x64.dll")
    set(_journey_installed "installed.json")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(_journey_tag "abi3-linux-arm64.so")
    set(_journey_installed "installed-linux-arm64.json")
else()
    set(_journey_tag "abi3-linux-x64.so")
    set(_journey_installed "installed-linux-x64.json")
endif()
foreach(_variant pager plane nomap text)
    string(TOUPPER "${_variant}" _variant_upper)
    add_library(open_journey_${_variant}_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/open_journey_plugin.cpp")
    target_include_directories(open_journey_${_variant}_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    target_compile_definitions(open_journey_${_variant}_fixture PRIVATE OPEN_PROBE_${_variant_upper})
    set_target_properties(open_journey_${_variant}_fixture PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_openjourney/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_openjourney/$<CONFIG>")
    list(APPEND _journey_outputs
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:open_journey_${_variant}_fixture>" "${CMAKE_CURRENT_BINARY_DIR}/journey_plugins/${_variant}-probe-1.0.0-${_journey_tag}")
    list(APPEND _journey_deps open_journey_${_variant}_fixture)
endforeach()
add_custom_target(journey_plugins ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/journey_plugins"
    ${_journey_outputs}
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:fax_picture_fixture>" "${CMAKE_CURRENT_BINARY_DIR}/journey_plugins/fax-probe-1.0.0-${_journey_tag}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/src/slint/tests/drive/fixtures/journey-plugins/${_journey_installed}" "${CMAKE_CURRENT_BINARY_DIR}/journey_plugins/installed.json"
    DEPENDS ${_journey_deps}
    COMMENT "journey_plugins: the fixture plugins folder for the Open-this-plugin journeys")

# A REAL PLUGIN MODULE THAT DECLARES THE WRONG ABI, for test_health_paths: the
# plugin host loads it as any plugin and refuses it, which is the "abi" word of
# the anonymous failure count (core/health_events.hpp). Its own directory.
add_library(abi_mismatch_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/abi_mismatch_plugin.cpp")
target_include_directories(abi_mismatch_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
set_target_properties(abi_mismatch_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_abi/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_abi/$<CONFIG>")
# ...and the same source as the plugin a host that is NOT the one it was built for
# meets in the field: its query declines (returns null) for an ABI it does not know.
add_library(abi_decline_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/abi_mismatch_plugin.cpp")
target_include_directories(abi_decline_fixture PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
target_compile_definitions(abi_decline_fixture PRIVATE ABI_FIXTURE_DECLINES)
set_target_properties(abi_decline_fixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_abi_decline/$<CONFIG>"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_abi_decline/$<CONFIG>")

# A REAL SoapySDR vendor module for test_soapy_enum_proc: put on
# SOAPY_SDR_PLUGIN_PATH and loaded by the real cascade.exe enumeration child,
# where it faults as it is detached at exit (the 2026-10-01 field fault) or in
# its find function. Its own directory, so nothing else is found there.
# Windows only, as the test blocks that use it are.
if(WIN32 AND TARGET SoapySDR)
    add_library(soapy_fault_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/soapy_fault_module.cpp")
    target_link_libraries(soapy_fault_fixture PRIVATE SoapySDR)
    set_target_properties(soapy_fault_fixture PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_soapy/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_soapy/$<CONFIG>")
    # The same source registering "sdrplay", with SoapySDRPlay3's API-session
    # singleton in miniature: whether the child closes that session before it
    # ends (endEnumerateHelperProcess) is read off what it records. Stages
    # nothing, so it never faults; same directory, so one plugin path holds both.
    add_library(soapy_sdrplay_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/soapy_fault_module.cpp")
    target_link_libraries(soapy_sdrplay_fixture PRIVATE SoapySDR)
    target_compile_definitions(soapy_sdrplay_fixture PRIVATE
        FIXTURE_DRIVER="sdrplay" FIXTURE_LABEL="SDRplay fixture" FIXTURE_STAGES=0)
    set_target_properties(soapy_sdrplay_fixture PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_soapy/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_soapy/$<CONFIG>")
    # A SECOND FAULTING DRIVER, in a module of another name and a directory of
    # its own: the same source registering "faultfixtureb". Two drivers that
    # fault on one machine fault in two different modules, so their reports
    # must hash to two different signatures - the check that one fault's
    # reports collapse into one upload and two faults' reports do not needs a
    # second module that really faults. A directory of its own, so the tests
    # that want ONE faulting driver put only the first on the plugin path.
    add_library(soapy_fault_fixture_b MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/soapy_fault_module.cpp")
    target_link_libraries(soapy_fault_fixture_b PRIVATE SoapySDR)
    target_compile_definitions(soapy_fault_fixture_b PRIVATE
        FIXTURE_DRIVER="faultfixtureb" FIXTURE_LABEL="Fault fixture B")
    set_target_properties(soapy_fault_fixture_b PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_soapy_b/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_soapy_b/$<CONFIG>")
endif()

# A DLL that is mapped only when something loads it and faults when called
# (tests/fixtures/late_fault_dll.cpp): for the tests that prove the crash
# handler names code mapped AFTER its module table was last refreshed. Its own
# directory, and never on SOAPY_SDR_PLUGIN_PATH or the test's search path -
# either would map it up front and test nothing. Windows only, as they are.
if(WIN32)
    add_library(late_fault_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/late_fault_dll.cpp")
    set_target_properties(late_fault_fixture PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_late/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_late/$<CONFIG>")
endif()

# THE DLLs THAT END THE PROCESS (tests/fixtures/exit_probe_dll.cpp, 0.99.119), for test_win_exit_record: exit() and ExitProcess() called from a module that
# is not the application, built with the C runtime shared (/MD) and linked in (/MT, as every published plugin is - a plugin's exit() is its own copy's). And
# the same code as a real plugin that calls exit(0) a while after it is loaded, for the end-to-end run; it is never copied anywhere by the build. Windows only.
if(WIN32)
    foreach(_crt md mt plugin)
        add_library(exit_probe_${_crt} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/exit_probe_dll.cpp")
        set_target_properties(exit_probe_${_crt} PROPERTIES
            PREFIX ""
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_exit/$<CONFIG>"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_exit/$<CONFIG>")
    endforeach()
    set_property(TARGET exit_probe_md PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
    set_property(TARGET exit_probe_mt exit_probe_plugin PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    target_compile_definitions(exit_probe_plugin PRIVATE CASCADE_EXIT_PROBE_PLUGIN)
    target_include_directories(exit_probe_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
endif()

# A DLL NAMED LIKE AN INTEL OPENGL DRIVER (ig11icd64.dll), for test_crash_capture and test_gfx_freeze_marker: the same faulting export as late_fault_fixture, in a folder of its own, so that a
# fault inside it is a fault in "a graphics driver" to the crash handler (the graphics-fault marker, 0.99.118). Windows only.
if(WIN32)
    add_library(fake_gfx_driver_fixture MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/late_fault_dll.cpp")
    set_target_properties(fake_gfx_driver_fixture PROPERTIES
        PREFIX ""
        OUTPUT_NAME "ig11icd64"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_gfx_driver/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_gfx_driver/$<CONFIG>")
endif()

# A STAND-IN FOR A RUNNING UPDATE SETUP (tests/fixtures/update_setup_fixture.cpp): it only stays running, and shows one window when given a title.
# test_fetch_place and test_update_setup copy it to a setup's file name. It links nothing of FoxSDR's, so a copy in an empty folder needs no DLL
# beside it. Windows only, as the cases are.
if(WIN32)
    add_executable(update_setup_fixture "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/update_setup_fixture.cpp")
    set_target_properties(update_setup_fixture PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_update_setup/$<CONFIG>")
    target_compile_definitions(update_setup_fixture PRIVATE UNICODE _UNICODE)
endif()

# DEVELOPER BENCH PROBE, not a test: no add_test, excluded from ALL, never shipped. Settles what WinUsb_SetPipePolicy(RAW_IO) answers for a pipe the
# interface does not carry (tests/probe_winusb_rawio.cpp). Build on demand: --target probe_winusb_rawio.
if(WIN32)
    add_executable(probe_winusb_rawio EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/probe_winusb_rawio.cpp")
    target_link_libraries(probe_winusb_rawio PRIVATE cascade_engine)
    target_include_directories(probe_winusb_rawio PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
endif()

foreach(src ${CASCADE_TESTS})
    get_filename_component(name "${src}" NAME_WE)
    add_executable(${name} "${src}")
    # The library a test links follows what it includes: a test that reaches
    # into the window (a gui/ header, imgui, GLFW) links cascade_gui, which
    # brings the engine with it; every other test links the ENGINE ALONE - so
    # each of those is also a small proof that the engine code it exercises
    # needs nothing of the window to link.
    file(STRINGS "${src}" _window_includes REGEX
         "^[ \t]*#[ \t]*include[ \t]*[<\"](gui/|imgui|GLFW/|backends/imgui)")
    if(_window_includes)
        target_link_libraries(${name} PRIVATE cascade_gui)
    else()
        target_link_libraries(${name} PRIVATE cascade_engine)
    endif()
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    # NO TEST MAKES A SOUND (silent_audio.hpp): forced into every test executable, so that one with its own harness (the engine-API ports, which
    # build a real engine) opens no sound device when it is run by hand, not only under ctest.
    if(MSVC)
        target_compile_options(${name} PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/silent_audio.hpp")
    else()
        target_compile_options(${name} PRIVATE "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/silent_audio.hpp")
    endif()
    # SCREEN LANE S5 (docs/multi-radio-records/screen-s5-sources.md): this test drives the Source section's rows (src/slint/s5_rows.cpp, pure: no Slint) against the real engine.
    if(name STREQUAL "test_engine_api_s5" OR name STREQUAL "test_engine_api_s5b")
        target_sources(${name} PRIVATE "${CMAKE_SOURCE_DIR}/src/slint/s5_logic.cpp" "${CMAKE_SOURCE_DIR}/src/slint/s5_rows.cpp" "${CMAKE_SOURCE_DIR}/src/slint/s5b_logic.cpp" "${CMAKE_SOURCE_DIR}/src/slint/s5b_rows.cpp" "${CMAKE_SOURCE_DIR}/src/slint/lanel_logic.cpp" "${CMAKE_SOURCE_DIR}/src/slint/lanek_logic.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_SOURCE_DIR}/src/slint")
    endif()
    # VEHICLE MODE (CV1c): the window's driver of the mode (src/slint/vehicle_drive.cpp and the rules it stands on; no Slint) against the real engine.
    if(name STREQUAL "test_vehicle_watchdog")
        target_sources(${name} PRIVATE "${CMAKE_SOURCE_DIR}/src/slint/vehicle_drive.cpp" "${CMAKE_SOURCE_DIR}/src/slint/vehicle_logic.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_SOURCE_DIR}/src/slint")
        target_include_directories(${name} SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/nlohmann_json/include")
    endif()
    # A SAVE LEFT BEHIND AND A NEWER WRITE (lane E29): the window's settings keeper (src/slint/lanek_logic.cpp, pure: no Slint) against the engine's real file writers.
    if(name STREQUAL "test_late_save_import")
        target_sources(${name} PRIVATE "${CMAKE_SOURCE_DIR}/src/slint/lanek_logic.cpp")
        target_include_directories(${name} PRIVATE "${CMAKE_SOURCE_DIR}/src/slint")
    endif()
    # The engine-API conformance ports (engine-stage4.md) use the reference
    # tests' own harness (check.hpp, engine_client.hpp), vendored beside the
    # mock engine they were written against.
    if(name MATCHES "^test_engine_api_" OR name STREQUAL "test_vehicle_watchdog" OR name STREQUAL "test_engine_plugin_pressure")
        target_include_directories(${name} PRIVATE
            "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api/reference/tests")
    endif()
    # NO DWARF IN A TEST EXECUTABLE (Linux). The Release flags carry -g so that
    # the application's own link has line tables to archive (see CMakeLists.txt),
    # and this tree builds 265 test programs on the same flags. Measured on
    # GCC: one translation unit that includes nlohmann::json went from 0.4 MB to
    # 6.4 MB of object with -g, and every test links most of cascade_lib - so
    # without this the CI runner would be asked to hold hundreds of full-DWARF
    # executables nobody will ever read. -g0 negates -g for the test's own
    # source (target options come after the configuration flags on the command
    # line), and --strip-debug drops what the linked-in library objects carry.
    # The function symbol table is untouched, so a crash test still names code.
    #
    # Not in a sanitizer build (CASCADE_SANITIZE, cmake/sanitize.cmake): that one
    # compiles with -g1 so a report names file and line, and stripping would
    # undo it.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CASCADE_SANITIZE_ENABLED)
        target_compile_options(${name} PRIVATE -g0)
        target_link_options(${name} PRIVATE -Wl,--strip-debug)
    endif()
    # The AddressSanitizer runtime DLL beside the test (MSVC sanitizer build
    # only), for the reason SoapySDR.dll is staged below.
    if(CASCADE_SANITIZE_ENABLED)
        cascade_sanitize_stage_runtime(${name})
    endif()
    # Put SoapySDR.dll beside the test binary EXPLICITLY.
    #
    # The application delay-loads it, so a missing runtime there is a readable
    # message; the tests link it normally, so a missing DLL is a Windows modal
    # ("The code execution cannot proceed because SoapySDR.dll was not found")
    # that blocks the run until someone clicks OK — which on an unattended
    # build means a hang, not a failure.
    #
    # This used to be supplied by vcpkg's implicit applocal-deps step, which
    # made the suite pass in the established build tree and fail in any FRESH
    # one: the first nightly build hit exactly that modal. Copying it here
    # depends on nothing implicit and works in a clean clone and in CI.
    if(WIN32 AND TARGET SoapySDR)
        add_custom_command(TARGET ${name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:SoapySDR> $<TARGET_FILE_DIR:${name}>)
    endif()

    if(name STREQUAL "test_extio")
        # The helper process and the stand-in drivers, built first; the test is handed the helper and the stand-ins' directory.
        add_dependencies(${name} ${CASCADE_EXTIO_HELPER_TARGET} ${CASCADE_EXTIO_STANDINS})
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:${CASCADE_EXTIO_HELPER_TARGET}>" "${CMAKE_CURRENT_BINARY_DIR}/fixture_extio/$<CONFIG>")
    elseif(name STREQUAL "test_font_assets" OR name STREQUAL "test_web_users" OR name STREQUAL "test_web_tls" OR name STREQUAL "test_web_secure" OR name STREQUAL "test_installer_report" OR name STREQUAL "test_installer_userdata" OR name STREQUAL "test_installer_setup_start" OR name STREQUAL "test_cat_surface" OR name STREQUAL "test_typed_number")
        # Compares something compiled INTO the binary against the files it was
        # generated from - the typefaces against third_party/fonts - so it
        # needs the repository root on its command line.
        add_test(NAME ${name} COMMAND ${name} "${CMAKE_SOURCE_DIR}")
    elseif(name STREQUAL "test_i18n" OR name STREQUAL "test_i18n_glyphs" OR
           name STREQUAL "test_countries" OR name STREQUAL "test_plain_errors" OR name STREQUAL "test_first_sound")
        # The translation tests read resources/lang, resources/bandplans and
        # scan src/ for the keys the code asks for, so they take the
        # repository root too. Run by hand without it, each walks up from its
        # working directory instead.
        add_test(NAME ${name} COMMAND ${name} "${CMAKE_SOURCE_DIR}")
    elseif(name STREQUAL "test_tester_usage" OR name STREQUAL "test_tester_link" OR name STREQUAL "test_tester_host_only")
        # Scans src/gui/app_window.cpp and src/gui/app_window_tester.cpp, src/core/tester_usage*.cpp,
        # src/core/tester_link*.cpp, src/engine/process_boot.cpp and src/main.cpp for the
        # token-never-logged property (test_tester_host_only: the engine's and the servers' sources
        # for the means of sending a tester report), so all of them need the repository root too.
        add_test(NAME ${name} COMMAND ${name} "${CMAKE_SOURCE_DIR}")
    elseif(name STREQUAL "test_json_dump_policy")
        # The only test in this loop that takes an argument: it scans src/
        # for nlohmann `.dump(` sites missing the error_handler_t::replace
        # guard (see tests/test_json_dump_policy.cpp), so it needs the
        # absolute src/ directory on its command line. This branch touches
        # only this one test's registration — every other name still gets
        # the plain `add_test(NAME ${name} COMMAND ${name})` below unchanged,
        # so adding this cannot register any test's NAME twice (CMake treats
        # that as a hard configure error, not a warning).
        add_test(NAME ${name} COMMAND ${name} "${CMAKE_SOURCE_DIR}/src")
    elseif(name STREQUAL "test_plugin_settings_ui")
        # Loads the fixture module above through the real loader, so it takes
        # the module's directory; built first.
        add_dependencies(${name} settings_ui_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE_DIR:settings_ui_fixture>")
    elseif(name STREQUAL "test_health_paths")
        # Loads the wrong-ABI fixture module through the real plugin host; built first.
        add_dependencies(${name} abi_mismatch_fixture abi_decline_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:abi_mismatch_fixture>"
                 "$<TARGET_FILE:abi_decline_fixture>")
    elseif(name STREQUAL "test_engine_api_txplugin")
        # A plugin may key the transmitter (stub campaign B13): the real engine, the transmitting fixture fitted in a scratch plugins folder, and a ledger radio -
        # no window and no real transmitter anywhere; built first.
        add_dependencies(${name} tx_audio_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:tx_audio_fixture>")
    elseif(name STREQUAL "test_tx_audio_app")
        # A real AppWindow with the transmitting fixture fitted in a scratch plugins folder, a
        # fake transmit radio and the real runner, driven through the page's own paths; built
        # first.
        add_dependencies(${name} tx_audio_fixture)
        # (the _stepped and _free variants the pass seam adds are handed the same fixture module)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:tx_audio_fixture>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
    elseif(name STREQUAL "test_tx_audio_plate_app")
        # Runs the real cascade.exe (built first) with the transmitting fixture fitted and pinned to run,
        # opens its page in Fitted modules and presses GRANT TRANSMIT with the input script.
        add_dependencies(${name} tx_audio_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:tx_audio_fixture>")
    elseif(name STREQUAL "test_tx_audio_page_app")
        # Runs the real cascade.exe (built first) with the TRANSMIT page opened by the bounded-run seam
        # and presses the plugin controls on it with the input script.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_display_menu_app")
        # Runs the real cascade.exe (built first) and right-clicks the spectrum, the waterfall and a
        # patch Spectrum part with the input script (0.99.76): the display range menu, the strength
        # key's MANUAL, and the tip that appears after four seconds of rest.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_passband_slide_app")
        # Runs the real cascade.exe (built first) on the signal generator and slides the passband with
        # Shift + wheel on the spectrum and the waterfall, using the input script (0.99.82): the step,
        # the carry past the end of the span, the picture following, the plain wheel's zoom, the truce
        # with a drag, and what a double-click does.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_band_follow_app")
        # Runs the real cascade.exe (built first) on the signal generator with the input script (2026-11-09, a
        # tester's band switch): a zoomed picture follows a typed retune out of it at its width, a typed or clicked
        # retune into another band takes that band's mode, the same band and the setting's off leave the mode alone.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_window_platform_app")
        # Runs the real cascade.exe (built first) in bounded runs and reads the diagnostics log it
        # leaves for the `window:` lines (0.99.78): their order before the first frame, the value of
        # DISPLAY that is not in them, and FOXSDR_WINDOW_PLATFORM ignored when it names no platform.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_display_query_app")
        # Runs the real cascade.exe (built first) and hands its GLFW error callback the
        # display-settings error (65544) on every frame of a range (FOXSDR_TEST_DISPLAY_QUERY_FAIL),
        # as the backend's per-frame monitor poll raises it while a monitor is detached, and reads
        # from the log that the whole range is one display change said once, settled once, and
        # that none of it spent the session's GLFW error lines.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_display_off_app")
        # Runs the real cascade.exe (built first) and hands its window procedure the notification
        # Windows sends when the session's display goes off and comes back
        # (FOXSDR_TEST_DISPLAY_OFF), and reads from the log and the self-capture that nothing was
        # drawn or presented in between.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_window_failed_app")
        # Runs the real cascade.exe (built first) with its window refused on purpose
        # (FOXSDR_TEST_WINDOW_FAIL) and the sentinel on, and reads the report the watcher writes
        # for it (field signature 85FF854AA2C772F9), including the hand-over to a second process on
        # the software renderer that is refused as well (0.99.90). No window is ever shown.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_software_gl_app")
        # Runs the real cascade.exe (built first, with softgl\ staged beside it) with the graphics
        # driver refused or taken to be too old, and with FOXSDR_GL=software, and reads the log both
        # processes leave (0.99.90): the hand-over to the software renderer, ending in a window.
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_plugin_rescan_skip")
        # Copies the two probe modules into a plugins folder of its own and
        # drives the real AppWindow's rescan against it; built first.
        add_dependencies(${name} rescan_probe_a rescan_probe_b)
        # (the _stepped variant the pass seam adds is handed the same two modules: CASCADE_TEST_ARGS_<name>)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:rescan_probe_a>" "$<TARGET_FILE:rescan_probe_b>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
    elseif(name STREQUAL "test_plugin_update_cleanup_app")
        # A real AppWindow updating a real plugin module (probe a 1.0.0 -> 1.1.0) beside an
        # unrelated one (probe b); all three built first, in that order on the command line.
        add_dependencies(${name} rescan_probe_a rescan_probe_a_newer rescan_probe_b)
        # (the _stepped variant the pass seam adds - the test is the engine's since stub batch B3 - is handed the same three modules)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:rescan_probe_a>" "$<TARGET_FILE:rescan_probe_a_newer>" "$<TARGET_FILE:rescan_probe_b>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
    elseif(name STREQUAL "test_plugin_host_origin")
        # A plugin site's module never takes a declared name from an official one (0.99.74): the
        # probe module built twice (1.0.0 and 1.1.0, one declared name), scanned by the real host and
        # the real AppWindow with install records saying which is whose; both built first.
        add_dependencies(${name} rescan_probe_a rescan_probe_a_newer)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:rescan_probe_a>" "$<TARGET_FILE:rescan_probe_a_newer>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
    elseif(name STREQUAL "test_plugin_dup_app")
        # Runs the real cascade.exe (built first) with two files of ONE plugin whose declared name
        # differs - probe b 1.0.0 and probe a 1.1.0, copied under file names that share a run id - in a
        # scratch plugins folder (0.99.77): one section in the DECODE bank, the older file REFUSED in
        # Fitted modules, the clean-up counting it, and no Dear ImGui ID-conflict report.
        add_dependencies(${name} rescan_probe_b rescan_probe_a_newer cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:rescan_probe_b>"
                 "$<TARGET_FILE:rescan_probe_a_newer>")
    elseif(name STREQUAL "test_slow_frames_app")
        # Runs the real cascade.exe (built first) and, in process, a real plugin
        # reload against one of the probe modules above.
        add_dependencies(${name} rescan_probe_a cascade)
        # (named for the variants too: it includes tests/pass_seam.hpp since stub batch B18, so it is registered again as _stepped, which runs the in-process half only)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:rescan_probe_a>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
    elseif(name STREQUAL "test_plugin_store_app")
        # Runs the real cascade.exe (built first) against a local catalogue of three fake
        # plugins, one of them installed as a real module: the probe fixture above, copied
        # into a scratch plugins folder as store-c 1.0.0.
        add_dependencies(${name} rescan_probe_a cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:rescan_probe_a>")
    elseif(name STREQUAL "test_decoder_window_app")
        # Runs the real cascade.exe (built first) in one viewport, presses the probe decoder's
        # preset (the probe module above, copied into a scratch plugins folder) and reads where
        # the shared Decoder output window opened from the UI census; and, with the image
        # fixture beside it, where a plugin's picture window opens.
        add_dependencies(${name} rescan_probe_a image_probe_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:rescan_probe_a>"
                 "$<TARGET_FILE:image_probe_fixture>")
    elseif(name STREQUAL "test_decoder_settings_fold_app")
        # Runs the real cascade.exe (built first) with the settings fixture fitted and the DECODE
        # bank up, and reads from the UI census whether the plugin's settings row is folded (0.99.74).
        add_dependencies(${name} settings_ui_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:settings_ui_fixture>")
    elseif(name STREQUAL "test_map_open_inside_app")
        add_dependencies(${name} track_probe_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:track_probe_fixture>")
    elseif(name STREQUAL "test_track_extra")
        # In process: the real loader on the two track-extra fixture modules (this header's, and the frozen 0.99.117 one), PluginUi's poll, the capability's
        # validation and the freshness rule (0.99.121).
        add_dependencies(${name} track_extra_fixture track_extra_fixture_0117)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE_DIR:track_extra_fixture>" "$<TARGET_FILE_DIR:track_extra_fixture_0117>")
    elseif(name STREQUAL "test_track_extra_app")
        # Runs the real cascade.exe (built first) with a track-extra fixture fitted and its map page opened by FOXSDR_OPEN_MAP, and reads the target list's
        # Vertical rate, Selected altitude and Selected heading cells from the UI census (0.99.121); the frozen-header build is the second run.
        add_dependencies(${name} track_extra_fixture track_extra_fixture_0117 cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:track_extra_fixture>" "$<TARGET_FILE:track_extra_fixture_0117>")
    elseif(name STREQUAL "test_unplaced_list_app")
        # Runs the real cascade.exe (built first) with the track fixture fitted and its map page opened
        # by FOXSDR_OPEN_MAP, and reads the target list's heading and rows from the UI census: aircraft
        # heard without a position are listed after the placed ones and never drawn (0.99.75).
        add_dependencies(${name} track_probe_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:track_probe_fixture>")
    elseif(name STREQUAL "test_map_coverage_app")
        # Runs the real cascade.exe (built first) with the track fixture fitted (TRACK_PROBE_COVERAGE=1: two aircraft in line of
        # sight, one 2,740 km away, a satellite 115 km away) and its map page opened by FOXSDR_OPEN_MAP, and reads the coverage
        # line's numbers from the UI census: only what a receiver could hear is counted (0.99.58; stub campaign B16).
        add_dependencies(${name} track_probe_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:track_probe_fixture>")
    elseif(name STREQUAL "test_plugin_settings_window")
        # The REAL window and the REAL engine with the settings fixture fitted (stub campaign B9): the form's wiring frame by frame in drawUi's order.
        # (the _stepped variant the pass seam adds is handed the same fixture module)
        add_dependencies(${name} settings_ui_fixture)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:settings_ui_fixture>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
    elseif(name STREQUAL "test_programme_audio_app")
        add_dependencies(${name} programme_audio_fixture)
        # (the _stepped variant the pass seam adds - the test is the engine's since stub batch B9 - is handed the same fixture module)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:programme_audio_fixture>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
        # THE DATA DECODER'S HALF (lane MU2): the same fixture module declared without CASCADE_CAP_AUDIO_OUT (FOXSDR_PROGRAMME_FIXTURE_DATA_ONLY=1, read when the
        # host queries the module) - what the screens say when a data decoder such as ADS-B silences the receiver.
        add_test(NAME test_programme_audio_data_only_app COMMAND ${name} ${CASCADE_TEST_ARGS_${name}} data-only)
        set_tests_properties(test_programme_audio_data_only_app PROPERTIES ENVIRONMENT "FOXSDR_PROGRAMME_FIXTURE_DATA_ONLY=1" TIMEOUT 120)
    elseif(name STREQUAL "test_channels_classic_run")
        # Runs the real cascade.exe; the programme-audio fixture is fitted for the part that has the "Playing sound from" banner up.
        add_dependencies(${name} programme_audio_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:programme_audio_fixture>")
    elseif(name STREQUAL "test_track_photo_app")
        # Runs the real cascade.exe (built first) with the track fixture (one aircraft with an ICAO
        # address) and the photo fixture fitted, opens the aircraft's details from its map page's
        # list, and reads from the UI census and the fixture's call log that the photo is drawn
        # with its credit, opens its page when clicked, and is let go when the details close.
        add_dependencies(${name} track_probe_fixture photo_probe_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:track_probe_fixture>"
                 "$<TARGET_FILE:photo_probe_fixture>")
    elseif(name STREQUAL "test_engine_preset_rate")
        add_dependencies(${name} required_rate_fixture floor_rate_fixture)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:required_rate_fixture>" "$<TARGET_FILE:floor_rate_fixture>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
    elseif(name STREQUAL "test_viewport_fallback_app")
        # Runs the real cascade.exe (built first) with the track fixture's map page, the plugin store
        # and the Fitted modules window open as separate windows, has the backend refuse the next
        # window part-way through the run (FOXSDR_TEST_VIEWPORT_REFUSE_AT), and reads from the
        # self-capture's window list that every page is then wholly inside the main window.
        add_dependencies(${name} track_probe_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:track_probe_fixture>")
    elseif(name STREQUAL "test_patch_blueprints_app")
        # Fits the preset probe (text and picture decoder, one preset) in a real AppWindow, stops
        # it, places its blueprints and runs one on the signal generator - built first.
        add_dependencies(${name} preset_probe_fixture)
        # (the _stepped and _free variants the pass seam adds - the test is converted for the engine extraction, 0.99.97 merge - are handed the same module)
        set(CASCADE_TEST_ARGS_${name} "$<TARGET_FILE:preset_probe_fixture>")
        add_test(NAME ${name} COMMAND ${name} ${CASCADE_TEST_ARGS_${name}})
    elseif(name STREQUAL "test_row_keys_app")
        # Runs the real cascade.exe (built first) with the row-keys fixture fitted and pinned to run,
        # opens its panel from the DECODE bank's row, presses its rows with the input script and reads
        # from the UI census and from the fixture's own log that a pressable row (0.99.77) is listed,
        # that a press reaches the plugin's poll_command with the id, and that sixteen commands are
        # sixteen keys on its page.
        add_dependencies(${name} row_keys_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:row_keys_fixture>")
    elseif(name STREQUAL "test_open_ask_app")
        # Runs the real cascade.exe with the open-request fixture fitted: a press on its panel's row brings up the confirmation, and nothing opens
        # (a stand-in records what would have) before the Open key.
        add_dependencies(${name} open_ask_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:open_ask_fixture>")
    elseif(name STREQUAL "test_fax_picture_app")
        # Runs the real cascade.exe (built first) with the fax-picture fixture fitted and pinned to run,
        # opens its recorder (a fax instrument) from the DECODE bank's row, and reads from the UI census
        # that the decoded picture is drawn inside the recorder, fitted with its aspect kept, with the
        # memory's key row beside it; and from the fixture's own log that a click on that picture
        # reaches CascadeImageInputApi::press in native pixels and a click on the key row reaches
        # poll_command, with the separate picture window never opened.
        add_dependencies(${name} fax_picture_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:fax_picture_fixture>")
    elseif(name STREQUAL "test_plugin_pressure_app")
        # The "computer is short" offer in the real classic window (lane TB1, 0.99.120): the fixture module copied three times, a short computer made by FOXSDR_TEST_PRESSURE_SHORT.
        add_dependencies(${name} fixture_fz1_plugin cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:fixture_fz1_plugin>")
    elseif(name STREQUAL "test_plugin_inuse_app")
        # Runs the real cascade.exe (built first) with the same two modules fitted, and the preset
        # probe beside them, and reads from the modules' own event logs WHEN the host creates and
        # destroys their decoders (0.99.73: a plugin runs only while it is used).
        add_dependencies(${name} rescan_probe_a image_probe_fixture preset_probe_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:rescan_probe_a>"
                 "$<TARGET_FILE:image_probe_fixture>" "$<TARGET_FILE:preset_probe_fixture>")
    elseif(name STREQUAL "test_patch_info_pane")
        # Runs the real cascade.exe; the two long-named decoders are fitted for the parts bin and the rail's picture row.
        add_dependencies(${name} longname_tv_fixture longname_hf_fixture manyname_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:longname_tv_fixture>" "$<TARGET_FILE:longname_hf_fixture>"
                 "$<TARGET_FILE:manyname_fixture>")
    elseif(name STREQUAL "test_plugin_pathpick_app")
        # Runs the real cascade.exe (built first) with the settings fixture module fitted, presses
        # the BROWSE key its PATH field draws (0.99.74) with the file dialog's answer given by the
        # FOXSDR_FILE_PICK seam, and reads the chosen path back from the config the run leaves.
        add_dependencies(${name} settings_ui_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:settings_ui_fixture>")
    elseif(name STREQUAL "test_import_dialog_app")
        # Runs the real cascade.exe (built first) with TOOLS > Bookmarks open and a name in its
        # import box (FOXSDR_BOOKMARK_IMPORT), presses Import and the window's keys with the input
        # script, and reads the window's parts from the UI census, whether it is still up from the
        # screenshot's window list, and the rows from the bookmarks file the run leaves (0.99.80).
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_iq_file_box_app")
        # Runs the real cascade.exe (built first) with a recording as the saved I/Q file, presses the
        # Source row's Browse and Open keys and pastes into its box with the input script (the file
        # dialog answered by FOXSDR_FILE_PICK, the paste from the scripted clipboard), and reads the
        # row's parts from the UI census, the log the run leaves and the config it saves (2026-10-29).
        add_dependencies(${name} cascade)
        add_test(NAME ${name} COMMAND ${name})
    elseif(name STREQUAL "test_soapy_enum_proc" AND TARGET soapy_fault_fixture)
        # Hands the fault fixture's directory to the real enumeration child;
        # cascade.exe is built first because that block runs it.
        add_dependencies(${name} soapy_fault_fixture soapy_fault_fixture_b soapy_sdrplay_fixture
                         late_fault_fixture cascade)
        # The second argument is the late-mapped DLL's full path, handed to the
        # fault fixture through the environment (its "late" stage). The third
        # is the second faulting driver's directory.
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE_DIR:soapy_fault_fixture>"
                 "$<TARGET_FILE:late_fault_fixture>" "$<TARGET_FILE_DIR:soapy_fault_fixture_b>")
    elseif(name STREQUAL "test_foreign_modules" AND TARGET late_fault_fixture)
        # The arrival test copies this DLL into a scratch folder - outside the test's own
        # folder and outside Windows' - and loads it for real; built first. The DLL is
        # mapped only when something loads it and does nothing when it is, which is all
        # a stand-in for another program's injected overlay has to be.
        add_dependencies(${name} late_fault_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:late_fault_fixture>")
    elseif(name STREQUAL "test_foreign_modules_app" AND TARGET late_fault_fixture)
        # The same DLL, mapped by the REAL cascade.exe on a frame of its own
        # (CASCADE_FOREIGN_MODULE_TEST) so the arrival reaches the real log through the
        # real frame loop; both built first.
        add_dependencies(${name} late_fault_fixture cascade)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:late_fault_fixture>")
    elseif(name STREQUAL "test_engine_api_source_kinds")
        # An I/Q file of the slint drive set plays as a second radio (multi-radio stage 7): the fixture folder is argument 1.
        add_test(NAME ${name} COMMAND ${name} "${CMAKE_SOURCE_DIR}/src/slint/tests/drive/fixtures")
    elseif(name STREQUAL "test_engine_api_decode_radio")
        # Real decoder modules (the installed ones; the test skips without them) on radios 2 to 5, each on its own fixture file (stage 7).
        add_test(NAME ${name} COMMAND ${name} "${CMAKE_SOURCE_DIR}/src/slint/tests/drive/fixtures")
        # Without the modules it exits 0 having run no decoder: ctest must say SKIPPED for that, not "Passed" in 0.03 s.
        set_tests_properties(${name} PROPERTIES SKIP_REGULAR_EXPRESSION "SKIPPED: the installed decoder modules")
    elseif(name STREQUAL "test_engine_api_plugin_radio")
        # The radio probe, copied into scratch plugin folders by the test (plugins per radio, stage 6).
        add_dependencies(${name} radio_probe_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:radio_probe_fixture>")
    elseif(name IN_LIST CASCADE_HOSTILE_TESTS)
        # The hostile-plugin fixture (plugin containment P2) copied into scratch plugin folders by the test.
        add_dependencies(${name} hostile_fixture)
        if(name STREQUAL "test_plugin_hostile_loop")
            add_dependencies(${name} foxsdr-engine)   # (it runs the real engine binary as a child)
        endif()
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:hostile_fixture>")
    elseif(name IN_LIST CASCADE_FAULT_PROBE_TESTS)
        # The fault probe (plugin containment P1) copied into scratch plugin folders by the test, and - for the ones that spawn the real
        # binaries - the engine and the window built first.
        add_dependencies(${name} fault_probe_fixture)
        if(name STREQUAL "test_plugin_crashloop")
            add_dependencies(${name} foxsdr-engine)
        endif()
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:fault_probe_fixture>")
    elseif((name STREQUAL "test_fetch_place" OR name STREQUAL "test_update_setup" OR name STREQUAL "test_update_setup_app") AND TARGET update_setup_fixture)
        # Run as a "running update setup" under the setup's own file name (see the fixture above).
        add_dependencies(${name} update_setup_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:update_setup_fixture>")
    elseif(name STREQUAL "test_win_exit_record" AND TARGET exit_probe_md)
        add_dependencies(${name} exit_probe_md exit_probe_mt)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:exit_probe_md>" "$<TARGET_FILE:exit_probe_mt>")
    elseif(name STREQUAL "test_crash_late_module" AND TARGET late_fault_fixture)
        # Loads the late fixture by full path after arming its handlers.
        add_dependencies(${name} late_fault_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:late_fault_fixture>")
    elseif((name STREQUAL "test_crash_capture" OR name STREQUAL "test_gfx_freeze_marker") AND TARGET fake_gfx_driver_fixture)
        # The stand-in graphics driver (ig11icd64.dll): the graphics-fault marker, left by a fault inside it or by a window thread frozen inside it.
        add_dependencies(${name} fake_gfx_driver_fixture)
        add_test(NAME ${name} COMMAND ${name} "$<TARGET_FILE:fake_gfx_driver_fixture>")
    else()
        add_test(NAME ${name} COMMAND ${name})
    endif()
    # A liveness bug (stuck spin loop, deadlock) must fail the suite, not hang
    # it forever — ctest's default per-test timeout is 1500 s.
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
    if(name STREQUAL "test_extio")
        set_tests_properties(${name} PROPERTIES TIMEOUT 300)   # real helper processes, real hangs and floods, timed: slow under load
    endif()
    if(name STREQUAL "test_engine_api_hpsdr_frequency")
        # Q6 starts an engine for every LO / mode / offset / tune combination (451 checks, lane FQ1 round 2): 254 s alone on a quiet PC (2026-12-10), past 120 s
        set_tests_properties(${name} PROPERTIES TIMEOUT 900)
    endif()
    if(name STREQUAL "test_radio_reports_engine")
        # some forty engines built one after another, with real network waits: about a minute alone, past 120 s beside other builds (2026-11-30)
        set_tests_properties(${name} PROPERTIES TIMEOUT 300)
    endif()
    if(name STREQUAL "test_engine_api_notices" OR name STREQUAL "test_engine_api_store_latest" OR name STREQUAL "test_engine_api_store_rescans")
        set_tests_properties(${name} PROPERTIES TIMEOUT 300)   # a dozen engines, real modules, store runs
    endif()
    # Every MCP tool with every argument shape, in every transmit state, at the server's own rate of calls (lane E20, mcp_tx_sweep.hpp): paced, so long.
    if(name STREQUAL "test_engine_api_mcp_tx")
        set_tests_properties(${name} PROPERTIES TIMEOUT 300)
    endif()
    # The receiver's own server moving the receiver is one of the routes both sweeps hold: the SpyServer stand-in, as a peer (tests/spy_peer.cpp).
    if(name STREQUAL "test_engine_api_remote_tx" OR name STREQUAL "test_engine_api_txplugin")
        target_sources(${name} PRIVATE spy_peer.cpp)
    endif()
    if(name STREQUAL "test_engine_api_remote_tx")
        # section G reads the source tree: the pinned list of routes that reach a radio without a click at the window
        target_compile_definitions(${name} PRIVATE CASCADE_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
    endif()
    # The first-run setup models (lane SM1) read resources/setup, tests/fixtures and their own sources from the tree.
    if(name STREQUAL "test_setup_fit" OR name STREQUAL "test_setup_flow" OR name STREQUAL "test_setup_host" OR name STREQUAL "test_setup_existing" OR name STREQUAL "test_setup_pages")
        target_compile_definitions(${name} PRIVATE CASCADE_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
    endif()
    # Every other outside route over its real transport, in every transmit state, with real waits for each answer (lane E20B, remote_tx_sweep.hpp): long.
    if(name STREQUAL "test_engine_api_remote_tx" OR name STREQUAL "test_engine_api_txplugin")
        set_tests_properties(${name} PROPERTIES TIMEOUT 900)
    endif()
    # For the sanitizer block at the end of this file: every test this loop
    # registers, by name.
    list(APPEND CASCADE_ALL_TEST_NAMES ${name})
endforeach()

# THE WINDOW TESTS AGAINST THE ENGINE'S PASS ON ITS OWN THREAD (the pump move's step P5; tests/pass_seam.hpp). A hermetic window test is its
# own pump: it never starts the engine's control thread and runs one frame's engine part by hand. Every test that says "one pass" through
# the seam is registered again, with FOXSDR_TEST_PASS set, so the same test runs against the pass on the control thread:
#   _stepped  the thread exists and runs a whole pass (its three parts in turn) each time the test asks for one, and the test waits for it -
#             the same order as inline, on the real thread (onControlThread(), the directive handshake and the table's thread gating are real)
#   _free     the thread free-runs (3 ms) and "one pass" is Engine::runPassNow() - passes of its own beside the test's. Only for the tests
#             that touch the engine through the session and the published state; a test that reads or writes an engine field directly races
#             the pass in this mode (that is a finding about the test, listed beside the names below, not something to paper over)
# (Under a ThreadSanitizer build only the _free variants are registered, and tests/tsan.cmake selects them: that is where a window test's
# thread meets the free-running pass. The stepped ones order threads and cannot race, so a sanitizer build does not register them.)
if(NOT CASCADE_SANITIZE_ENABLED OR CASCADE_SANITIZE_THREAD)
    # THE FREE-RUNNING SET (the pump move's P6): every window test that reaches the engine only through the session, the published state,
    # the seam's passseam::on/read (the work runs ON THE PASS THREAD with the pass out of the way) or a documented thread-safe accessor.
    #   P5 had 11 in: test_airspy_app test_config_snapshot_app test_gps_window test_map_window test_panel_note_once
    #       test_patch_graph_draft_input test_plugin_window test_rail_reads test_remote_key_release test_scanner_draft_input
    #       test_usage_diag_window.
    #   P6 CONVERTED the 14 that P5 left out (each read or wrote engine fields from the test's thread beside the pass: crashes, 7/8, 2/8):
    #       test_apply_command test_bias_key_app test_converter_app_paths test_decoders_mute_grants test_fitted_modules_window
    #       test_patch_add_radio_part test_plugin_store_window test_radio_panel_reads test_recorder_bookmarks_scanner test_scope_window
    #       test_snapshot_app test_soundcard_app_paths test_source_section_window test_tuning_surface
    #     by moving every engine touch onto passseam::on/read and, where an assertion is about what happens BETWEEN two passes ("the click
    #     only queued it", "nothing is applied yet"), holding the pass for that stretch only (a posted job that blocks the pass thread, or
    #     Engine::TestHooks::betweenPublishes parking it between the two publishes) - the pass free-runs everywhere else. Each ran inline 3,
    #     stepped 5, free solo 8 and free under load 24 (six copies at once) green, with a break-it. ONE CHECK stays stepped-only, in
    #     test_recorder_bookmarks_scanner D: the scanner's "Scanning | 144.0000 MHz" right after START is tick-exact (a free pass ticks on
    #     its own clock); in free mode it is skipped, said so, and the readout is checked against the scanner's own frequency under a hold.
    #   (docs/engine-stage4.md, the P6 record, has the per-test detail.)
    set(CASCADE_FREE_PASS_TESTS test_airspy_app test_config_snapshot_app test_gps_window test_map_window
        test_panel_note_once test_patch_graph_draft_input test_plugin_window test_rail_reads test_remote_key_release
        test_scanner_draft_input test_usage_diag_window
        test_apply_command test_bias_key_app test_converter_app_paths test_decoders_mute_grants test_fitted_modules_window
        test_patch_add_radio_part test_plugin_store_window test_radio_panel_reads test_recorder_bookmarks_scanner test_scope_window
        test_snapshot_app test_soundcard_app_paths test_source_section_window test_tuning_surface
        # stub batch B13 (SAFETY): the plugin's key on the pass against the page's session, the TX thread and the DSP thread - inline 3, stepped 3, free 5 green
        test_tx_audio_app
        # the 0.99.97 merge: the saved radio's retry is the ENGINE's (the pass's) and the blueprints' placement is the window's against the engine's graph
        # - both were master's single-thread window tests; converted, they run on the pass's own thread too (and, under TSan, on both)
        test_saved_radio_retry_app test_patch_blueprints_app
        # shell retirement R5: the window's half of the settings sent to the engine and read back through the table - the window's looks against the pass's
        # own thread (the engine is touched only through its thread-safe accessors)
        test_interface_half_app)
    foreach(src ${CASCADE_TESTS})
        get_filename_component(_name "${src}" NAME_WE)
        file(STRINGS "${src}" _seam REGEX "^[ \t]*#[ \t]*include[ \t]*\"pass_seam[.]hpp\"")
        if(_seam AND TARGET ${_name})
            # THE VARIANTS RUN THE TEST'S OWN COMMAND, arguments included: a test that is handed the probe modules it drives (the plugin
            # tests) names them in CASCADE_TEST_ARGS_<name> where it is registered, and every variant is handed them too.
            set(_base_cmd ${_name} ${CASCADE_TEST_ARGS_${_name}})
            if(NOT CASCADE_SANITIZE_ENABLED)
                add_test(NAME ${_name}_stepped COMMAND ${_base_cmd})
                set_tests_properties(${_name}_stepped PROPERTIES ENVIRONMENT "FOXSDR_TEST_PASS=stepped" TIMEOUT 120)
            endif()
            if(${_name} IN_LIST CASCADE_FREE_PASS_TESTS)
                add_test(NAME ${_name}_free COMMAND ${_base_cmd})
                set_tests_properties(${_name}_free PROPERTIES ENVIRONMENT "FOXSDR_TEST_PASS=free" TIMEOUT 120)
                if(CASCADE_SANITIZE_ENABLED)
                    # (the sanitizer block below sets the runtime options and adds FOXSDR_TEST_PASS=free back for the names ending _free)
                    list(APPEND CASCADE_ALL_TEST_NAMES ${_name}_free)
                endif()
            endif()
        endif()
    endforeach()
    # THE RADIO REPORT SCENARIOS, STEPPED, NEED THE LIMIT THEIR INLINE RUN HAS (lane RR1): the same forty-odd engines, 83 s a run with four at once and no load, so
    # 120 s is one busy PC away; the inline program took up to 130 s under load.
    if(TEST test_radio_reports_engine_stepped)
        set_tests_properties(test_radio_reports_engine_stepped PROPERTIES TIMEOUT 300)
    endif()
endif()

# THE REAL-BINARY TESTS ALSO RUN WITH THE ENGINE'S PASS FREE-RUNNING (the pump move's step P5, adopted decision 3). A bounded run (--frames N)
# STEPS the pass from the frame - so N frames is the same N frames and a picture at a frame is reproducible - and these eleven assert
# invariants, not frame-exact states, so they hold with the pass running on its own thread beside the frame as it does in the product:
# FOXSDR_PASS=free (read by AppWindow::run; the child process inherits it). Each ran six more times on top of its first green (11 of 11
# 6/6). OUT, because they are frame-exact: test_bias_key_run (a scripted click at a fixed frame expects the dialog and the lamp a few frames
# later: 5 of 6 - a pass at 60 a second has not answered by then at 1300 frames a second) and test_main_view (the UI census walks the rail's
# banks by frame number: 5 of 6); test_theme_census (sixteen layouts photographed at fixed frames) was not run free at all. The picture
# campaigns stay stepped.
if(NOT CASCADE_SANITIZE_ENABLED)
    foreach(_t IN ITEMS test_config test_crash_upload test_diag_hang test_diagnostics test_gps_app test_patch_map_credit
                       test_plugin_status_report test_shell_open test_shutdown_budget test_startup_state test_stop_ends_recordings)
        if(TARGET ${_t})
            add_test(NAME ${_t}_free COMMAND ${_t})
            set_tests_properties(${_t}_free PROPERTIES ENVIRONMENT "FOXSDR_PASS=free" TIMEOUT 300)
            # The stepped test and its _free twin are the same program in the same working directory: files they make there by name
            # (test_diag_hang's cascade-hang-suppressed-0 was deleted under the other one: "filesystem error: cannot check if file is empty",
            # std::terminate, in a parallel ctest run) collide when both run at once, so a pair never runs together.
            if(TEST ${_t})
                set_property(TEST ${_t} APPEND PROPERTY RESOURCE_LOCK ${_t}_and_free)
                set_property(TEST ${_t}_free APPEND PROPERTY RESOURCE_LOCK ${_t}_and_free)
            endif()
        endif()
    endforeach()
endif()

# NO TEST MAKES A SOUND (tests/test_silent_audio.cpp): it reads the settings guard's JSON (tests/silent_run.hpp).
if(TARGET test_silent_audio)
    target_link_libraries(test_silent_audio PRIVATE cascade_json)
endif()

# TESTS THAT RUN THE APPLICATION ITSELF (CASCADE_APP_BINDIR/cascade.exe, or
# the exe beside the test binaries' parent for the Soapy child tests). Building
# one of them alone must rebuild the application too, or its end-to-end half
# drives whatever stale cascade.exe the build tree last held.
foreach(_runs_app IN ITEMS test_bias_key_run test_channels_classic_run test_crash_upload test_diag_hang test_diagnostics test_plugin_status_report
                           test_gps_app test_problem_report_app test_shutdown_budget test_startup_state
                           test_stop_ends_recordings test_theme_census test_tester_usage_app test_ui_scale_app test_soapy_enum_proc test_mute_lamp_app
                           test_soapy_source test_plugin_fault_notice_app test_update_setup_app)
    if(TARGET ${_runs_app})
        add_dependencies(${_runs_app} cascade)
    endif()
endforeach()

# THE foxsdr-engine TESTS (stages 7b, 7c, 7d and 7e) spawn the engine executable - and the window application where they compare
# against it (--version, --selftest, the refused --seconds) - so both are built first, or an end-to-end half would
# drive whatever stale binary the build tree last held. They link the engine alone (no window include in them).
foreach(_t IN ITEMS test_engine_main_version test_engine_main_args test_engine_main_helpers test_engine_main_smoke
                    test_engine_main_links_headless test_engine_main_config_roundtrip test_engine_main_clean_exit_marker
                    test_engine_main_damaged_config test_engine_main_second_instance_refused
                    test_engine_main_sigterm test_engine_main_sigterm_wedged test_engine_main_provision
                    test_engine_main_password_not_in_argv test_tester_host_only test_engine_main_sentinel
                    test_engine_service_lost_settings)
    if(TARGET ${_t})
        add_dependencies(${_t} foxsdr-engine cascade)
    endif()
endforeach()
# STAGE 7g: what is beside the engine and what is kept of it (tests/test_engine_packaging.cpp). It reads the built
# executables, so both are built first; FOXSDR_ENGINE_BINDIR is where the build put foxsdr-engine, to be compared
# with CASCADE_APP_BINDIR (where cascade is): the staging is "beside both" only while they are one directory.
if(TARGET test_engine_packaging)
    add_dependencies(test_engine_packaging foxsdr-engine cascade)
    target_compile_definitions(test_engine_packaging PRIVATE
        FOXSDR_ENGINE_BINDIR="$<TARGET_FILE_DIR:foxsdr-engine>")
endif()
# ...and the configure-level proof of CASCADE_BUILD_INTERFACE=OFF (tests/engine_only_configure.cmake): a nested configure of
# this project, option OFF and OpenGL disabled, in a scratch directory, must succeed; the same with the option ON must fail
# (so the first is not vacuous); and the OFF tree's staging must land. No build of the engine happens inside it (CI's
# linux-engine-only job and the stage's record do that). Its generator, platform, toolchain and triplet are this build's.
add_test(NAME engine_only_configure
    COMMAND ${CMAKE_COMMAND}
            -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DSCRATCH=${CMAKE_CURRENT_BINARY_DIR}/engine_only_configure
            "-DGENERATOR=${CMAKE_GENERATOR}"
            "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}"
            "-DTOOLCHAIN=${CMAKE_TOOLCHAIN_FILE}"
            "-DTRIPLET=${VCPKG_TARGET_TRIPLET}"
            -DCONFIG=$<CONFIG>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/engine_only_configure.cmake)
set_tests_properties(engine_only_configure PROPERTIES TIMEOUT 600)

# The Linux release tarball's read-back (tools/check-linux-tarball.sh, called by .github/workflows/build.yml) proves it can FAIL:
# its --self-test builds small archives of stand-in scripts and shows the check accepting a good one and refusing one without the
# engine, without cascade, without a band plan, without the firmware notice, of the wrong version, and one that does not exist.
# Run through a bash when there is one: Git's on Windows (named, NOT the first on PATH: that can be WSL's launcher), the system's
# elsewhere. No bash, no test: it says so.
if(WIN32)
    find_program(CASCADE_TEST_BASH NAMES bash HINTS "$ENV{ProgramFiles}/Git/bin" "$ENV{ProgramFiles}/Git/usr/bin" NO_DEFAULT_PATH)
else()
    find_program(CASCADE_TEST_BASH NAMES bash)
endif()
if(CASCADE_TEST_BASH)
    add_test(NAME release_tarball_check_selftest
        COMMAND ${CASCADE_TEST_BASH} ${CMAKE_SOURCE_DIR}/tools/check-linux-tarball.sh --self-test)
    set_tests_properties(release_tarball_check_selftest PROPERTIES TIMEOUT 120)
else()
    message(STATUS "no bash: release_tarball_check_selftest is not registered")
endif()

# STAGE 7d: the wedged-stop test runs the production budget once (a stop wedged for 120 s, ended at 53 s + the 5 s grace),
# on top of its seven-second cases, so the default 120 s is not enough; a bound that holds with room under a loaded machine.
if(TARGET test_engine_main_sigterm_wedged)
    set_tests_properties(test_engine_main_sigterm_wedged PROPERTIES TIMEOUT 360)
endif()

# THE STAGE-1 FIXTURE PLUGIN (engine extraction, docs/engine-stage1.md): a
# real module - a decoder, two presets and a command key - so
# test_apply_command applies the plugin ops to a loaded plugin. Built beside
# the tests; the test copies it into its OWN scratch plugin directory
# (AppWindow::testHooks_.pluginDir), never where other tests look.
add_library(fixture_stage1_plugin SHARED fixture_stage1_plugin.cpp)
target_include_directories(fixture_stage1_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
add_dependencies(test_apply_command fixture_stage1_plugin)
target_compile_definitions(test_apply_command PRIVATE
    FIXTURE_STAGE1_PLUGIN="$<TARGET_FILE:fixture_stage1_plugin>")
# THE STACK OF test_engine_service_options (plugin containment P1, docs/engine-stage4.md 6.28): its main() keeps one EngineService (an Engine by value) per scenario in one
# frame - 962 KB of the 1 MB default stack on MSVC, measured from a crash in __chkstk under ConfigStore::load when the Engine grew by the containment's few hundred
# bytes. The test was one scenario away from the edge before this change and nothing about the product moved; the headroom is the test host's to give.
if(MSVC AND TARGET test_engine_service_options)
    target_link_options(test_engine_service_options PRIVATE /STACK:8388608)
endif()
# THE STACK OF test_config (engine serial lane A): its main() keeps hundreds of AppConfig scenarios in one frame - 1,005,800 bytes (dumpbin /disasm of test_config.obj: the __chkstk size) against the 1 MB
# default stack on MSVC. About half the runs died with 0xC00000FD under ConfigStore::load (fault offsets in ntdll; the same binary with /STACK:8388608 passed 14 of 14). The frame was already at the edge before
# this lane (its additions to main are assignments, no new locals); nothing about the product moved, the headroom is the test host's to give.
if(MSVC AND TARGET test_config)
    target_link_options(test_config PRIVATE /STACK:8388608)
endif()
# THE STACK OF test_audio_lead_app (engine merge 11): its th::applyConfig helper keeps AppConfig scenarios in one frame - 0xF42E0 = 1,000,160 bytes (dumpbin /disasm of the object: the __chkstk size) against the 1 MB
# default stack on MSVC. Security lane 2 added two std::string members to AppConfig (tciAllow, catAllow) and the frame went over the edge: the test died with 0xC00000FD before its first line, alone, in both
# variants. Nothing about the product moved; same remedy as test_config above, the headroom is the test host's to give.
if(MSVC AND TARGET test_audio_lead_app)
    target_link_options(test_audio_lead_app PRIVATE /STACK:8388608)
endif()
# THE STACK OF test_radio_reports_engine (lane RR1): its main() holds some twenty test windows in one frame. The optimiser overlapped their slots (0x5C990 = 379 KB, dumpbin /disasm: the __chkstk size) until
# a few more statements went into main, and then did not (0x206E10 = 2.1 MB): 0xC00000FD before the first line. Same remedy as above; nothing about the product moved.
if(MSVC AND TARGET test_radio_reports_engine)
    target_link_options(test_radio_reports_engine PRIVATE /STACK:8388608)
endif()
# THE GROUP-8 FIXTURE (window port group 8, API 0.3 section 8.7): a second real module - an I/Q
# decoder (mute-while-running defaults ON), a DEVICE-CENTRE preset, a preset the host drops, a
# preset with no label, and two marks on the spectrum - loaded beside the stage-1 fixture by the
# tests that read the plugin lists (test_engine_api_03 groups M, test_decoders_mute_grants). Each
# copies them into a plugin directory of its own (Engine::testHooks_.pluginDir).
add_library(fixture_group8_plugin SHARED fixture_group8_plugin.cpp)
target_include_directories(fixture_group8_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
foreach(_t IN ITEMS test_engine_api_03 test_engine_publish_alloc test_decoders_mute_grants test_fitted_modules_window test_plugin_store_window test_plugin_window test_plugin_status_report)
    if(TARGET ${_t})
        add_dependencies(${_t} fixture_stage1_plugin fixture_group8_plugin)
        target_compile_definitions(${_t} PRIVATE
            FIXTURE_STAGE1_PLUGIN="$<TARGET_FILE:fixture_stage1_plugin>"
            FIXTURE_GROUP8_PLUGIN="$<TARGET_FILE:fixture_group8_plugin>")
    endif()
endforeach()
# THE SETTINGS FIXTURE THROUGH THE TABLE (stub campaign B9, API 0.3 9.7): test_engine_api_settings fits tests/fixtures/settings_ui_plugin.cpp into a plugin
# directory of its own (Engine::testHooks_.pluginDir) and holds PLUGIN_SETTINGS, its facts and FOXAPP_OP_PLUGIN_SETTING_EDIT against the real engine.
if(TARGET test_engine_api_settings)
    add_dependencies(test_engine_api_settings settings_ui_fixture)
    target_compile_definitions(test_engine_api_settings PRIVATE
        FIXTURE_SETTINGS_UI_PLUGIN="$<TARGET_FILE:settings_ui_fixture>")
endif()
# THE SETTINGS-FOLLOW FIXTURE (0.99.118): one source, two declared names, so test_engine_api_settings_follow can install a plugin and then the
# same plugin renamed under one catalogue id. It reads its settings only when it first starts and when settings_seq moves.
foreach(_fv IN ITEMS Old New)
    string(TOLOWER "${_fv}" _fvl)
    add_library(settings_follow_fixture_${_fvl} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/settings_follow_plugin.cpp")
    target_include_directories(settings_follow_fixture_${_fvl} PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    if(_fv STREQUAL "Old")
        set(_fver "1.0.0")
    else()
        set(_fver "2.0.0")
    endif()
    target_compile_definitions(settings_follow_fixture_${_fvl} PRIVATE SETTINGS_FOLLOW_NAME="Follow Fixture ${_fv}" SETTINGS_FOLLOW_VERSION="${_fver}")
    set_target_properties(settings_follow_fixture_${_fvl} PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_follow/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_follow/$<CONFIG>")
endforeach()
# A MODULE WITH A ROW-ONLY COMMAND, FITTED INTO THE WINDOW (lane O2; src/slint/tests/drive/setup-walkthrough-row-only.txt): the settings-follow fixture (a plate key and a key
# only a row presses) copied under the file name of the SID monitor, which has a setup guide, into the wg3 fixture folder. The setup key sits after the keys DRAWN,
# and a registered command that is row-only is not drawn: the key's index must count the drawn ones. Windows only: the guide table holds the Windows rules only.
if(WIN32)
    add_custom_command(TARGET wg3_plugins POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:settings_follow_fixture_new>" "${CMAKE_CURRENT_BINARY_DIR}/wg3_plugins/sid-monitor-0.1.1-abi3-win-x64.dll"
        COMMENT "wg3_plugins: the row-only fixture under the SID monitor's file name")
    add_dependencies(wg3_plugins settings_follow_fixture_new)
endif()
if(TARGET test_engine_api_settings_follow)
    add_dependencies(test_engine_api_settings_follow settings_follow_fixture_old settings_follow_fixture_new)
    target_compile_definitions(test_engine_api_settings_follow PRIVATE
        FIXTURE_FOLLOW_OLD="$<TARGET_FILE:settings_follow_fixture_old>"
        FIXTURE_FOLLOW_NEW="$<TARGET_FILE:settings_follow_fixture_new>")
endif()
# THE PAGER PROBE (lane E32, the patch's Table part): a decoder that says a line every tenth of a second, built twice - one with CASCADE_FLAG_PRIVATE_DATA, as the pager plugins have it, and one
# without - so test_engine_api_patch_table can follow where a running patch's decoder text goes.
foreach(_pp IN ITEMS private open)
    add_library(pager_probe_fixture_${_pp} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/pager_probe_plugin.cpp")
    target_include_directories(pager_probe_fixture_${_pp} PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    if(_pp STREQUAL "private")
        target_compile_definitions(pager_probe_fixture_${_pp} PRIVATE PAGER_PROBE_PRIVATE)
    endif()
    set_target_properties(pager_probe_fixture_${_pp} PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_pager/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_pager/$<CONFIG>")
endforeach()
if(WIN32)
    add_dependencies(wg3_plugins pager_probe_fixture_private pager_probe_fixture_open)
endif()
if(TARGET test_engine_api_patch_table)
    add_dependencies(test_engine_api_patch_table pager_probe_fixture_private pager_probe_fixture_open)
    target_compile_definitions(test_engine_api_patch_table PRIVATE
        FIXTURE_PAGER_PRIVATE="$<TARGET_FILE:pager_probe_fixture_private>"
        FIXTURE_PAGER_OPEN="$<TARGET_FILE:pager_probe_fixture_open>")
endif()
# THE PATCH-FOLLOW FIXTURE (0.99.118, lane E38): one I/Q decoder source built twice, as the old and the new file of one plugin, so test_engine_api_patch_follow can
# update a plugin under a saved patch.
foreach(_fv IN ITEMS Old New)
    string(TOLOWER "${_fv}" _fvl)
    add_library(patch_follow_fixture_${_fvl} MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/patch_follow_plugin.cpp")
    target_include_directories(patch_follow_fixture_${_fvl} PRIVATE "${CMAKE_SOURCE_DIR}/src/core")
    if(_fv STREQUAL "Old")
        set(_fver "1.0.0")
    else()
        set(_fver "2.0.0")
    endif()
    target_compile_definitions(patch_follow_fixture_${_fvl} PRIVATE PATCH_FOLLOW_VERSION="${_fver}")
    set_target_properties(patch_follow_fixture_${_fvl} PROPERTIES
        PREFIX ""
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_patch_follow_${_fvl}/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture_patch_follow_${_fvl}/$<CONFIG>")
endforeach()
if(TARGET test_engine_api_patch_follow)
    add_dependencies(test_engine_api_patch_follow patch_follow_fixture_old patch_follow_fixture_new)
    target_compile_definitions(test_engine_api_patch_follow PRIVATE
        FIXTURE_PATCH_FOLLOW_OLD="$<TARGET_FILE:patch_follow_fixture_old>"
        FIXTURE_PATCH_FOLLOW_NEW="$<TARGET_FILE:patch_follow_fixture_new>")
endif()
if(TARGET test_engine_api_notices)
    add_dependencies(test_engine_api_notices notices_fixture_v1 notices_fixture_v11 notices_fixture_v2 notices_fixture_two settings_ui_fixture settings_ui_fixture_0117)
    target_compile_definitions(test_engine_api_notices PRIVATE
        FIXTURE_NOTICES_V1="$<TARGET_FILE:notices_fixture_v1>"
        FIXTURE_NOTICES_V11="$<TARGET_FILE:notices_fixture_v11>"
        FIXTURE_NOTICES_V2="$<TARGET_FILE:notices_fixture_v2>"
        FIXTURE_NOTICES_TWO="$<TARGET_FILE:notices_fixture_two>"
        FIXTURE_PLAIN_NOW="$<TARGET_FILE:settings_ui_fixture>"
        FIXTURE_PLAIN_0117="$<TARGET_FILE:settings_ui_fixture_0117>"
        NOTICES_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
endif()
# THE NEWEST VERSION ON A PRESS (0.99.118, lane E33): the same fixture modules in the versions a catalogue moves through.
if(TARGET test_engine_api_store_latest)
    add_dependencies(test_engine_api_store_latest notices_fixture_v1 notices_fixture_v11 notices_fixture_v2 notices_fixture_two notices_fixture_two_v11)
    target_compile_definitions(test_engine_api_store_latest PRIVATE
        FIXTURE_NOTICES_V1="$<TARGET_FILE:notices_fixture_v1>"
        FIXTURE_NOTICES_V11="$<TARGET_FILE:notices_fixture_v11>"
        FIXTURE_NOTICES_V2="$<TARGET_FILE:notices_fixture_v2>"
        FIXTURE_NOTICES_TWO="$<TARGET_FILE:notices_fixture_two>"
        FIXTURE_NOTICES_TWO_V11="$<TARGET_FILE:notices_fixture_two_v11>")
endif()
# ONE RESCAN PER STORE RUN (0.99.118, fix lane A1): the same fixture modules as the newest-version test.
if(TARGET test_engine_api_store_rescans)
    add_dependencies(test_engine_api_store_rescans notices_fixture_v1 notices_fixture_v11 notices_fixture_v2 notices_fixture_two notices_fixture_two_v11)
    target_compile_definitions(test_engine_api_store_rescans PRIVATE
        FIXTURE_NOTICES_V1="$<TARGET_FILE:notices_fixture_v1>"
        FIXTURE_NOTICES_V11="$<TARGET_FILE:notices_fixture_v11>"
        FIXTURE_NOTICES_V2="$<TARGET_FILE:notices_fixture_v2>"
        FIXTURE_NOTICES_TWO="$<TARGET_FILE:notices_fixture_two>"
        FIXTURE_NOTICES_TWO_V11="$<TARGET_FILE:notices_fixture_two_v11>")
endif()
# THE GROUP-9 FIXTURE (window port group 9, API 0.3 section 8.8): a third real module that is NOT a
# decoder - an in-chain audio processor with two command keys and a descriptor of its own (a version,
# an author, a licence) - for the tests of the fitted-modules window's reads (test_engine_api_03 group
# H, test_engine_publish_alloc case F3) and of the window that draws them (test_fitted_modules_window, which
# also loads the two fixtures above). Copied into a plugin directory of the test's own.
add_library(fixture_group9_plugin SHARED fixture_group9_plugin.cpp)
target_include_directories(fixture_group9_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
foreach(_t IN ITEMS test_engine_api_03 test_engine_publish_alloc test_fitted_modules_window test_plugin_store_window)
    if(TARGET ${_t})
        add_dependencies(${_t} fixture_group9_plugin)
        target_compile_definitions(${_t} PRIVATE
            FIXTURE_GROUP9_PLUGIN="$<TARGET_FILE:fixture_group9_plugin>")
    endif()
endforeach()
# THE GROUP-13 FIXTURE (window port group 13, part c, API 0.3 section 8.12.7): a REAL picture decoder - the one module that
# produces a picture through the plugin ABI, deterministically, from the audio a patch on the signal generator hands it - for
# the tests of the patch decoders' pictures (test_engine_api_03 G13-5, test_engine_publish_alloc F8) and of the face that
# draws them (test_patch_graph_draft_input scenario W). Copied into a plugin directory of the test's own.
add_library(fixture_group13_plugin SHARED fixture_group13_plugin.cpp)
target_include_directories(fixture_group13_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
foreach(_t IN ITEMS test_engine_api_03 test_engine_publish_alloc test_patch_graph_draft_input test_plugin_window test_plugin_status_report test_web_pictures)
    if(TARGET ${_t})
        add_dependencies(${_t} fixture_group13_plugin)
        target_compile_definitions(${_t} PRIVATE
            FIXTURE_GROUP13_PLUGIN="$<TARGET_FILE:fixture_group13_plugin>")
    endif()
endforeach()
# THE GROUP-14 FIXTURE (window port group 14, part a): a REAL track source - four aircraft at fixed places (one of them
# stale) and a trail - for the tests of the map pages, the target register, the details window and the offer to take the
# middle of the traffic (test_map_window). Before it no hermetic frame could put a track in the window's plugin UI: the
# aircraft of the radar scope and of the Patch page's Map part were held by code reading. Copied into a plugin directory of
# the test's own. SINCE PART D it also declares a PANEL and an INSTRUMENT (a fixed table and a fixed reading), so the plugin
# windows the plugin UI feeds besides the map have something to draw (test_plugin_window, which loads this fixture with the
# stage-1 text decoder and the group-13 picture decoder).
add_library(fixture_group14_plugin SHARED fixture_group14_plugin.cpp)
target_include_directories(fixture_group14_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
foreach(_t IN ITEMS test_map_window test_plugin_window test_plugin_status_report test_engine_api_03 test_fitted_modules_window)
    if(TARGET ${_t})
        add_dependencies(${_t} fixture_group14_plugin)
        target_compile_definitions(${_t} PRIVATE
            FIXTURE_GROUP14_PLUGIN="$<TARGET_FILE:fixture_group14_plugin>")
    endif()
endforeach()
# THE TRANSMITTING FIXTURE IN THE FITTED-MODULES WINDOW'S TEST (the deep pre-merge review, batch B, finding 1; docs/engine-stage4.md 6.32): section G fits
# tests/fixtures/tx_audio_plugin.cpp first in the list, grants it TRANSMIT and removes it, to show that the module that moves up into its slot keeps nothing of its
# grant, its key or its plate. (The module is the one test_tx_audio_app, test_tx_audio_plate_app and test_tx_audio_page_app already build.)
if(TARGET test_fitted_modules_window)
    add_dependencies(test_fitted_modules_window tx_audio_fixture)
    target_compile_definitions(test_fitted_modules_window PRIVATE
        FIXTURE_TX_AUDIO_PLUGIN="$<TARGET_FILE:tx_audio_fixture>")
endif()
# TWO FILES OF ONE PLUGIN IN THE DISPLAY-NAME LOOKUP'S TEST (the deep pre-merge review, batch B, finding 2; docs/engine-stage4.md 6.32): the rescan probe at 1.0.0 and at 1.1.0 (the
# same declared name), copied into a plugin folder as an update leaves them - the older one turned off and listed first - for test_module_file_for_name.
if(TARGET test_module_file_for_name)
    add_dependencies(test_module_file_for_name rescan_probe_a rescan_probe_a_newer)
    target_compile_definitions(test_module_file_for_name PRIVATE
        FIXTURE_RESCAN_A_PLUGIN="$<TARGET_FILE:rescan_probe_a>"
        FIXTURE_RESCAN_A_NEWER_PLUGIN="$<TARGET_FILE:rescan_probe_a_newer>")
endif()
# THE STAGE-ONE TEXT DECODER IN THE FULL-SESSION TEST (the deep pre-merge review, batch B, finding 6; docs/engine-stage4.md 6.32): the plugin the Decoder output window wants, so the
# window's plugin-use table has a line to send - and to refuse - for test_window_full_session.
if(TARGET test_window_full_session)
    add_dependencies(test_window_full_session fixture_stage1_plugin)
    target_compile_definitions(test_window_full_session PRIVATE
        FIXTURE_STAGE1_PLUGIN="$<TARGET_FILE:fixture_stage1_plugin>")
endif()
# THE WAKE PROBE (stub campaign B2, PLUGIN-RUN; tests/fixture_wake_probe_plugin.cpp): an audio TEXT decoder that says one line per block it is
# handed, naming the block by its first sample - the module that shows WHICH block a plugin woken by a window's signal decoded first
# (test_engine_api_03 group N). Copied into a plugin directory of the test's own.
add_library(fixture_wake_probe_plugin SHARED fixture_wake_probe_plugin.cpp)
target_include_directories(fixture_wake_probe_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
if(TARGET test_engine_api_03)
    # test_engine_api_03.cpp (nine thousand lines, group N the last) is past the 65,535 sections an ordinary MSVC object file holds
    # ("error C1128"): /bigobj for that one file, as src/gui/app_window.cpp has it (CMakeLists.txt).
    if(MSVC)
        set_source_files_properties(test_engine_api_03.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
    endif()
    add_dependencies(test_engine_api_03 fixture_wake_probe_plugin)
    target_compile_definitions(test_engine_api_03 PRIVATE
        FIXTURE_WAKE_PROBE_PLUGIN="$<TARGET_FILE:fixture_wake_probe_plugin>")
endif()
# ...and a SECOND track source from the same file under another name and id prefix ("Group Fourteen Tracks B", ids G14B...), for
# the tests of one map page per plugin (test_plugin_window: the per-page filter of tracks and paths, a page pruned beside a
# live one).
add_library(fixture_group14_plugin_b SHARED fixture_group14_plugin.cpp)
target_include_directories(fixture_group14_plugin_b PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_definitions(fixture_group14_plugin_b PRIVATE FIXTURE_NAME="Group Fourteen Tracks B" FIXTURE_PREFIX="G14B")
# (window port group 14, part e: test_plugin_status_report fits four of these fixtures to hold the bounded-run status report the
# engine prints, line by line.)
foreach(_t IN ITEMS test_plugin_window test_plugin_status_report test_engine_api_03)
    if(TARGET ${_t})
        add_dependencies(${_t} fixture_group14_plugin_b)
        target_compile_definitions(${_t} PRIVATE
            FIXTURE_GROUP14B_PLUGIN="$<TARGET_FILE:fixture_group14_plugin_b>")
    endif()
endforeach()
# ...and a THIRD, for the engine's test that a herd of track sources wakes two a pass (test_engine_api_03 group N8, 0.99.119).
add_library(fixture_group14_plugin_c SHARED fixture_group14_plugin.cpp)
target_include_directories(fixture_group14_plugin_c PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_definitions(fixture_group14_plugin_c PRIVATE FIXTURE_NAME="Group Fourteen Tracks C" FIXTURE_PREFIX="G14C")
if(TARGET test_engine_api_03)
    add_dependencies(test_engine_api_03 fixture_group14_plugin_c)
    target_compile_definitions(test_engine_api_03 PRIVATE
        FIXTURE_GROUP14C_PLUGIN="$<TARGET_FILE:fixture_group14_plugin_c>")
endif()
# THE FREEZES WHILE PLUGINS START (0.99.119, tests/test_engine_api_wake_freeze.cpp): one module that is many plugins by the name of the file
# it is loaded from (tests/fixture_fz1_plugin.cpp), copied into a plugin folder of the test's own. The test holds itself to two processors
# and times what it does, so it runs alone.
add_library(fixture_fz1_plugin SHARED fixture_fz1_plugin.cpp)
target_include_directories(fixture_fz1_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(fixture_fz1_plugin PRIVATE ${CMAKE_DL_LIBS})
if(TARGET test_engine_api_wake_freeze)
    add_dependencies(test_engine_api_wake_freeze fixture_fz1_plugin)
    target_compile_definitions(test_engine_api_wake_freeze PRIVATE
        FIXTURE_FZ1_PLUGIN="$<TARGET_FILE:fixture_fz1_plugin>")
    set_tests_properties(test_engine_api_wake_freeze PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
endif()
# THE "THIS COMPUTER IS SHORT" OFFER in the real engine (lane TB1, 0.99.120; tests/test_engine_plugin_pressure.cpp): the same one-module-many-plugins fixture,
# copied into a plugin folder of the test's own; the load is the test hook's. It waits real seconds for the offer's confirmation, so it runs alone.
if(TARGET test_engine_plugin_pressure)
    add_dependencies(test_engine_plugin_pressure fixture_fz1_plugin)
    target_compile_definitions(test_engine_plugin_pressure PRIVATE
        FIXTURE_FZ1_PLUGIN="$<TARGET_FILE:fixture_fz1_plugin>")
    set_tests_properties(test_engine_plugin_pressure PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
endif()
# ...and ADD ALL over modules that are slow to load (tests/test_engine_api_load_freeze.cpp): it times passes, so it runs alone too.
if(TARGET test_engine_api_load_freeze)
    add_dependencies(test_engine_api_load_freeze fixture_fz1_plugin)
    target_compile_definitions(test_engine_api_load_freeze PRIVATE
        FIXTURE_FZ1_PLUGIN="$<TARGET_FILE:fixture_fz1_plugin>")
    set_tests_properties(test_engine_api_load_freeze PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
endif()
# THE PAGE PROBES (above) FOR THE ENGINE'S OWN TESTS of "Retuned for X, go back" and the passband per mode (lane E18); each copies them into a folder of its own.
foreach(_t IN ITEMS test_engine_api_retune_undo test_engine_api_mode_passband)
    if(TARGET ${_t})
        add_dependencies(${_t} page_probe_a page_probe_b page_probe_c)
        target_compile_definitions(${_t} PRIVATE FIXTURE_PAGE_PROBES_DIR="${CMAKE_CURRENT_BINARY_DIR}/fixture_pages/$<CONFIG>")
    endif()
endforeach()
# THE PUMP MOVE'S STEP P3 FIXTURE (tests/fixture_pump3_plugin.cpp): an INSTRUMENTED track source that is also a host client (it can
# Doppler-churn request_tune from its poll), with a basemap and a track-info table, which counts every create and destroy, the
# thread each ran on, any poll or destroy through a dead handle and any destroy beside a poll, can be HELD inside poll_tracks, and
# writes how many handles were alive when its image was unmapped. For the tests of the plugin UI's thread ownership: the directive
# the engine posts and the window applies, and the unload handshake. Copied into a plugin directory of the test's own.
add_library(fixture_pump3_plugin SHARED fixture_pump3_plugin.cpp)
target_include_directories(fixture_pump3_plugin PRIVATE "${CMAKE_SOURCE_DIR}/src")
foreach(_t IN ITEMS test_plugin_ui_threaded test_plugin_unload_handshake test_pump_live_traffic test_engine_service_window)
    if(TARGET ${_t})
        add_dependencies(${_t} fixture_pump3_plugin)
        target_compile_definitions(${_t} PRIVATE
            FIXTURE_PUMP3_PLUGIN="$<TARGET_FILE:fixture_pump3_plugin>")
    endif()
endforeach()
# THE TWO THREADED PLUGIN-UI TESTS RUN ALONE (RUN_SERIAL), for the reason the transmit suite does: they hold REAL bounds (the unload
# handshake's 250 ms, a stop that must come back in milliseconds, a frame that must acknowledge within one) and spin a frame thread
# against the engine's pass for seconds, so beside seven other tests on a loaded runner a bound can be missed by the machine and not by
# the code - and they would add their own load to the audio-timing tests beside them.
if(TARGET test_plugin_ui_threaded AND TARGET test_plugin_unload_handshake)
    set_tests_properties(test_plugin_ui_threaded test_plugin_unload_handshake PROPERTIES RUN_SERIAL TRUE)
endif()
# THE PUMP MOVE'S STEP P5 TESTS THAT HOLD REAL TIMES RUN ALONE TOO: test_pump_live_traffic measures the handshake and the transmit key
# against a framing window (and a silent one) at real bounds - 250 ms waits, 400 ms silences, a 1 s keep-alive - and test_pass_control
# holds a wake to a few milliseconds and a floor to a count of passes in a second; test_window_threaded_look spins four threads against
# the pass for three seconds and test_look_order two more for several - beside seven other tests on a loaded runner a bound can be missed
# by the machine and not by the code.
foreach(_t IN ITEMS test_pump_live_traffic test_pass_control test_window_threaded_look test_look_order)
    if(TARGET ${_t})
        set_tests_properties(${_t} PROPERTIES RUN_SERIAL TRUE)
    endif()
endforeach()
# test_snapshot_app loads three decoders at once (engine stage 2): the same
# fixture built under three descriptor names, since the host runs one plugin
# per name.
foreach(_fx IN ITEMS a b c)
    add_library(fixture_snap_${_fx} SHARED fixture_stage1_plugin.cpp)
    target_include_directories(fixture_snap_${_fx} PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_compile_definitions(fixture_snap_${_fx} PRIVATE FIXTURE_NAME="Snapshot Fixture ${_fx}")
    add_dependencies(test_snapshot_app fixture_snap_${_fx})
endforeach()
target_compile_definitions(test_snapshot_app PRIVATE
    FIXTURE_SNAP_A="$<TARGET_FILE:fixture_snap_a>"
    FIXTURE_SNAP_B="$<TARGET_FILE:fixture_snap_b>"
    FIXTURE_SNAP_C="$<TARGET_FILE:fixture_snap_c>")

# THE STAGE-2 GOLDEN RECORD (docs/engine-stage2.md): what every reader of the
# receiver's state was told before stage 2, written by that code, compared by
# this one. The test reads it from the source tree.
target_compile_definitions(test_state_snapshot_golden PRIVATE
    GOLDEN_FILE="${CMAKE_CURRENT_SOURCE_DIR}/golden/state_snapshot.golden")

# The engine, whole archive, linked with nothing of the window (top-level
# CMakeLists.txt, "the line between them"). The build is the real check; this
# confirms the binary it produced runs.
add_test(NAME engine_link_check COMMAND cascade_engine_link_check)
set_tests_properties(engine_link_check PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "cascade_engine links on its own: FoxSDR")

# test_tester_link spawns the real cascade.exe with a foxsdr: link and needs
# it to be the only copy in its single-instance scope. It used to be
# RUN_SERIAL for that, which only kept this ctest's own app_* smoke tests away
# and did nothing about another checkout's suite or the owner's FoxSDR. Each
# spawn now runs in a private per-run scope (FOXSDR_INSTANCE_SCOPE, honoured
# only with CASCADE_CONFIG_TEST - see core/tester_link.hpp), so it runs in
# parallel like everything else.

# The app doubles as a smoke test. The PASS_REGULAR_EXPRESSION makes the
# exact-count half of the --frames contract observable: rendering N+1 frames
# (or none) fails even though the exit code would still be 0.
# The theme census starts the application sixteen times (eight layouts at two
# window sizes), so it gets more than the loop's two minutes - most of all on a
# software-rendered Linux runner.
if(TEST test_theme_census)
    set_tests_properties(test_theme_census PROPERTIES TIMEOUT 600)
endif()
# The throughput bench runs the real pipeline for about 70 s of wall clock: the DSP
# chain's ceiling at five rates and in four modes, then the tester's bursting source
# at three rates and three silences (GitHub issue 6; the 0.99.101 merge, master's line,
# guarded like its neighbours).
if(TEST test_pipeline_throughput)
    set_tests_properties(test_pipeline_throughput PROPERTIES TIMEOUT 300)
endif()
# The reference's transmit safety suite, ported, runs its rules at the real
# timers (holds of 2 s, keep-alives of 1-2 s, a re-arm of 1 s, over and over):
# about 95 s here. The merge sweep is 5450 cases of one pass each (about 40 s;
# FOXSDR_MERGE_FULL=1 runs all 70450, about 10 minutes, by hand). Both get
# room for a slow or shared runner - and each runs ALONE (RUN_SERIAL): the
# transmit suite holds real 1 s keep-alives on up to 15 threads at once and the
# sweep keeps a worker per core busy, so beside each other (and two more
# jobs) on a 4-core runner a probe's heartbeat can starve past its keep-alive
# and the key ends "because the interface stopped answering" - the rule
# working, on a machine too busy for the probe to hold up its end.
set_tests_properties(test_engine_api_transmit test_engine_api_merge PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE)
# CF3: the slow-radio test holds a fake driver for real seconds (banner limits of 3 s, 5 s and 12 s calls), so it needs longer than the default.
foreach(_slow test_radio_slow_app test_radio_slow_app_stepped test_radio_slow_app_free test_radio_settings_thread test_radio_settings_thread_stepped)
    if(TEST ${_slow})
        set_tests_properties(${_slow} PROPERTIES TIMEOUT 400)
    endif()
endforeach()

# The core-formats tests (docs/feature-records/core-formats.md). test_rf64_writer WRITES MORE THAN 4 GiB for real (about 15 s idle, 60 s on a
# loaded shared machine; it deletes the file and skips when under 12 GiB are free); test_decode_db writes a million records; test_alert_rules and
# test_dsp_benchmark time a loop. None of them fails on a speed: the longer limit is for the machine being slow, not for a hang.
set_tests_properties(test_rf64_writer PROPERTIES TIMEOUT 900)
# THE PLUGIN SMOKE ON RADIO 2 puts every installed decoder on radio 2 in turn and leaves each running for 2.3 s (test_engine_api_plugin_smoke_radio.cpp), so its time is
# the module count of the folder it reads (argument, else $FOXSDR_DRIVE_PLUGINS_DIR, else %LOCALAPPDATA%\FoxSDR\plugins). The inherited 120 s was written for the 43 modules of the
# release; the owner's folder holds 89 and the test timed out. The limit now scales with the count: 120 s plus 5 s a module (twice the 2.5 s a decoder costs), counted when CMake runs
# and again whenever the folder changes (CONFIGURE_DEPENDS), and said in the configure log.
if(TEST test_engine_api_plugin_smoke_radio)
    set(_smoke_dir "")
    if(NOT "$ENV{FOXSDR_DRIVE_PLUGINS_DIR}" STREQUAL "")
        file(TO_CMAKE_PATH "$ENV{FOXSDR_DRIVE_PLUGINS_DIR}" _smoke_dir)
    elseif(NOT "$ENV{LOCALAPPDATA}" STREQUAL "")
        file(TO_CMAKE_PATH "$ENV{LOCALAPPDATA}/FoxSDR/plugins" _smoke_dir)
    endif()
    set(_smoke_n 0)
    if(NOT "${_smoke_dir}" STREQUAL "")
        file(GLOB _smoke_modules CONFIGURE_DEPENDS "${_smoke_dir}/*.dll")
        list(LENGTH _smoke_modules _smoke_n)
    endif()
    math(EXPR _smoke_timeout "120 + 5 * ${_smoke_n}")
    set_tests_properties(test_engine_api_plugin_smoke_radio PROPERTIES TIMEOUT ${_smoke_timeout})
    message(STATUS "test_engine_api_plugin_smoke_radio: ${_smoke_n} plugin module(s) in '${_smoke_dir}', timeout ${_smoke_timeout} s")
endif()
set_tests_properties(test_decode_db test_alert_rules test_dsp_benchmark PROPERTIES TIMEOUT 300)
# test_dsp_equivalence (the demod performance pass's bit-identity checks) runs 28 ten-second chain runs and about 2.3 billion oscillator samples:
# measured 68 s alone and 99 s inside `ctest -j4` on the owner's desk (2026-11-23), so the inherited 120 s bound left no room; the limit is at least
# four times the slower figure, for a slower or loaded machine. A timeout is not what the test is about.
set_tests_properties(test_dsp_equivalence PROPERTIES TIMEOUT 600)
# The disk-work tests (stub campaign B19) are made of fixed waits - a 2.5 s "slow disk" a dozen times over - and run 50 - 95 s on the owner's desk, so the
# inherited 120 s bound leaves a shared runner no room; a timeout is not what they are about.
set_tests_properties(test_gui_file_jobs test_failure_files PROPERTIES TIMEOUT 300)
# The CTCSS and DCS block tests run minutes of generated audio through the detectors (false-lock counts over noise and speech, every tone and every code at two rates): about 30-60 s on an idle desk, more beside other work.
foreach(_sb test_ctcss test_dcs)
    if(TEST ${_sb})
        set_tests_properties(${_sb} PROPERTIES TIMEOUT 300)
    endif()
endforeach()
# The team-message test starts the real application fourteen times, 70 frames each.
# CI run 38564730541: x64 passed in 61.98 s; arm64 hit the inherited 120 s
# bound at 120.11 s without stdout (Store test: 35.27 s x64, 69.55 s arm64).
# Give only this test 300 s; unbuffered launch tags identify a child if it hangs.
# The hostile-plugin suites (plugin containment P2): the loop rows stand a budget down to 100 ms and the plugin spins past four of them (about 1.3 s
# a row, eighteen rows), the dead-process ones start the real engine eight times.
foreach(_h test_plugin_hostile test_plugin_hostile_loop test_engine_api_plugin_hostile test_plugin_misuse)
    if(TEST ${_h})
        set_tests_properties(${_h} PROPERTIES TIMEOUT 300)
    endif()
endforeach()
if(TEST test_plugin_fault_notice_app)
    set_tests_properties(test_plugin_fault_notice_app PROPERTIES TIMEOUT 300)
endif()
if(TEST test_team_message_app)
    set_tests_properties(test_team_message_app PROPERTIES TIMEOUT 300)
endif()
# BOTH START A PROGRAM UNDER A SETUP'S FILE NAME, and each asks the machine which setups are running: side by side, the application test's "no setup is
# running" run would see the other's.
foreach(_t IN ITEMS test_update_setup test_update_setup_app)
    if(TEST ${_t})
        set_tests_properties(${_t} PROPERTIES RESOURCE_LOCK foxsdr_update_setup_processes)
    endif()
endforeach()
# The report-page test starts the real application 26 times, 110 frames each (stub campaign B14): the same bound on a desk; 900 s for the Linux
# runners, where the frames are drawn by a software renderer: the x86-64 runner took 214 s and the Arm64 runner ran past 300 s (release/0.99.108's
# run, 2026-11-09: "Timeout 300.11 sec").
if(TEST test_problem_report_app)
    set_tests_properties(test_problem_report_app PROPERTIES TIMEOUT 900)
endif()
# The beta-tester section test starts the real application about twenty times (stub campaign B15), a few of them holding the frame loop for real time while a worker
# claims a link and a loopback site answers: the same bound. test_tester_host_only starts the engine and the window once each against a stand-in site.
if(TEST test_tester_usage_app)
    set_tests_properties(test_tester_usage_app PROPERTIES TIMEOUT 300)
endif()
if(TEST test_tester_host_only)
    set_tests_properties(test_tester_host_only PROPERTIES TIMEOUT 300)
endif()
# The kill-switch test starts the real application six times, 60 frames each.
if(TEST test_withdrawn_app)
    set_tests_properties(test_withdrawn_app PROPERTIES TIMEOUT 300)
endif()
# The deck-knobs test starts the real application dozens of times (as a child of
# itself, so that a fake radio can sit behind the window; the noise-floor and Airband
# runs hold a few seconds of real time each): 46 s on this desktop before the Airband
# scenarios, 140 to 150 s with them, and 321 s (x64) and 335 s (arm64) on the GitHub
# Linux runners (CI run 38288445561), so it gets the same room the census does.
if(TEST test_deck_knobs_app)
    set_tests_properties(test_deck_knobs_app PROPERTIES TIMEOUT 600)
endif()
# THE CLASSIC WINDOW'S FIRST START (lane LG1): five runs of the window, each held to 60 frames a second for 15 s.
if(TEST test_classic_first_start)
    set_tests_properties(test_classic_first_start PROPERTIES TIMEOUT 300)
endif()
# FIRST SOUND IN THE OLD WINDOW: two runs of the window, each held to 60 frames a second for 25 s (first sound is a matter of seconds, not frames).
if(TEST test_first_sound_app)
    set_tests_properties(test_first_sound_app PROPERTIES TIMEOUT 240)
endif()
# The TRANSMIT-grant plate test starts the real cascade eight times (the Fitted modules
# window with a real plugin module pinned to run and the receiver running, 1013 frames
# in all): 19 to 37 s on this desktop (about 4 s of each run is start-up, shutdown and its
# sleeps). Both GitHub Linux runners were still in it when the loop's two minutes ended
# (CI run 38288445561, x64 and arm64), its siblings that start the real application
# (test_tx_audio_page_app 24 s there against 8 s here) run at 3 times this desktop's
# time, and the deck-knobs test shows frames of 50 ms or more there. It prints each run's
# start and duration unbuffered, so a run stopped by this bound still says which one was
# in hand.
if(TEST test_tx_audio_plate_app)
    set_tests_properties(test_tx_audio_plate_app PROPERTIES TIMEOUT 600)
endif()
# The exit-cause test starts the real application eleven times (a staged run per
# class and per case with nothing to read, then two real kills and the start that
# reads them) and leaves a second between each kill and the next start, because a
# report and a session start are stamped in whole seconds. 78 s on this desktop; the
# loop's two minutes is not enough on a loaded runner. Windows only (it SKIPs elsewhere).
if(TEST test_exit_cause_app)
    set_tests_properties(test_exit_cause_app PROPERTIES TIMEOUT 600)
endif()
# The radio-setup test starts the real application fifteen times (one per
# synthetic machine, the persisted tick, the key, CHECK AGAIN, and the real bus).
# 71 s on this desktop; the GitHub Linux runners run the application-launching
# tests at about half that speed (test_airband_app: 123 s here, 261 s there), so
# the loop's two minutes killed it on both Linux jobs of the 0.99.69 run.
if(TEST test_radio_setup_app)
    set_tests_properties(test_radio_setup_app PROPERTIES TIMEOUT 600)
endif()
# The airband test starts the application thirty-one times (a layout run and a
# scripted run per scenario: lookup, O'Hare's list listened to (0.99.71), listen,
# hand-back, the spectrum, the typed list, presets). Six runs took 68 s on the
# x64 runner and 101 s on arm64, so twenty-nine would not fit the loop's two
# minutes there (0.99.66: both Linux jobs timed out at 120 s). On this desktop
# it is 80 s.
if(TEST test_airband_app)
    set_tests_properties(test_airband_app PROPERTIES TIMEOUT 900)
endif()
# The update-cleanup test runs the real AppWindow's plugin rescan five times against real
# modules and waits on a worker for each transfer (a second or two here); the Linux runners
# are half this desktop's speed, so it is given its own bound instead of the loop's two minutes.
if(TEST test_plugin_update_cleanup_app)
    set_tests_properties(test_plugin_update_cleanup_app PROPERTIES TIMEOUT 300)
endif()
# The catalogue/pictures test builds the real AppWindow six times and waits on workers (a few
# hundred milliseconds each here); same reasoning, same bound.
if(TEST test_plugin_catalogue_app)
    set_tests_properties(test_plugin_catalogue_app PROPERTIES TIMEOUT 300)
endif()
# The store test starts the real application about a dozen times (a layout run and a scripted
# run per scenario: the Browse and Updates tabs, a page, the legal notice's tick, the window's
# remembered rectangle, the Fitted modules window and its page). Each is 120 to 200 frames.
# Linux runners are half this desktop's speed, so it is given the generous bound its siblings are.
if(TEST test_plugin_store_app)
    set_tests_properties(test_plugin_store_app PROPERTIES TIMEOUT 600)
endif()
# The Decoder output window test starts the real application nine times (the preset on three
# window sizes, the capture seam, two picture-window runs, and a layout, a drag and a reset run),
# 100 to 110 frames each.
# The same bound, for the same reason, as the store test.
if(TEST test_decoder_window_app)
    set_tests_properties(test_decoder_window_app PROPERTIES TIMEOUT 600)
endif()
# The settings-fold test starts the real application three times (folded as it opens, one click,
# two clicks), 40 to 60 frames each. The same bound, for the same reason, as the test above.
if(TEST test_decoder_settings_fold_app)
    set_tests_properties(test_decoder_settings_fold_app PROPERTIES TIMEOUT 600)
endif()
# The unplaced-list test starts the real application three times (the heard rows, a bare NaN, and
# "On screen only"), 80 frames each. The same bound, for the same reason, as the test above.
if(TEST test_unplaced_list_app)
    set_tests_properties(test_unplaced_list_app PROPERTIES TIMEOUT 600)
endif()
# The coverage test starts the real application twice (a receiver set, and none), 60 to 80 frames each. The same bound, for the same reason.
if(TEST test_map_coverage_app)
    set_tests_properties(test_map_coverage_app PROPERTIES TIMEOUT 300)
endif()
# The track-photo test starts the real application three times (the list alone, the details
# opened, and opened-clicked-closed), up to 160 frames each.
if(TEST test_track_photo_app)
    set_tests_properties(test_track_photo_app PROPERTIES TIMEOUT 600)
endif()
# The viewport-fallback test starts the real application three times (refused mid-run, one viewport
# from the start, and the control that keeps separate windows), 110 frames each.
if(TEST test_viewport_fallback_app)
    set_tests_properties(test_viewport_fallback_app PROPERTIES TIMEOUT 600)
endif()
# The display-off test starts the real application three times (off then on, off to the end, and
# the control), 200 frames each.
if(TEST test_display_off_app)
    set_tests_properties(test_display_off_app PROPERTIES TIMEOUT 600)
endif()
# The display-query test starts the real application twice (the control, and the error on every
# frame of a range), 400 frames each.
if(TEST test_display_query_app)
    set_tests_properties(test_display_query_app PROPERTIES TIMEOUT 600)
endif()
# These two classic-window tests wait on the wall clock (the display-query test for 2.0 s of
# quiet, the radio-setup test for its USB probe thread, about 94 ms) while a bounded
# `--frames N` run counts frames. With the monitor powered off the frame loop paces on vsync
# and the bounded run ends about ten times too fast, so both fail. FOXSDR_FRAME_CAP_HZ
# (FrameCap::fromEnvironment, src/gui/frame_log.cpp) paces the frames at 60 Hz whatever the
# display does; a test-environment setting only, the application is unchanged.
foreach(_t test_display_query_app test_radio_setup_app)
    if(TEST ${_t})
        set_property(TEST ${_t} APPEND PROPERTY ENVIRONMENT "FOXSDR_FRAME_CAP_HZ=60")
    endif()
endforeach()
# The row-keys test starts the real application twelve times (a layout run, the window open, a
# press of HD2, of HD1 then HD2, the three that must press nothing and the control for the click's
# geometry, an instrument's memory rows opened and pressed, and the module's page with sixteen
# keys), 60 to 160 frames each with a half-second sleep in most: 28 s on this desktop. The same
# bound, for the same reason, as the tests above.
if(TEST test_row_keys_app)
    set_tests_properties(test_row_keys_app PROPERTIES TIMEOUT 600)
endif()
# The fax-picture test starts the real application five times (a layout run, the recorder open, a
# click on the picture, the control that ends before the click's release, and a click on the key
# row), 60 to 120 frames each with a half-second sleep in most. The same bound, for the same
# reason, as the tests above.
if(TEST test_fax_picture_app)
    set_tests_properties(test_fax_picture_app PROPERTIES TIMEOUT 600)
endif()
if(TEST test_programme_audio_app)
    set_tests_properties(test_programme_audio_app PROPERTIES TIMEOUT 120)
endif()
# The in-use test starts the real application about twenty times (the scenarios in its header: a
# layout run and a scripted run each, three of them paced at 16 ms a frame for a few seconds so an
# interval in milliseconds can pass). Linux runners are half this desktop's speed, so it is given
# the generous bound its siblings are.
if(TEST test_plugin_inuse_app)
    set_tests_properties(test_plugin_inuse_app PROPERTIES TIMEOUT 600)
endif()
if(TEST test_plugin_pressure_app)
    set_tests_properties(test_plugin_pressure_app PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE)
endif()
# The duplicate-plugin test starts the real application five times (the bank's layout, a pointer sweep of
# 110 frames, the Fitted modules window with and without an install record, and a run with no hook), 12 to
# 110 frames each. The Linux runners are half this desktop's speed, so it is given the generous bound its
# siblings are.
if(TEST test_plugin_dup_app)
    set_tests_properties(test_plugin_dup_app PROPERTIES TIMEOUT 600)
endif()
# The BROWSE-key test starts the real application five times (a layout run, the press, its control,
# the cancelled press and a relaunch), 33 to 46 frames each. The Linux runners are half this
# desktop's speed, so it is given a bound well past the loop's two minutes.
if(TEST test_plugin_pathpick_app)
    set_tests_properties(test_plugin_pathpick_app PROPERTIES TIMEOUT 300)
endif()
# The Import-window test starts the real application sixteen times (a layout run, the failure and the
# empty box with a control each, Browse chosen with a control, cancelled, Escape, the Cancel key, a
# bare name with a control, and the AIRBAND section's layout, empty box and Browse), 23 to 90 frames
# each and a screenshot in most: 33 s for the first thirteen on this desktop and 111 s for all sixteen
# (the AIRBAND runs are the slow ones). The Linux runners are half this desktop's speed, so it is given
# the generous bound its siblings are.
if(TEST test_import_dialog_app)
    set_tests_properties(test_import_dialog_app PROPERTIES TIMEOUT 600)
endif()
# Six starts of the real application, 50 to 60 frames each (the I/Q-file row's layout, Browse, an
# emptied box's Open, its cancel, a paste and its control); the same bound as its siblings.
if(TEST test_iq_file_box_app)
    set_tests_properties(test_iq_file_box_app PROPERTIES TIMEOUT 600)
endif()
# The display-menu test starts the real application twenty-three times (the menu on the waterfall and the
# spectrum, Manual with its sliders, the ten-decibel rule, Reset, a restart, a 0.99.75 config, a patch
# Spectrum part, and nine runs that hold the frame loop with `sleep` steps for the 4-second tip, 4 to
# 9 s each): 95 s on this desktop. The Linux runners are half this desktop's speed and the tip runs
# measure real time, so it is given the generous bound its siblings are rather than the loop's two
# minutes.
if(TEST test_display_menu_app)
    set_tests_properties(test_display_menu_app PROPERTIES TIMEOUT 600)
endif()
# The window-platform test starts the real application five times (a default run, =bad, =any, the
# platform Windows does not have, a forced one on Linux), a few seconds each; the Linux runners are
# half this desktop's speed and open the window slowly under a virtual display, so it is given the
# generous bound its siblings are rather than the loop's two minutes.
if(TEST test_window_platform_app)
    set_tests_properties(test_window_platform_app PROPERTIES TIMEOUT 600)
endif()
# Six starts of the real application, three of them a hand-over to a second process on llvmpipe.
if(TEST test_software_gl_app)
    set_tests_properties(test_software_gl_app PROPERTIES TIMEOUT 600)
endif()
# The classic channels test starts the real application in 150-frame runs: 85 s uncapped, 184 s at the release gate's 60 frames a second (0.99.119).
if(TEST test_channels_classic_run)
    set_tests_properties(test_channels_classic_run PROPERTIES TIMEOUT 600)
endif()
# The passband-slide test starts the real application about twenty times, 40 to 90 frames each.
if(TEST test_passband_slide_app)
    set_tests_properties(test_passband_slide_app PROPERTIES TIMEOUT 600)
endif()
# The audio-buffer test builds the real AppWindow three times (its sink opened and then closed, which
# is a device open each) and makes a few hundred starved callbacks against it by hand. A few seconds
# here; the Linux runners are half this desktop's speed and open ALSA's `null` device slowly, so it is
# given the generous bound its siblings are rather than the loop's two minutes.
if(TEST test_audio_lead_app)
    set_tests_properties(test_audio_lead_app PROPERTIES TIMEOUT 300)
endif()
# A null ALSA sink cannot prove sustained playback. Report the integration test's
# explicit skip as Skipped in CTest, while real-output runs still test the join.
set_tests_properties(test_pipeline_audio_lead PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP the pipeline's target")
# The priority test starts a real pipeline twice (a stop and a start is a new thread and a new request).
if(TEST test_dsp_priority)
    set_tests_properties(test_dsp_priority PROPERTIES TIMEOUT 120)
endif()

add_test(NAME app_smoke COMMAND cascade --frames 3)
set_tests_properties(app_smoke PROPERTIES
    TIMEOUT 60
    PASS_REGULAR_EXPRESSION "rendered 3 frames")

# End-to-end DSP proof, headless: tone in at +300 kHz must peak at the right
# fftshifted bin. This is the wiring test the unit suites cannot provide.
add_test(NAME app_selftest COMMAND cascade --selftest)
set_tests_properties(app_selftest PROPERTIES
    TIMEOUT 60
    PASS_REGULAR_EXPRESSION "selftest PASS")

# --version is read back by tools/build-nightly.ps1 to check the binary agrees
# with the name its installer is about to be given, so its FORMAT is a contract,
# not a convenience. The regex pins the injected version too: a build whose
# CASCADE_VERSION_STRING never reached version.cpp reports the
# "0.0.0-unconfigured" fallback and fails here rather than shipping.
add_test(NAME app_version COMMAND cascade --version)
set_tests_properties(app_version PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "^FoxSDR ${CASCADE_VERSION_STRING}\n$")

# The usage Worker and its reader (telemetry-worker/): the Worker's handler is
# imported and driven with old-format, new-format and malformed records, and
# usage.ps1 is run against a stand-in for Cloudflare's SQL API on loopback. Plain
# Node, no wrangler, no account, no network. Registered only where node is found.
find_program(CASCADE_NODE node)
if(CASCADE_NODE)
    add_test(NAME telemetry_worker
             COMMAND ${CASCADE_NODE} --test "${CMAKE_SOURCE_DIR}/telemetry-worker/worker.test.mjs"
                     "${CMAKE_SOURCE_DIR}/telemetry-worker/radio-reports.test.mjs")
    set_tests_properties(telemetry_worker PROPERTIES TIMEOUT 240)
endif()

# THE RADIO REPORTS, APP SIDE (docs/multi-radio-records/radio-reports-app.md): these tests read the Worker's fixtures and, where node is found, hand
# every message the app made to the Worker's own validator.
# A node that is not found is the CMake value "CASCADE_NODE-NOTFOUND", which the tests would take for a program: it reaches them as an empty path (their SKIP line).
if(CASCADE_NODE)
    set(_cascade_node_path "${CASCADE_NODE}")
else()
    set(_cascade_node_path "")
endif()
foreach(_t IN ITEMS test_radio_report test_radio_reporter test_radio_reports_never_sent test_radio_reports_engine test_radio_events test_mustfix_b test_radio_message test_native_drop_reopen)
    if(TARGET ${_t})
        target_compile_definitions(${_t} PRIVATE CASCADE_SOURCE_ROOT="${CMAKE_SOURCE_DIR}" CASCADE_NODE_PATH="${_cascade_node_path}")
    endif()
endforeach()
# LANE X, G5-17: the browser page under touch input in a HEADLESS browser (tests/web_touch_drive.mjs through the DevTools protocol); a GUI-labelled test: it runs through the hidden-desktop launcher.
if(TARGET test_web_touch)
    if(CASCADE_NODE)
        target_compile_definitions(test_web_touch PRIVATE FOXSDR_TEST_NODE="${CASCADE_NODE}" FOXSDR_TEST_TOUCH_JS="${CMAKE_SOURCE_DIR}/tests/web_touch_drive.mjs")
    endif()
    set_tests_properties(test_web_touch PROPERTIES TIMEOUT 240)
endif()

# CLI error contract: each malformed invocation must exit nonzero.
add_test(NAME app_cli_bad_value COMMAND cascade --frames abc)
add_test(NAME app_cli_negative COMMAND cascade --frames -1)
add_test(NAME app_cli_missing_value COMMAND cascade --frames)
add_test(NAME app_cli_unknown_arg COMMAND cascade --bogus)
set_tests_properties(app_cli_bad_value app_cli_negative app_cli_missing_value
                     app_cli_unknown_arg PROPERTIES WILL_FAIL TRUE TIMEOUT 30)

# ---------------------------------------------------------------------------
# THE FENCE'S COMPILE PROOF (engine extraction stage 4, step 5; cmake/interface_fence.cmake).
#
# The interface target (cascade_interface) cannot include the engine: a stub of every header it may not name is first on its include path.
# That is a claim about the COMPILER, so it is proved by the compiler. Each probe below is one translation unit that includes ONE denied
# header and nothing else, compiled with exactly the interface's fence (cascade_apply_interface_fence); a ctest builds it and PASSES only
# if the build FAILS and says why (tests/fence_probe.cmake). Two controls keep it honest: the same translation units compiled WITHOUT the
# fence must build (so the failure is the fence's, not a broken probe), and a probe that includes only what the interface may see - the
# command vocabulary, the table, the plugin UI port, the data headers, and the twelve pure helpers that are core/ headers since shell retirement
# R10 - must build WITH it. (the shell header, the door that was the allow side's thirteenth, is DELETED: no probe can include it,
# and tests/test_engine_shell_guard.cpp holds by grep that nothing in src/, tests/ or cmake/ does.)
#
# The probes are EXCLUDE_FROM_ALL (they are built by their tests), except the two controls, which are part of every build. The tests share
# one resource lock: each runs a nested build of the same build tree.
# ---------------------------------------------------------------------------
set(CASCADE_FENCE_PROBE_DIR "${CMAKE_CURRENT_BINARY_DIR}/fence_probes")
set(CASCADE_FENCE_DENIED_PROBES
    engine/engine.hpp engine/engine_host.hpp engine/fox_engine_api.hpp engine/pass_stats.hpp
    # src/engine is denied WHOLE since shell retirement R10 (no allow list): the engine's own vocabulary, its service and process boot, the bounded
    # run's harness and a pure-looking helper that was never allowed (record_start) are refused like the Engine
    engine/engine_types.hpp engine/engine_service.hpp engine/host_measure.hpp engine/process_boot.hpp engine/record_start.hpp
    # the engine's side of the plugin UI port (shell retirement R4): the window sees core/plugin_ui_port.hpp, which the allows probe below includes
    engine/plugin_ui_port.hpp
    core/pipeline.hpp core/plugin_ui.hpp core/plugin_api.hpp core/plugin_runner.hpp core/recorder.hpp core/transmitter.hpp
    # the machinery whose data the interface was reaching (shell retirement R11a): hoisted to data headers, the machinery denied
    core/plugin_host.hpp core/plugin_repo.hpp core/freq_manager.hpp core/mp3_writer.hpp
    # src/net, denied whole by stage 5f (the servers are the engine's): every header of the directory, one probe each
    net/cat_protocol.hpp net/cat_server.hpp net/control_ops.hpp net/status_compose.hpp net/web_audio.hpp net/web_auth.hpp
    net/web_control.hpp net/web_policy.hpp net/web_server.hpp net/web_session.hpp
    net/ws_frame.hpp net/tci_protocol.hpp net/tci_server.hpp net/udp_audio.hpp net/web_users.hpp net/web_tls.hpp
    # feat/webmodels: the standalone web models (viewport, bookmarks, clip, profiles, arbiter, CORS, UPnP IGD client)
    net/web_viewport.hpp net/web_bookmarks.hpp net/web_clip.hpp net/web_profiles.hpp net/web_arbiter.hpp net/web_cors.hpp net/upnp_igd.hpp net/web_guard.hpp)
function(_cascade_fence_probe_source out_var id body)
    set(_src "${CASCADE_FENCE_PROBE_DIR}/${id}.cpp")
    set(_old "")
    if(EXISTS "${_src}")
        file(READ "${_src}" _old)
    endif()
    if(NOT _old STREQUAL body)
        file(WRITE "${_src}" "${body}")
    endif()
    set(${out_var} "${_src}" PARENT_SCOPE)
endfunction()
foreach(_h IN LISTS CASCADE_FENCE_DENIED_PROBES)
    string(MAKE_C_IDENTIFIER "${_h}" _id)
    _cascade_fence_probe_source(_src "probe_${_id}" "// GENERATED by tests/CMakeLists.txt: includes one header the interface may not.\n#include \"${_h}\"\nint main() { return 0; }\n")
    add_library(interface_fence_probe_${_id} OBJECT EXCLUDE_FROM_ALL "${_src}")
    target_link_libraries(interface_fence_probe_${_id} PRIVATE cascade_engine)
    cascade_apply_interface_fence(interface_fence_probe_${_id})
    # the control: the same unit, no fence, must compile
    add_library(interface_fence_control_${_id} OBJECT EXCLUDE_FROM_ALL "${_src}")
    target_link_libraries(interface_fence_control_${_id} PRIVATE cascade_engine)
    add_test(NAME interface_fence_denies_${_id}
        COMMAND ${CMAKE_COMMAND} -DMODE=DENIED -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG>
                -DTARGET=interface_fence_probe_${_id} -DHEADER=${_h}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/fence_probe.cmake)
    add_test(NAME interface_fence_control_${_id}
        COMMAND ${CMAKE_COMMAND} -DMODE=BUILDS -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG>
                -DTARGET=interface_fence_control_${_id} -DHEADER=${_h}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/fence_probe.cmake)
    set_tests_properties(interface_fence_denies_${_id} interface_fence_control_${_id} PROPERTIES
        TIMEOUT 300 RESOURCE_LOCK interface_fence_probes)
endforeach()
# What the interface MAY see compiles behind the fence: the command vocabulary, the table, the port, the data headers, the twelve moved helpers, ImGui.
set(_cascade_allowed_includes
    foxsdr_api.h core/app_commands.hpp core/plugin_ui_data.hpp core/plugin_ui_port.hpp core/bounded_hooks.hpp core/pass_part.hpp core/engine_vocab.hpp
    core/status_text.hpp core/server_ports.hpp core/demod_names.hpp
    # the data headers the R11a hoists made: the module scan's records, the catalogue's entries, the bookmark, the MP3 fact
    core/plugin_host_data.hpp core/plugin_repo_data.hpp core/bookmark.hpp core/mp3_support.hpp
    # the twelve pure helpers that were src/engine's until shell retirement R10: they build from core/ behind the fence
    core/tune_control.hpp core/bias_tee.hpp core/soundcard_panel.hpp core/audio_open.hpp core/device_scan_plan.hpp core/receiver_tables.hpp
    core/source_fallback.hpp core/add_all_plan.hpp core/running_view.hpp core/rate_follow_status.hpp core/plugin_store_reasons.hpp core/tx_frequency.hpp
    gui/tune_local.hpp gui/scope_gain.hpp gui/converter_lo_seed.hpp imgui.h)
set(_cascade_allowed_body "// GENERATED by tests/CMakeLists.txt: includes what the interface may see and nothing it may not.\n")
foreach(_a IN LISTS _cascade_allowed_includes)
    string(APPEND _cascade_allowed_body "#include \"${_a}\"\n")
endforeach()
string(APPEND _cascade_allowed_body "int main() { return 0; }\n")
_cascade_fence_probe_source(_allowed_src "probe_allowed" "${_cascade_allowed_body}")
add_library(interface_fence_allows OBJECT "${_allowed_src}")
target_link_libraries(interface_fence_allows PRIVATE cascade_engine imgui)
cascade_apply_interface_fence(interface_fence_allows)
add_test(NAME interface_fence_allows
    COMMAND ${CMAKE_COMMAND} -DMODE=BUILDS -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG>
            -DTARGET=interface_fence_allows -DHEADER=core/tune_control.hpp
            -P ${CMAKE_CURRENT_SOURCE_DIR}/fence_probe.cmake)
set_tests_properties(interface_fence_allows PROPERTIES TIMEOUT 300 RESOURCE_LOCK interface_fence_probes)

# Fuzz targets for the parsers and the rate-dependent DSP, and the regression
# corpus each one replays as an ordinary test (fuzz_corpus_<target>). See
# tests/fuzz/fuzz.cmake.
include("${CMAKE_CURRENT_SOURCE_DIR}/fuzz/fuzz.cmake")

# ---------------------------------------------------------------------------
# Sanitizer build (-DCASCADE_SANITIZE=..., cmake/sanitize.cmake). Nothing below
# runs, and nothing above changes, when it is off. AT THE END OF THE FILE ON
# PURPOSE: it reads each test's TIMEOUT to scale it, so every property set
# above must already be set.
#
# Master's block (merged at 0.99.84), plus the branch's: the exclusion lists are filtered to
# the tests THIS tree registers (set_tests_properties on a test that is not there is a
# configure error), and the window tests registered a second time against the
# free-running pass (_free) take FOXSDR_TEST_PASS=free with the sanitizer's options.
# ---------------------------------------------------------------------------
if(CASCADE_SANITIZE_ENABLED)
    list(APPEND CASCADE_ALL_TEST_NAMES engine_link_check app_smoke app_selftest app_version
         app_cli_bad_value app_cli_negative app_cli_missing_value app_cli_unknown_arg)

    # TESTS THAT CANNOT RUN UNDER A SANITIZER, AND WHY. Each is still registered,
    # so ctest lists it - "Not Run (Disabled)" in its summary, and
    # `ctest -N -L sanitize-excluded` prints the set - rather than the suite
    # quietly getting smaller. One "name|reason" per entry (no semicolons).
    set(_cascade_san_excluded_master
        # A case inside it corrupts the heap on purpose; the rest of the file is
        # the same crash-handler territory as the three below.
        "test_crash_second_fault|its heap-trashed case writes into freed heap blocks on purpose to prove the crash handler survives a damaged heap and AddressSanitizer reports that write as a heap-use-after-free and ends the process before the handler under test runs"
        # Real-time audio: the DSP thread must keep pace with a source paced by
        # the wall clock. Instrumented it does not (measured: the channel filter
        # alone costs 40 to 85 percent of real time, the sink counts underruns),
        # so tone and RDS measurements fail with NO sanitizer report. They pass
        # in the plain build, which is where their timing claims are made.
        "test_channel_bandwidth|its pipeline cases measure audio against a real-time source and the instrumented DSP thread falls behind the clock (sink underruns) so tone levels fail with no sanitizer report"
        "test_pipeline_audio|its pipeline cases measure audio against a real-time source and the instrumented DSP thread falls behind the clock (sink underruns) so RDS and stereo measurements fail with no sanitizer report"
        "test_pipeline_device_rate_audio|its pipeline cases measure audio against a real-time source and the instrumented DSP thread falls behind the clock (sink underruns) so tone share fails with no sanitizer report"
        # The same cause, found by the first Linux run (37355910809): the generator
        # is paced by the wall clock, a DSP thread that is behind lets the ring fill,
        # the source drops the overflow (Pipeline::sourceThreadBody) and every drop is
        # a phase jump in the tone being measured - 773 Hz where the CW sidetone is
        # 700, a 1 kHz patch tone at 0.006 where it must exceed 0.01.
        "app_selftest|it measures the CW sidetone of the built-in generator through the real pipeline and the instrumented DSP thread falls behind the clock (ring overflow drops samples) so the tone reads 773 Hz instead of 700 with no sanitizer report"
        "test_patch_audio|its pipeline cases measure tone levels against a real-time source and the instrumented DSP thread falls behind the clock (ring overflow drops samples, the patch's own ring starves) so levels fail with no sanitizer report"
        "test_pipeline_audio_lead|it reads the drift matcher's correction while a pipeline plays to the real output, and the instrumented DSP thread falls behind the clock (sink underruns un-prime the ring, where the matcher holds) so the correction is never seen to move, with no sanitizer report"
        "test_plugin_audio|its takeover case measures the length of a changeover in the real pipeline's audio against a real-time source and the instrumented DSP thread falls behind the clock: the fade read 68 frames where it is 240 with no sanitizer report (1896 of its 1897 checks passed, so this one is a loss of coverage worth revisiting)"
        # The 0.99.101 ring change (GitHub issue 6; master's line, here in the filtered list): the throughput bench measures the DSP chain's ceiling
        # against the wall clock and drives the real pipeline from a bursting source paced by it.
        "test_pipeline_throughput|it measures the DSP thread's ceiling against the wall clock and drives the real pipeline from a real-time bursting source (GitHub issue 6), and the instrumented DSP thread falls behind the clock (ring overflow drops samples) so both measurements fail with no sanitizer report")
    set(CASCADE_SANITIZE_EXCLUDED_TESTS)
    foreach(_entry ${_cascade_san_excluded_master})
        string(REPLACE "|" ";" _parts "${_entry}")
        list(GET _parts 0 _n)
        if(TEST ${_n})
            list(APPEND CASCADE_SANITIZE_EXCLUDED_TESTS "${_entry}")
        endif()
    endforeach()

    # TESTS THAT FAULT A CHILD PROCESS ON PURPOSE, to prove the crash handler
    # writes its report. They run under AddressSanitizer with ASan's OWN handlers
    # for access violations, aborts, illegal instructions and arithmetic faults
    # switched off: with them on, the sanitizer's handler runs first, prints its
    # report and ends the process (exit 1), and the product's handler - the thing
    # under test - never sees the fault. Memory-error CHECKS (heap, stack, use
    # after free) are instrumentation, not handlers, and stay on.
    set(CASCADE_SANITIZE_FAULT_TESTS)
    foreach(_n test_crash_capture test_crash_late_module test_soapy_enum_proc)
        if(TEST ${_n})
            list(APPEND CASCADE_SANITIZE_FAULT_TESTS ${_n})
        endif()
    endforeach()
    set(_cascade_fault_env ${CASCADE_SANITIZE_TEST_ENV})
    list(TRANSFORM _cascade_fault_env REPLACE "^ASAN_OPTIONS=(.*)$"
         "ASAN_OPTIONS=\\1:handle_segv=0:handle_abort=0:handle_sigill=0:handle_sigfpe=0")

    if(CASCADE_SANITIZE_THREAD)
        # THREADSANITIZER RUNS A SELECTION, NOT THE SUITE. Only a test that puts
        # two of our threads against each other can find a race, so the job builds
        # and runs those (label `tsan`, target cascade_tsan_tests) and every other
        # test is disabled and labelled `sanitize-excluded`, with its reason, as
        # above. The lists and the judgement behind them are in tests/tsan.cmake.
        include("${CMAKE_CURRENT_SOURCE_DIR}/tsan.cmake")
        cascade_tsan_select()
    endif()

    foreach(t ${CASCADE_ALL_TEST_NAMES})
        # The per-test limits were chosen for a plain build.
        get_test_property(${t} TIMEOUT _limit)
        if(_limit)
            math(EXPR _limit "${_limit} * ${CASCADE_SANITIZE_TIMEOUT_SCALE}")
            set_tests_properties(${t} PROPERTIES TIMEOUT ${_limit})
        endif()
        # Runtime options travel with the test, not with whoever runs ctest.
        if(t IN_LIST CASCADE_SANITIZE_FAULT_TESTS)
            set_tests_properties(${t} PROPERTIES ENVIRONMENT "${_cascade_fault_env}")
        elseif(t MATCHES "_free$")
            # a window test against the free-running pass (above): the sanitizer's options and the seam's mode
            set_tests_properties(${t} PROPERTIES ENVIRONMENT "${CASCADE_SANITIZE_TEST_ENV};FOXSDR_TEST_PASS=free")
        else()
            set_tests_properties(${t} PROPERTIES ENVIRONMENT "${CASCADE_SANITIZE_TEST_ENV}")
        endif()
    endforeach()

    foreach(entry ${CASCADE_SANITIZE_EXCLUDED_TESTS})
        string(REPLACE "|" ";" entry "${entry}")
        list(GET entry 0 t)
        list(GET entry 1 why)
        set_tests_properties(${t} PROPERTIES DISABLED TRUE LABELS "sanitize-excluded")
        message(STATUS "sanitizer: ${t} is excluded - ${why}")
    endforeach()
endif()

# ---------------------------------------------------------------------------
# THE REAL-TIME AUDIO MEASUREMENTS DO NOT SHARE A MACHINE. Each of these runs
# a pipeline against a source paced by the wall clock and asserts tone levels,
# RDS, fades or drift corrections; a DSP thread that falls behind the clock
# drops samples and the measurement fails with nothing else wrong - the exact
# mechanism that keeps them out of the sanitizer builds (see
# CASCADE_SANITIZE_EXCLUDED_TESTS above). Seven siblings running beside them
# under `ctest -j8` is the same starvation by another route: measured here,
# test_pipeline_audio and test_tx_audio fail under -j8 and pass alone. They
# stay in the headless pass but each takes the machine to itself.
set(CASCADE_REALTIME_AUDIO_TESTS
    app_selftest
    test_channel_bandwidth
    test_patch_audio
    test_pipeline_audio
    test_pipeline_audio_lead
    test_pipeline_device_rate_audio
    test_plugin_audio
    test_tx_audio
)
foreach(t ${CASCADE_REALTIME_AUDIO_TESTS})
    set_tests_properties(${t} PROPERTIES RUN_SERIAL TRUE)
endforeach()

# ---------------------------------------------------------------------------
# EVERY TEST IS "gui" OR "headless", SO THE SUITE CAN RUN IN TWO PASSES:
#
#   ctest -L headless -j8       # the bulk of the suite, in parallel
#   ctest -L gui                # the window-openers, serial as before
#
# "gui" is every test that puts a real window on the desktop: it spawns
# cascade with --frames (a bounded AppWindow::run, which is glfwCreateWindow),
# calls AppWindow::run itself (test_deck_knobs_app, in a child of itself), or
# creates a GLFW window of its own (test_mouse_passthrough_cache,
# test_viewports). Those cannot run in parallel on a desktop - they fight for
# focus and the input script's pointer - and they are what kept the whole
# 40-minute suite serial. Everything else never opens a window and is safe
# under -j: that includes the tests that only CONSTRUCT an AppWindow (the
# window is made in run(), not the constructor), test_window_failed_app
# (every spawn sets FOXSDR_TEST_WINDOW_FAIL, so glfwCreateWindow - or, for
# =imgui, the backend behind a still-hidden window - fails by design and no
# window is ever shown), and test_soapy_enum_proc (the real
# enumeration child is windowless).
#
# The list below is maintained BY HAND and checked twice at configure time:
# a name that is not a registered test is a hard error (a rename must update
# this list), and a registered test that ends up with neither label - or both -
# is a hard error too, so the partition stays total as tests are added. A new
# test is headless by default; add it here only if it opens a window.
set(CASCADE_GUI_TESTS
    app_smoke
    test_airband_app
    test_bias_key_run
    test_bookmark_groups_app
    test_bookmark_stacking_app
    test_bookmark_tick_app
    test_channels_classic_run
    test_clean_exit_marker
    test_console_owner_app
    test_crash_upload
    test_deck_knobs_app
    test_first_sound_app
    test_classic_first_start
    test_decoder_settings_fold_app
    test_decoder_window_app
    test_diag_hang
    test_diagnostics
    test_display_fold_app
    test_display_menu_app
    test_display_restart_app
    test_display_off_app
    test_display_query_app
    test_exit_cause_app
    test_fax_picture_app
    test_foreign_modules_app
    test_freq_markers_app
    test_gps_app
    test_health_app
    test_import_dialog_app
    test_iq_file_box_app
    test_main_view
    test_map_coverage_app
    test_markers_window_app
    test_mouse_passthrough_cache
    test_mute_lamp_app
    test_passband_slide_app
    test_patch_canvas_nav
    test_patch_info_pane
    test_patch_map_credit
    test_plugin_dup_app
    test_plugin_fault_notice_app
    test_plugin_inuse_app
    test_plugin_pressure_app
    test_plugin_pathpick_app
    test_plugin_store_app
    test_problem_report_app
    test_popup_stays_inside
    test_radio_setup_app
    test_rail_fold_app
    test_receiver_layout_app
    test_row_keys_app
    test_sentinel_app
    test_shutdown_budget
    test_slow_frames_app
    test_software_gl_app
    test_spectrum_trace_app
    test_stall_count
    test_startup_state
    test_status_fold_app
    test_stop_ends_recordings
    test_store_update_app
    test_team_message_app
    test_tester_host_only
    test_tester_link
    test_tester_usage
    test_tester_usage_app
    test_theme_census
    test_update_setup_app
    test_withdrawn_app
    test_tx_audio_page_app
    test_track_photo_app
    test_track_extra_app
    test_tx_audio_plate_app
    test_typed_band_mode_app
    test_band_follow_app
    test_ui_scale_app
    test_unplaced_list_app
    test_map_open_inside_app
    test_viewport_fallback_app
    test_viewports
    test_window_platform_app
)

# PACKAGING (lane feat/packaging; docs/feature-records/packaging.md). Files and scripts only, no build of the product needed:
#  * packaging_manifests: tools/make-package-manifests.ps1 and the winget, Scoop and Chocolatey templates (needs PowerShell 7;
#    runs `winget validate` read-only when winget is on the PC). Writes only to its own scratch folder; contacts nothing.
#  * packaging_openapi_routes: docs/api/openapi.yaml against the web server's source, so the file cannot rot (needs Python 3).
# The SDK template under sdk/ has its own CMake project and is built by hand (sdk/README.md).
find_program(CASCADE_TEST_PWSH NAMES pwsh)
# wire-c begin: the WindowsApps pwsh.exe is an app-execution alias that can answer "found" and then fail to start from some environments
# (the engine-merge lanes saw it): ask it a question first, and when it cannot answer register the test as a visible SKIP (exit 77), never silently absent.
if(CASCADE_TEST_PWSH)
    execute_process(COMMAND ${CASCADE_TEST_PWSH} -NoProfile -Command "exit 0" RESULT_VARIABLE CASCADE_TEST_PWSH_RC OUTPUT_QUIET ERROR_QUIET TIMEOUT 60)
    if(NOT CASCADE_TEST_PWSH_RC EQUAL 0)
        message(STATUS "pwsh (${CASCADE_TEST_PWSH}) does not run here: packaging_manifests will report SKIP")
        set(CASCADE_TEST_PWSH_RUNS FALSE)
    else()
        set(CASCADE_TEST_PWSH_RUNS TRUE)
    endif()
endif()
# wire-c end
if(CASCADE_TEST_PWSH AND CASCADE_TEST_PWSH_RUNS)
    add_test(NAME packaging_manifests
        COMMAND ${CASCADE_TEST_PWSH} -NoProfile -File ${CMAKE_SOURCE_DIR}/tests/packaging/test_package_manifests.ps1)
    set_tests_properties(packaging_manifests PROPERTIES TIMEOUT 600)
else()
    # wire-c begin
    message(STATUS "no usable pwsh (PowerShell 7): packaging_manifests reports SKIP")
    add_test(NAME packaging_manifests
        COMMAND ${CMAKE_COMMAND} -E echo "SKIP packaging_manifests: PowerShell 7 (pwsh) is not usable on this PC; run tests/packaging/test_package_manifests.ps1 with it")
    set_tests_properties(packaging_manifests PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP packaging_manifests")
    # wire-c end
endif()
# wire-c begin: the release script's package-manifests step, fake-only (no generator run, nothing published)
if(CASCADE_TEST_PWSH AND CASCADE_TEST_PWSH_RUNS)
    add_test(NAME release_package_step
        COMMAND ${CASCADE_TEST_PWSH} -NoProfile -File ${CMAKE_SOURCE_DIR}/tests/test_release_packaging_step.ps1)
    set_tests_properties(release_package_step PROPERTIES TIMEOUT 300)
endif()
# wire-c end
# 0.99.121 (lane ST1): the Store package holds both programs and the setup data. Runs the real installer\msix\build-msix.ps1 under Windows PowerShell 5.1 against stand-in programs
# and the real SDK tools (makepri, makeappx); signs, installs and uploads nothing. Exit 77 (a tool is missing) is reported as skipped.
if(WIN32)
    add_test(NAME msix_package_layout
        COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File ${CMAKE_SOURCE_DIR}/tests/test_msix_package.ps1
                -Repo ${CMAKE_SOURCE_DIR} -ScratchRoot ${CMAKE_BINARY_DIR}/msix-package-test)
    set_tests_properties(msix_package_layout PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77)
endif()
find_program(CASCADE_TEST_PYTHON NAMES python3 python)
if(CASCADE_TEST_PYTHON)
    add_test(NAME packaging_openapi_routes
        COMMAND ${CASCADE_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/packaging/test_openapi_routes.py)
    set_tests_properties(packaging_openapi_routes PROPERTIES TIMEOUT 120)
    # The drive fixtures' WAV files are git-ignored and made by their make_<name>.py (src/slint/tests/drive/fixtures/.gitignore): a fresh
    # checkout has none, so the two tests that play them as radios stopped at "the fixture scope.wav is not in ..." (exit 2) or, for the
    # others, at a radio that never opened, on a clean Linux build. Standard library only; each script writes its WAV beside itself, where the
    # tests read it. test_engine_api_source_kinds plays scope.wav, cw-decoder.wav and twotone-decoder.wav; test_engine_api_decode_radio plays those four of the cw, pocsag, rtty and twotone decoders and scope.wav.
    foreach(_n IN ITEMS scope cw-decoder twotone-decoder pocsag-decoder rtty-decoder)
        add_test(NAME fixture_${_n}_wav
            COMMAND ${CASCADE_TEST_PYTHON} -I ${CMAKE_SOURCE_DIR}/src/slint/tests/drive/fixtures/make_${_n}.py)
        set_tests_properties(fixture_${_n}_wav PROPERTIES FIXTURES_SETUP drive_wavs TIMEOUT 120)
    endforeach()
    foreach(_t IN ITEMS test_engine_api_source_kinds test_engine_api_decode_radio)
        if(TEST ${_t})
            set_property(TEST ${_t} APPEND PROPERTY FIXTURES_REQUIRED drive_wavs)
        endif()
    endforeach()
else()
    message(STATUS "no python: packaging_openapi_routes and the drive WAV fixtures are not registered")
endif()
# These five read files of the source tree and find it by walking UP from the working directory. ctest runs a test in the build folder
# (<build>/tests), which is inside the source tree only when the build folder is: with the build beside or away from the tree (CI on
# Linux, D:/foxsdr-build, WSL) the walk found nothing and all four failed, on Windows too. Running them from the source root is the fix.
foreach(_t IN ITEMS test_airband_data test_band_plan test_converter_call_sites test_page_resize_id test_png_decode)
    if(TEST ${_t})
        set_tests_properties(${_t} PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    endif()
endforeach()

# wire-c begin: wiring lane C's test settings in ONE block (each item appends its own lines inside it)
foreach(_t IN ITEMS test_wire_c_portable test_wire_c_updater)
    if(TARGET ${_t})
        target_compile_definitions(${_t} PRIVATE WIRE_C_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    endif()
endforeach()
if(TARGET test_wire_c_portable)
    add_dependencies(test_wire_c_portable foxsdr-engine)   # (the end-to-end half runs a copy of the real engine program)
endif()
# wire-c end

# THE DESKTOP GUARD (engine fixes 4, item 3; tests/gui_desktop_guard.hpp says why). A gui-labelled test opens a window on the desktop its process runs on; nothing in the
# test runners creates or switches a desktop. So every gui test REQUIRES the CTest fixture `gui_desktop`, whose setup test `gui_desktop_guard` fails (one line, no window, no
# dialog) when the process runs on the visible desktop, and ctest then does not start the gui tests (they are counted as not run = failed). FOXSDR_ALLOW_VISIBLE_GUI_TESTS=1
# is the override. src/slint/CMakeLists.txt gives the same property to its gui tests; the loop below asserts it for the ones registered here.
add_executable(gui_desktop_guard gui_desktop_guard.cpp)
target_compile_features(gui_desktop_guard PRIVATE cxx_std_20)
add_test(NAME gui_desktop_guard COMMAND gui_desktop_guard)
set_tests_properties(gui_desktop_guard PROPERTIES FIXTURES_SETUP gui_desktop TIMEOUT 30)
list(APPEND CASCADE_GUI_TESTS gui_desktop_guard)
list(APPEND CASCADE_GUI_TESTS test_web_touch)   # lane X, G5-17: a headless browser, run through the launcher like the window tests
if(TARGET test_gui_desktop_guard)
    target_compile_definitions(test_gui_desktop_guard PRIVATE GUI_GUARD_EXE="$<TARGET_FILE:gui_desktop_guard>")
    add_dependencies(test_gui_desktop_guard gui_desktop_guard)
endif()

# test_plugin_abi3_compat checks nothing unless FOXSDR_PUBLISHED_PLUGINS_DIR names the published plugin binaries (engine fixes 5, item 4): without it the test prints a line that begins
# "SKIPPED (nothing was proved)" and CTest reports it Skipped, not Passed.
if(TARGET test_plugin_abi3_compat)
    set_tests_properties(test_plugin_abi3_compat PROPERTIES SKIP_REGULAR_EXPRESSION "SKIPPED .nothing was proved")
endif()

# THE REAL-HARDWARE GUARD (engine fixes 5, item 1; tests/hardware_guard.hpp says why). No test opens the person's own radio unless they set FOXSDR_ALLOW_REAL_HARDWARE_TESTS=1.
# test_rtlsdr_live is wholly about the dongle: without the variable it prints "SKIP real hardware ..." and CTest reports it SKIPPED (not passed, not failed). test_usb_winusb and
# test_soapy_source keep their fake-based sections and skip only their real-hardware parts (their own line; they pass). test_hardware_guard proves both branches and scans for new
# unguarded tests.
if(TARGET test_rtlsdr_live)
    set_tests_properties(test_rtlsdr_live PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP real hardware")
endif()
if(TARGET test_rtlsdr_rate_live)
    set_tests_properties(test_rtlsdr_rate_live PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP real hardware")
endif()
if(TARGET test_setup_radio_check_live)
    set_tests_properties(test_setup_radio_check_live PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP real hardware")
endif()
if(TARGET test_rtlsdr_stop_live)
    set_tests_properties(test_rtlsdr_stop_live PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP real hardware")
endif()
if(TARGET test_hardware_guard AND TARGET test_rtlsdr_live AND TARGET test_usb_winusb AND TARGET test_soapy_source)
    target_compile_definitions(test_hardware_guard PRIVATE
        RTLSDR_LIVE_EXE="$<TARGET_FILE:test_rtlsdr_live>"
        USB_WINUSB_EXE="$<TARGET_FILE:test_usb_winusb>"
        SOAPY_SOURCE_EXE="$<TARGET_FILE:test_soapy_source>"
        TESTS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_dependencies(test_hardware_guard test_rtlsdr_live test_usb_winusb test_soapy_source)
endif()

# THE ERROR-PATH GATE (docs/multi-radio-records/errpath-gate.md): test_error_paths scans src/ as TEXT and fails when an error path is
# neither reported (tests/errpath_reporters.txt), allowed with a reason, nor PENDING (tests/errpath_allow.tsv, pinned count); the self-test
# runs the same scanner over tests/errpath_fixtures/ to prove it bites. Neither links the engine (header-only scanner, standard library
# only), so `cmake --build <dir> --target test_error_paths errpath_gate_selftest` takes seconds.
foreach(_ep IN ITEMS test_error_paths errpath_gate_selftest)
    add_executable(${_ep} "${CMAKE_CURRENT_SOURCE_DIR}/${_ep}.cpp")
    target_compile_features(${_ep} PRIVATE cxx_std_20)
    target_include_directories(${_ep} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME ${_ep} COMMAND ${_ep} "${CMAKE_SOURCE_DIR}")
    set_tests_properties(${_ep} PROPERTIES TIMEOUT 120)
    list(APPEND CASCADE_ALL_TEST_NAMES ${_ep})
endforeach()
# The stand-alone form of the same gate, vendored into the plugins repository (tools/errpath-for-plugins/README.md). Built here so the
# copy is compiled by the project's compiler; the test above checks its scanner is byte for byte the engine's.
add_executable(errpath_check "${CMAKE_SOURCE_DIR}/tools/errpath-for-plugins/errpath_check.cpp")
target_compile_features(errpath_check PRIVATE cxx_std_20)
target_include_directories(errpath_check PRIVATE "${CMAKE_SOURCE_DIR}/tools/errpath-for-plugins")

# Label APPENDED, not set: the sanitizer and TSan passes above put their own
# labels on some tests (sanitize-excluded, tsan, fuzz on the corpus replays)
# and those must survive.
get_directory_property(_cascade_registered_tests TESTS)
foreach(t ${CASCADE_GUI_TESTS})
    if(NOT t IN_LIST _cascade_registered_tests)
        message(FATAL_ERROR "CASCADE_GUI_TESTS names '${t}' but no such test is "
                "registered - renamed or removed? Update the list above.")
    endif()
endforeach()
foreach(t ${_cascade_registered_tests})
    if(t IN_LIST CASCADE_GUI_TESTS)
        set_property(TEST ${t} APPEND PROPERTY LABELS gui)
        if(NOT t STREQUAL "gui_desktop_guard")
            set_property(TEST ${t} APPEND PROPERTY FIXTURES_REQUIRED gui_desktop)
        endif()
    else()
        set_property(TEST ${t} APPEND PROPERTY LABELS headless)
    endif()
endforeach()

# The partition is total, asserted: every registered test carries exactly one
# of the two labels. This cannot fail for the loop above alone - it is the
# guard against a later edit that sets LABELS outright (wiping gui/headless)
# or labels a test both ways.
foreach(t ${_cascade_registered_tests})
    get_test_property(${t} LABELS _labels)
    set(_n 0)
    if("gui" IN_LIST _labels)
        math(EXPR _n "${_n} + 1")
    endif()
    if("headless" IN_LIST _labels)
        math(EXPR _n "${_n} + 1")
    endif()
    if(NOT _n EQUAL 1)
        message(FATAL_ERROR "test '${t}' carries ${_n} of the labels gui/headless "
                "(labels: '${_labels}'); every test must carry exactly one.")
    endif()
endforeach()

# recplay lane: the attachments test hashes and copies files and fuzzes 4000 manifests (47 s beside other work on a loaded desk); give it the room the other disk-heavy tests have.
if(TEST test_record_attachments)
    set_tests_properties(test_record_attachments PROPERTIES TIMEOUT 300)
endif()
# --- lane sysmodels: the standalone manifest signing tool (tools/manifest_sign.cpp) --------------------------------------------------------------------
# Built beside the tests (it links the engine only for sys_hash / sys_ed25519 / sys_manifest_sig); test_sys_manifest_tool runs the built tool. It reads the files it is
# named and generates no key; see the header of the tool.
add_executable(foxsdr_manifest_sign "${CMAKE_SOURCE_DIR}/tools/manifest_sign.cpp")
target_link_libraries(foxsdr_manifest_sign PRIVATE cascade_engine)
add_dependencies(test_sys_manifest_tool foxsdr_manifest_sign)
# sigmeas lane: a stand-alone runner of the sigmeas blocks on a real recording (numbers on stdout only; not a ctest).
# THE STAND-IN HERMES-LITE 2 AS A PROGRAM (lane F2 of 0.99.118): the end-to-end run of the local-network search starts it beside foxsdr-slint (not a test; never run by ctest)
add_executable(tool_hl2_sim EXCLUDE_FROM_ALL tool_hl2_sim.cpp ${CMAKE_SOURCE_DIR}/src/source/hpsdr_netsearch.cpp ${CMAKE_SOURCE_DIR}/src/source/hpsdr_protocol.cpp)
target_compile_features(tool_hl2_sim PRIVATE cxx_std_20)
target_include_directories(tool_hl2_sim PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/third_party/nlohmann_json/include")
if(WIN32)
    target_link_libraries(tool_hl2_sim PRIVATE ws2_32 iphlpapi)
    target_compile_definitions(tool_hl2_sim PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()
add_executable(sigmeas_realdata sigmeas_realdata.cpp)
target_include_directories(sigmeas_realdata PRIVATE "${CMAKE_SOURCE_DIR}/src")
# hamops lane: the source-scan tests of the new ham-operations models read their own headers; they are given the repository root.
foreach(_hamops_t test_cabrillo test_contest_macros test_adif_qso test_adif_broadcast test_contest_score test_band_map test_omnirig_client
                  test_radioinfo_udp test_antenna_genius test_xplane_udp test_hid_report test_transcript_store test_hamops_scan)
    if(TARGET ${_hamops_t})
        target_compile_definitions(${_hamops_t} PRIVATE HAMOPS_SRC_DIR="${CMAKE_SOURCE_DIR}")
    endif()
endforeach()

# --- lane osslibs: stand-in vendor libraries for the run-time bridges ------------------------------------------------------------------------------
# G39DDCAPI.dll (a stand-in written from WiNRADiO's published document), a library that exports too little, and a pair where the first needs the
# second; the second is built into a folder of its own so a copy of the first, taken alone, cannot find it. They misbehave on purpose and live in
# fixture_osslibs/. The tests find them beside the test executable (tests/<config>/ -> tests/fixture_osslibs/<config>/).
if(WIN32)
    set(_eol_dir "${CMAKE_CURRENT_BINARY_DIR}/fixture_osslibs")
    add_library(eol_g39ddc_standin MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/g39ddc_standin.cpp")
    target_include_directories(eol_g39ddc_standin PRIVATE "${CMAKE_SOURCE_DIR}/src")
    set_target_properties(eol_g39ddc_standin PROPERTIES PREFIX "" OUTPUT_NAME "G39DDCAPI"
        LIBRARY_OUTPUT_DIRECTORY "${_eol_dir}/$<CONFIG>" RUNTIME_OUTPUT_DIRECTORY "${_eol_dir}/$<CONFIG>")
    add_library(eol_g33ddc_standin MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/g33ddc_standin.cpp")
    target_include_directories(eol_g33ddc_standin PRIVATE "${CMAKE_SOURCE_DIR}/src")
    set_target_properties(eol_g33ddc_standin PROPERTIES PREFIX "" OUTPUT_NAME "G33DDCAPI"
        LIBRARY_OUTPUT_DIRECTORY "${_eol_dir}/$<CONFIG>" RUNTIME_OUTPUT_DIRECTORY "${_eol_dir}/$<CONFIG>")
    add_library(eol_partial_standin MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/eol_partial_lib.cpp")
    set_target_properties(eol_partial_standin PROPERTIES PREFIX "" OUTPUT_NAME "eol_partial"
        LIBRARY_OUTPUT_DIRECTORY "${_eol_dir}/$<CONFIG>" RUNTIME_OUTPUT_DIRECTORY "${_eol_dir}/$<CONFIG>")
    add_library(eol_dep SHARED "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/eol_dep_lib.cpp")
    set_target_properties(eol_dep PROPERTIES PREFIX "" OUTPUT_NAME "eol_dep"
        LIBRARY_OUTPUT_DIRECTORY "${_eol_dir}/dep/$<CONFIG>" RUNTIME_OUTPUT_DIRECTORY "${_eol_dir}/dep/$<CONFIG>")
    add_library(eol_needs_dep MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/eol_needs_dep_lib.cpp")
    target_link_libraries(eol_needs_dep PRIVATE eol_dep)
    set_target_properties(eol_needs_dep PROPERTIES PREFIX "" OUTPUT_NAME "eol_needs_dep"
        LIBRARY_OUTPUT_DIRECTORY "${_eol_dir}/$<CONFIG>" RUNTIME_OUTPUT_DIRECTORY "${_eol_dir}/$<CONFIG>")
    foreach(_eol_t test_g39ddc_source test_g33ddc_source)
        if(TARGET ${_eol_t})
            target_compile_definitions(${_eol_t} PRIVATE EOL_SRC_DIR="${CMAKE_SOURCE_DIR}")
        endif()
    endforeach()
    foreach(_eol_t test_vendor_lib test_g39ddc_source test_g33ddc_source)
        if(TARGET ${_eol_t})
            add_dependencies(${_eol_t} eol_g39ddc_standin eol_g33ddc_standin eol_partial_standin eol_dep eol_needs_dep)
        endif()
    endforeach()
endif()

# radio-bridges begin ---------------------------------------------------------------------------------------------------------------------------
# A stand-in ftd2xx.dll (written from FTDI's published D2XX programmer's guide) for test_sdriq_d2xx, beside the other stand-in vendor libraries.
if(WIN32)
    set(_rb_dir "${CMAKE_CURRENT_BINARY_DIR}/fixture_osslibs")
    add_library(rb_ftd2xx_standin MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/ftd2xx_standin.cpp")
    target_include_directories(rb_ftd2xx_standin PRIVATE "${CMAKE_SOURCE_DIR}/src")
    set_target_properties(rb_ftd2xx_standin PROPERTIES PREFIX "" OUTPUT_NAME "ftd2xx"
        LIBRARY_OUTPUT_DIRECTORY "${_rb_dir}/$<CONFIG>" RUNTIME_OUTPUT_DIRECTORY "${_rb_dir}/$<CONFIG>")
    foreach(_rb_t test_sdriq_d2xx test_engine_api_wireb_ftdi)   # (the second: the ftdi-d2xx row of the one needed-library table, through the engine; engine fixes 4)
        if(TARGET ${_rb_t})
            target_compile_definitions(${_rb_t} PRIVATE EOL_SRC_DIR="${CMAKE_SOURCE_DIR}")
            add_dependencies(${_rb_t} rb_ftd2xx_standin eol_partial_standin eol_needs_dep)
        endif()
    endforeach()
endif()
if(TARGET test_rfexplorer_source)
    target_compile_definitions(test_rfexplorer_source PRIVATE RB_SRC_DIR="${CMAKE_SOURCE_DIR}")
endif()
# radio-bridges end -----------------------------------------------------------------------------------------------------------------------------
# wire-b second pass begin ----------------------------------------------------------------------------------------------------------------------
# The WiNRADiO engine test loads the stand-in G39DDCAPI.dll / G33DDCAPI.dll of the osslibs lane (defined above), which must be built first.
if(WIN32)
    if(TARGET test_engine_api_wireb_winradio)
        add_dependencies(test_engine_api_wireb_winradio eol_g39ddc_standin eol_g33ddc_standin)
    endif()
endif()
# wire-b second pass end ------------------------------------------------------------------------------------------------------------------------

# lane S5c begin ---------------------------------------------------------------------------------------------------------------------------------
# A stand-in Fobos SDR library (written from the maker's public header, in this tree's own words) for test_fobos_source, beside the other stand-in vendor libraries.
if(WIN32)
    set(_s5c_dir "${CMAKE_CURRENT_BINARY_DIR}/fixture_osslibs")
    add_library(s5c_fobos_standin MODULE "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fobos_standin.cpp")
    target_include_directories(s5c_fobos_standin PRIVATE "${CMAKE_SOURCE_DIR}/src")
    set_target_properties(s5c_fobos_standin PROPERTIES PREFIX "" OUTPUT_NAME "fobos"
        LIBRARY_OUTPUT_DIRECTORY "${_s5c_dir}/$<CONFIG>" RUNTIME_OUTPUT_DIRECTORY "${_s5c_dir}/$<CONFIG>")
    if(TARGET test_fobos_source)
        target_compile_definitions(test_fobos_source PRIVATE EOL_SRC_DIR="${CMAKE_SOURCE_DIR}")
        add_dependencies(test_fobos_source s5c_fobos_standin eol_partial_standin eol_needs_dep)
    endif()
endif()
# lane S5c end -----------------------------------------------------------------------------------------------------------------------------------

# NO TEST SENDS A REPORT OFF THIS COMPUTER (send-on lane): see cmake/NoOutsideReports.cmake.
cascade_forbid_outside_reports()
