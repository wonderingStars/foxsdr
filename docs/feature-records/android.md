# Record: lane `android` (U2 Android, N26's "Android follows U2")

Branch `feat/android` (from engine/multi-radio d3630d78). Merge commit a5413660 (parents d3630d78 and `origin/android` 40d56988),
follow-up c6fbae20, this record last. Nothing pushed, nothing merged into another branch, `origin/android` untouched, no fetch.
No version string changed (CMake `project(cascade VERSION 0.99.108)` as before).

## Verdict in one paragraph

The android branch is merged forward as far as it merges mechanically, and the desktop still builds and passes. The Android app
itself does NOT link yet: `AppWindow` was not ported onto `PlatformWindow` (a 1,600-line change to a 24,866-line file that other lanes
edit), so `src/platform/android/main.cpp` calls a function the merged window does not have. No Android SDK, NDK, JDK or Gradle exists on
this PC, so nothing Android was compiled, built or run: the APK, its size and every device behaviour are UNVERIFIED. Hand-off:
`docs/android-handoff/README.md` plus one `.android.patch` per file the merge did not carry.

## Step 0: reading (no change made)

- `origin/android`: 260 commits in all, 49 of them since the merge base f07d9035 (0.98.1); tip 40d56988 "android: the tablet's own GPS
  sets the receiver position", 2026-09-21. The engine tip is 927 commits past the same base. 164 files changed (+22,930 / -1,802).
- By folder, files / added / removed: `src/gui` 42 / 7,110 / 1,536; `src/core` 26 / 2,987 / 157; `android/app` 19 / 2,064 / 0 (plus
  `android/gradle`, `gradlew*`, `android/tools`, `android/README.md`, settings, wrapper jar); `src/usb` 6 / 884; `src/sink` 5 / 641 / 41;
  `src/platform/android` 4 / 594; `third_party` 3 / 382 (imgui Android backend, THIRD_PARTY.md); `src/net` 2; `tools` 6 scripts
  (`build-android-release.sh`, `build-android-plugins.sh`, `run-android-tests.sh`, `gen-android-usb-ids.py`, `android_tls_front.py`,
  `archive-symbols-linux.sh`); root `CMakeLists.txt` +465/-; 25 changed or new test files.
- Where the app is: the Gradle project `android/` (Kotlin `MainActivity`, Java `Net`/`Usb`/`UsbIds`/`Loc`), NativeActivity, native code in
  `src/platform/android/` plus the same `src/` tree through the root CMake with `-DCASCADE_ANDROID=ON`. Shared source it changed:
  `CMakeLists.txt`, 27 `src/core` files, 42 `src/gui` files (mostly `gui::px()` scaling and the PlatformWindow refactor), sinks, usb, net.
- How the APK is built: `android/gradlew assembleDebug|assembleRelease` (Gradle 8.7 wrapper, sha256-pinned; Android Gradle plugin 8.5.2;
  Kotlin 1.9.24; compileSdk/targetSdk 34, minSdk 26; NDK 27.2.12479018; SDK CMake 3.22.1; JDK 17; ABIs arm64-v8a and x86_64;
  `-DCASCADE_ANDROID=ON -DANDROID_STL=c++_shared -DCASCADE_VERSION_SUFFIX=-android.N`). The README expects a WSL toolchain at
  `/root/android-sdk` with `~/android-env.sh`. versionName is read from the root CMake project line; versionCode 5, build number 4.
  Release signing reads `FOXSDR_KEYSTORE*` from `~/.gradle/gradle.properties`; `tools/build-android-release.sh` generates a keystore.
- Toolchain on this PC (read-only look: `ANDROID_HOME`, `ANDROID_SDK_ROOT`, `ANDROID_NDK_HOME/ROOT`, `JAVA_HOME`, `GRADLE_HOME` all
  empty; no `%LOCALAPPDATA%\Android`, `C:\Android`, `C:\Program Files\Android`, `~/.gradle`, `~/.android`, `D:\Android`, no `java`/`javac`/
  `gradle`/`sdkmanager`/`adb` on PATH, no Android Studio): NONE. Nothing downloaded or installed. APK build UNVERIFIED, as the brief says.
- Manifest permissions as merged (unchanged by this lane): `INTERNET`, `ACCESS_FINE_LOCATION`, `ACCESS_COARSE_LOCATION`; features
  `location.gps` and `usb.host`, both `required=false`. No microphone, no storage, no foreground-service permission. Cleartext traffic is
  refused except to 127.0.0.1, ::1 and localhost (`network_security_config.xml`); `allowBackup=false`. The single USB_DEVICE_ATTACHED
  filter grows by two ids in this lane (below): that is a per-device runtime prompt, not a manifest permission.

