# cascade — a modular SDR receiver
#
# SPDX-License-Identifier: MIT
#
# Dependency licences are deliberately permissive so the whole tree can be
# relicensed or shipped closed later without renegotiation:
#   Dear ImGui  MIT     GLFW  Zlib     PortAudio  MIT-like
#   nlohmann/json  MIT  pffft  FFTPACK/BSD-style  SoapySDR  BSL-1.0
# Note the absence of FFTW (GPL) and of GNU Radio VOLK (LGPL). The `volk`
# package present in this vcpkg tree is the *Vulkan* loader, an unrelated
# project that happens to share the name.
#
# All linked libraries except SoapySDR are VENDORED under third_party/ at
# pinned revisions (see third_party/THIRD_PARTY.md for exact tags/commits,
# archive hashes, and per-library notes) and built by this file — upstream or
# vcpkg changes can no longer alter this build. SoapySDR alone stays external
# (vcpkg, via the toolchain file): it is the hardware ABI boundary, and the
# runtime-loaded vendor modules (SoapyUHD etc.) must match the *system*
# SoapySDR ABI — vendoring it would break exactly what it exists to provide.

cmake_minimum_required(VERSION 3.20)
project(cascade VERSION 0.99.108 LANGUAGES C CXX)

# The version string the BINARY reports, which is not always the project
# version. A nightly is built from this tree with a pre-release suffix naming
# the date and the commit it came from, and the About line, the usage report
# and the bug-report form must all say that rather than the release it is
# heading towards - otherwise a report names a version that does not exist and
# nobody can tell which build produced it.
#
# Set CASCADE_VERSION_STRING to override (tools/build-nightly.ps1 does).
# Left alone it is the project version, which is what a release build wants.
# NOT a cache variable, and that is the whole point. As a CACHE STRING it stuck
# at whatever it was first configured with, so bumping project() above left the
# binary still reporting the OLD version - a 0.57.0 installer packaging a binary
# that called itself 0.56.0, which is precisely what injecting the version was
# meant to make impossible. The app_version test could not see it either: it
# compares the binary against this variable, so both were wrong together.
#
# A -DCASCADE_VERSION_STRING=... on the command line still wins, because that
# creates a cache entry this if() sees; tools/build-nightly.ps1 relies on that.
if(NOT CASCADE_VERSION_STRING)
    set(CASCADE_VERSION_STRING "${PROJECT_VERSION}")
endif()
message(STATUS "cascade version string: ${CASCADE_VERSION_STRING}")

# Appended to CASCADE_VERSION_STRING at compile time (src/core/version.cpp).
# Empty by default, which is a normal desktop build and leaves the string
# unchanged. android/app/build.gradle passes "-android.<buildNumber>" here
# through externalNativeBuild arguments, so every report a sideloaded Android
# alpha sends is distinguishable from a desktop release of the same version -
# the site's version comparator treats "-<anything>" as a pre-release, which
# is what we want. A CACHE STRING (unlike CASCADE_VERSION_STRING above) is
# correct here: it is genuinely a build-time knob set once per configure
# (Gradle reconfigures Android builds itself), not a value this file derives
# from something that can move underneath a stale cache entry.
set(CASCADE_VERSION_SUFFIX "" CACHE STRING
    "Suffix appended to the reported version string (e.g. -android.1)")

# ---------------------------------------------------------------------------
# Android — ONE tree, and no early return
# ---------------------------------------------------------------------------
#
# -DCASCADE_ANDROID=ON is set by android/app/build.gradle's externalNativeBuild,
# which points Gradle at THIS file so the phone build and the desktop build come
# out of one source of truth rather than a second CMakeLists that drifts.
#
# THERE USED TO BE AN EARLY RETURN HERE, and removing it is the point of this
# slice. Gradle passed CASCADE_ANDROID_SHELL_ONLY as well and got a return
# straight into src/platform/android, where a placeholder target compiled just
# enough of src/dsp and two files of src/gui to draw a first screen; the
# portable-core cross-build read on through the whole file and produced a
# library that shell could not use. Both halves now come out of ONE configure:
# the file is read to the end, cascade_lib is built for Android with the
# desktop-only units excluded (see the CASCADE_ANDROID option below and every
# `if(CASCADE_ANDROID)` filter), src/gui is compiled INTO it, and
# src/platform/android at the very bottom links the lot into libfoxsdr.so.
# CASCADE_ANDROID_SHELL_ONLY is gone from this file and from build.gradle.
#
# What is still not built for Android is guarded where it lives rather than
# skipped wholesale: find_package(OpenGL)/(SoapySDR)/(OpenSSL) and libunwind
# are never looked for, GLFW and PortAudio are not built, the `cascade`
# executable, the Inno Setup version file and the symbol-archiving POST_BUILD
# steps do not exist, and the test tree takes a curated subset.

