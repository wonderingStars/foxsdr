; FoxSDR (cascade) Windows installer (Inno Setup 6).
;
; Builds a self-contained setup.exe: cascade.exe + SoapySDR.dll (the hardware
; ABI boundary — the ONLY runtime DLL the build produces, enforced below; with the
; default SlintIsApp=1 the Slint window foxsdr-slint.exe + its slint_cpp.dll are the
; application and cascade.exe stays as the Legacy window, see SlintIsApp below) plus
; app-local MSVC runtime DLLs (msvcp140/vcruntime140/vcruntime140_1, sourced
; from the VS Redist folder — mirrors mayhem-b200's app-local-CRT approach; the
; UCRT is inbox on Windows 10+). Hardware vendor modules (SoapyUHD etc.) are
; deliberately NOT bundled — see POSTINSTALL.txt; the app runs with zero
; hardware (signal generator + IQ file playback).
;
; Compile:  "%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" installer\cascade.iss
;   (or "C:\Program Files (x86)\Inno Setup 6\ISCC.exe" on a machine-wide install)
; Override the VC CRT source dir if your VS version differs:
;   ISCC.exe /DVcCrtDir="<...>\VC\Redist\MSVC\<ver>\x64\Microsoft.VC143.CRT" installer\cascade.iss
;
; SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#define AppName "FoxSDR"
; The product's identity across every version and both install scopes. It is
; the AppId below AND the registry key the [Code] section looks for in the
; other hive, so it is written once here rather than twice.
;
; OVERRIDABLE FOR ONE REASON ONLY: a test build that must not be able to touch
; the real product's registration. The data cleaner below deletes a user's
; whole FoxSDR profile, and the only honest way to test that is to install and
; uninstall a REAL setup.exe - which, with the product's own AppId, would find
; the machine's actual FoxSDR in the other hive and silently uninstall it
; (PrepareToInstall does exactly that, by design). A test build passes its own
; GUID, so it is a different product to Windows and to this script.
#ifndef AppGuid
  #define AppGuid "B3D4A7E2-6C51-4F8B-9A0D-2E7F5C8B1A64"
#endif
; TEST BUILDS ONLY (tests/test_installer_cleaninstall.ps1 passes /DTestSuffix=<id>): a
; test install writes the foxsdr: protocol key to HKCU and a Desktop shortcut, both
; of which a real FoxSDR also owns; the suffix renames both so a test can neither
; overwrite nor delete the real registration or the real shortcut. Without it (every
; release build) the names are exactly "foxsdr" and "FoxSDR" as before.
#ifdef TestSuffix
  #define ProtoKey "foxsdr-" + TestSuffix
  #define ShortcutName AppName + "-" + TestSuffix
#else
  #define ProtoKey "foxsdr"
  #define ShortcutName AppName
#endif
; Overridable so a nightly can be stamped with its own version:
;   ISCC.exe /DAppVersion="0.56.0-nightly.20260819.58fe5a3" installer\cascade.iss
; tools/build-nightly.ps1 does exactly that, and passes the SAME string to
; CMake as CASCADE_VERSION_STRING so the binary agrees with its installer.
#ifndef AppVersion
  ; NOT a literal. The version lives in CMakeLists.txt and CMake writes it into
  ; generated-version.iss at configure time, so the installer cannot be stamped
  ; with a different number from the binary it packages.
  ;
  ; It was a literal until it drifted: the project moved to 0.57.0 and this file
  ; still said 0.56.0, so a build of the new code produced an installer named
  ; after the old release - the same class of mistake as the checksum the
  ; website published for a file it was not serving.
  #include "generated-version.iss"
#endif
#define AppPublisher "Steven Fox"
; THE INSTALL-OUTCOME REPORT (owner decision 15; installer/install-report.iss) IS OFF. Remove the semicolon in front of the next line only when the Worker accepts
; the kind "install_outcome" (docs/multi-radio-records/engine-e1.md, CONTRACT ISSUES). With it off, nothing of that file is compiled into the setup program.
;#define ReportInstallOutcome
#define ReportInstallUrl "https://telemetry.foxsdr.com/"
; SlintIsApp: WHICH WINDOW IS THE APPLICATION (docs/engine-stage4.md 6.36-6.38; the port session's decision of
; 2026-11-03). DEFAULT ON: the Slint window foxsdr-slint.exe (built by CASCADE_BUILD_SLINT into
; build\src\slint\Release, with its runtime slint_cpp.dll beside it) is what the Start-menu entry, the desktop
; icon, the Add/Remove Programs icon, the foxsdr: protocol handler and the run-after-install entry start.
; cascade.exe (the ImGui window) is STILL INSTALLED beside it, with one secondary Start-menu entry, "FoxSDR
; (Classic)", because the store, bookmarks, scanner, airband and recorder pages are not ported yet.
; Both exes are in {app}, so ONE {app}\plugins folder serves both (each looks for plugins\ beside itself).
; To build the classic installer (cascade.exe the application, no Slint files, nothing else changed):
;   ISCC.exe /DSlintIsApp=0 installer\cascade.iss
#ifndef SlintIsApp
  #define SlintIsApp "1"
