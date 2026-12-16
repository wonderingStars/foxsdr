# CLOSING THE SETUP (0.99.122): the real start-up call (setup_win_run.cpp runAtStart) on the setup window alone, headless, over the real engine and the program's own settings writer.
# Built here for the reason test_slint_duties is: it needs the engine library.
set(_slint "${CMAKE_SOURCE_DIR}/src/slint")
set(_sources "${_slint}/tests/test_slint_setup_close.cpp" "${CMAKE_SOURCE_DIR}/src/gui/shell_open.cpp")
foreach(_f IN ITEMS setup_win_run setup_win_hooks setup_win_sound setup_win_publish host_duties desk_logic simple_view_logic view3d_prefs scene3d kit_logic plugin_menus_logic land_logic host_logic)
    list(APPEND _sources "${_slint}/${_f}.cpp")   # desk_logic: the system's opener; the last seven: what the saved Simple choice stands on
endforeach()
add_executable(test_slint_setup_close ${_sources})
target_compile_features(test_slint_setup_close PRIVATE cxx_std_20)
target_link_libraries(test_slint_setup_close PRIVATE cascade_engine slint_render_harness)
target_include_directories(test_slint_setup_close PRIVATE
    "${_slint}"
    "${_slint}/tests"
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/tests"
    "${CMAKE_SOURCE_DIR}/third_party/foxsdr_api")
target_include_directories(test_slint_setup_close SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/nlohmann_json/include" "${CMAKE_SOURCE_DIR}/third_party/imgui")
target_compile_definitions(test_slint_setup_close PRIVATE CASCADE_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
set_property(TARGET test_slint_setup_close PROPERTY SLINT_EMBED_RESOURCES embed-files)
slint_target_sources(test_slint_setup_close "${_slint}/ui/setup_window.slint")
foxsdr_slint_copy_dll(test_slint_setup_close)
if(MSVC)
    target_compile_options(test_slint_setup_close PRIVATE /utf-8)
    target_compile_definitions(test_slint_setup_close PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME test_slint_setup_close COMMAND test_slint_setup_close)
set_tests_properties(test_slint_setup_close PROPERTIES LABELS "slint" TIMEOUT 240)