## What the merge did

A normal merge, `git merge origin/android`, no rebase, no reset. Conflict-free: every new file (the whole `android/` tree, the platform
seam `platform_window*`, `ui_scale.hpp`-aside, AAudio sink, `net_post`, `device_location`, `android_app_info`, `background_exit`,
`crash_stack_start`, USB bridge/JNI, `first_run_decoders`, `centre_dock`, `android_window_logic`) and the Android tests that do not touch the GUI.
About 50 files conflicted (about 320 hunks). None of the forbidden files (`engine.cpp`, `pipeline.cpp`, `receiver.hpp`, `demod.cpp`,
`plugin_abi.h`, `fox_engine_api.cpp`, the core recorder, any `.slint`) conflicted; none was edited.

### Every conflict resolution

Taken whole from the engine tip (the android change is a `.android.patch` in `docs/android-handoff/`):
`src/gui/app_window.cpp`, `app_window.hpp`, `src/main.cpp`, `src/gui/tune_control.hpp` (the file moved to `src/core/`; kept deleted),
`instrument_beacon/face/fax/fax_math/meter/nav_bearing/pager/teleprinter/tone_alert/weather_console.cpp|hpp` and their `_math.hpp`,
`map_view.cpp`, `plugin_store_view.cpp|hpp`, `plugins_view.cpp|hpp`, `scope_view.cpp`, `spectrum_view.cpp`, `waterfall_view.cpp`,
`track_metrics.hpp`, `fonts.cpp|hpp`, `basemap_cache.cpp`, and tests `test_shutdown_budget.cpp` (android's anchor rename depends on the
port), `test_bench_text_fits`, `test_instrument_*` (8), `test_track_metrics`, `test_plugin_store_view`, `test_plugins_view`.
Reason, measured: a first attempt took the engine side only for conflicting hunks and kept android's clean hunks; it did not compile
(variables introduced by one half used by the other). Whole-file engine side was the consistent alternative.

Merged by hand (both sides kept):
- `CMakeLists.txt` (9 hunks): OpenGL, GLFW, PortAudio, ImGui stay under android's `if(NOT CASCADE_ANDROID)` and the tip's
  `CASCADE_BUILD_INTERFACE`; `cascade_lib` became `cascade_engine` (+ `cascade_interface`); `cascade_core` is an ALIAS of
  `cascade_engine`; `CASCADE_VERSION_SUFFIX` on the engine; the `CASCADE_ANDROID` definition PUBLIC on the engine and the
  `CASCADE_APP_BINDIR` pair only off Android; engine links `portaudio_static SoapySDR` off Android and `aaudio android log` on the cross
  target; `cascade_interface` links `imgui native_app_glue GLESv3 EGL` on the cross target and the desktop's `imgui glfw OpenGL::GL`
  otherwise; the Android application subdirectory is added last and only if `cascade_interface` exists. Added after the first gate:
  the host-native configure forces `CASCADE_BUILD_INTERFACE` OFF and adds `tests/` anyway; the engine-link check filters its target list
  to existing targets (its pinned line is unchanged).
- `tests/CMakeLists.txt`: android's `test_audio_out_aaudio` special case plus the tip's window/engine link rule; the Android curated
  branch links `cascade_engine`.
- `src/platform/android/CMakeLists.txt` (no conflict, semantic fix): links `cascade_interface cascade_engine` instead of `cascade_lib`.
- `src/core/config.cpp|hpp` (`uiZoomPercent`), `config_halves.hpp` (new row, Interface), `crash_handler_posix.cpp|hpp` (android signal
  context and PC; the tip's `faultLine` kept, after the `#endif`), `crash_upload.cpp` (includes only), `diag_log.cpp` (logcat line before
  the tip's two-lock block), `hang_watchdog.cpp` (tip's tagged capture and signal-frame skip; `_Unwind_Backtrace` helper under Android),
  `plugin_host.cpp` (tip's test seam, then android's directory rule), `plugin_repo.cpp` (include), `telemetry.cpp` (tip's `bool postJson`
  contract applied to the shared-shaper POSIX body and to the Java transport; hook result passes through `httpStatusAccepted`).
