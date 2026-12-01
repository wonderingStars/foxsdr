# NoOutsideReports.cmake - THE CTEST HALF OF "NO TEST SENDS A REPORT OFF THIS COMPUTER" (send-on lane; src/core/report_send_guard.hpp).
# Every test of the directory that calls this gets FOXSDR_NO_OUTSIDE_REPORTS=1 appended to its environment: the real transports then refuse any destination
# that is not 127.0.0.1, localhost or ::1, so a test that starts a stand-in server still works and one that forgets to redirect the telemetry address
# cannot reach telemetry.foxsdr.com. Call it as the LAST line of a CMakeLists.txt that defines tests (properties are appended, never replaced).
#
# ...AND "NO TEST MAKES A SOUND" (lane E24, 2026-12-01; tests/silent_audio.hpp, src/sink/audio_silence.hpp), by the same macro so that no list of tests
# can have one guarantee and miss the other: every test also gets FOXSDR_CI_NULL_AUDIO=1, with which the test process and every program it starts open no
# sound output. The few tests whose subject is the real output take the variable off themselves (foxsdrTestUsesRealSoundOutput) and hand it only silence.
macro(cascade_forbid_outside_reports)
    get_property(_cfor_tests DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" PROPERTY TESTS)
    foreach(_cfor_t IN LISTS _cfor_tests)
        set_property(TEST ${_cfor_t} APPEND PROPERTY ENVIRONMENT "FOXSDR_NO_OUTSIDE_REPORTS=1" "FOXSDR_CI_NULL_AUDIO=1")
    endforeach()
endmacro()