# Hand the version to the Inno Setup script, so the installer cannot be stamped
# with a number the binary does not carry. It used to be a literal in
# cascade.iss and drifted the moment this file was bumped: 0.57.0 source
# produced a "0.56.0" installer. Written at configure time; the .iss includes it
# unless a nightly overrides AppVersion outright.
file(WRITE "${CMAKE_CURRENT_SOURCE_DIR}/installer/generated-version.iss"
     "; Generated by CMake - do not edit, and do not commit a stale copy.
"
     "#define AppVersion \"${PROJECT_VERSION}\"
")

# The commit this binary was built from.
#
# A version alone does not identify a build. "0.61.0" is the release, the
# nightly heading towards it, and every rebuild in between; a crash report that
# names only the version cannot be matched to a source tree. The short SHA
# costs nothing and makes the report reproducible.
#
# GENERATED ON EVERY BUILD, not baked in at configure time. This was an
# execute_process here, and it was silently wrong: CMake re-configures when
# CMakeLists.txt changes, not when HEAD moves, so every build after the next
# commit stamped the PREVIOUS commit into the binary and into every report it
# wrote. See cmake/git-commit.cmake, which is run by the cascade_git_commit
# target below and rewrites the header only when the SHA actually changes.
find_package(Git QUIET)
set(CASCADE_COMMIT_HEADER_DIR "${CMAKE_BINARY_DIR}/generated")
set(CASCADE_COMMIT_HEADER "${CASCADE_COMMIT_HEADER_DIR}/cascade_git_commit.h")
file(MAKE_DIRECTORY "${CASCADE_COMMIT_HEADER_DIR}")
# Once at configure time as well, so the header exists before the first build
# of anything that includes it.
execute_process(COMMAND "${CMAKE_COMMAND}" "-DGIT=${GIT_EXECUTABLE}"
                        "-DTREE=${CMAKE_CURRENT_SOURCE_DIR}"
                        "-DOUT=${CASCADE_COMMIT_HEADER}"
                        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/git-commit.cmake")
add_custom_target(cascade_git_commit ALL
    COMMAND "${CMAKE_COMMAND}" "-DGIT=${GIT_EXECUTABLE}"
            "-DTREE=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DOUT=${CASCADE_COMMIT_HEADER}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/git-commit.cmake"
    COMMENT "Reading HEAD for the commit stamped into this build"
    VERBATIM)

# Where the symbols for every build of this tree are kept. See
# tools/archive-symbols.ps1 and docs/DIAGNOSTICS.md - without the PDB that
# matches a shipped binary, every crash report against it is unreadable hex
# forever, and PDBs are not shipped to users.
set(CASCADE_SYMBOL_ARCHIVE "${CMAKE_CURRENT_SOURCE_DIR}/symbols")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# RELEASE BUILDS MUST PRODUCE PDBs. Without /Zi and /DEBUG the linker writes no
# PDB and no CodeView record, and a crash report from the field can never be
# read - that is the one failure in this whole diagnostics feature that cannot
# be repaired after the fact.
#
# /Zi is a debug-INFORMATION switch, not an optimisation switch: the generated
# code is byte-for-byte what /O2 produced without it. /DEBUG on its own would
# disable the linker's own optimisations, so /OPT:REF and /OPT:ICF are restored
# explicitly - this is exactly what CMake's own RelWithDebInfo does, applied to
# Release so that the configuration we actually ship is the one carrying
# symbols.
if(MSVC)
    string(APPEND CMAKE_C_FLAGS_RELEASE " /Zi")
    string(APPEND CMAKE_CXX_FLAGS_RELEASE " /Zi")
    string(APPEND CMAKE_EXE_LINKER_FLAGS_RELEASE " /DEBUG /OPT:REF /OPT:ICF")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS_RELEASE " /DEBUG /OPT:REF /OPT:ICF")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # THE LINUX HALF OF THE SAME RULE. CMake's own Release flags for GCC and
    # Clang are "-O3 -DNDEBUG" and carry no -g, so until this line every Linux
    # build was linked with NO line tables - measured with readelf on the
    # archived 0.99.59 split-debug file: a symbol table and no .debug_*
    # section - and a Linux crash could be named ("52 bytes before the end of
    # _glfwTerminateWayland") but never placed on a line, which is what the
    # Windows PDB gives for free.
    #
    # -g is a debug-INFORMATION switch, like /Zi: it does not change the code
    # generated (GCC's manual: -g0 negates -g, and -fcompare-debug exists to
    # check that debug info changes nothing; and 12 of this repository's own
    # translation units, compiled at -O3 with and without -g by GCC 16 on
    # x86-64, had byte-identical code and data sections). C as well as C++,
    # because the frame that started this was in GLFW, which is C.
    #
    # The DWARF does NOT ship. tools/archive-symbols-linux.sh, run after the
    # link, splits it into the symbol archive and strips the binary the CI
    # tarball and the AppImage copy; the test executables (tests/CMakeLists.txt)
    # never carry it at all.
    string(APPEND CMAKE_C_FLAGS_RELEASE " -g")
    string(APPEND CMAKE_CXX_FLAGS_RELEASE " -g")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# -DCASCADE_SANITIZE=thread (GCC/Clang, Linux CI) or address (MSVC, or
# address,undefined on GCC/Clang) builds the engine, the window, the application,
# the report reader and every test with that sanitizer. Empty - the default, and
# what every shipped binary is built with - this changes nothing: the file returns
# before it defines a target or edits a flag. See cmake/sanitize.cmake and docs/SANITIZERS-AND-FUZZING.md.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/sanitize.cmake")

# -DCASCADE_ANALYZE=ON runs MSVC's /analyze over OUR code; -DCASCADE_WERROR=ON
# makes our warnings errors. Both off - the default - change nothing. See
# cmake/analyze.cmake and docs/SANITIZERS-AND-FUZZING.md.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/analyze.cmake")

# ---------------------------------------------------------------------------
# CASCADE_ANDROID — the portable-core subset for the Android port.
#
# ON automatically when configuring through the NDK's toolchain file
# (CMAKE_SYSTEM_NAME is "Android" in that case), so a plain
# -DCMAKE_TOOLCHAIN_FILE=.../android.toolchain.cmake configure needs no
# second flag. It can ALSO be set explicitly on a normal Linux x86-64
# configure with no NDK at all — that builds and tests the exact same
# exclusion set natively, which is how this subset is proven coherent
# without a device (see tests/CMakeLists.txt).
#
# Under it: no GLFW, no PortAudio, no SoapySDR (find_package does not even
# run — the ABI does not exist on Android), no OpenSSL (the NDK ships
# neither; see the ANDROID-TODO(auth-crypto)/(uploads-via-java) stubs in
# net/web_auth.cpp, core/plugin_repo.cpp, core/crash_upload.cpp,
# core/telemetry.cpp), no cascade executable, no tests glob, no
# symbol-archive post-build step. What remains — src/dsp, most of src/core,
# the native SDR drivers in src/source, src/usb, src/net minus TLS — builds
# into ONE static library, cascade_core (see the cascade_lib target below).
#
# This is a compile definition of cascade_lib as well as a CMake option: C++
# code guards the same exclusions with "#if defined(CASCADE_ANDROID)" rather
# than the compiler-supplied "__ANDROID__", precisely so the host-native
# validation configure exercises the identical code path a real NDK build
# takes, instead of a hand-maintained parallel one.
option(CASCADE_ANDROID "Build the portable-core subset for Android (no GUI, audio, SoapySDR, or OpenSSL)" OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(CASCADE_ANDROID ON CACHE BOOL "" FORCE)
endif()
# True only for a REAL NDK cross-compile (device or emulator ABI), never for
# the native Linux x86-64 validation configure above. tests/CMakeLists.txt
# uses this to tell "no device to run anything on, skip tests entirely" apart
# from "prove the subset on the host, build a curated test list".
if(CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(CASCADE_ANDROID_CROSS_TARGET ON)
else()
    set(CASCADE_ANDROID_CROSS_TARGET OFF)
endif()
if(CASCADE_ANDROID)
    message(STATUS "cascade: CASCADE_ANDROID is ON (cross-target: ${CASCADE_ANDROID_CROSS_TARGET})")
endif()

# ---------------------------------------------------------------------------
# External dependencies (deliberately minimal — see header comment)
# ---------------------------------------------------------------------------

# libunwind, Linux only - the LOCAL unwinder src/core/crash_handler_posix.cpp
# and src/core/hang_watchdog.cpp use to walk a stack from a ucontext_t/live
# thread, the same role RtlVirtualUnwind plays on Windows. Not vendored: it is
# a system ABI-adjacent library the way SoapySDR and OpenSSL are, and pulling
# in our own copy would strand it on whatever DWARF unwind quirks the
# distribution's own libunwind has already been patched for.
#
# NOT under CASCADE_ANDROID: the NDK ships no libunwind local-unwind API, so
# crash_handler_posix.cpp uses clang's compiler-runtime _Unwind_Backtrace
# there instead (<unwind.h>, no separate library — see that file's header)
# and needs this package not at all; hang_watchdog.cpp's equivalent capture
# is still compiled out under CASCADE_ANDROID — see its own
# ANDROID-TODO(crash-capture) notes; that slice is unaffected by this one.
# Skipping the lookup, not just the link, matters here: this find_package is
# REQUIRED, and CASCADE_ANDROID's whole point (including the native Linux
# x86-64 validation build) is not needing libunwind at all.
if(NOT WIN32 AND NOT CASCADE_ANDROID)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBUNWIND REQUIRED IMPORTED_TARGET libunwind)
endif()

# CASCADE_BUILD_INTERFACE (engine extraction stage 7g). ON - the default, and what every shipped
# window application is built with - configures everything as it always did. OFF builds the
# ENGINE alone: cascade_engine, foxsdr-engine (the receiver with no window), the report reader and
# the engine link check, for a machine that will only ever run headless (a Raspberry Pi image with
# no desktop). With it OFF this file never reaches find_package(OpenGL), the GLFW subdirectory,
# Dear ImGui, the interface, cascade_gui or the cascade executable, so none of OpenGL,
# X11, Wayland or xkbcommon has to be installed just to configure. The tests directory is not added
# either: its programs link the window or spawn cascade, and a headless image has no use for them
# (tests/engine_only_configure.cmake proves the OFF configure instead, from the full build).
option(CASCADE_BUILD_INTERFACE "Build the window application (cascade; needs OpenGL, GLFW's windowing libraries). OFF builds the engine and foxsdr-engine only" ON)
# The host-native Android validation configure (-DCASCADE_ANDROID=ON, no NDK) compiles no window source at all
# (CASCADE_GUI is empty there), so there is no interface to build: force the option OFF rather than let
# cascade_interface be a target with no sources. Only the curated, GUI-free test list is built (tests/CMakeLists.txt),
# which is why the tests directory is added below for CASCADE_ANDROID as well. (android branch + engine/interface split.)
if(CASCADE_ANDROID AND NOT CASCADE_ANDROID_CROSS_TARGET)
    set(CASCADE_BUILD_INTERFACE OFF CACHE BOOL "forced OFF by the host-native CASCADE_ANDROID configure" FORCE)
endif()
message(STATUS "cascade: window application ${CASCADE_BUILD_INTERFACE} (CASCADE_BUILD_INTERFACE)")

# Desktop OpenGL: the GUI's renderer (Dear ImGui's OpenGL3 backend). Not
# needed under CASCADE_ANDROID, where the renderer is GLES (see the imgui
# target below) - the android branch's guard, merged with the window option.
if(CASCADE_BUILD_INTERFACE AND NOT CASCADE_ANDROID)
    find_package(OpenGL REQUIRED)
endif()
# Hardware sources (P4+). Target verified from SoapySDRExport.cmake: plain
# `SoapySDR`, shared. Vendor support (B200 via SoapyUHD, RTL dongles, etc.)
# arrives through SoapySDR's runtime-loaded modules, keeping this tree MIT.
# NOT vendored, by design — the ABI-boundary exception documented above and
# in third_party/THIRD_PARTY.md.
#
# NOT under CASCADE_ANDROID: SoapySDR's vendor-module ABI does not exist on
# Android, so find_package must not even be attempted (there is no vcpkg
# toolchain feeding it there) — every source that reaches it
# (soapy_source.cpp, soapy_modules.cpp, soapy_enum_proc.cpp,
# soapy_log_bridge.cpp, vendor_guard.cpp) is excluded below instead. The
# native drivers (rtlsdr, hackrf, airspy, ...) reach hardware through
# src/usb directly and need nothing here.
if(NOT CASCADE_ANDROID)
    find_package(SoapySDR CONFIG REQUIRED)
endif()

# OpenSSL, non-Windows non-Android only. Windows takes SHA-256/PBKDF2/entropy
# from CNG (bcrypt.lib), which is part of the OS and needs no package; every
# other desktop platform takes the same three primitives from OpenSSL.
# Apache-2.0, so it satisfies the permissive-only rule, and it is a system
# library rather than a vendored one for the same reason SoapySDR is: it is
# the platform's crypto, and shipping our own copy would strand it on the
# distribution's security updates.
#
# NOT under CASCADE_ANDROID: the NDK ships no OpenSSL at all (it is not part
# of the public NDK API on any recent version). net/web_auth.cpp's crypto,
# core/plugin_repo.cpp's httpsGet, core/crash_upload.cpp's and
# core/telemetry.cpp's POSIX posts, and cpp-httplib's SSL half are all
# stubbed or narrowed under CASCADE_ANDROID instead of linking this — see the
# ANDROID-TODO(auth-crypto) / ANDROID-TODO(uploads-via-java) comments in
# those files. HTTPS on Android is planned to go through Java's
# HttpsURLConnection over JNI in a later slice.
if(NOT WIN32 AND NOT CASCADE_ANDROID)
    find_package(OpenSSL REQUIRED)
endif()

# ---------------------------------------------------------------------------
# Vendored dependencies — third_party/, pinned; see THIRD_PARTY.md
# ---------------------------------------------------------------------------

set(CASCADE_TP "${CMAKE_CURRENT_SOURCE_DIR}/third_party")

# GLFW 3.4, PortAudio 19.7 and Dear ImGui's desktop (GLFW+OpenGL3) backend are
# all GUI/audio plumbing with no Android equivalent in this slice - the
# vendored imgui_impl_android backend exists in third_party/ (see
# THIRD_PARTY.md) but is not wired to any target yet, and PortAudio's
# Android counterpart is AAudio, a different agent's slice. None of the
# three are needed to build cascade_core, so none are built under
# CASCADE_ANDROID. (This `if` is closed by the `elseif(CASCADE_ANDROID_CROSS_TARGET)`
# below the imgui target.)
if(NOT CASCADE_ANDROID)
# GLFW 3.4 (static; docs/tests/examples/install off). The window's, so not configured at all
# with CASCADE_BUILD_INTERFACE OFF: EXCLUDE_FROM_ALL defers its BUILD, not its configure, and its
# configure is the one that wants the X11 / Wayland headers.
if(CASCADE_BUILD_INTERFACE)
    set(GLFW_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL        OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CASCADE_TP}/glfw" EXCLUDE_FROM_ALL)
endif()

# PortAudio 19.7 (static). Windows host APIs: WASAPI + WMME only — ASIO needs
# the proprietary Steinberg SDK, DirectSound and WDM/KS are deliberately off
# (WDM/KS is also the one host API whose source vcpkg had to patch; disabling
# it lets the pristine upstream tree build unmodified).
set(PA_BUILD_SHARED          OFF CACHE BOOL "" FORCE)
set(PA_BUILD_STATIC          ON  CACHE BOOL "" FORCE)
set(PA_USE_ASIO              OFF CACHE BOOL "" FORCE)
set(PA_USE_DS                OFF CACHE BOOL "" FORCE)
set(PA_USE_WDMKS             OFF CACHE BOOL "" FORCE)
set(PA_USE_WDMKS_DEVICE_INFO OFF CACHE BOOL "" FORCE)
set(PA_USE_WMME              ON  CACHE BOOL "" FORCE)
set(PA_USE_WASAPI            ON  CACHE BOOL "" FORCE)
set(PA_DISABLE_INSTALL       ON  CACHE BOOL "" FORCE)
# PortAudio's cmake_minimum_required(2.8) predates CMake 4's policy floor;
# give the subdirectory a 3.5 floor (build-system accommodation only — no
# vendored source is modified).
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
add_subdirectory("${CASCADE_TP}/portaudio" EXCLUDE_FROM_ALL)
unset(CMAKE_POLICY_VERSION_MINIMUM)

# Dear ImGui 1.92.8: same translation units the vcpkg port compiled (core +
# imgui_stdlib + the GLFW and OpenGL3 backends). Include dirs exported so
# <imgui.h>, <imgui_impl_glfw.h>, <imgui_impl_opengl3.h> resolve as before.
# The window's, like GLFW above: not defined with CASCADE_BUILD_INTERFACE OFF.
if(CASCADE_BUILD_INTERFACE)
    add_library(imgui STATIC
        "${CASCADE_TP}/imgui/imgui.cpp"
        "${CASCADE_TP}/imgui/imgui_demo.cpp"
        "${CASCADE_TP}/imgui/imgui_draw.cpp"
        "${CASCADE_TP}/imgui/imgui_tables.cpp"
        "${CASCADE_TP}/imgui/imgui_widgets.cpp"
        "${CASCADE_TP}/imgui/misc/cpp/imgui_stdlib.cpp"
        "${CASCADE_TP}/imgui/backends/imgui_impl_glfw.cpp"
        "${CASCADE_TP}/imgui/backends/imgui_impl_opengl3.cpp")
    target_include_directories(imgui SYSTEM PUBLIC
        "${CASCADE_TP}/imgui"
        "${CASCADE_TP}/imgui/backends"
        "${CASCADE_TP}/imgui/misc/cpp")
    target_link_libraries(imgui PUBLIC glfw OpenGL::GL)
endif()

elseif(CASCADE_ANDROID_CROSS_TARGET)

# THE SAME LIBRARY, THE OTHER PLATFORM BACKEND. `imgui` is deliberately the
# same TARGET NAME as the desktop's: everything downstream (cascade_lib, the
# gui sources' `#include <imgui.h>`) then needs no Android branch at all, and
# the only difference is which two backends are compiled in.
#
#   imgui_impl_android replaces imgui_impl_glfw - it is what turns an
#   AInputEvent into ImGui's mouse and keys; there is no GLFW here.
#
#   imgui_impl_opengl3 is the SAME renderer backend as the desktop, compiled in
#   GLES mode. That is the whole reason the platform seam was drawn where it
#   was (see gui/platform_window.hpp): desktop GL and GLES ES3 share this
#   backend and differ only in the shader version string.
#
# IMGUI_IMPL_OPENGL_ES3 is PUBLIC and it is load-bearing in both directions:
# it is what makes imgui_impl_opengl3.cpp include <GLES3/gl3.h> instead of
# trying to load desktop GL entry points, and what makes it emit the
# "#version 300 es" shader prologue. Any translation unit of ours that includes
# imgui_impl_opengl3.h - gui/app_window.cpp does - must see the same define, or
# the two disagree about which GL they are talking to.
#
# imgui_demo.cpp is absent on purpose: a megabyte of example code nothing on
# the phone calls.
add_library(imgui STATIC
    "${CASCADE_TP}/imgui/imgui.cpp"
    "${CASCADE_TP}/imgui/imgui_draw.cpp"
    "${CASCADE_TP}/imgui/imgui_tables.cpp"
    "${CASCADE_TP}/imgui/imgui_widgets.cpp"
    "${CASCADE_TP}/imgui/misc/cpp/imgui_stdlib.cpp"
    "${CASCADE_TP}/imgui/backends/imgui_impl_android.cpp"
    "${CASCADE_TP}/imgui/backends/imgui_impl_opengl3.cpp")
target_include_directories(imgui SYSTEM PUBLIC
    "${CASCADE_TP}/imgui"
    "${CASCADE_TP}/imgui/backends"
    "${CASCADE_TP}/imgui/misc/cpp")
target_compile_definitions(imgui PUBLIC IMGUI_IMPL_OPENGL_ES3)
# imgui_impl_android.cpp needs <android/native_window.h> and friends; the
# renderer needs GLESv3. EGL is the platform window's rather than ImGui's, and
# comes along for anything that links this.
target_link_libraries(imgui PUBLIC android log GLESv3 EGL)

# android_native_app_glue: the NDK's own NativeActivity <-> native-thread glue.
# NDK-PROVIDED, not vendored - it ships inside the NDK and is compiled from
# there, so there is no copy in this repository to go stale and nothing to
# record in THIRD_PARTY.md. It is C and it is upstream, so it builds at its own
# defaults with none of our warning flags imposed on it.
#
# Built HERE rather than in src/platform/android because gui/
# platform_window_android.cpp - which is part of cascade_lib - includes
# <android_native_app_glue.h>: the platform window IS the thing that pumps the
# activity's looper.
set(CASCADE_GLUE_DIR "${ANDROID_NDK}/sources/android/native_app_glue")
if(NOT EXISTS "${CASCADE_GLUE_DIR}/android_native_app_glue.c")
    message(FATAL_ERROR "native_app_glue not found at ${CASCADE_GLUE_DIR}")
endif()
add_library(native_app_glue STATIC "${CASCADE_GLUE_DIR}/android_native_app_glue.c")
target_include_directories(native_app_glue PUBLIC "${CASCADE_GLUE_DIR}")
target_link_libraries(native_app_glue PUBLIC android log)

endif()  # NOT CASCADE_ANDROID / CASCADE_ANDROID_CROSS_TARGET

# pffft v1.0.0: mirrors the vcpkg port's own CMakeLists — pffft.c only,
# _USE_MATH_DEFINES on MSVC, no /arch flag (pffft auto-selects SSE via _M_X64
# on MSVC x64, where SSE2 is implicit). The include root is third_party/ so
# the existing <pffft/pffft.h> include spelling keeps working.
add_library(cascade_pffft STATIC "${CASCADE_TP}/pffft/pffft.c")
if(MSVC)
    target_compile_definitions(cascade_pffft PRIVATE _USE_MATH_DEFINES)
endif()
target_include_directories(cascade_pffft SYSTEM PUBLIC "${CASCADE_TP}")

# nlohmann/json 3.12.0 single header (config persistence, P5+).
add_library(cascade_json INTERFACE)
target_include_directories(cascade_json SYSTEM INTERFACE
    "${CASCADE_TP}/nlohmann_json/include")

# cpp-httplib — the HTTP/1.1 server behind web server mode. Header-only, so an
# INTERFACE target carrying the include root plus the Winsock import library the
# header's socket code needs. SYSTEM so /W4 does not police 747 KB of upstream.
#
# THE SERVER SPEAKS PLAIN HTTP ON EVERY PLATFORM. That is why the bind policy
# treats loopback and LAN differently and why remote access is documented as
# "terminate TLS in front of it" rather than "open the port".
#
# The CLIENT is a separate matter. On Windows the plugin catalogue is fetched
# through WinHTTP, so this stays a plain header-only include. Elsewhere there
# is no WinHTTP, and plugin_repo.cpp compiles this header with
# CPPHTTPLIB_OPENSSL_SUPPORT to get an HTTPS client — which adds no new
# dependency, because OpenSSL is already linked there for SHA-256 and PBKDF2.
# Enabling it for the client does not enable it for the server: the server is
# constructed as a plain httplib::Server and never as an SSLServer.
add_library(cascade_httplib INTERFACE)
target_include_directories(cascade_httplib SYSTEM INTERFACE
    "${CASCADE_TP}/cpp_httplib/include")
if(WIN32)
    target_link_libraries(cascade_httplib INTERFACE ws2_32)
endif()

# ---------------------------------------------------------------------------
# Warnings — /W4 applies to OUR code only (cascade_flags is linked by
# cascade_engine, and through it cascade_gui, never by the vendored targets, which build at their defaults;
# vendored headers are SYSTEM includes, so they stay warning-silent in our
# translation units too).
# ---------------------------------------------------------------------------

add_library(cascade_flags INTERFACE)
if(MSVC)
    target_compile_options(cascade_flags INTERFACE /W4 /permissive- /Zc:__cplusplus /utf-8 /MP)
    target_compile_definitions(cascade_flags INTERFACE
        NOMINMAX WIN32_LEAN_AND_MEAN _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(cascade_flags INTERFACE -Wall -Wextra)
endif()
# CASCADE_ANALYZE / CASCADE_WERROR (cmake/analyze.cmake): carried by cascade_flags,
# so by exactly the targets /W4 already applies to.
if(TARGET cascade_analyze)
    target_link_libraries(cascade_flags INTERFACE cascade_analyze)
endif()

# ---------------------------------------------------------------------------
# The two libraries: the ENGINE and the WINDOW
# ---------------------------------------------------------------------------
#
# cascade_engine is everything that is not the window - core, dsp, source,
# sink, net, usb: the radio, the DSP, the decoder host, the recorder, the
# transmitter, the web and CAT servers, crash reporting. cascade_gui is the
# window (src/gui, Dear ImGui, GLFW, OpenGL) and links the engine. cascade.exe
# links both. This is step 1 of the engine extraction (the plan is
# docs/ENGINE-EXTRACTION.md in the foxsdr-api repository): one engine, and
# later a second front-end driven through the engine API, with no behaviour
# change and no speed loss. Since stage 3a the ENGINE owns the receiver's
# objects (src/engine: cascade::engine::Engine holds the Pipeline, the device,
# the recorders, the transmitter, the plugins, the scanner, the snapshot ...)
# and the window holds an Engine and asks it (docs/engine-stage3.md); both
# still run on one thread until stage 3b.
#
# THE LINE IS ENFORCED, not remembered:
#   * cascade_engine links no imgui, glfw, OpenGL or cascade_gui (checked at
#     the END of the configure, through every target it reaches and inside
#     generator expressions);
#   * no engine source or header may include a gui/ header, imgui, GLFW,
#     OpenGL or an ImGui backend, by any path spelling (every file scanned
#     below, at configure time);
#   * cascade_engine_link_check links EVERY engine object (whole archive)
#     into an executable with nothing of the window, so an engine file that
#     calls into src/gui without including it fails the build rather than
#     waiting for the day something else is linked against the engine.

file(GLOB CASCADE_CORE   CONFIGURE_DEPENDS src/core/*.cpp)
# Linux-only: sigaction/libunwind/dl_iterate_phdr, none of which exist on
# Windows, so this is never handed to MSVC even though the glob above would
# otherwise pick it up automatically like every other src/core/*.cpp.
if(WIN32)
    list(REMOVE_ITEM CASCADE_CORE "${CMAKE_CURRENT_SOURCE_DIR}/src/core/crash_handler_posix.cpp")
endif()
if(CASCADE_ANDROID)
    # crash_handler_posix.cpp USED TO BE REMOVED HERE, one level past the
    # WIN32 removal above: the NDK ships no libunwind local-unwind API, so it
    # looked like the same exclusion for the same reason. It compiles fine —
    # the file picks between libunwind and clang's compiler-runtime
    # _Unwind_Backtrace (<unwind.h>, part of every Android binary, no
    # separate library) internally via "#if defined(CASCADE_ANDROID)", the
    # same macro this whole file filters on, so the host-native validation
    # configure below (no NDK) exercises the identical branch a real device
    # build does. See crash_handler_posix.cpp's file header for the two
    # unwinders and why the technique is safe on both. libunwind itself is
    # still never looked for under CASCADE_ANDROID (the pkg_check_modules
    # guard above) or linked (the target_link_libraries guard near the
    # bottom of this file) — Android's branch needs neither.
    #
    # gps_reader.cpp used to be removed here: it pulls in "gui/scope_view.hpp"
    # for one acceptance-rule constant, and nothing in a GUI-less core build
    # reached GPS. Both halves of that reasoning went when src/gui was
    # compiled for Android - AppWindow owns a GpsReader and starts it from the
    # rail - so the file is built, and the honest degradation is a RUNTIME one
    # rather than a link-time absence: there is no serial port on a phone, so
    # the port list is empty and the page says so. (Android's own position
    # source is LocationManager over JNI, still a later slice.)
endif()
file(GLOB CASCADE_DSP    CONFIGURE_DEPENDS src/dsp/*.cpp)
file(GLOB CASCADE_GUI CONFIGURE_DEPENDS src/gui/*.cpp)
if(CASCADE_ANDROID_CROSS_TARGET)
    # THE WHOLE GUI IS COMPILED FOR ANDROID, and lifting this exclusion is the
    # point of this slice: app_window.cpp, the spectrum, the waterfall, the
    # instrument faces, the pages - the real desktop interface, on the phone,
    # because the owner asked for the same layout rather than a phone-shaped
    # one. It builds against the SAME `imgui` target name (the Android
    # backends, above) and the platform seam gui/platform_window.hpp, so not
    # one of those files needed an Android branch for the WINDOW.
    #
    # Exactly one file goes: platform_window_glfw.cpp, which IS GLFW. Its
    # counterpart gui/platform_window_android.cpp is in this same glob and is
    # compiled only here - it includes EGL, ANativeWindow and
    # android_native_app_glue, so the desktop build must never see it either
    # (the exclusion below, in the NOT-Android branch).
    list(REMOVE_ITEM CASCADE_GUI
         "${CMAKE_CURRENT_SOURCE_DIR}/src/gui/platform_window_glfw.cpp")
    # The touch translation the platform window drives: a long press becomes a
    # right click and a two-finger drag becomes the wheel, because the desktop
    # interface uses both and a touchscreen has neither. It lives under
    # src/platform/android with the rest of the shell, so the glob above does
    # not reach it.
    list(APPEND CASCADE_GUI "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/android/input.cpp")
elseif(CASCADE_ANDROID)
    # THE HOST-NATIVE VALIDATION CONFIGURE (-DCASCADE_ANDROID=ON with no NDK)
    # keeps the GUI out, and it has to: gui/platform_window_android.cpp and
    # app_window.cpp's Android branches need EGL, GLESv3 and the NDK's
    # android/* headers, none of which exist on a Linux host, and the desktop
    # ImGui target is not built in this configuration either. What this
    # configure is FOR is unchanged - proving the portable core's exclusion set
    # is coherent without a device - and the GUI half is proved by the real
    # cross-build instead.
    #
    # A handful of gui/*.hpp headers are still reached from in-scope code
    # (core/config.cpp, net/web_server.cpp) for pure data/logic they declare —
    # demod_scope.hpp, rail_banks.hpp, scope_view.hpp, track_metrics.hpp,
    # font_blobs.hpp, plus page_geometry.hpp, viewport_policy.hpp,
    # list_pick.hpp, ui_scale.hpp, android_window_logic.hpp and
    # shell_open.hpp reached from elsewhere — and every one of them includes no
    # GLFW/ImGui/NDK header itself, so leaving the whole directory on the
    # include path (see target_include_directories below) costs nothing.
    set(CASCADE_GUI "")
else()
    # The desktop never sees the Android window: EGL, ANativeWindow and
    # android_native_app_glue are NDK sysroot headers.
    list(REMOVE_ITEM CASCADE_GUI
         "${CMAKE_CURRENT_SOURCE_DIR}/src/gui/platform_window_android.cpp")
endif()
file(GLOB CASCADE_SOURCE CONFIGURE_DEPENDS src/source/*.cpp)
if(CASCADE_ANDROID)
    # SoapySDR-only sources — see the "NOT CASCADE_ANDROID" guard around
    # find_package(SoapySDR) above for why the ABI itself is unavailable.
    # vendor_guard.cpp exists solely to protect soapy_enum_proc.cpp's calls
    # into SoapySDR::Device::enumerate(), so it goes with them. Every native
    # driver (rtlsdr, hackrf, airspy, airspyhf, rx888, mirisdr, msi2500,
    # pluto/iiod) reaches hardware through src/usb or a socket instead and is
    # untouched.
    list(FILTER CASCADE_SOURCE EXCLUDE REGEX
         "/(soapy_source|soapy_modules|soapy_enum_proc|soapy_log_bridge|vendor_guard)\\.cpp$")
    # ...and, once src/gui is compiled here, the CLASS still has to exist:
    # AppWindow reaches SoapySource::enumerate(), moduleSearchPaths(),
    # vendorInstalls() and anyDeviceOpen() from a dozen places that have
    # nothing to do with opening a device. soapy_source_android.cpp is the
    # honest refusal - the same shape audio_out/audio_out_aaudio use, one
    # class with two implementations and exactly one compiled. Only added for
    # the cross-target: the host validation configure has no GUI to reference
    # it, and linking two definitions of the class there would be an ODR
    # violation the moment anything else changed.
    if(CASCADE_ANDROID_CROSS_TARGET)
        list(APPEND CASCADE_SOURCE
             "${CMAKE_CURRENT_SOURCE_DIR}/src/source/soapy_source_android.cpp")
    endif()
else()
    # The desktop builds the real SoapySDR-backed class, never the refusal.
    list(FILTER CASCADE_SOURCE EXCLUDE REGEX "/soapy_source_android\\.cpp$")
endif()
file(GLOB CASCADE_SINK   CONFIGURE_DEPENDS src/sink/*.cpp)
# Two backends, one AudioOut class (see audio_out.hpp): audio_out.cpp is
# PortAudio, audio_out_aaudio.cpp is AAudio. Exactly one of them is compiled
# into the library. On Android the PortAudio pair goes (audio_in.cpp too -
# PortAudio has no Android host API; the microphone side is a later slice,
# and transmitter.cpp's use of AudioIn is a known link-time gap there); on
# every other platform the AAudio file goes and is reached only by
# tests/CMakeLists.txt's test_audio_out_aaudio, which compiles it against a
# fake AAudio for its host-testable ring/priming/underrun core.
if(CASCADE_ANDROID)
    # audio_out.cpp (PortAudio) goes; audio_in.cpp STAYS, and that changed
    # with this slice. It was excluded as "the microphone side is a later
    # slice", which was true and stopped being sufficient the moment src/gui
    # was compiled here: the TRANSMIT page holds an AudioIn and would not
    # link. The file now carries a CASCADE_ANDROID branch for exactly the six
    # members that name PortAudio - an empty device list and a refused open,
    # which is how the page degrades honestly - and shares the ring, the meter
    # and the realtime core with the desktop. See its own header comment.
    list(FILTER CASCADE_SINK EXCLUDE REGEX "/audio_out\\.cpp$")
else()
    list(FILTER CASCADE_SINK EXCLUDE REGEX "audio_out_aaudio\\.cpp$")
endif()
file(GLOB CASCADE_NET    CONFIGURE_DEPENDS src/net/*.cpp)
# The receiver's machinery that used to live in the window (engine extraction
# stage 3, docs/engine-stage3.md): the Engine class and the pure helpers it
# shares with the window. Part of cascade_engine, under the same line as the
# rest of it - no gui/ header, imgui, GLFW or OpenGL (checked below).
file(GLOB CASCADE_ENGINE_SRC CONFIGURE_DEPENDS src/engine/*.cpp)
# (There was a shell source here that the glob had to leave out - the fence's one door, the SHELL target's - until shell retirement R10,
# 2026-10-29 deleted it: every file of src/engine/ is the engine's now, and the headless engine links all of them.)
# Native radio drivers talk to the hardware through our own USB transport
# (src/usb) - WinUSB on Windows, usbfs directly on Linux - not through
# SoapySDR modules or libusb: see src/usb/usb_device.hpp.
file(GLOB CASCADE_USB    CONFIGURE_DEPENDS src/usb/*.cpp)
# usbfs_device.cpp includes <linux/usbdevice_fs.h> and friends, which exist
# nowhere else; it is compiled ONLY on Linux (Android included — Android IS
# Linux, __linux__ stays defined, and CMake's own UNIX test is not relied on
# here for exactly that reason); every other platform (Windows, macOS, *BSD)
# keeps building against winusb_device.cpp's portable stub for
# enumerateWinUsb()/enumerateUnbound()/openWinUsb() exactly as before this
# file existed. usb_android_bridge.cpp is the extern "C" wrapper the Android
# JNI layer calls into the adopted-device registry declared alongside
# usbfs_device.cpp's own header (src/usb/usbfs_device.hpp) - it has no
# purpose without that registry and #errors on any non-Linux build the same
# way, so it is excluded right beside it. usb_android_jni.cpp - the JNI seam
# that binds com.foxsdr.app.Usb's native methods and calls that bridge - goes
# with them: its whole body is behind "#if defined(__ANDROID__)" (a desktop
# Linux build compiles the no-op branch, which is what keeps the header
# includable without a platform guard), so on Windows and macOS it would add
# a translation unit that contains nothing at all. CASCADE_ANDROID is named as
# well as UNIX because the NDK toolchain sets CMAKE_SYSTEM_NAME to Android, for
# which CMake's UNIX is true but is not something this file wants to rely on.
if(NOT ((UNIX AND NOT APPLE) OR CASCADE_ANDROID))
    list(FILTER CASCADE_USB EXCLUDE REGEX "usbfs_device\\.cpp$")
    list(FILTER CASCADE_USB EXCLUDE REGEX "usb_android_bridge\\.cpp$")
    list(FILTER CASCADE_USB EXCLUDE REGEX "usb_android_jni\\.cpp$")
endif()

# --- the engine --------------------------------------------------------------

# src/gui/app_window.cpp is one translation unit of nearly thirty thousand lines
# and it sits within a few hundred sections of the 65,535 an ordinary MSVC object
# file can hold (0xFE12 = 65,042 at 0.99.64, read with `dumpbin /headers`): each
# inline function and each lambda or template it instantiates is two or three of
# them, and one more std::function-wrapped hook stopped the compile with
# "error C1128: number of sections exceeded object file format limit". /bigobj
# lifts the limit for that one file, so a change to the window is not a change to
# the object format.
if(MSVC)
    set_source_files_properties(src/gui/app_window.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
endif()

add_library(cascade_engine STATIC
    ${CASCADE_CORE} ${CASCADE_DSP} ${CASCADE_SOURCE} ${CASCADE_SINK}
    ${CASCADE_NET} ${CASCADE_USB} ${CASCADE_ENGINE_SRC})
# The name the Android port's build scripts and CI ask for. On the android
# branch cascade_lib WAS the portable core (engine + gui in one library);
# since the engine/gui split the portable part is cascade_engine, so the alias
# points there. The android GUI sources are cascade_gui's (see below).
add_library(cascade_core ALIAS cascade_engine)

target_include_directories(cascade_engine PUBLIC src "${CASCADE_COMMIT_HEADER_DIR}")
# The engine API's command vocabulary (third_party/foxsdr_api, vendored
# unmodified): src/core/app_commands.hpp speaks FoxCommand, and so does every
# control path that ends in AppWindow::applyCommand (docs/engine-stage1.md).
target_include_directories(cascade_engine PUBLIC "${CASCADE_TP}/foxsdr_api")
# See src/core/version.cpp: the reported version is injected, never written in.
target_compile_definitions(cascade_engine PRIVATE
    CASCADE_VERSION_STRING="${CASCADE_VERSION_STRING}"
    CASCADE_VERSION_SUFFIX="${CASCADE_VERSION_SUFFIX}")
# The commit comes from the generated header instead, so it is re-read on every
# build rather than frozen at configure time.
add_dependencies(cascade_engine cascade_git_commit)
if(CASCADE_ANDROID)
    # The single macro every "#if defined(CASCADE_ANDROID)" branch in src/
    # tests for - see net/web_auth.cpp, core/plugin_repo.cpp,
    # core/crash_upload.cpp, core/telemetry.cpp, core/crash_handler.cpp and
    # core/hang_watchdog.cpp. PUBLIC so a test binary built against
    # cascade_engine in the host-subset configuration (tests/CMakeLists.txt)
    # sees the same definition the library itself was compiled with.
    # (android branch; its cascade_lib is cascade_engine since the split.)
    target_compile_definitions(cascade_engine PUBLIC CASCADE_ANDROID)
else()
# PUBLIC, and only these two: the test binaries need to find the application
# binary and the symbol archive in order to assert that this build's PDB was
# actually archived under the build id a report would quote. Nothing in the
# library itself reads them. The directory is the window application's; with CASCADE_BUILD_INTERFACE
# OFF there is none, and it is the directory foxsdr-engine is built into (the same one: both
# executables take the default output directory, which tests/test_engine_packaging.cpp holds).
# Meaningless under CASCADE_ANDROID, where neither `cascade` nor the symbol
# archive step exist.
if(CASCADE_BUILD_INTERFACE)
    set(CASCADE_APP_BINDIR_TARGET cascade)
else()
    set(CASCADE_APP_BINDIR_TARGET foxsdr-engine)
endif()
target_compile_definitions(cascade_engine PUBLIC
    CASCADE_APP_BINDIR="$<TARGET_FILE_DIR:${CASCADE_APP_BINDIR_TARGET}>"
    CASCADE_SYMBOL_ARCHIVE_DIR="${CASCADE_SYMBOL_ARCHIVE}")
endif()
# ...and these three so tests/test_diagnostics.cpp can hold the commit a
# report quotes to what git says HEAD is RIGHT NOW, and can run the commit
# generator against a scratch repository whose HEAD moves under it. Paths
# rather than a PATH lookup: a test that silently found a different git (or
# none) would pass by not testing anything. Kept PUBLIC under CASCADE_ANDROID
# too: nothing about reading git depends on the desktop GUI/audio/SoapySDR
# exclusions, and the host-subset build still has this test's dependencies.
target_compile_definitions(cascade_engine PUBLIC
    CASCADE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    CASCADE_GIT_EXECUTABLE="${GIT_EXECUTABLE}"
    CASCADE_CMAKE_COMMAND="${CMAKE_COMMAND}")
# Vendored targets are listed BEFORE SoapySDR so third_party/ include dirs
# always precede vcpkg's shared installed-include root (which still contains
# same-named headers for other consumers of that vcpkg tree). Under
# CASCADE_ANDROID none of glfw/OpenGL/portaudio_static/SoapySDR were even
# built above, so linking them is skipped along with them (see below).
target_link_libraries(cascade_engine PUBLIC
    cascade_flags
    cascade_json
    cascade_pffft
    cascade_httplib)
if(NOT CASCADE_ANDROID)
    # The desktop's own sink and the SoapySDR vendor-module ABI. (imgui, glfw
    # and OpenGL belong to cascade_interface, below - the engine/interface split.)
    target_link_libraries(cascade_engine PUBLIC
        portaudio_static
        SoapySDR)
elseif(CASCADE_ANDROID_CROSS_TARGET)
    # aaudio is the sink's: src/sink/audio_out_aaudio.cpp replaces the
    # PortAudio one in this configuration. android/log: the NDK's own.
    # (The android branch also linked imgui, native_app_glue, GLESv3 and EGL
    # here because its one library held the GUI; those are on
    # cascade_interface now - see below.)
    target_link_libraries(cascade_engine PUBLIC
        aaudio
        android
        log)
endif()

if(WIN32)
    # The native drivers' USB transport: SetupAPI/CfgMgr for enumeration by
    # device interface (never opening a device to list it), WinUSB for the
    # pipes. All three are inbox on Windows 10+, so the installer payload
    # contract (cascade.exe + SoapySDR.dll) does not change.
    # newdev: the one-click RTL-SDR driver install (core/winusb_install.cpp, 0.99.88; master's line, on this branch's target).
    target_link_libraries(cascade_engine PUBLIC winusb setupapi cfgmgr32 newdev)
    # The multimedia timer (timeBeginPeriod): the engine's control thread asks for a 1 ms tick so its period and floor mean what they say.
    target_link_libraries(cascade_engine PUBLIC winmm)
    # Media Foundation: Windows' own MP3 encoder for the patch page's MP3
    # output (core/mp3_writer.cpp, 0.99.17).
    target_link_libraries(cascade_engine PUBLIC mf mfplat mfreadwrite mfuuid ole32)
    # The Windows Runtime, for the Microsoft Store update check a packaged copy
    # makes (core/store_update.cpp, 0.99.53): RoGetActivationFactory and the
    # HSTRING functions C++/WinRT calls. Inbox on Windows 10+, like the above.
    target_link_libraries(cascade_engine PUBLIC runtimeobject)
    # The common file dialog, for the BROWSE key a PATH settings field draws
    # (core/file_pick.cpp, 0.99.74): GetOpenFileNameW. Inbox, like the above.
    target_link_libraries(cascade_engine PUBLIC comdlg32)
endif()

if(NOT WIN32 AND NOT CASCADE_ANDROID)
    # Crypto for the password/digest primitives, SSL for the plugin
    # catalogue's HTTPS client (cpp-httplib built with
    # CPPHTTPLIB_OPENSSL_SUPPORT). Windows takes both from the OS instead —
    # CNG and WinHTTP — which is why neither is a dependency there. Android
    # takes neither: see the find_package(OpenSSL)/pkg_check_modules(LIBUNWIND)
    # guards above and the ANDROID-TODO stubs they point at.
    target_link_libraries(cascade_engine PUBLIC OpenSSL::Crypto OpenSSL::SSL)
    # The stack unwinder crash_handler_posix.cpp and hang_watchdog.cpp use.
    # See the find_package(PkgConfig)/pkg_check_modules block above.
    target_link_libraries(cascade_engine PUBLIC PkgConfig::LIBUNWIND)
endif()

# THE WINDOW HALF (the interface, cascade_gui): defined only with CASCADE_BUILD_INTERFACE
# ON. The block between here and the matching endif() below is deliberately not indented, so that
# the diff that made it optional is the two lines that bracket it.
if(CASCADE_BUILD_INTERFACE)

# (There was a cascade_shell target here - the fence's one door, the shell header, and the one translation unit that saw both that header
# and the Engine - until shell retirement R10, 2026-10-29: the window asks the engine through the API table, the plugin UI port and the bounded
# run's two hooks, and no header it includes names an engine. docs/engine-stage4.md 6.26.)

# --- the interface -----------------------------------------------------------

# THE FENCE (engine extraction stage 4, step 5). The window's translation units are their own target, and the compiler is told what
# that target may include: cmake/interface_fence.cmake generates a stub for every engine header the interface must not name, and
# cascade_apply_interface_fence puts them first on its include path. engine/engine.hpp, engine_host.hpp, fox_engine_api.hpp, the
# pipeline ... are not reachable from a src/gui translation unit: naming one is a compile error that says why. What the interface
# asks of the engine it asks through the engine API's table (and the plugin UI port, core/plugin_ui_port.hpp: the one extension) - nothing else.
include(cmake/interface_fence.cmake)

add_library(cascade_interface STATIC ${CASCADE_GUI})
cascade_apply_interface_fence(cascade_interface)
# The window's own include root first, then imgui, GLFW and OpenGL BEFORE the
# engine: the engine carries SoapySDR, whose include root is vcpkg's shared
# installed-include directory, and that directory holds other packages'
# copies of same-named headers (imgui.h among them). Listed in this order the
# window's include search is the one the single pre-split library gave it -
# src, the generated commit header, the vendored imgui/GLFW roots, then the
# engine's vendored roots, then vcpkg - so no window translation unit can pick
# up a different imgui.h than the imgui library it links.
target_include_directories(cascade_interface PUBLIC src "${CASCADE_COMMIT_HEADER_DIR}")
if(CASCADE_ANDROID)
    # The same ImGui (with the Android backends), the NativeActivity glue the
    # platform window pumps, GLES for the renderer and EGL for the surface -
    # what the android branch's single library linked before the split. In the
    # host-native validation configure (no NDK) CASCADE_GUI is empty, so these
    # target names are only reached for the cross target.
    if(CASCADE_ANDROID_CROSS_TARGET)
        target_link_libraries(cascade_interface PUBLIC
            imgui
            native_app_glue
            GLESv3
            EGL
            cascade_engine)
    else()
        target_link_libraries(cascade_interface PUBLIC cascade_engine)
    endif()
else()
target_link_libraries(cascade_interface PUBLIC
    imgui
    glfw
    OpenGL::GL
    cascade_engine)
endif()

# cascade_gui is the window AS THE PRODUCT AND THE TESTS LINK IT: the interface and the engine library it links (for core/'s objects, not for the Engine).
# A name kept so that "links cascade_gui" still means "reaches the window", for tests/CMakeLists.txt's rule and for the engine-side
# check below, which refuses it to the engine.
add_library(cascade_gui INTERFACE)
target_link_libraries(cascade_gui INTERFACE cascade_interface cascade_engine)

endif()  # CASCADE_BUILD_INTERFACE: the window half ends here

# --- the line between them, enforced -----------------------------------------

# 1. The engine links nothing of the window - checked at the END of the
#    configure, not here. A check made at this line sees only what has been
#    linked by this line: a `target_link_libraries(cascade_engine PRIVATE
#    imgui)` appended further down this file, or in a subdirectory, passed it
#    (engine step 1a review, 2026-09-25), and so did one spelled
#    `$<BUILD_INTERFACE:imgui>`, because a generator expression is not a list
#    item equal to "imgui". So the check is DEFERRED to the end of the top
#    directory - after every add_subdirectory has run - and it walks
#    LINK_LIBRARIES and INTERFACE_LINK_LIBRARIES of the engine and of every
#    target those reach, taking every generator expression apart into its
#    words. Any word naming imgui, GLFW, OpenGL or cascade_gui fails the
#    configure.
function(_cascade_engine_link_words item out)
    # "$<BUILD_INTERFACE:imgui>" -> BUILD_INTERFACE;imgui
    string(REGEX REPLACE "[$<>:,;]+" ";" _w "${item}")
    set(${out} ${_w} PARENT_SCOPE)
endfunction()
#    Round 2 of the review (2026-09-26) closed four more ways past it: a
#    src/gui SOURCE compiled into the engine (target_sources), gui objects
#    folded in with $<TARGET_OBJECTS:...>, an ALIAS with a neutral name to
#    OpenGL::GL (the alias's own name says nothing - the target it points at
#    does), and a link registered with a DEFER of its own after this one. So
#    the walk also checks each reached target's REAL name and imported
#    library, its SOURCES and INTERFACE_SOURCES (relative to the source tree),
#    the targets named in $<TARGET_OBJECTS:...>, and LINK_OPTIONS; and the
#    check re-defers itself behind any deferred call still queued.
set_property(GLOBAL PROPERTY _CASCADE_ENGINE_CHECK_DEFERS 0)
function(_cascade_window_word word out)
    string(TOLOWER "${word}" _lw)
    if(_lw MATCHES "imgui|glfw|opengl|^gl$|^cascade_gui$|^cascade_interface$")
        set(${out} TRUE PARENT_SCOPE)
    else()
        set(${out} FALSE PARENT_SCOPE)
    endif()
endfunction()
function(_cascade_check_engine_links)
    # Anything else still queued for the end of this directory runs first
    # (it may be a link), then this check again - bounded, so two checks that
    # both do this cannot chase each other for ever.
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" GET_CALL_IDS _queued)
    get_property(_n GLOBAL PROPERTY _CASCADE_ENGINE_CHECK_DEFERS)
    if(_queued AND _n LESS 50)
        math(EXPR _n "${_n} + 1")
        set_property(GLOBAL PROPERTY _CASCADE_ENGINE_CHECK_DEFERS ${_n})
        cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _cascade_check_engine_links)
        return()
    endif()
    # The engine, and the headless programs built on it: none of them reaches the interface either (the shell target that this list once named is gone: R10).
    set(_todo cascade_engine cascade_engine_link_check foxsdr-reports foxsdr-engine)
    # Only the ones this configuration defines: under CASCADE_ANDROID the headless programs are not built
    # (the android branch's own guard around the Application section), so naming them would read
    # properties of targets that do not exist.
    set(_present "")
    foreach(_cand IN LISTS _todo)
        if(TARGET ${_cand})
            list(APPEND _present ${_cand})
        endif()
    endforeach()
    set(_todo ${_present})
    set(_seen "")
    set(_bad "")
    string(TOLOWER "${CMAKE_SOURCE_DIR}/" _root)
    string(LENGTH "${_root}" _rootlen)
    while(_todo)
        list(POP_FRONT _todo _t)
        if(_t IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen "${_t}")
        # The target itself: its real name (an ALIAS has already been
        # resolved to it) and, when imported, the library it stands for.
        if(NOT _t STREQUAL "cascade_engine" AND NOT _t STREQUAL "cascade_engine_link_check" AND NOT _t STREQUAL "foxsdr-reports" AND NOT _t STREQUAL "foxsdr-engine")
            _cascade_window_word("${_t}" _hit)
            if(_hit)
                list(APPEND _bad "reaches ${_t}")
            endif()
        endif()
        get_target_property(_imported "${_t}" IMPORTED)
        if(_imported)
            foreach(_prop IMPORTED_LIBNAME IMPORTED_LOCATION IMPORTED_LOCATION_RELEASE
                          IMPORTED_LOCATION_DEBUG IMPORTED_IMPLIB IMPORTED_IMPLIB_RELEASE)
                get_target_property(_v "${_t}" ${_prop})
                if(_v)
                    string(TOLOWER "${_v}" _lv)
                    if(_lv MATCHES "opengl|glfw|imgui")
                        list(APPEND _bad "${_t} is ${_v}")
                    endif()
                endif()
            endforeach()
        endif()
        # Its sources: nothing from src/gui, imgui or GLFW compiled in, and
        # the objects of any target folded in with $<TARGET_OBJECTS:x>.
        foreach(_prop SOURCES INTERFACE_SOURCES)
            get_target_property(_v "${_t}" ${_prop})
            if(_v)
                foreach(_src IN LISTS _v)
                    if(_src MATCHES "TARGET_OBJECTS:([^>]+)>")
                        list(APPEND _todo "${CMAKE_MATCH_1}")
                        continue()
                    endif()
                    string(REPLACE "\\" "/" _rel "${_src}")
                    string(TOLOWER "${_rel}" _rel)
                    string(FIND "${_rel}" "${_root}" _at)
                    if(_at EQUAL 0)
                        string(SUBSTRING "${_rel}" ${_rootlen} -1 _rel)
                    endif()
                    if(_rel MATCHES "(^|/)(gui|imgui[^/]*|glfw[^/]*|backends)/|(^|/)imgui[^/]*[.](c|cpp|h|hpp)$")
                        list(APPEND _bad "${_t} compiles ${_src}")
                    endif()
                endforeach()
            endif()
        endforeach()
        # Compile definitions and options that name a window header or
        # library (a forced include, IMGUI_USER_CONFIG="gui/..."), with this
        # tree's own paths taken out first so a checkout under a directory
        # called "gui" is not refused for its location.
        foreach(_prop COMPILE_DEFINITIONS INTERFACE_COMPILE_DEFINITIONS
                      COMPILE_OPTIONS INTERFACE_COMPILE_OPTIONS)
            get_target_property(_v "${_t}" ${_prop})
            if(_v)
                string(REPLACE "\\" "/" _lv "${_v}")
                string(TOLOWER "${_lv}" _lv)
                string(TOLOWER "${CMAKE_SOURCE_DIR}" _sd)
                string(TOLOWER "${CMAKE_BINARY_DIR}" _bd)
                string(REPLACE "${_sd}" "" _lv "${_lv}")
                string(REPLACE "${_bd}" "" _lv "${_lv}")
                if(_lv MATCHES "gui/|imgui|glfw|opengl")
                    list(APPEND _bad "${_t} ${_prop} ${_v}")
                endif()
            endif()
        endforeach()
        # The engine's own include directories: none that is src/gui or a
        # window library's.
        if(_t STREQUAL "cascade_engine")
            get_target_property(_v "${_t}" INCLUDE_DIRECTORIES)
            foreach(_d IN LISTS _v)
                string(REPLACE "\\" "/" _ld "${_d}")
                string(TOLOWER "${_ld}" _ld)
                string(FIND "${_ld}" "${_root}" _at)
                if(_at EQUAL 0)
                    string(SUBSTRING "${_ld}" ${_rootlen} -1 _ld)
                endif()
                if(_ld MATCHES "(^|/)(gui|imgui[^/]*|glfw[^/]*|backends)(/|$)")
                    list(APPEND _bad "${_t} includes ${_d}")
                endif()
            endforeach()
        endif()
        # Raw linker options naming the libraries.
        foreach(_prop LINK_OPTIONS INTERFACE_LINK_OPTIONS)
            get_target_property(_v "${_t}" ${_prop})
            if(_v)
                string(TOLOWER "${_v}" _lv)
                if(_lv MATCHES "opengl|glfw|imgui")
                    list(APPEND _bad "${_t} link option ${_v}")
                endif()
            endif()
        endforeach()
        set(_items "")
        foreach(_prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
            get_target_property(_v "${_t}" ${_prop})
            if(_v)
                list(APPEND _items ${_v})
            endif()
        endforeach()
        foreach(_item IN LISTS _items)
            # A whole item first ("OpenGL::GL", "glfw"), then its words, so a
            # namespaced target survives the split for the TARGET test below.
            _cascade_engine_link_words("${_item}" _words)
            foreach(_w IN ITEMS "${_item}" ${_words})
                _cascade_window_word("${_w}" _hit)
                if(_hit)
                    list(APPEND _bad "${_t} -> ${_item}")
                    break()
                endif()
                if(TARGET "${_w}")
                    get_target_property(_aliased "${_w}" ALIASED_TARGET)
                    if(_aliased)
                        list(APPEND _todo "${_aliased}")
                    else()
                        list(APPEND _todo "${_w}")
                    endif()
                endif()
            endforeach()
        endforeach()
    endwhile()
    if(_bad)
        list(REMOVE_DUPLICATES _bad)
        string(REPLACE ";" "\n  " _bad "${_bad}")
        message(FATAL_ERROR
            "cascade_engine links the window (the engine must not depend on imgui, GLFW, "
            "OpenGL, cascade_gui or cascade_interface):\n  ${_bad}")
    endif()
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _cascade_check_engine_links)

# 2. No engine file names a window header. EVERY file under the engine's
#    directories, subdirectories and every extension included, scanned for a
#    quoted or bracketed path that names src/gui, Dear ImGui (imgui*, the
#    backends), GLFW or OpenGL (gl/) ANYWHERE in it - "gui/x.hpp",
#    "../gui/x.hpp", "src/gui/x.hpp", <imgui.h>, "third_party/imgui/imgui.h",
#    <GLFW/glfw3.h>, <GL/gl.h> - on ANY line that is not a comment. Not only
#    #include lines: the review of 5bdcdab got "../gui/" and "src/gui/" past a
#    pattern anchored at the opening quote, round 2 `#define H "gui/x.hpp"` /
#    `#include H`, and round 3 an #include continued onto the next line with a
#    backslash; an engine file has no business naming a window header on any
#    line. Case-insensitive, either slash, because MSVC opens "..\GUI\x.hpp"
#    as readily as "../gui/x.hpp". A comment that mentions one is fine. Also
#    refused: a `#pragma comment(lib, ...)` naming OpenGL, GLFW or imgui.
file(GLOB_RECURSE _cascade_engine_files
    src/core/* src/dsp/* src/source/* src/sink/* src/net/* src/usb/* src/engine/*)
set(_cascade_hdr_re "[<\"]([^\"<>]*[/\\\\])?([gG][uU][iI][/\\\\]|[iI][mM][gG][uU][iI]|[gG][lL][fF][wW]|[gG][lL][/\\\\]|[bB][aA][cC][kK][eE][nN][dD][sS][/\\\\][iI][mM][gG][uU][iI])")
set(_cascade_engine_bad "")
set(_cascade_pragma_re "#[ \t]*pragma[ \t]+comment[ \t]*\\([ \t]*lib")
foreach(_f IN LISTS _cascade_engine_files)
    # One pass over each file (the embedded language table alone is 24 MB).
    file(STRINGS "${_f}" _hits REGEX "${_cascade_hdr_re}|${_cascade_pragma_re}")
    foreach(_hit IN LISTS _hits)
        string(STRIP "${_hit}" _h)
        if(_h MATCHES "${_cascade_pragma_re}")
            string(TOLOWER "${_h}" _l)
            if(_l MATCHES "opengl|glfw|imgui")
                string(APPEND _cascade_engine_bad "\n  ${_f}: ${_hit}")
            endif()
            continue()
        endif()
        if(_h MATCHES "^(//|/\\*|\\*)")
            continue()
        endif()
        string(APPEND _cascade_engine_bad "\n  ${_f}: ${_hit}")
    endforeach()
endforeach()
if(_cascade_engine_bad)
    message(FATAL_ERROR
        "Engine files include window headers (the engine may not depend on src/gui, "
        "imgui, GLFW or OpenGL - move the code or invert the dependency):${_cascade_engine_bad}")
endif()

# 3. Every engine object links on its own. WHOLE ARCHIVE, because an ordinary
#    link pulls only the objects main() reaches, and a file nothing reaches
#    would hide a call into src/gui until the day something did.
add_executable(cascade_engine_link_check tests/engine_link_check.cpp)
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    target_link_libraries(cascade_engine_link_check PRIVATE
        "$<LINK_LIBRARY:WHOLE_ARCHIVE,cascade_engine>")
elseif(MSVC)
    target_link_libraries(cascade_engine_link_check PRIVATE cascade_engine)
    target_link_options(cascade_engine_link_check PRIVATE
        "/WHOLEARCHIVE:$<TARGET_FILE:cascade_engine>")
else()
    target_link_libraries(cascade_engine_link_check PRIVATE
        -Wl,--whole-archive cascade_engine -Wl,--no-whole-archive)
endif()
if(WIN32 AND TARGET SoapySDR)
    add_custom_command(TARGET cascade_engine_link_check POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:SoapySDR> $<TARGET_FILE_DIR:cascade_engine_link_check>)
endif()

# ---------------------------------------------------------------------------
# Application
#
# NONE of this exists under CASCADE_ANDROID: no `cascade` executable (Android
# has no desktop GUI/audio to run one against — see the GLFW/PortAudio/ImGui
# guard above), so nothing here that references the `cascade` target — the
# icon, the delay-load, staging SoapySDR.dll beside it, staging the band
# plans, the symbol-archive POST_BUILD step — has anything to attach to.
# foxsdr-reports goes with it: it exists to resolve a `cascade` crash report
# against `symbols/`, neither of which this configuration produces.
# ---------------------------------------------------------------------------
if(NOT CASCADE_ANDROID)

# Windows executable icon (Explorer, taskbar, Alt-Tab, Add/Remove Programs).
# The .rc must be a SOURCE of the EXECUTABLE target - rc.exe compiles it and
# the linker embeds the RT_GROUP_ICON - and only of the executable: the two
# libraries and the test binaries neither need it nor should carry it. The runtime window
# icon is a separate mechanism set in AppWindow::run; see
# resources/icon/README.md.
#
# THE WINDOWS SUBSYSTEM (0.99.69). cascade.exe used to be a console-subsystem
# program, so that --version and the bench checks print to the terminal that ran
# them, and every launch NOT from a terminal - the Start Menu, Explorer, the Store
# tile - made Windows create a console for it: with Windows Terminal as the default
# host, a Windows Terminal window beside the real one for the whole session. Calling
# FreeConsole() at the top of main() was measured and is not enough: the console
# host is created by process start-up, before main runs, and the window was still
# visible for about 255 ms. Only an image with no console at start-up has none, so
# the executable is WIN32 (/SUBSYSTEM:WINDOWS) and keeps `int main` through
# /ENTRY:mainCRTStartup rather than gaining a WinMain; the terminal comes back, for
# the tool modes and for Ctrl+C, through AttachConsole (core/console_owner.hpp).
# What it costs (measured, 0.99.69): cmd.exe and PowerShell do not wait for a
# windows-subsystem program, so `cascade --version` at a prompt returns before it
# has printed and ERRORLEVEL / $LASTEXITCODE are not its exit code. PowerShell
# waits, captures and sets $LASTEXITCODE only when the output is piped in the SAME
# pipeline (`& cascade.exe --version 2>&1 | Out-String`; `(& cascade.exe --version)
# | ...` comes back empty - installer/msix/build-msix.ps1 was changed for that), and
# a harness that reads pipes or waits on the process handle (ctest, CreateProcess,
# Git Bash) is unaffected.
#
# Only with CASCADE_BUILD_INTERFACE ON (the default): with it OFF there is no window application,
# and no enable_language(RC) for its icon.
if(CASCADE_BUILD_INTERFACE)
    if(WIN32)
        enable_language(RC)
        add_executable(cascade WIN32 src/main.cpp resources/icon/foxsdr.rc)
        if(MSVC)
            target_link_options(cascade PRIVATE /ENTRY:mainCRTStartup)
        endif()
    else()
        add_executable(cascade src/main.cpp)
    endif()
    # The window, and through it the engine.
    target_link_libraries(cascade PRIVATE cascade_gui)
endif()

# ---------------------------------------------------------------------------
# foxsdr-reports - the reader that makes an uploaded report readable
# ---------------------------------------------------------------------------
#
# A crash report arrives as module+offset, and an offset is unreadable hex
# forever unless the PDB from THAT EXACT LINK can be found. This tool resolves
# them against symbols/ - here, never on the server: the PDBs are the complete
# private debug information for every shipped build, they are tens of megabytes
# each, and uploading them to save a step is not a trade worth making. See
# src/core/report_reader.hpp.
#
# Built by the normal build so it cannot rot: a tool that only compiles when
# somebody remembers to compile it is a tool that will not compile on the day a
# report matters.
add_executable(foxsdr-reports tools/report-reader/main.cpp)
# Engine only: the reader resolves reports against symbols/ and draws nothing.
target_link_libraries(foxsdr-reports PRIVATE cascade_engine)

# multi_radio_load - multi-radio engine stage 0 (docs/multi-radio-engine-design.md section 10): N bare Pipelines in one
# process, each with its own paced source, DSP thread and real audio stream at volume zero; prints ring drops, underruns,
# per-thread and whole-process CPU. A measuring tool, not a test: not registered with ctest and not part of the default
# build (build it by name). Windows only (Toolhelp, WASAPI endpoint query). Its sibling foxsdr-engine.exe is the
# enumeration child for --device-mix.
if(WIN32)
    add_executable(multi_radio_load EXCLUDE_FROM_ALL tools/multi_radio_load/main.cpp)
    target_link_libraries(multi_radio_load PRIVATE cascade_engine psapi propsys ole32)
    # ...and its successor for the multi-radio engine (stage 4): the same load through the REAL ENGINE (control thread, API host, per-radio publish).
    add_executable(multi_radio_load_engine EXCLUDE_FROM_ALL tools/multi_radio_load/engine_main.cpp)
    target_link_libraries(multi_radio_load_engine PRIVATE cascade_engine psapi)
    # ...and the real-hardware run of stage 7 (a USRP B200 and an RTL-SDR as radios 1 and 2, thirty minutes, the fault checks): a tool, not a test.
    add_executable(multi_radio_hw EXCLUDE_FROM_ALL tools/multi_radio_hw/main.cpp)
    target_link_libraries(multi_radio_hw PRIVATE cascade_engine psapi)
endif()

# nb_real_noise - measures the noise blanker on a REAL I/Q recording of power-line impulse noise through the real Vfo, and
# times its cost (docs/multi-radio-records/agc-nb-blocks.md, "Real power-line noise"). Off-line tool taking the WAV path as an
# argument: not a test, not registered with ctest, not part of the default build (build it by name).
add_executable(nb_real_noise EXCLUDE_FROM_ALL tools/nb_real_noise/main.cpp)
target_link_libraries(nb_real_noise PRIVATE cascade_engine)

# ---------------------------------------------------------------------------
# foxsdr-engine - the receiver with no window (engine extraction stage 7b)
# ---------------------------------------------------------------------------
#
# A second executable on the engine library, beside cascade: the same boot
# (src/engine/process_boot.hpp, as an ENGINE process), then the engine alone. It
# links cascade_engine and nothing else - no window, no GL, no ImGui - and is on
# the configure-time walk's start list above, so a link to the window
# fails the configure, not a test. src/engine_main.cpp says what it does and what
# its exit codes are; tests/test_engine_main_*.cpp pin it.
#
# A CONSOLE program, not a windows-subsystem one: it is a service and a command-line
# tool, and its stdout and stderr are the point. None of cascade's /ENTRY and
# AttachConsole story (above) applies. Not packaged for Windows (owner decision O4:
# the installer and the MSIX stay the window application's); it ships in the Linux
# tarballs (.github/workflows/build.yml), and its symbols are archived below.
add_executable(foxsdr-engine src/engine_main.cpp)
target_link_libraries(foxsdr-engine PRIVATE cascade_engine)
# The same delay-load as cascade (below, for why), so a missing hardware runtime is a
# readable message from the source and not a loader modal before main() - the Windows
# service this is for is the one place a modal nobody sees is worst.
if(MSVC)
    target_link_options(foxsdr-engine PRIVATE "/DELAYLOAD:SoapySDR.dll")
    target_link_libraries(foxsdr-engine PRIVATE delayimp)
endif()
# THE ENGINE'S RESOURCES: resources/bandplans and resources/firmware, beside the executable.
# BandPlan::defaultDir() and aorFirmwarePath() are executable-relative, and both are
# engine code, so a headless engine needs the same two directories the window application
# does (stage 7b staged only SoapySDR.dll and left these to 7g). They are copied by ONE
# target that both executables depend on, not by a POST_BUILD step on each: two
# copy_directory commands into the same place, run by a parallel build, are a race for a
# file, and copy_directory_if_different, the safe form, needs CMake 3.26 where the
# project's floor is 3.20. One target, run once per build, and a dependency that says so:
# building foxsdr-engine alone (the only executable there is with CASCADE_BUILD_INTERFACE
# OFF) stages what it needs, and so does building cascade. Both executables take the
# default output directory, so this is "beside" both (tests/test_engine_packaging.cpp
# holds that, and that the files land).
add_custom_target(cascade_stage_resources ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/resources/bandplans"
            "$<TARGET_FILE_DIR:foxsdr-engine>/resources/bandplans"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/resources/firmware"
            "$<TARGET_FILE_DIR:foxsdr-engine>/resources/firmware"
    COMMENT "Staging resources/bandplans and resources/firmware beside the executables"
    VERBATIM)
add_dependencies(foxsdr-engine cascade_stage_resources)

# SoapySDR.dll beside the engine too (Windows; copy_if_different has no version floor and
# writes nothing when the file is there), so a build of this target alone still runs.
if(WIN32 AND TARGET SoapySDR)
    add_custom_command(TARGET foxsdr-engine POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:SoapySDR> $<TARGET_FILE_DIR:foxsdr-engine>)
endif()

# THE ENGINE'S SYMBOLS, archived by the same action that links it, exactly as the window
# application's are (the full argument is at the end of this file, where cascade's own step
# is). The module name in a crash report is the binary's - foxsdr-engine(.exe) - and its
# build id is its own, so a report from a headless run resolves against symbols/ only if
# THIS binary was archived. tools/archive-symbols.ps1 and tools/archive-symbols-linux.sh
# take any binary; nothing in them is cascade's. They share one archive (and one index.txt)
# with cascade's step, which a parallel build runs at the same moment: the Windows script's
# index append retries a held file for that reason. Whether the crash feed on the site
# accepts the module name is NOT known from this tree (docs/headless-service.md).
if(WIN32)
    add_custom_command(TARGET foxsdr-engine POST_BUILD
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/archive-symbols.ps1"
                -Binary "$<TARGET_FILE:foxsdr-engine>"
                -ArchiveRoot "${CASCADE_SYMBOL_ARCHIVE}"
                -Version "${CASCADE_VERSION_STRING}"
                -CommitHeader "${CASCADE_COMMIT_HEADER}"
        VERBATIM)
else()
    add_custom_command(TARGET foxsdr-engine POST_BUILD
        COMMAND bash
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/archive-symbols-linux.sh"
                --binary "$<TARGET_FILE:foxsdr-engine>"
                --archive-root "${CASCADE_SYMBOL_ARCHIVE}"
                --version "${CASCADE_VERSION_STRING}"
                --commit-header "${CASCADE_COMMIT_HEADER}"
                --module "$<TARGET_FILE_BASE_NAME:foxsdr-engine>"
                --config "$<CONFIG>"
        VERBATIM)
endif()

# Sanitizer build only (CASCADE_SANITIZE, cmake/sanitize.cmake): instrument the
# vendored libraries that are linked into the executables, hand the flags to
# everything that links cascade_engine (the window, the application, the tests -
# master carries this on cascade_lib, which the branch has split in two), and put
# the runtime beside the programs. Not in a normal build: the block is skipped.
if(CASCADE_SANITIZE_ENABLED)
    foreach(_vendored imgui glfw portaudio_static cascade_pffft)
        # imgui and glfw are the window's: not there with CASCADE_BUILD_INTERFACE OFF
        if(TARGET ${_vendored})
            cascade_sanitize_target(${_vendored})
        endif()
    endforeach()
    target_link_libraries(cascade_engine PUBLIC cascade_sanitize)
    if(TARGET cascade)
        cascade_sanitize_stage_runtime(cascade)
    endif()
    cascade_sanitize_stage_runtime(foxsdr-reports)
    cascade_sanitize_stage_runtime(foxsdr-engine)
    cascade_sanitize_stage_runtime(cascade_engine_link_check)
endif()

# Delay-load SoapySDR so a missing or broken hardware runtime cannot stop the
# app from starting. Without this the Windows loader kills the process before
# main() with an unactionable "SoapySDR.dll was not found" modal; with it, the
# app opens normally and SoapySource::runtimeAvailable() reports the problem
# in the Source panel while the generator and IQ-file sources keep working.
# Only the shipped executable needs it — the test binaries link it normally and
# are given a copy of the DLL beside them (see tests/CMakeLists.txt).
#
# opengl32.dll is delay-loaded too (0.99.90), for a different reason: the
# software renderer (src/gui/software_gl.hpp) can only stand in for the
# system's OpenGL if nothing has loaded the system's first. A normal import
# loads it before main(); delayed, it is loaded by the first GL call - which
# comes after the start-up has decided whose OpenGL this process uses.
# (cascade only: foxsdr-engine imports no OpenGL at all, which
# test_engine_main_links_headless holds, and has no software renderer to stand in for it.)
#
# EVERYTHING FROM HERE TO THE TESTS IS THE WINDOW APPLICATION'S (cascade), so it is
# only there with CASCADE_BUILD_INTERFACE ON; not indented, as the other bracketed
# block above is not. That includes the software renderer's staging below.
if(CASCADE_BUILD_INTERFACE)

if(MSVC)
    target_link_options(cascade PRIVATE "/DELAYLOAD:SoapySDR.dll" "/DELAYLOAD:opengl32.dll")
    target_link_libraries(cascade PRIVATE delayimp)
endif()

# The software OpenGL renderer: Mesa's llvmpipe in softgl\ beside cascade.exe
# (Windows, 0.99.90; src/gui/software_gl.hpp says how it is used, and
# third_party/softgl/README.md where it comes from). Two files of one pinned
# mesa-dist-win release, fetched once per build tree and checked against the
# hashes in third_party/softgl/PINNED.txt - the archive's and each file's - so
# a different download can never be staged, packaged or shipped.
# CASCADE_SOFTGL_ARCHIVE names a copy already on disk (no network); the build
# without the renderer (CASCADE_SOFTGL=OFF) still runs on every machine that
# has an OpenGL driver, and cannot be packaged (installer\cascade.iss).
if(WIN32)
    option(CASCADE_SOFTGL "Stage Mesa's llvmpipe software OpenGL renderer in softgl/ beside cascade.exe" ON)
    set(CASCADE_SOFTGL_ARCHIVE "" CACHE FILEPATH "A local copy of the pinned Mesa archive (skips the download)")
endif()
if(WIN32 AND CASCADE_SOFTGL)
    file(STRINGS "${CMAKE_SOURCE_DIR}/third_party/softgl/PINNED.txt" _softgl_pins REGEX "^[a-z]")
    set(_softgl_members "")
    foreach(_pin IN LISTS _softgl_pins)
        string(REGEX MATCHALL "[^ ]+" _f "${_pin}")
        list(GET _f 0 _key)
        if(_key STREQUAL "url")
            list(GET _f 1 _softgl_url)
        elseif(_key STREQUAL "archive")
            list(GET _f 1 _softgl_archive_name)
            list(GET _f 2 _softgl_archive_sha)
        elseif(_key STREQUAL "member")
            list(GET _f 1 _m)
            list(GET _f 2 _sha)
            list(APPEND _softgl_members "${_m}")
            set(_softgl_sha_${_m} "${_sha}")
        endif()
    endforeach()
    if(NOT _softgl_url OR NOT _softgl_archive_sha OR NOT _softgl_members)
        message(FATAL_ERROR "third_party/softgl/PINNED.txt has no url, archive or member line")
    endif()

    set(_softgl_dir "${CMAKE_BINARY_DIR}/_softgl")
    if(CASCADE_SOFTGL_ARCHIVE)
        set(_softgl_archive "${CASCADE_SOFTGL_ARCHIVE}")
    else()
        set(_softgl_archive "${_softgl_dir}/${_softgl_archive_name}")
    endif()
    set(_softgl_have "")
    if(EXISTS "${_softgl_archive}")
        file(SHA256 "${_softgl_archive}" _softgl_have)
    endif()
    if(NOT _softgl_have STREQUAL _softgl_archive_sha)
        if(CASCADE_SOFTGL_ARCHIVE)
            message(FATAL_ERROR "CASCADE_SOFTGL_ARCHIVE ${_softgl_archive} is not the pinned archive "
                    "(sha256 ${_softgl_have}, want ${_softgl_archive_sha})")
        endif()
        message(STATUS "softgl: downloading ${_softgl_url}")
        file(DOWNLOAD "${_softgl_url}" "${_softgl_archive}"
             EXPECTED_HASH SHA256=${_softgl_archive_sha} TLS_VERIFY ON STATUS _softgl_status)
        list(GET _softgl_status 0 _softgl_code)
        if(NOT _softgl_code EQUAL 0)
            file(REMOVE "${_softgl_archive}")
            message(FATAL_ERROR "softgl: download failed (${_softgl_status}). Fetch ${_softgl_url} by "
                    "hand and pass -DCASCADE_SOFTGL_ARCHIVE=<file>, or configure with -DCASCADE_SOFTGL=OFF.")
        endif()
    endif()

    set(_softgl_staged "")
    foreach(_m IN LISTS _softgl_members)
        set(_out "${_softgl_dir}/extract/${_m}")
        set(_have "")
        if(EXISTS "${_out}")
            file(SHA256 "${_out}" _have)
        endif()
        if(NOT _have STREQUAL _softgl_sha_${_m})
            file(ARCHIVE_EXTRACT INPUT "${_softgl_archive}" DESTINATION "${_softgl_dir}/extract" PATTERNS "${_m}")
            file(SHA256 "${_out}" _have)
            if(NOT _have STREQUAL _softgl_sha_${_m})
                message(FATAL_ERROR "softgl: ${_m} from the archive has sha256 ${_have}, "
                        "third_party/softgl/PINNED.txt says ${_softgl_sha_${_m}}")
            endif()
        endif()
        list(APPEND _softgl_staged "${_out}")
    endforeach()
    message(STATUS "softgl: Mesa ${_softgl_archive_name} verified; staged beside cascade.exe in softgl/")
    add_custom_command(TARGET cascade POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:cascade>/softgl"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_softgl_staged} "$<TARGET_FILE_DIR:cascade>/softgl")
endif()

# Stage SoapySDR.dll beside the executable, explicitly.
#
# The installer refuses to package a build without it (a deliberate payload
# check), and until now the file arrived only through vcpkg's implicit
# applocal-deps step. That works in a build tree that has been around a while
# and NOT in a fresh one, so the first build from a clean directory failed to
# package with "SoapySDR.dll not found in build\Release" — and, before that,
# the test binaries hit a Windows "DLL not found" modal that blocks an
# unattended build rather than failing it. Both are one missing copy; neither
# should depend on a side effect of the dependency manager.
if(WIN32 AND TARGET SoapySDR)
    add_custom_command(TARGET cascade POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:SoapySDR> $<TARGET_FILE_DIR:cascade>)
endif()

# Stage the band plans beside the executable.
#
# BandPlan::defaultDir() is deliberately EXECUTABLE-relative, so the overlay
# can only ever find its data next to cascade.exe. Without this copy the
# feature is dead in the build tree, which is exactly how it went unnoticed
# that the installer never packaged the plans either: the model, the palette,
# the overlay renderer, the "what am I tuned to" readout and a full test file
# all worked, and no user has ever been able to see any of it.
#
# Stage resources/firmware beside the executable for the same reason: the AOR
# driver looks for AOR's FX2 firmware at <exe dir>/resources/firmware/aor/
# fx2fw.hex (source/aor_source.cpp, aorFirmwarePath). Until AOR supplies the
# file with its redistribution notice, only the NOTICE placeholder is there,
# and the driver says so in words instead of opening the receiver.
#
# BOTH ARE COPIED BY cascade_stage_resources (defined with foxsdr-engine above, which needs
# the same two directories): one target that cascade and foxsdr-engine both depend on, where
# these were two POST_BUILD steps of cascade's. The files land in the same place, before
# cascade links instead of after.
add_dependencies(cascade cascade_stage_resources)

# ARCHIVE THE SYMBOLS, in the same action that produced the binary.
#
# This is deliberately a POST_BUILD step on the application rather than a line
# in the release or nightly script. Both of those build through CMake, so this
# covers them; and a step that only runs when someone remembers to run it is a
# step that will eventually be missed - at which point the shipped binary
# exists, its PDB does not, and every crash report against that build is
# unreadable hex forever. There is no repairing that afterwards.
#
# The script never fails the build (a missing PDB is a warning). The assertion
# that this build's symbols really are in the archive, under the build id a
# report would quote, lives in tests/test_diagnostics.cpp.
if(WIN32)
    add_custom_command(TARGET cascade POST_BUILD
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/archive-symbols.ps1"
                -Binary "$<TARGET_FILE:cascade>"
                -ArchiveRoot "${CASCADE_SYMBOL_ARCHIVE}"
                -Version "${CASCADE_VERSION_STRING}"
                # The header, not a variable: it is regenerated every build, so
                # the commit in the index is the commit in the binary. A CMake
                # variable here would be the configure-time SHA, which is what
                # left nine different build ids in symbols\index.txt all
                # stamped with the same commit.
                -CommitHeader "${CASCADE_COMMIT_HEADER}"
        VERBATIM)
else()
    # THE LINUX MIRROR of the step above - see tools/archive-symbols-linux.sh
    # for what differs (no PDB; a split-debug file plus the stripped module,
    # keyed by the GNU build id note instead of a CodeView record) and why it
    # never fails the build. Same governing rule as Windows: this is what
    # keeps symbols/ populated by the SAME action that produces the binary,
    # so no crash report against a Linux build is ever unreadable because
    # someone forgot a separate archiving step existed.
    add_custom_command(TARGET cascade POST_BUILD
        COMMAND bash
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/archive-symbols-linux.sh"
                --binary "$<TARGET_FILE:cascade>"
                --archive-root "${CASCADE_SYMBOL_ARCHIVE}"
                --version "${CASCADE_VERSION_STRING}"
                --commit-header "${CASCADE_COMMIT_HEADER}"
                --module "$<TARGET_FILE_BASE_NAME:cascade>"
                # Debug and RelWithDebInfo keep their DWARF in the binary; any
                # other configuration has it split out and stripped.
                --config "$<CONFIG>"
        VERBATIM)
endif()

endif()  # NOT CASCADE_ANDROID (Application)

endif()  # CASCADE_BUILD_INTERFACE: the window application's half ends here

# ---------------------------------------------------------------------------
# The Slint front end (spike, 2026-11-02)
# ---------------------------------------------------------------------------
# A SECOND window over the same C API table, built only on request and only when the prebuilt Slint
# SDK is on CMAKE_PREFIX_PATH (src/slint/CMakeLists.txt returns quietly otherwise). It is independent
# of CASCADE_BUILD_INTERFACE: it links the engine, not OpenGL, GLFW or Dear ImGui, and changes nothing
# about the ImGui window or the tests. docs/engine-stage4.md records the spike.
option(CASCADE_BUILD_SLINT "Build foxsdr-slint, the Slint window over the C API table (needs the Slint SDK on CMAKE_PREFIX_PATH)" OFF)
if(CASCADE_BUILD_SLINT)
    # The Slint tests (ctest label `slint`) register under THIS tree too, whether or not the ImGui window is built: the root's own
    # enable_testing() is below, inside CASCADE_BUILD_INTERFACE, and an add_test with no enable_testing above it is dropped without a word
    # (the engine-only build ran no Slint test through ctest). Calling it twice is harmless.
    enable_testing()
    add_subdirectory(src/slint)
endif()

# ---------------------------------------------------------------------------
# The Android application - libfoxsdr.so
#
# The counterpart of the `cascade` executable above: the same engine and
# interface, entered through android_main instead of main(). LAST, because it
# links cascade_engine / cascade_interface and everything they link, and CMake
# wants those defined first.
#
# Cross-target only. The host-native validation configure has no NDK, no
# NativeActivity and nothing to run an activity on.
# UNVERIFIED on this machine (no NDK): written against the engine/interface
# split, see docs/feature-records/android.md.
# ---------------------------------------------------------------------------
if(CASCADE_ANDROID_CROSS_TARGET AND TARGET cascade_interface)
    add_subdirectory(src/platform/android)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

# The tests link the window or spawn cascade, nearly all of them, so there is no test
# build without the window application (see CASCADE_BUILD_INTERFACE above). The
# configure of that OFF build is itself a test, run from the full build:
# tests/engine_only_configure.cmake.
if(CASCADE_BUILD_INTERFACE OR CASCADE_ANDROID)
    enable_testing()
    add_subdirectory(tests)
endif()