- `src/sink/audio_in.cpp` (android no-microphone branch, tip's `paInitializeShared` constructor on the desktop branch), `audio_out.hpp`
  (both comment/member blocks), `src/usb/usbfs_device.hpp` (both), `tools/archive-symbols-linux.sh` (the tip's compressed split-debug
  with android's NDK `llvm-objcopy` fallback: `run_objcopy_only_keep_debug` takes an optional fourth argument), `PRIVACY.md` (two rows:
  Android and Linux added to the operating-system examples, the tip's longer `reason` row kept), `third_party/THIRD_PARTY.md` (both),
  `src/gui/shell_open.hpp` (android's `#if defined(__ANDROID__)` refusal before the POSIX body), `page_geometry.hpp` (both additions),
  `src/gui/ui_scale.hpp` (both designs, different namespaces; android's test of its half is `tests/test_android_ui_scale.cpp`),
  `tests/test_usb_usbfs.cpp` (both sections), `tests/test_diag_hang.cpp` (android's skip guard, tip's engine_service scan).
- Moved out of the build (they test android GUI code that was not merged): `tests/test_plugin_store_deck.cpp`,
  `tests/test_plugin_store_row.cpp` -> `docs/android-handoff/tests/`.
- Fixes needed by the tip's rules, in android-only or test files: `core/device_location.cpp` (receiver-position rule now
  `core/receiver_position.hpp`; vformatUtf8), `core/net_post.cpp` (vformatUtf8), `tests/test_audio_out_aaudio.cpp` (ring 1<<17),
  `tests/test_usb_android_ids.cpp` + regenerated `UsbIds.java` / `usb_device_filter.xml` (AOR 08d0:a001 and HydraSDR 38af:0001),
  `tests/test_shutdown_budget.cpp` (AAudio close wait row), `tests/test_engine_shell_guard.cpp` (second `..` include row, budget 2),
  `app_window.cpp|hpp` (three lines: carry `uiZoomPercent_` through load and save), `test_config_halves` and
  `test_engine_main_config_roundtrip` (populated configs set `uiZoomPercent`).

## Desktop gate (real results)

Build: `cmake --build D:/foxsdr-build/en-android --config Release --parallel 3` (configure as feat-web's cache with
`-DCASCADE_BUILD_SLINT=OFF -DCASCADE_SOFTGL=OFF`): last build `BUILD-DONE rc=0`, 621 project lines, no `error`.
Host-native Android configure (CMake logic only, MSVC host, no NDK): `cmake -S . -B D:/foxsdr-build/en-android-host -DCASCADE_ANDROID=ON
-DCASCADE_BUILD_SLINT=OFF` -> `-- cascade: window application OFF`, `Build files have been written`, rc=0. It compiles nothing.

First full ctest of the merge commit (792 tests, hidden desktop, `-j2 --timeout 240`): `97% tests passed, 20 tests failed out of 792`.
Triage of the 20 (each by a re-run, and for the ones that exist there, the same test on `D:/foxsdr-build/feat-web`):

| test | cause | status |
|---|---|---|
| test_airband_data, test_band_plan, test_converter_call_sites, test_page_resize_id, test_png_decode, test_window_failed_app | the known false failures (configuration) | not mine |
| test_health_app, test_pa_stream_list_guard, test_plugin_hostile, test_rtl_tcp_source | load flakes: pass on a re-run | pass |
| test_crash_upload, test_crash_upload_free | the stub-server upload never connects; the SAME checks fail on the feat-web build | pre-existing |
| test_software_gl_app | needs the softgl DLLs (`CASCADE_SOFTGL=OFF`); fails the same on feat-web | pre-existing |
| test_engine_api_source_kinds, test_engine_api_decode_radio | need the git-ignored `scope.wav` fixtures under `src/slint/tests/drive/fixtures` (`*.wav` is ignored there; a fresh worktree has none). Not in feat-web to compare | environment |
| test_config_halves, test_engine_main_config_roundtrip | `uiZoomPercent` unplaced / unwritten | FIXED, pass |
| test_i18n | two fixed-buffer formats in android's `device_location.cpp`, `net_post.cpp` | FIXED, pass |
| test_usb_android_ids | the tip gained AOR and HydraSDR drivers after the android snapshot | FIXED, pass |
| test_audio_out_aaudio | ring size 1<<15 vs the tip's 1<<17 | FIXED, pass |
| test_shutdown_budget(_free) | an unknown bounded wait (AAudio close) | FIXED, pass |
| test_engine_main_links_headless, test_engine_shell_guard | my first CMake edit changed a pinned line; a second `..` include (platform_window_glfw.cpp) | FIXED, pass |
| test_diagnostics | known false on an uncommitted tree | passes after commit |

Re-run after the fixes (19 tests): all pass except source_kinds, decode_radio (fixtures), software_gl_app, crash_upload_free (pre-existing).
FINAL full ctest of the fixed tree (c6fbae20 plus the committed-record-free source; 792 tests): `98% tests passed, 16 tests failed out of
792`, `Total Test time (real) = 2719.94 sec`. The 16: test_airband_data, test_band_plan, test_converter_call_sites, test_page_resize_id,
test_png_decode, test_window_failed_app (known false failures); test_crash_upload, test_crash_upload_free (fail identically on feat-web);
test_software_gl_app (softgl DLLs, fails identically on feat-web); test_engine_api_source_kinds, test_engine_api_decode_radio (git-ignored
`scope.wav` fixtures); and five that passed on the immediate re-run: test_link_request_poll, test_slow_frames_app, test_health_app_stepped
(load flakes), test_diagnostics, test_diagnostics_free (the build's stamped commit predated the follow-up commit; after a rebuild:
`5/5 ... Passed`, `RERUN-DONE 0`). No red is attributable to the merge.

### Break-it (two features of this lane)

| change | test | result |
|---|---|---|
| remove `cfg.uiZoomPercent = uiZoomPercent_;` from `AppWindow::buildConfig` | test_config_halves | RED: `'uiZoomPercent' is an Interface row but no window function assigns it` (`test_config_halves.cpp:412`); restored: pass |
| `fittedUiScale` fits the width only | test_android_ui_scale | RED, 3 checks (`kEmu=1.76874995 vs 1.5f`, and two refused-override lines); restored: `86 checks, 0 failed` |

## Android workflow (step 4)

`.github/workflows/android.yml`: `workflow_dispatch` only, jobs `apk` (JDK 17, `sdkmanager` installs the four pinned pieces, `./gradlew
--no-daemon assembleDebug`, size to the step summary, artifact upload) and `host-subset` (Linux x86-64 `-DCASCADE_ANDROID=ON`, build,
`ctest`). Linted by reading only; never run, never pushed. Written from the pattern of `feat/platform`'s `macos-headless.yml`: manual
dispatch, a header saying it was never run and is expected to fail first. Assumptions not checked here: `ANDROID_HOME` and
`cmdline-tools/latest` exist on `ubuntu-latest`; `actions/setup-java@v4`, `actions/upload-artifact@v4` accept those inputs; a
workflow_dispatch workflow can only be started from a branch that has it pushed. It signs nothing and does not call
`build-android-release.sh`. The `apk` job is expected to fail at compile until the AppWindow port (hand-off step 1) is done.

## UNVERIFIED

- Everything Android: no SDK/NDK/JDK/Gradle here. The APK build, its size, the exact command's success, install, launch, touch, AAudio,
  USB adoption, the device's GPS, the Java HTTPS transport, `_Unwind_Backtrace` crash and hang capture, logcat lines.
- That `src/platform/android/CMakeLists.txt` and the root CMake's Android branches configure for the NDK (only the host-native configure
  was run, on Windows, with the interface forced OFF).
- That the `host-subset` Linux job builds: the Android curated tests were not compiled on Linux (Windows MSVC host only).
- The shutdown row for `kCloseWaitForStop` (declared 0).
- Whether the merged Android `versionName` (`0.99.108-android.4`, versionCode 5) is what a release wants.

## Wiring and screen hand-off

No new desktop control. Strings: none new on the desktop. Android strings: `res/values/strings.xml` has only `app_name` = "FoxSDR";
the shell-open refusal "FoxSDR cannot open links or folders on Android yet - that needs an Android intent, which this build does not
send" is android-only code and untranslated. Android's "Interface size" slider (`SliderInt`, 100-250 %, step 25, default 100, English
label "Interface size", op: `uiZoomPercent`) is in `src_gui_app_window.cpp.android.patch` and not wired.
The ordered work list is `docs/android-handoff/README.md`.

## Sources opened

None outside the repository (no URL opened). Licences: the android branch's own `THIRD_PARTY.md` entries (Gradle wrapper Apache-2.0,
NDK `android_native_app_glue` Apache-2.0, not vendored) came across unread by this lane beyond that file.

## Owner decisions

1. Accepting the Android SDK licences on a GitHub runner (the workflow's `sdkmanager --licenses` line) before the first dispatch.
2. Who ports `AppWindow` onto `PlatformWindow` and when (after the lanes that edit `app_window.cpp` have merged), and the choice
   between the android branch's `gui::px()` scaling and the engine tip's `uiscale`/`fonts::uiPx()` (hand-off step 2).
3. Whether the two new USB ids (AOR, HydraSDR) belong in the Android launch filter now (the generator derives them from the udev rules).
4. A release keystore and the APK's versionName/versionCode. Nothing was signed; no keystore exists; `build-android-release.sh` (which
   makes one with keytool) was not run.
5. The Slint interface for Android: not estimated, not started.
