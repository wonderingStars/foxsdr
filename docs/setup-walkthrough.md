# Plugin setup walkthrough: survey and design (2026-11-30, written before the code)

Owner's words, 2026-11-30: "we also need to make easy setup walkthough menus for adding lib and ciodens to plugins so we show the user what do you and help then as much as we can".

## 1. Survey: what plugins need from the user

Read on `plugins/line-118b` (2eee7c5), not on `plugins/line` (dae89c9, the base the task names): the public catalogue already serves
dmr-monitor 0.9.3, dab 0.7.2 and python-script 0.1.0, which exist only on the merged line. No plugin file is changed by this work.
Paths below are in the plugins repo.

| Plugin (catalogue id) | What the user must add | How the plugin finds it | What it says when it is missing |
|---|---|---|---|
| `dab` | The **ffmpeg program**, for DAB+ sound only (DAB's MPEG Layer II is built in) | setting `decoder_path` (file or folder), then PATH, then `%ProgramFiles%\ffmpeg`, WinGet packages and Links, `C:\ffmpeg`, Chocolatey (`src/dab/dab_extdec.cpp:433`; setting `src/dab/dab_plugin.cpp:1421`) | "DAB+ sound needs ffmpeg: install it (winget install Gyan.FFmpeg, or ffmpeg.org/download.html), put it on your PATH, or set its path..." (`dab_extdec.cpp:43`, `:337`; panel rows `dab_plugin.cpp:1179`) |
| `dab` (optional second route) | **FFmpeg shared libraries** `avcodec-NN.dll` + `avutil-NN.dll`, 64-bit | setting `aac_library` (folder) only (`dab_plugin.cpp:1456`; `src/avbridge/avcodec_bridge.cpp:151` picks the names) | "AAC audio needs the FFmpeg libraries (avcodec and avutil, a shared LGPL build): put them in the plugin's folder or name the folder in the settings" (`avcodec_bridge.cpp:312`) |
| `drm` | **FFmpeg shared libraries**, for xHE-AAC sound only | the `xhe_library <folder>` line of `%LOCALAPPDATA%\foxsdr\drm\drm.cfg`, a text file, NOT a plugin setting (`src/drm/drm_config.cpp:69-87`, `src/drm/drm_audio.cpp:86`) | "needs a decoder library you add: put its folder in drm.cfg (xhe_library). Nothing is bundled" (`src/drm/drm_decoder.cpp:1107`; the numbered text `src/drm/drm_xhe.cpp:518-523`) |
| `dmr-monitor` | **mbelib**, for half-rate (DMR) voice only, plus a tick box | setting `voice.mbelib-folder`, else the plugin's own folder; names `mbelib.dll`, `libmbe.dll`, `mbe.dll` (`src/dvmon/dvmon_plugin.cpp:161`, `:425`; `src/mbe_voice/mbelib_bridge.cpp:143`) | five short lines and a panel row "mbelib not found" (`src/dvmon/dmr_voice_help.h:49-66`, new in 0.9.2) |
| `freedv-rx` | **Codec 2**, for everything it does | setting `freedv.library` (file or folder), else `codec2.dll` beside the plugin (`src/freedv/freedv_plugin.cpp:457`, `:648`; `src/mbe_voice/codec2_bridge.cpp:164`) | "FreeDV needs the Codec 2 library, which you add yourself: put codec2.dll next to this plugin or give its path in the settings." (`freedv_plugin.cpp:283`). No download page, no steps |
| `python-script`, `python-script-audio` | **Python 3.10+, 64-bit** | setting `python.home`, else the PEP 514 registry keys and the python.org install folders; needs `python3.dll`, `python3NN.dll` and `Lib\` (`src/pyscript/pyscript_python.cpp:116`) | the fullest one today: Needed / Where / How, a Check again row and `request_open_url` (`pyscript_python.cpp:486`, `pyscript_plugin.cpp:158`). The only plugin that uses the host's open-page call |
| `iboc-radio` | The **nrsc5 program** (GPL-3.0-or-later) | setting `nrsc5_path`, PATH, Downloads, Desktop, `%ProgramFiles%\nrsc5`, others (`src/iboc/iboc_bridge.cpp:113`, `:232`) | "nrsc5 was not found. Looked at: ..." (`iboc_bridge.cpp:1343`) |
| `propagation-tools` (optional) | An installed **VOACAP** (ITS HFWIN32). Without it the built-in engines are used | setting `voacap_path`, else `itshfbc` under Program Files, the drive root, the plugin's data folder, then PATH; needs `run\`, `antennas\`, `bin_win\voacapw.exe` (`src/propagation/prop_voacap_ext.cpp:445`; setting `propagation_plugin.cpp:370`) | numbered text in the panel (`prop_voacap_ext.cpp:536`) |
| `companion-*` (19) | The companion **program** (fitted by the Plugin store) and, for all but `packet`, the **Visual C++ runtime** | setting `helper_folder`, the plugin folder, its `helpers` folder (`src/helper_host/helper_bridge.cpp:911`) | "not installed - ... is installed from the Plugin store" (`helper_bridge.cpp:1023`); "Needed: the Microsoft Visual C++ runtime" rows, shown only AFTER the program has failed with 0xC0000135 (`helper_bridge.cpp:1806-1811`) |
| `screen-recorder` | **Windows Media Foundation** (absent on Windows N editions) | loads `mfplat.dll` and `mfreadwrite.dll` (`src/screenrec/screenrec_engine.cpp:536`) | "Media Foundation is not installed" (`:538`). Nothing about what to do |

Looked at and NOT given a walkthrough, with the reason:

- `effect-chain`: loads effect modules the user chooses. They are the user's own content, not something it needs.
- `m17-decoder`: says voice is not decoded; it loads no library (`src/m17/m17_plugin.cpp:11`).
- `tetra-decoder`: no speech codec, and no user-added route exists (`src/tetra/tetra_plugin.cpp:115`). A walkthrough would suggest one.
- `p25-trunk`: needs nothing of its own.
- `helper-bridge`: not in the catalogue.
- Radios (vendor drivers, SoapySDR modules): the engine already lists them (`src/source/needed_library.cpp`, Settings > Needed libraries).

### What is wrong today

1. Nine different ways of saying it, from five numbered steps to one sentence with no next step.
2. No shared "needed library" component was ever built (also found by lane P17, H4). The host calls `request_open_url` and
   `request_open_library_folder` exist since wire-c; only `python-script` uses one.
3. A request raised that way appears under Settings > Needed libraries, away from the plugin.
4. **Codec 2 name trap:** the project's README says its Windows build makes `libcodec2.dll`; `freedv-rx` looks for `codec2.dll`.
   A user who follows both is told the library is missing. Naming the FILE in the setting works.
5. "Not found" is the only failure most of them can explain. A 32-bit file, a saved web page or a wrong DLL mostly reads "would not load".

## 2. Sources, opened 2026-11-30

| Item | Page opened | What it says that the walkthrough relies on |
|---|---|---|
| mbelib | github.com/szechyjs/mbelib and its COPYRIGHT file | ISC-style permission text; no release files; README gives Linux build steps only; patent notice |
| Codec 2 | github.com/drowe67/codec2; COPYING by `gh api` (LGPL-2.1) | no release files; README cross-compiles for Windows with MinGW and says this makes `libcodec2.dll` |
| FFmpeg | ffmpeg.org/download.html and gyan.dev/ffmpeg/builds | FFmpeg publishes source only and links gyan.dev and BtbN builds; gyan offers "release full shared" (`ffmpeg-release-full-shared.7z`), 64-bit, GPLv3 |
| Python | python.org/downloads/windows | "Windows installer (64-bit)" and the Python install manager |
| Visual C++ runtime | learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist | x64 permalink `https://aka.ms/vc14/vc_redist.x64.exe` |
| nrsc5 | github.com/theori-io/nrsc5; LICENSE by `gh api` (GPL-3.0-or-later) | no release files; README builds it with MSYS2 or cross-compiles; copy `nrsc5.exe` and its DLLs together |
| VOACAP | its.ntia.gov/software/high-frequency/windows-32-bit-hf-propagation-models/ | HFWIN32 download (zip), free, Tarma installer, do not install on a compressed NTFS file system |
| Media Feature Pack | support.microsoft.com "Media Feature Pack list for Windows N editions" | Windows 10 N and 11 N: add it as an Optional Feature |

UNVERIFIED, and therefore not shown to users: the winget id `Gyan.FFmpeg` that the DAB panel prints (gyan's page lists other
winget lines); whether Python fitted by the new Python install manager is found by `python-script`; a Windows build of mbelib
(P12 read its CMakeLists; nobody ran it); a ready-made Windows Codec 2, mbelib or nrsc5 from anyone.

Nothing was downloaded or installed. No GPL source file was opened (nrsc5: licence and README only).

## 3. Design

### 3.1 Does it need a plugin ABI or engine change? NO.

- **Plugin ABI:** none. No plugin is rebuilt, so the walkthrough works for the modules already in the catalogue.
- **Engine:** none. No new command, fact or setting. The window already knows each module's file and folder and its settings
  form, saves a setting through the existing `FOXAPP_OP_PLUGIN_SETTING_EDIT` (the engine validates it), opens pages and folders
  itself, and has the system file dialog.
- **New code:** one pure module (`src/core/plugin_setup.{hpp,cpp}`: the table and the checks, no window, no engine) and the
  window's side (`src/slint/setup_logic.*`, `setup_publish.*`, `ui/setup_guide.slint`) with small hooks.

**The price:** the table repeats each plugin's lookup rules. If a plugin changes where it looks, the table is wrong until the
next program release. Each row names the plugin source line it copies. The lasting fix is a table each plugin declares itself;
that is a plugin ABI addition and is NOT built here.

### 3.2 One walkthrough, four steps

Opened for one plugin. Where a plugin has two or three needs, step 1 lists them with their state and the user picks one.

1. **What is needed.** The name, the exact file names, 64-bit or not, minimum version; what works once it is there; what
   still works without it; the licence; "FoxSDR does not include or supply it"; the patent note where the project has one.
2. **Where to get it.** The publisher, the official address as text, "Open the download page". Where the project publishes no
   ready-made Windows file, the page says so plainly.
3. **Put it in place.** Numbered steps written for this item; the folder, with "Open that folder"; "Choose the file..." (or
   folder, by choosing a file in it); a tick the plugin also needs (DMR voice), turned on by one key.
4. **Check.** "Check again". PASS or FAIL, one plain sentence saying why, and where FoxSDR looked.

Back, Next and Close are at the foot. Nothing opens, is saved or changes without a press.

### 3.3 The check

It READS file headers and export names. It loads nothing and runs nothing, and the pass sentence says so: the plugin loads the
file when it runs. (A load test would run unknown code inside FoxSDR.)

| Result | Meaning | Example sentence |
|---|---|---|
| ready | found where the plugin looks, right kind | "Found mbelib.dll. It is a 64-bit library with the functions DMR Monitor needs." |
| not found | nowhere the plugin looks | "Not found: FoxSDR looked for mbelib.dll, libmbe.dll or mbe.dll in the plugin's folder." |
| wrong place | not where the plugin looks, but in Downloads, Desktop or the plugin's library folder | "It is in your Downloads folder, but DMR Monitor does not look there." |
| 32-bit / wrong processor | cannot be loaded into 64-bit FoxSDR | "mbe.dll is a 32-bit file. FoxSDR needs the 64-bit one." |
| wrong file | not a Windows library or program (a saved web page, a cut-off download, a program where a library is needed) | |
| wrong file or version | a library, but it lacks functions the plugin calls | "It does not offer mbe_processAmbe2450Data. It is another library or a different version." |
| wrong version | Python older than 3.10; half an FFmpeg pair | |
| wrong name | a good file the plugin would not find by that name | |

"Choose the file..." checks the chosen file FIRST. Only a pass writes the plugin's setting; a fail writes nothing and says why.
Nothing is copied or moved. A module that has no such setting (an older version) says so.

Programs that run beside FoxSDR (ffmpeg, nrsc5, VOACAP) may be 32-bit; only libraries loaded into FoxSDR must be 64-bit.

DRM keeps its folder in `drm.cfg`. FoxSDR does not edit a plugin's own file: step 3 shows the exact line to add with an "Open that
folder" key, and the check reads `drm.cfg`.

### 3.4 Where it is opened

1. The plugin's own panel page: a "Set up what it needs" key above the table (where "DAB+ sound needs ffmpeg" is read).
2. The plugin's page under Fitted modules: the same key.
3. Settings > Needed libraries: "Plugin setup", one key per fitted plugin that has a guide.

### 3.5 Rules held

- Nothing is downloaded, installed, bundled, copied or run. Only pages in the built-in table can be opened, only on a press.
- The Visual C++ row opens Microsoft's page, not the direct installer link.
- No patent work-round. Patent wording only repeats that the project's own page warns of patents.
- Voice for DMR is unencrypted traffic only (the plugin's own rule, unchanged; the walkthrough says so).
- Paths appear on screen only: never in the log, a report or the usage message.
- Library ids match `links-worker/registry/libraries.json` (`mbelib`, `codec2`, `ffmpeg`, `vc-runtime-x64`). That registry still
  marks these four "unverified" with no address; section 2 gives the addresses to add. The window has no registry client yet,
  so the addresses are built in.
- The IBOC plugin has its own "Download nrsc5" key. The walkthrough does not mention or use it (see the report).

## 4. The checklist: every plugin, and its guide (added the same day)

The owner, 2026-11-30, relayed by lane E10 (typed in that lane's thread): "each plugin that needs to be setup should have a step by step guide to setting it".

Every catalogue id on `plugins/line-118b` was classed from its settings table, its own "missing" messages and its README (a read-only helper
did the first pass; every setting key used by a guide was then checked against the plugin's source by search).

- **Needs setup** (does nothing, or not its main job, until something is added, filled in or connected): has a guide.
- **Optional extra**: the main job works untouched. NO guide is written for the extra; each is set in the plugin's own settings. This is the open part.
- **Nothing to set up**: tuning or pressing a preset is not setup.

### 4.1 Needs software or files: guide written (sections 1 to 3)

`dab`, `drm`, `dmr-monitor`, `freedv-rx`, `python-script`, `python-script-audio`, `iboc-radio`, `screen-recorder`, `propagation-tools` (optional VOACAP),
and the 19 `companion-*` plugins.

### 4.2 Needs setting up: the 20 found

| Plugin | Guide | How it is checked |
|---|---|---|
| call-uploader | written | settings filled, folder exists; the API key is a password: never shown or checked |
| clip-uploader | written | settings filled, folder exists |
| dx-spots | written | master tick; cluster boxes only while the cluster tick is on |
| effect-chain | written | folder exists, stage list filled (whether each effect loads is on the plugin's panel) |
| event-outputs | written | one output on and its boxes filled; a mail rule names something; passwords not checked |
| falcon9-legacy | written | not checkable here (needs an old recording) |
| freq-counter | written | counter tick |
| helper-bridge | NOT written | it is not in the catalogue; each companion has its own guide |
| metar | written | tick, and airport codes or the nearest tick |
| operator-log | written | log or NMEA tick |
| packet-tnc | written, receive only | not checkable here (the client program connects to it) |
| per-tester | written | not checkable here (needs a test transmitter) |
| radio-email | written | callsign; the password is never shown or checked |
| rf-measurements | written | measure tick |
| rig-link | written | one source on; FLRig's port while FLRig is on; the tune permission is a step, not checked |
| satellites | written | satellite.cfg has an uncommented observer line of three numbers; the position is never repeated |
| sid-monitor | written | carriers and tick |
| station-labels | written | not checkable here (the download is a key on its panel) |
| tait-ccdi | written | source filled (whether the port opens is on its panel) |
| touchstone-viewer | written | file named and exists |

Transmit setup (packet-tnc) is left out of its guide: this lane edits nothing about transmit.

### 4.3 Optional extra only: NO guide written (46)

| Plugin | The optional extra that has setup |
|---|---|
| acars-decoder | extra outputs and filters |
| adsb-decoder | extra outputs, alerts and lists |
| aircraft-info | online and offline data choices |
| airports-navaids | data folder choices (environment variables) |
| ais-decoder | extra outputs and own-ship check |
| antenna-calculators | typed figures |
| aprs-decoder | the APRS-IS internet link |
| apt-decoder | picture options |
| ble-advertising | zones, alerts and position display |
| cw-decoder | skimmer options and lists |
| demod-analyzer | analysing a recorded file |
| dvb-receiver | DVB-S and DVB-S2 need a symbol rate in dvb.cfg |
| eas-decoder | area filter, county names file, logs |
| ert-decoder | network and CSV outputs, filters |
| flex-decoder | CAPCODE filter and outputs |
| fox-hunt | the attenuator key needs a permission |
| ft8-decoder | reporting to PSK Reporter and related uploads |
| goes | saving pictures; the dish and amplifier are hardware |
| gsc-decoder | known word values |
| hfdl-decoder | extra outputs |
| hostapi-example | developer example; its keys ask for permissions |
| ils-meter | glide-path mode |
| lora-monitor | a whitening sequence of the user's own |
| lrpt-decoder | saving pictures |
| meteor-ping | another carrier, saving files |
| navtex-dsc-decoder | alerts and name files |
| nearby-signal-catch | tune and sweep modes need a permission |
| openmaptiles-basemap | another map source |
| p25-trunk | following calls needs the tune permission |
| pocsag-decoder | watch list and logs |
| radio-astronomy | position, pointing and rotator |
| radiosonde-decoder | logs and network output (environment variables) |
| selcal-decoder | a registry file |
| short-range-frames | protocol choice and EnOcean profile |
| signal-identifier | recorded files and extra tables |
| solar-system-view | your locator |
| sstv-decoder | saving pictures, decoding a file |
| stdc-decoder | Aero bit rate, logs, alerts |
| survey-engine | band limits in survey.cfg; sweeping needs a permission |
| twotone-decoder | your tone sets, recording |
| vdl2-decoder | network and file outputs |
| vor-decoder | the ident check and scanning |
| weather-decoder | tick boxes for extra decoders and band hopping |
| wefax-decoder | saving charts |
| wmbus-decoder | meter keys and outputs |
| workbench | your own band list |

### 4.4 Nothing to set up (29)

`ale-decoder`, `analogue-tv`, `ccir-selcall`, `clipfsk-decoder`, `cquam-stereo`, `dgps-decoder`, `dtmf-decoder`, `epirb-decoder`, `feld-hell`,
`fmsfsk-decoder`, `fpv-detector`, `gsm-broadcast`, `hf-keyboard-modes`, `hfarq-decoder`, `hrpt-decoder`, `loran-c` (files and generated signals only),
`lte-cell-search`, `m17-decoder` (no voice, no library), `mpt1327-monitor`, `radar-sweep`, `rade-decoder` (never decodes: it has no engine, and no setup
changes that), `rtty-decoder`, `synop-decoder`, `tetra-decoder` (no voice, no user-added route), `timesig-decoder`, `uat-978`, `uk-cb-channels`,
`voice-inversion-detector`, `wifi-occupancy`.

### 4.5 What a "settings" guide does

Step 1 says what the plugin does once set up and what leaves the PC. Step 2 is what to have ready (no web address: none of these plugins' outside pages was
opened). Step 3 shows the numbered steps with the plugin's own boxes and ticks, saved straight into its settings through the same edit the settings
form uses. Step 4 says PASS when what it needs is filled in (and says that this does not prove it works), FAIL with the names of what is missing, or NOT
CHECKED where FoxSDR has nothing to look at.

## 5. What is built, tested, and not tested

Code: `src/core/plugin_setup.{hpp,cpp}` and `plugin_setup_guides.inc` (the table and the checks), `src/slint/setup_logic.*`,
`setup_publish.*`, `ui/setup_guide.slint`, with small hooks in `main.cpp`, `main.slint`, `pages.slint`, `kit_publish.*` and
`lanel_publish.*`.

Tests: `tests/test_plugin_setup.cpp` (the checks over a fabricated machine and hand-built Windows images; one real system DLL for the
export reader), `src/slint/tests/test_slint_setup_logic.cpp` (the steps), and five scripts of the real program,
`src/slint/tests/drive/setup-walkthrough*.txt`, with published modules from the public catalogue on a scratch profile at volume 0. The
scripts SKIP where the plugin folder does not hold those modules.

NOT tested:

- No real mbelib, Codec 2, FFmpeg shared build, nrsc5 or VOACAP was used: a PASS for them has only been seen on hand-built images.
- No plugin was shown to WORK after a walkthrough. A PASS means the file or settings are where the plugin looks, not that it decodes.
- The key above a plugin's panel page has no scripted run (the module-page key and the Needed-libraries list have).
- The system file dialog itself (a scripted run uses a stand-in path), and a page or folder actually opening.
- There are 47 guides (9 software, 19 companion, 19 settings). The real program's scripts opened only DMR Monitor, DAB, Screen Recorder
  and SID monitor, and listed FreeDV. The other 42 were drawn only by the unit test; the settings keys and labels in them were checked
  against the plugins' source by search. The file names and search places of the software guides were copied from source by reading it.
- Linux: no guide is offered there.
