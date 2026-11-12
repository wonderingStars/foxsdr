# Android hand-off: what the merge of `origin/android` did NOT carry over

Written 2026-11-12 by lane `android` (branch `feat/android`, merge of `origin/android` 40d56988 into engine/multi-radio d3630d78).
The android branch was cut from 0.98.1 (merge base f07d9035, 927 commits behind the engine tip, 49 commits of its own). Its
interface is the classic ImGui window, not the Slint one. The merge brought across everything that does not collide
(the whole `android/` Gradle project, `src/platform/android/`, the Android transports, the platform seam files, the Android tests)
and resolved the collisions as the record lists them. What follows is what is left, in the order a person should do it.

Every `*.android.patch` in this folder is `git diff f07d9035 origin/android -- <file>`: the android branch's own change to that
file against the merge base, so it applies in spirit (not byte for byte) to the file as the engine tip has it now.

## 1. Port `AppWindow` onto `PlatformWindow` (the blocker; nothing Android links without it)

The android branch replaced every direct GLFW call in `AppWindow::run` and `main()` with a `PlatformWindow&`
(`src/gui/platform_window.hpp`, with `platform_window_glfw.*` for the desktop and `platform_window_android.*` for the phone).
Those five files ARE in the tree (they merged cleanly, new files), `test_platform_window` runs against them, and the desktop
`AppWindow` does not use them yet. So `src/platform/android/main.cpp` calls `AppWindow::run(frames, PlatformWindow&)`, which does
not exist in the merged `AppWindow`: the Android APK cannot link until this is done.

- `src_gui_app_window.cpp.android.patch` (1,599 lines) and `src_gui_app_window.hpp.android.patch` (158): the whole port.
  89 of its hunks collide with the engine tip's `app_window.cpp`; taking the engine side wholesale was the only safe merge, and
  the file is 24,866 lines. Port by hand, hunk by hunk; the GLFW-specific bodies (viewport probe, window icon, display-error
  counter, second-context probe) moved to `platform_window_glfw.cpp` already.
- `src_main.cpp.android.patch`: `main()` constructs `GlfwPlatformWindow` and passes it to `AppWindow::run`.
- `tests_test_shutdown_budget.cpp.android.patch`: the test's anchor moved from `glfwTerminate();` to `platform.destroy();`.
  Apply with step 1 or the budget test goes red.
- This is the one hand-off that touches a file another lane edits (`app_window.cpp`): do it after those lanes have merged.

## 2. The interface scale (two designs in one header)

`src/gui/ui_scale.hpp` now holds BOTH designs, in different namespaces, with no shared name: the engine tip's `cascade::gui::uiscale`
(the user's choice plus the monitor's DPI) and the android branch's `cascade::gui::px/units/uiScale/fittedUiScale/zoomedUiScale`
(the largest scale at which the 1280x720 layout fits a phone, times the user's zoom step). The desktop never calls `setUiScale`,
so `gui::px(v) == v` bit for bit there. What does NOT exist on the desktop side is the android branch's use of `px()` at every
layout figure in the GUI: those are the `*.android.patch` files for `instrument_*`, `map_view`, `plugin_store_view`,
`plugins_view`, `scope_view`, `spectrum_view`, `waterfall_view`, `track_metrics.hpp`, `fonts.*`, `basemap_cache.cpp`, `app_window.*`
and `tune_control.hpp` (now `src/core/tune_control.hpp`; the patch is against its old `src/gui` path). The two designs should
become one: feed `uiscale::setMonitorDpi` / `setChoice` from the Android window's fitted scale and keep the engine tip's
`fonts::uiPx()` family as the only multiplier, rather than porting every `gui::px()` call. That is a decision, not a mechanical step.

A partial merge of those GUI files (android's non-conflicting hunks in, the conflicting ones out) was tried and did not compile
(locals introduced in one half and used in the other), so every one of them is the engine tip's version unchanged.

## 3. Android tests that need the android GUI code

Moved out of `tests/` (they do not compile against the engine tip's GUI; they come back with steps 1 and 2):
`tests/test_plugin_store_deck.cpp`, `tests/test_plugin_store_row.cpp` (the android branch's plugin-store row and deck geometry).
The android branch's `tests/test_ui_scale.cpp` was replaced by the engine tip's test of the same name; the android half that tests
only `ui_scale.hpp` is `tests/test_android_ui_scale.cpp` (runs on the desktop). The rest of the android branch's changed tests
(`test_instrument_*`, `test_track_metrics`, `test_plugins_view`, `test_plugin_store_view`, `test_bench_text_fits`) are the engine
tip's versions; the android changes are in `*.android.patch`.

## 4. Things that were resolved by judgment and should be looked at once

- `CMakeLists.txt`: the android branch's single library `cascade_lib` (engine + GUI) became `cascade_engine` + `cascade_interface`
  at the engine tip. The android conditionals were re-applied to the split (record: "conflict resolutions"). `cascade_core` is an
  ALIAS of `cascade_engine`. The host-native configure (`-DCASCADE_ANDROID=ON`, no NDK) forces `CASCADE_BUILD_INTERFACE` OFF and
  still adds `tests/` (the curated GUI-free list). Proven: configures on this PC. Not proven: any Android compile.
- `src/core/telemetry.cpp`: the engine tip's `postJson` now returns `bool` (HTTP 2xx); the android branch's three transports were
  moved onto that contract, including the Java one.
- `src/core/hang_watchdog.cpp`: the engine tip's tagged capture and signal-frame skip are kept; Android uses
  `_Unwind_Backtrace` for the walk and keeps all frames.
- `src/core/device_location.cpp` (android-only file) now includes `core/receiver_position.hpp`; the rule had moved out of `gui/`.
- `src/core/config_halves.hpp`: `uiZoomPercent` is declared an Interface field (the config-halves test requires every field be placed).
- The Android versionName is READ from `project(cascade VERSION ...)`: it is now `0.99.108-android.4`, versionCode 5. The android
  branch's own numbering (0.98.x) is gone; whoever releases an APK decides the suffix and versionCode.
- `tools/build-android-release.sh` generates a signing keystore. It was NOT run and must not be run on a shared machine;
  `.github/workflows/android.yml` never calls it and builds `assembleDebug` only.