#endif
; ISPP hands a /D value over as text, and the text "0" is TRUE in a bare #if, so the switch is compared as a string:
; SlintOn is 1 unless SlintIsApp is exactly 0 (every other value, including /DSlintIsApp=1, leaves it on).
#define SlintOn (("" + SlintIsApp) != "0")
#if SlintOn
  #define AppExe "foxsdr-slint.exe"
#else
  #define AppExe "cascade.exe"
#endif
; Install-dir leaf avoids '+' (some tools mishandle it in paths); display name keeps it.
#define InstallLeaf "FoxSDR"
; Overridable so a nightly can be packaged from its own build tree. That tree
; is kept separate from the release one deliberately: the reported version is a
; compile definition, and a shared build directory would let a stale object
; leave a release binary calling itself a nightly.
#ifndef BuildDir
  #define BuildDir AddBackslash(SourcePath) + "..\build\Release"
#endif
#if SlintOn
  ; Where the Slint build leaves its two files. Overridable like BuildDir.
  #ifndef SlintDir
    #define SlintDir AddBackslash(SourcePath) + "..\build\src\slint\Release"
  #endif
#endif
#ifndef VcCrtDir
  #define VcCrtDir "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Redist\MSVC\14.44.35112\x64\Microsoft.VC143.CRT"
#endif

; ---------------------------------------------------------------------------
; Compile-time payload contract checks — fail loudly, never ship silently.
; The build's runtime payload is cascade.exe + SoapySDR.dll ONLY (everything
; else is statically linked), plus the software renderer's two files in its own
; softgl\ folder (checked below). If another *.dll ever appears in
; build\Release, the compile aborts so the new DLL is added here DELIBERATELY or
; removed.
; ---------------------------------------------------------------------------
#if !FileExists(BuildDir + "\cascade.exe")
  #pragma error "cascade.exe not found in build\Release — build the Release configuration first (see README.md)"
#endif
#if !FileExists(VcCrtDir + "\msvcp140.dll")
  #pragma error "VC CRT redist dir not found: " + VcCrtDir + " — pass /DVcCrtDir=<...\Microsoft.VC143.CRT>"
#endif
#define DllCount 0
#define FindHandle
#define FindResult
#sub CheckRuntimeDll
  #define DllName FindGetFileName(FindHandle)
  #if SlintOn
    ; With the Slint window as the application the contract admits ONE more runtime DLL, slint_cpp.dll.
    #if LowerCase(DllName) != "soapysdr.dll" && LowerCase(DllName) != "slint_cpp.dll"
      #pragma error "Unexpected runtime DLL in build\Release: " + DllName + " — payload contract is cascade.exe + SoapySDR.dll (+ slint_cpp.dll with SlintIsApp) only; update installer\cascade.iss deliberately"
    #endif
  #else
    #if LowerCase(DllName) != "soapysdr.dll"
      #pragma error "Unexpected runtime DLL in build\Release: " + DllName + " — payload contract is cascade.exe + SoapySDR.dll only; update installer\cascade.iss deliberately"
    #endif
  #endif
  #expr DllCount = DllCount + 1
#endsub
#for {FindHandle = FindResult = FindFirst(BuildDir + "\*.dll", 0); FindResult; FindResult = FindNext(FindHandle)} CheckRuntimeDll
#if FindHandle
  #expr FindClose(FindHandle)
#endif
#if DllCount == 0
  #pragma error "SoapySDR.dll not found in build\Release — the build is incomplete"
#endif
; The software OpenGL renderer (0.99.90, third_party/softgl/README.md): exactly two
; files in build\Release\softgl, staged by the build (CASCADE_SOFTGL) after their
; hashes were checked against third_party/softgl/PINNED.txt. A build configured
; without it runs only where there is an OpenGL driver, and is not packaged.
#if !FileExists(BuildDir + "\softgl\opengl32.dll") || !FileExists(BuildDir + "\softgl\libgallium_wgl.dll")
  #pragma error "softgl\opengl32.dll and softgl\libgallium_wgl.dll not found in build\Release — configure with CASCADE_SOFTGL=ON (the default) and build again"
