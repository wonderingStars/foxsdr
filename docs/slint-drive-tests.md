# Running the window (drive) tests so that none is skipped

1. Build, Release: `foxsdr-slint cascade foxsdr-engine test_slint_drive_run gui_desktop_guard wg3_plugins`.
2. Gather the modules from a clone of the catalogue `foxsdr-plugins` (read only): `py -3.14 -I tools/slint_drive_modules.py --catalogue <clone> --out <folder>`. A publish can remove an old version from the clone's `plugins/`; the tool takes it from git history. Set `FOXSDR_DRIVE_PLUGINS_DIR=<folder>`. (Linux: `--platform linux-x64`; the catalogue holds Linux files for only some versions, so build the rest.)
3. Run on the hidden desktop only: `run_on_hidden_desktop.ps1 -CommandLine '... ctest --test-dir <build> -C Release -L drive'`. A build without branch `fix/tests-are-silent` makes sound: give it volume 0.
4. A script declares what it needs, `#! plugins=<id>@<x.y.z>,...` (the line may repeat) and `size=<w>x<h>`; the runner fits exactly those and never the plugins installed on the machine. A module a script names on purpose and does NOT fit (a patch document holding a decoder whose plugin file an update removed) is `#! absent=<id>@<x.y.z>`: named, so that the rule still holds, but not fitted. Two more folders, for the fixtures of the open-journey and land scripts: `pluginsdir=journey` and `pluginsdir=land`.
5. No source, a missing file or version, or a window the desktop cannot give: **NOT RUN** with the reason (ctest shows Skipped). A script that names an undeclared module, or says `all`, **fails**.
6. A new plugin version changes no result: the script keeps its version until someone changes the header and the file names in it, and runs it against the new one.
7. Never address a setting by number: `state pluginSetting.<id>.<key>`. A control below the window's foot is not found: `scroll "<label>" <pixels>` to it, or `tabto "<label>" <max>`.
8. `ctest -R slint_drive_declarations` checks every script against rules 4 and 7 without opening a window; `-R slint_drive_rule_` proves rule 5.