#endif
#sub CheckSoftglDll
  #define SoftglName LowerCase(FindGetFileName(FindHandle))
  #if SoftglName != "opengl32.dll" && SoftglName != "libgallium_wgl.dll"
    #pragma error "Unexpected file in build\Release\softgl: " + SoftglName + " — the software renderer is exactly opengl32.dll + libgallium_wgl.dll"
  #endif
#endsub
#for {FindHandle = FindResult = FindFirst(BuildDir + "\softgl\*", 0); FindResult; FindResult = FindNext(FindHandle)} CheckSoftglDll
#if FindHandle
  #expr FindClose(FindHandle)
#endif
; The Slint window (SlintIsApp): foxsdr-slint.exe and its runtime slint_cpp.dll, built by CASCADE_BUILD_SLINT into
; build\src\slint\Release (NOT build\Release; only these two files are taken from there - that folder also holds the
; test programs and a SoapySDR.dll copy for them). Their other imports are Windows itself, SoapySDR.dll and the VC
; runtime, which this script already stages.
#if SlintOn
  #if !FileExists(SlintDir + "\foxsdr-slint.exe") || !FileExists(SlintDir + "\slint_cpp.dll")
    #pragma error "foxsdr-slint.exe and slint_cpp.dll not found in " + SlintDir + " — configure with CASCADE_BUILD_SLINT=ON and the Slint SDK on CMAKE_PREFIX_PATH and build the foxsdr-slint target, or build the classic installer with /DSlintIsApp=0"
  #endif
#endif

[Setup]
AppId={{{#AppGuid}}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher={#AppPublisher}
DefaultDirName={autopf}\{#InstallLeaf}
DefaultGroupName={#AppName}
DisableProgramGroupPage=auto
LicenseFile=..\LICENSE
InfoAfterFile=POSTINSTALL.txt
OutputDir=Output
OutputBaseFilename=foxsdr-setup-{#AppVersion}
; The setup.exe's own icon (Explorer, the download bar, the UAC prompt) and the
; wizard's title-bar icon. Same .ico the executable embeds via
; resources\icon\foxsdr.rc, so setup and app are visually one product.
SetupIconFile=..\resources\icon\foxsdr.ico
; Add/Remove Programs icon. Resolves to the installed AppExe: cascade.exe and
; foxsdr-slint.exe both embed resources\iconoxsdr.rc as their lowest-numbered
; RT_GROUP_ICON - no separate .ico is installed.
UninstallDisplayIcon={app}\{#AppExe}
UninstallDisplayName={#AppName} {#AppVersion}
WizardStyle=modern
Compression=lzma2/ultra
SolidCompression=yes
; x64 only — the payload is an x64 build.
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Default machine-wide (Program Files); /CURRENTUSER on the command line gives
; an unelevated per-user install ({autopf} then resolves under %LOCALAPPDATA%).
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=commandline
; Windows' VERSIONINFO resource takes a NUMERIC x.y.z[.w] and nothing else, so
; a pre-release version like "0.56.0-nightly.20260819.abc1234" is rejected
; outright. The display version above keeps the full string - that is what the
; user, the About line and any bug report see - while this one carries just the
; numeric part for the file properties dialog. tools/build-nightly.ps1 passes
; it; a release build leaves it equal to AppVersion.
#ifndef AppVersionNumeric
  #define AppVersionNumeric AppVersion
#endif
VersionInfoVersion={#AppVersionNumeric}
; A LOG OF EVERY RUN (0.99.118), in the TEMP folder of the user running Setup: what setup did to a profile can then be read after the fact.
SetupLogging=yes

; THE FIRST-RUN SETUP'S DATA IS MISSING FROM THIS TREE: said at compile time, because the [Files] entry for it is allowed to find nothing (skipifsourcedoesntexist).
#if !DirExists(AddBackslash(SourcePath) + "..\resources\setup")
  #pragma warning "resources\setup not found: this setup program will ship WITHOUT the first-run setup's data files (plugin-bands.json, antenna-reach.json)"
#endif

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"
; NO "DELETE MY DATA" TICK BOX (removed in 0.99.118). The wizard used to offer to delete the settings, plugins, caches and logs first. About one in five
; in-app updates to 0.99.117 came back as a new install, and this was the only thing on the update path that removes both of a user's folders (up to
; 0.99.115 a tick Setup had merely REMEMBERED did it on every later update). Only the explicit /CLEANINSTALL=1 switch asks for a clean install now, and
; even that renames the folders instead of deleting them (see CurStepChanged).

[Files]
; Core payload — the runtime binaries the build produces.
Source: "{#BuildDir}\cascade.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\SoapySDR.dll"; DestDir: "{app}"; Flags: ignoreversion
; The software OpenGL renderer, in a folder of its own: beside cascade.exe its
; opengl32.dll would replace the graphics driver for every start. FoxSDR loads it
; only when the driver cannot be used (src/gui/software_gl.hpp). Both files are
; Mesa's own build (unsigned) and import nothing but Windows itself.
Source: "{#BuildDir}\softgl\opengl32.dll"; DestDir: "{app}\softgl"; Flags: ignoreversion
Source: "{#BuildDir}\softgl\libgallium_wgl.dll"; DestDir: "{app}\softgl"; Flags: ignoreversion
; App-local MSVC runtime (from the VS Redist folder — NEVER from C:\Windows).
; cascade.exe and SoapySDR.dll import exactly these three; the UCRT they also
; need is an OS component on Windows 10+.
Source: "{#VcCrtDir}\msvcp140.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#VcCrtDir}\vcruntime140.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#VcCrtDir}\vcruntime140_1.dll"; DestDir: "{app}"; Flags: ignoreversion
; License + post-install notes (also shown as wizard pages).
Source: "..\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"; Flags: ignoreversion
; Third-party notices ship with the binary because MIT, BSD-3 and Zlib all
; require their copyright and permission notices to accompany distribution --
; a hard condition of the licences, not a courtesy, and one that applies to a
; commercial release exactly as it does to a free one.
Source: "THIRD-PARTY-LICENSES.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "POSTINSTALL.txt"; DestDir: "{app}"; Flags: ignoreversion
; Band plans. BandPlan::defaultDir() looks beside cascade.exe, so these have
; to land in {app}\resources\bandplans or the whole overlay is inert -- which
; is what shipped up to 0.80.0, where the feature existed complete and tested
; and no released build ever carried a single plan file for it to read.
; Authored from public regulatory allocations; INFORMATIONAL, not a licensing
; reference. See src/core/band_plan.hpp for the provenance note.
Source: "..\resources\bandplans\*.json"; DestDir: "{app}\resources\bandplans"; Flags: ignoreversion
; THE FIRST-RUN SETUP'S DATA (0.99.121): plugin-bands.json and antenna-reach.json, which the setup window reads to judge which plugins fit the radio and the
; antennas the user ticks. SetupData::defaultDir() is <program folder>\resources\setup, exactly like resources\bandplans above, so they land in {app}\resources\setup.
; skipifsourcedoesntexist (Inno Setup help, [Files] section: "silently skip over the entry if the source file does not exist, instead of displaying an error
; message") keeps a build of a tree that has no resources\setup folder from failing; the #pragma warning just before [Languages] says so loudly at compile
; time instead, because a release without these two files would show a setup that cannot judge plugins.
Source: "..\resources\setup\*.json"; DestDir: "{app}\resources\setup"; Flags: ignoreversion skipifsourcedoesntexist
; THE SLINT WINDOW AS THE APPLICATION (SlintIsApp, on by default; see the header): foxsdr-slint.exe and its runtime
; slint_cpp.dll sit in {app} beside cascade.exe, SoapySDR.dll and the VC runtime. Both exes look for plugins\ beside
; themselves, so {app}\plugins serves both (this script stages no plugins; user-installed ones land there).
#if SlintOn
Source: "{#SlintDir}\foxsdr-slint.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SlintDir}\slint_cpp.dll"; DestDir: "{app}"; Flags: ignoreversion
#endif

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; Comment: "Start {#AppName}"
Name: "{group}\Hardware setup notes"; Filename: "{app}\POSTINSTALL.txt"
#if SlintOn
Name: "{group}\{#AppName} (Classic)"; Filename: "{app}\cascade.exe"; WorkingDir: "{app}"; Comment: "Start the Classic {#AppName} window (the store, bookmarks, scanner, airband and recorder pages)"
#endif
Name: "{group}\Uninstall {#AppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#ShortcutName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; Comment: "Start {#AppName}"; Tasks: desktopicon

[Registry]
; THE foxsdr: PROTOCOL - the beta-tester portal's "Link FoxSDR" button opens
; foxsdr://beta?t=<token>, and this is what makes Windows hand that URL to
; cascade.exe (see core/tester_link.hpp's parseBetaLinkUrl and main.cpp's
; activation handling). Nothing registered a protocol before this
; (AppxManifest.xml's own "NO FILE TYPE ASSOCIATION AND NO PROTOCOL" comment,
; and this file had no [Registry] section at all - PORTAL-LINK-VERDICT.md's
; own citations, now out of date).
;
; Root: HKA (verified against jrsoftware.org's [Registry] documentation
; before use, per PORTAL-LINK-VERDICT.md finding 7's instruction to check
; rather than assume): HKA resolves to HKLM for an admin ("machine-wide")
; install and to HKCU for a /CURRENTUSER ("per-user") install - exactly the
; scope this installer actually used, rather than HKCU unconditionally,
; which would register the handler for the ADMIN ACCOUNT that approved the
; UAC prompt on a machine-wide install rather than the account that actually
; uses the machine day to day (finding 7's own example).
;
; uninsdeletekey on the top key removes the whole "foxsdr" subtree on
; uninstall, the same way every other [Registry] entry in this codebase would
; clean up after itself, if this were not the first one.
Root: HKA; Subkey: "Software\Classes\{#ProtoKey}"; ValueType: string; ValueName: ""; ValueData: "URL:FoxSDR Beta Link"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\{#ProtoKey}"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""
Root: HKA; Subkey: "Software\Classes\{#ProtoKey}\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\{#AppExe}"" ""%1"""

[Run]
; THE PROGRAM STARTS AS THE USER WHO LAUNCHED SETUP, NEVER AS THE ELEVATED ACCOUNT (0.99.121). This installer is elevated (PrivilegesRequired=admin) and the
; first-run setup runs INSIDE the program, on a new profile; a setup that ran elevated would put the user's plugins into Program Files (PluginHost::defaultPluginDir
; picks the program folder when it is writable), so the program must start with ordinary rights. runasoriginaluser (Inno Setup help, [Run] section): "the spawned
; process will execute with the (normally non-elevated) credentials of the user that started Setup initially (i.e., the "pre-UAC dialog" credentials). This is the
; default behavior when the postinstall flag is used." It is written out so the script says what it relies on. The same help names the limit: started by
; right-click "Run as administrator", or from an already-elevated process, the flag "will have no effect" (Setup never had the original credentials); the program's
; own setup then finds itself elevated and stops before writing anything (src/core/setup_flow.cpp checkRunIdentity). skipifsilent stays: a silent install starts nothing.
; NOTHING HERE IS REMEMBERED: no task, no check, no parameter (the program alone decides whether setup shows, from the profile it finds), so an update over an
; existing profile starts the program exactly as it always did. tests/test_installer_setup_start.cpp holds all of this.
Filename: "{app}\{#AppExe}"; Description: "Launch {#AppName} now"; WorkingDir: "{app}"; Flags: postinstall nowait skipifsilent runasoriginaluser

[InstallDelete]
; The WebView radar unit shipped as a second program, foxsdr-radar.exe, from
; 0.72.0 to 0.76.0 and was removed in 0.77.0 in favour of the native scope.
; Inno only ever ADDS on an upgrade: a file and a Start Menu key that a newer
; script no longer lists stay exactly where the older installer put them, so
; every upgraded install kept a dead "Radar unit" beside the real one (seen on
; the 0.77.0 upgrade of this machine: the .exe in {app} and the .lnk in the
; group, both dated from the old install). Removed here, at install time,
; before the new files go down.
Type: files; Name: "{app}\foxsdr-radar.exe"
Type: files; Name: "{group}\Radar unit.lnk"
; The classic window's Start-menu entry was "{#AppName} (classic window)" up to 0.99.108 and was "{#AppName} (Legacy)" from 0.99.109 (a change of name only,
; the same cascade.exe). Inno only adds on an upgrade, so the old entry is removed here or it would sit beside the new one.
Type: files; Name: "{group}\{#AppName} (classic window).lnk"
; ...and it is "{#AppName} (Classic)" from 0.99.122: one name for that window everywhere a person reads it.
Type: files; Name: "{group}\{#AppName} (Legacy).lnk"

[UninstallDelete]
; The app never writes into {app} at runtime (config lives under the user
; profile), so nothing to purge beyond what the installer placed. The user's
; profile data is removed by CurUninstallStepChanged below, on a yes/no
; question - not from here, because [UninstallDelete] cannot ask.

[Code]
#ifdef ReportInstallOutcome
#include "install-report.iss"
#endif

// ONE FoxSDR PER MACHINE, WHICHEVER SCOPE IT WAS INSTALLED IN.
//
// Inno keys an upgrade on AppId within ONE registry hive: a machine-wide
// install (HKLM, Program Files) and a per-user one (HKCU, %LOCALAPPDATA%)
// never see each other, so a per-user 0.64.0 survived every machine-wide
// upgrade after it - with its own Start Menu folder, also called "FoxSDR",
// merged into the same menu as the current one. The two entries look
// identical, and which version ran depended on which was clicked; the
// application's own log showed 0.64.0 starting between runs of 0.75.0 on the
// same afternoon, and every bug fixed in between came back with it (found
// 2026-09-04). So before installing, the OTHER hive is checked for the same
// AppId, and the install found there is uninstalled silently first. Its own
// uninstaller does the removal, so nothing here has to know what it placed.
//
// The user's data is untouched: config, plugins, logs and caches live under
// the profile, not under either install directory.

function OtherScopeUninstaller(): String;
var
  Root: Integer;
  Key: String;
  Value: String;
begin
  Result := '';
  // The preprocessor pastes the GUID; the braces round it are literal here,
  // because [Code] strings do not expand constants.
  Key := 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{{#AppGuid}}_is1';
  // The hive THIS setup is not writing to.
  if IsAdminInstallMode then
    Root := HKEY_CURRENT_USER
  else
    Root := HKEY_LOCAL_MACHINE;
  if RegQueryStringValue(Root, Key, 'UninstallString', Value) then
    Result := RemoveQuotes(Value)
  else if RegQueryStringValue(Root, 'WOW6432Node\' + Key, 'UninstallString', Value) then
    Result := RemoveQuotes(Value);
end;

// --- THE USER'S OWN DATA, AND THE TWO PLACES IT LIVES -----------------------
//
// Everything FoxSDR keeps about a user is under exactly two roots:
//
//   %APPDATA%\foxsdr        config.json - the settings, bookmarks, the
//                           receiver position, the plugin permissions
//   %LOCALAPPDATA%\FoxSDR   plugins\ (installed plugins and their manifest),
//                           logs\, crashes\, and the caches each plugin keeps
//                           (satellite\, tiles\, aircraft\, surveyengine\)
//
// RECORDINGS ARE NOT IN EITHER, and that is deliberate: they default to
// Documents\SDR-recordings and are the user's captured signals, not the
// program's state. Nothing here touches them, and both prompts say so.
//
// A note on which profile: in an administrative install elevated with a
// DIFFERENT account's credentials, Windows gives Setup that account's
// profile, so these constants resolve to the elevating user's folders rather
// than the ones the program actually used. The uninstaller's prompt therefore
// PRINTS the two paths it is about to delete, so a user in that situation can
// see that they are not theirs and answer No.
//
// The /DATAROOTS= switch exists for the installer's own test: it moves both
// roots under a scratch directory so an end-to-end install-and-uninstall run
// can prove the deletion without a real profile being anywhere near it.

function RoamingDataDir(): String;
var
  Base: String;
begin
  Base := ExpandConstant('{param:dataroots|}');
  if Base <> '' then
    Result := AddBackslash(Base) + 'Roaming\foxsdr'
  else
    Result := ExpandConstant('{userappdata}\foxsdr');
end;

function LocalDataDir(): String;
var
  Base: String;
begin
  Base := ExpandConstant('{param:dataroots|}');
  if Base <> '' then
    Result := AddBackslash(Base) + 'Local\FoxSDR'
  else
    Result := ExpandConstant('{localappdata}\FoxSDR');
end;

// DelTree on a path built from a constant is a loaded gun: if a constant ever
// expands to empty, '{userappdata}\foxsdr' becomes '\foxsdr' and the tree
// removed is not the one intended. So every delete AND every rename goes through
// here, and here refuses anything whose last component is not the exact folder
// name this installer created. A guard that can never fire in normal use is the
// point: it is the one that matters when something else has gone wrong.
function IsDataTree(const Dir: String; const ExpectedLeaf: String): Boolean;
var
  Trimmed: String;
begin
  Result := False;
  if Dir = '' then begin
    Log('Data cleanup: refused an empty path.');
    exit;
  end;
  Trimmed := RemoveBackslashUnlessRoot(Dir);
  if CompareText(ExtractFileName(Trimmed), ExpectedLeaf) <> 0 then begin
    Log('Data cleanup: refused "' + Dir + '" - it does not end in "' + ExpectedLeaf + '".');
    exit;
  end;
  if Length(Trimmed) < 8 then begin
    Log('Data cleanup: refused "' + Dir + '" - too short to be a profile folder.');
    exit;
  end;
  Result := True;
end;

function DataPathsSentence(): String;
begin
  Result := RoamingDataDir() + #13#10 + LocalDataDir();
end;

// ---- UNINSTALL ONLY: the one place data is deleted, and only on the user's answer (or /CLEANDATA=1) ----

function DeleteDataTree(const Dir: String; const ExpectedLeaf: String): Boolean;
var
  Trimmed: String;
begin
  Result := False;
  if not IsDataTree(Dir, ExpectedLeaf) then
    exit;
  Trimmed := RemoveBackslashUnlessRoot(Dir);
  if not DirExists(Trimmed) then begin
    Log('Data cleanup: nothing at "' + Trimmed + '".');
    Result := True;
    exit;
  end;
  Result := DelTree(Trimmed, True, True, True);
  if Result then
    Log('Data cleanup: removed "' + Trimmed + '".')
  else
    Log('Data cleanup: could NOT remove "' + Trimmed + '" (a file may be in use).');
end;

// Both roots, in one place, so the two cannot come to disagree about what "the
// user's data" means.
function RemoveUserData(): Boolean;
var
  RoamingOk: Boolean;
  LocalOk: Boolean;
begin
  RoamingOk := DeleteDataTree(RoamingDataDir(), 'foxsdr');
  LocalOk := DeleteDataTree(LocalDataDir(), 'FoxSDR');
  Result := RoamingOk and LocalOk;
end;

// ---- INSTALL: NOTHING IS DELETED. A clean install RENAMES each folder to a dated one beside it (0.99.118) ----
//
// "<folder>-removed-<yyyymmdd-hhmmss>". The program never looks in such a folder, so it starts clean, and everything the user had is still on
// the disk. A rename that fails (a file open somewhere inside) leaves the folder exactly where it was: there is no fall-back that deletes.

function RemovedName(const Dir: String; const Stamp: String): String;
var
  N: Integer;
begin
  Result := Dir + '-removed-' + Stamp;
  N := 2;
  while (DirExists(Result) or FileExists(Result)) and (N < 100) do begin
    Result := Dir + '-removed-' + Stamp + '-' + IntToStr(N);
    N := N + 1;
  end;
end;

function SetDataTreeAside(const Dir: String; const ExpectedLeaf: String; const Stamp: String): Boolean;
var
  Trimmed, Target: String;
begin
  Result := False;
  if not IsDataTree(Dir, ExpectedLeaf) then
    exit;
  Trimmed := RemoveBackslashUnlessRoot(Dir);
  if not DirExists(Trimmed) then begin
    Log('Clean install: nothing at "' + Trimmed + '".');
    Result := True;
    exit;
  end;
  Target := RemovedName(Trimmed, Stamp);
  Result := RenameFile(Trimmed, Target);
  if Result then
    Log('Clean install: renamed "' + Trimmed + '" to "' + Target + '".')
  else
    Log('Clean install: could NOT rename "' + Trimmed + '" (a file may be in use); it is left where it was.');
end;

function SetUserDataAside(): Boolean;
var
  Stamp: String;
  RoamingOk: Boolean;
  LocalOk: Boolean;
begin
  Stamp := GetDateTimeString('yyyymmdd"-"hhnnss', #0, #0);
  RoamingOk := SetDataTreeAside(RoamingDataDir(), 'foxsdr', Stamp);
  LocalOk := SetDataTreeAside(LocalDataDir(), 'FoxSDR', Stamp);
  Result := RoamingOk and LocalOk;
end;

// A CLEAN INSTALL IS ASKED FOR BY ONE THING ONLY: /CLEANINSTALL=1 on the command line (0.99.118). The application never passes it. No wizard
// page, no remembered choice, no /TASKS or /MERGETASKS can ask for it.
function CleanInstallWanted(): Boolean;
begin
  Result := ExpandConstant('{param:cleaninstall|0}') = '1';
end;

// NEVER LEAVE "cleaninstall" IN THE REMEMBERED TASKS. Up to 0.99.117 the script had a task of that name, and Inno stores the tasks a user chose in
// the uninstall key (value "Inno Setup: Selected Tasks", the value the next install pre-selects from). This script no longer has the task and
// reads no task at all, but an OLDER installer run later (a roll-back to 0.99.115 or before) would wipe on a stored tick, so the name is removed
// from the stored list. The Inno documentation gives the installation order (the Add/Remove Programs entry is created before the uninstaller is
// finalized) and says ssPostInstall comes "just after the actual installation finishes" and ssDone "just before Setup terminates after a
// successful install", but never names this value or says which step first sees it, so the strip is tried at both steps (it changes nothing the
// second time) and the setup log records what each step found.
procedure ForgetCleanTask(const StepName: String);
var
  Key, Tasks, Cleaned: String;
begin
  Key := 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{{#AppGuid}}_is1';
  if not RegQueryStringValue(HKEY_AUTO, Key, 'Inno Setup: Selected Tasks', Tasks) then begin
    Log(StepName + ': no stored task list to clean.');
    exit;
  end;
  Cleaned := ',' + Tasks + ',';
  StringChangeEx(Cleaned, ',cleaninstall,', ',', True);
  if Length(Cleaned) > 0 then
    Cleaned := Copy(Cleaned, 2, Length(Cleaned) - 2);
  if Cleaned = Tasks then
    Log(StepName + ': stored tasks "' + Tasks + '" hold no cleaninstall.')
  else if RegWriteStringValue(HKEY_AUTO, Key, 'Inno Setup: Selected Tasks', Cleaned) then
    Log(StepName + ': stored tasks "' + Tasks + '" cleaned to "' + Cleaned + '".')
  else
    Log(StepName + ': could not rewrite the stored tasks "' + Tasks + '".');
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
#ifdef ReportInstallOutcome
  ReportNoteStep(CurStep);
#endif
  if CurStep = ssPostInstall then
    ForgetCleanTask('ssPostInstall');
  if CurStep = ssDone then
    ForgetCleanTask('ssDone');
  // BEFORE the files go down, so the program never runs once against a
  // half-cleared profile.
  if CurStep <> ssInstall then
    exit;
  if CleanInstallWanted() then begin
    Log('Clean install requested with /CLEANINSTALL=1: renaming the existing FoxSDR data out of the way.');
    if not SetUserDataAside() then
      SuppressibleMsgBox('Some FoxSDR data could not be moved out of the way, most likely because a file is ' +
                         'still open. It has been left where it was and nothing was deleted. The installation ' +
                         'will continue.' + #13#10#13#10 + DataPathsSentence(), mbInformation, MB_OK, IDOK);
  end;
end;

// UNINSTALL. Asked, never assumed: a user removing a version to install
// another one keeps their settings by answering No, and one who is leaving -
// or starting again - answers Yes. An unattended uninstall (/SILENT from a
// script, or the one PrepareToInstall runs to clear the other scope) NEVER
// deletes data unless it is told to with /CLEANDATA, because an upgrade path
// runs exactly that command and must not take a user's plugins with it.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Answer: Integer;
begin
  if CurUninstallStep <> usPostUninstall then
    exit;
  if ExpandConstant('{param:keepdata|0}') = '1' then begin
    Log('Uninstall: /KEEPDATA given; the settings stay.');
    exit;
  end;
  if ExpandConstant('{param:cleandata|0}') = '1' then begin
    Log('Uninstall: /CLEANDATA given; removing the settings without asking.');
    RemoveUserData();
    exit;
  end;
  if UninstallSilent then begin
    Log('Uninstall: silent and no /CLEANDATA; the settings stay.');
    exit;
  end;
  Answer := MsgBox('Also remove your FoxSDR settings and data?' + #13#10#13#10 +
                   DataPathsSentence() + #13#10#13#10 +
                   'That is your configuration, the plugins you installed, the map and ' +
                   'satellite caches, and the logs and crash reports.' + #13#10#13#10 +
                   'Your recordings are NOT touched. Choose No to keep everything for a ' +
                   'future install.', mbConfirmation, MB_YESNO or MB_DEFBUTTON2);
  if Answer = IDYES then begin
    if not RemoveUserData() then
      MsgBox('Some FoxSDR settings could not be removed, most likely because a file is still ' +
             'open. What is left is here:' + #13#10#13#10 + DataPathsSentence(),
             mbInformation, MB_OK);
  end else
    Log('Uninstall: the user chose to keep the settings.');
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Uninstaller: String;
  ResultCode: Integer;
begin
  Result := '';
  Uninstaller := OtherScopeUninstaller();
  if Uninstaller = '' then
    exit;
  Log('Removing the FoxSDR installed in the other scope: ' + Uninstaller);
  // /SILENT keeps its own progress window; /NORESTART because nothing here
  // needs one; /SUPPRESSMSGBOXES so a "still running" prompt cannot stall an
  // unattended install. A failure is logged and does not abort this install:
  // a stale copy is a nuisance, and refusing to install over it would be
  // worse than leaving it.
  if not Exec(Uninstaller, '/SILENT /NORESTART /SUPPRESSMSGBOXES', '', SW_SHOW,
              ewWaitUntilTerminated, ResultCode) then
    Log('The other-scope uninstaller could not be started (error ' +
        IntToStr(ResultCode) + '); continuing.')
  else
    Log('The other-scope uninstaller exited with code ' + IntToStr(ResultCode) + '.');
end;
