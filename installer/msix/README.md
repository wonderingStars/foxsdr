# FoxSDR as an MSIX package

This directory packages FoxSDR as an MSIX so it can be submitted to the
Microsoft Store, where **Microsoft signs the package** and no code-signing
certificate has to be bought.

    installer\msix\
      AppxManifest.xml    the package manifest, as a template
      make-logos.py       renders every Store logo asset from the app's own icon
      build-msix.ps1      stages, indexes, packs, and (for local tests) signs
      owner-local-check.ps1  the owner's own check of an installed test package (section 14.6)
      README.md           this file
      Layout\             generated - the package contents before packing
      Output\             generated - FoxSDR-<ver>-x64.msix

Build it:

    powershell -ExecutionPolicy Bypass -File installer\msix\build-msix.ps1 -Force

Build it and sign it so it can be installed on this machine for testing:

    powershell -ExecutionPolicy Bypass -File installer\msix\build-msix.ps1 -TestSign -Force

Build the one you would actually submit, once the name is reserved:

    powershell -ExecutionPolicy Bypass -File installer\msix\build-msix.ps1 -Force `
        -IdentityName      "<Package/Identity/Name from Partner Center>" `
        -IdentityPublisher "<Package/Identity/Publisher from Partner Center>"

**Citation convention**, as in the research notes this work follows:
learn.microsoft.com pages carry `ms.date` (when written) and `updated_at`
(when last refreshed), and on these pages they differ by years. Both are
given. Anything not verified is labelled as such rather than answered from
memory.

---

## 1. Why MSIX, and what it costs instead

The EXE route needs an Authenticode certificate. The MSIX route does not:

> "Your MSIX and AppX packages don't have to be signed with a certificate
> rooted in a trusted certificate authority when submitting to the Microsoft
> Store. The Microsoft Store will automatically re-sign your MSIX/AppX packages
> with a Microsoft certificate during the publishing process after your app
> passes certification. This means:
> - You don't need to purchase a CA-trusted code signing certificate for
>   MSIX/AppX Store submissions
> - You don't need to provide a .pfx or .cer file from a certificate authority
>   to submit MSIX/AppX packages
> - USB tokens or hardware security modules (HSMs) are not required for
>   MSIX/AppX Store submissions"

— `learn.microsoft.com/windows/apps/publish/publish-your-app/msix/app-package-requirements`
(`ms.date` 2022-10-30, `updated_at` 2026-08-24).

So **the package you submit is unsigned.** `build-msix.ps1` produces exactly
that by default. `-TestSign` exists only so the package can be installed on a
development machine, and a self-signed certificate is worthless for any other
purpose — `.../publish/code-signing-options` (2026-08-29): "self-signed
certificates are not accepted".

What it costs instead is that the product installs, updates and finds its own
files differently from the Inno Setup build. Sections 3 to 6 are that
difference, written down.

---

## 2. What the package contains

Item for item what `installer\cascade.iss` ships, and `build-msix.ps1`
enforces the same payload contract the `.iss` enforces at compile time (only
`SoapySDR.dll` may appear as a runtime DLL beside `cascade.exe`, and `softgl\`
must hold exactly the software renderer's `opengl32.dll` and
`libgallium_wgl.dll`; anything else aborts the build, so a new DLL is added to
both packages deliberately or to neither).

| In the package | From |
|---|---|
| `cascade.exe` | the Release build: the Classic window, the package's entry point (section 14) |
| `foxsdr-slint.exe`, `slint_cpp.dll` | the Slint build folder (`-SlintDir`): the new window, which holds the first-run setup and the Simple view (0.99.121, section 14); the script refuses a package without them |
| `resources\setup\*.json` | the first-run setup's two data files, when the tree has them (section 13 item 1) |
| `SoapySDR.dll` | the Release build — the hardware ABI boundary |
| `msvcp140.dll`, `vcruntime140.dll`, `vcruntime140_1.dll` | the VS Redist folder, never `C:\Windows` |
| `LICENSE.txt` | the repository `LICENSE` (PolyForm Noncommercial 1.0.0) |
| `THIRD-PARTY-LICENSES.txt` | required by the MIT, BSD-3 and Zlib notices |
| `POSTINSTALL.txt` | the hardware setup notes |
| `resources\bandplans\*.json` | nine plans — `BandPlan::defaultDir()` looks beside `cascade.exe` |
| `Assets\*.png` | 84 logo assets, section 7 |
| `AppxManifest.xml`, `resources.pri` | generated |

**No plugins are staged, and that is correct rather than an omission.** The
Inno installer ships none either: decoder modules come from the catalogue, on a
press, into a per-user directory (section 4).

Measured on the 0.96.2 build: 3,397,686 bytes, 107 files.

---

## 3. Where FoxSDR writes, and what a package does to that

### 3.1 The rule for the package directory, which is not in doubt

> | Write inside the package | Not allowed. The package is read-only. | Writes under `C:\Program Files\WindowsApps\<package_full_name>` aren't allowed. |

and

> "After deployment, package files are marked read-only, and are heavily
> locked down by the operating system (OS). Windows prevents apps from
> launching if those files are tampered with."

— `learn.microsoft.com/windows/msix/desktop/desktop-to-uwp-behind-the-scenes`
(`ms.date` 2025-09-09, `updated_at` 2026-01-28).

FoxSDR never writes into its install directory at runtime, so nothing about
the product has to change for this. The one place it *would* have touched the
package directory is the plugin-directory write probe, and that is now skipped
— section 4.

### 3.2 AppData redirection — READ THIS BEFORE ASSUMING IT HAPPENS

It is widely repeated (and was the starting assumption of this work) that a
packaged desktop app's `%APPDATA%` and `%LOCALAPPDATA%` writes are virtualised
into a per-package private location. **The current Microsoft documentation says
that applies only to app-container apps, which FoxSDR is not.**

The same page divides packaged apps two ways. By runtime behaviour:

> - One type includes both WinUI 3 apps … and Desktop Bridge apps (Centennial).
>   Declared with `uap10:RuntimeBehavior="packagedClassicApp"`.

and by trust level:

> - A *full trust* app. Declared with `uap10:TrustLevel="mediumIL"`.
> - An *appContainer* app. Declared with `uap10:TrustLevel="appContainer"`.
>   Runs in a lightweight app container.

and then says what virtualising is and who gets it:

> "But a key goal of an *appContainer* app is to separate app state from system
> state as much as possible… Windows accomplishes that by detecting and
> redirecting certain changes that it makes to the file system and registry at
> runtime (known as *virtualizing*). **We'll call out when a section applies
> only to virtualized apps.**"

Every one of the following sections carries the line "This section applies only
to virtualized apps": *AppData operations on Windows 10, version 1903 and
later*, *AppData operations on OSes earlier than…*, *Working directory, and
application files*, the whole *Registry* section, and *Uninstallation*.

FoxSDR's manifest declares `uap10:TrustLevel="mediumIL"` — it must, because it
opens USB devices with `WinUsb_Initialize`, loads native plugin DLLs, opens
serial ports and `LoadLibrary`s the SDRplay API from outside the package. So
**on the current documentation, FoxSDR's AppData writes are NOT redirected**
and a Store copy reads and writes the same `%APPDATA%\foxsdr\config.json` and
`%LOCALAPPDATA%\FoxSDR` as the installer copy.

**This was not measured** — see section 9 — and it is the single most important
thing to measure before submitting, because two opposite designs follow from
it:

* **If AppData is NOT redirected** (what the documentation says): a user with
  both the Store copy and the website copy shares one config, one plugin
  directory and one log. That is arguably the better outcome — no surprise
  "where did my bookmarks go" — but it means **uninstalling the Store package
  does not remove the user's data**, and the two copies can fight over
  `config.json` if both are open.
* **If AppData IS redirected** (the older, widely-assumed behaviour): the Store
  copy starts with a blank profile, and uninstalling it cleans up. The user
  then has two FoxSDRs that cannot see each other's settings, which needs
  saying in the listing.

The test that settles it is three lines and is written out in section 9.

### 3.3 Where each thing goes

Verified by reading the code, not assumed:

| What | Where | Source | Under a package |
|---|---|---|---|
| Settings, bookmarks, receiver position, plugin permissions | `%APPDATA%\foxsdr\config.json` | `ConfigStore::defaultPath()`, `src/core/config.cpp:153` — `getenv("APPDATA")` | see 3.2 |
| Logs, crash dumps | `%LOCALAPPDATA%\FoxSDR\logs`, `…\crashes` | `diagBaseDir()`, `src/core/diag_log.cpp:63` — `getenv("LOCALAPPDATA")` | see 3.2 |
| Installed plugins and their caches | `%LOCALAPPDATA%\foxsdr\plugins` | `PluginHost::userPluginDir()`, `src/core/plugin_host.cpp:1012` | **always this, now** — section 4 |
| Band plans | `<install dir>\resources\bandplans` | `BandPlan::defaultDir()`, `src/core/band_plan.cpp:79` | read-only inside the package, which is all it needs |
| **Recordings** | `%USERPROFILE%\Documents\SDR-recordings` | `src/gui/app_window.cpp:763` | **not AppData, so not virtualised on any reading of the docs** |

**Documents is not virtualised**, and that is worth stating plainly because the
question was asked directly. The behind-the-scenes page's redirection table
covers `AppData` and the `VFS`-mapped well-known folders (`System32`,
`Program Files`, `Windows`, `ProgramData` and the `System32` sub-trees). The
user's Documents folder is in neither list, and the rule that does cover it is:

> | Write outside the package | Allowed if the user has permissions. |

So a recording written by a packaged FoxSDR lands in the user's real
`Documents\SDR-recordings`, where they expect it, and survives an uninstall.
That is the right behaviour and needs no change.

---

## 4. Store-mode detection in the app

`src/core/package_identity.{hpp,cpp}` asks one question —
`GetCurrentPackageFullName` from `kernel32` (declared in the SDK's
`appmodel.h`; `APPMODEL_ERROR_NO_PACKAGE` is `15700`) — and two behaviours hang
off it.

The API is resolved with `GetProcAddress` rather than linked, so a system
without the app-model exports reports "unpackaged" instead of failing to start.
The mapping from the return code to a decision is a pure function
(`identityFromApiResult`), and an **unknown** code means unpackaged: that is the
answer that cannot break the ordinary installed build, which is every copy in
the world today.

### 4.1 The update check asks the Microsoft Store (0.99.53)

`AppWindow::startUpdateCheck()` consults
`updateCheckDisposition(packaged, userEnabled)`. Unticked asks nobody; an
ordinary install asks foxsdr.com; a **packaged** copy with the box ticked
(`UpdateCheckDisposition::AskStore`) never asks foxsdr.com and instead asks
the Microsoft Store, through `src/core/store_update.{hpp,cpp}`. The log
carries, once per launch:

    update check: running from a Store package - asking the Microsoft Store, not foxsdr.com
    store update: the Store lists <n> update(s)[, at least one mandatory]

**Why not foxsdr.com.** That check downloads `foxsdr-setup-<ver>.exe` and
hands it to the shell. Run from inside a package it would install a *second,
unpackaged* FoxSDR beside the packaged one: two products, two install
directories, two update paths, and - given section 3.2 - possibly one shared
config between them.

**Why ask at all (until 0.99.53 the check simply stood down).** The Store's
own background updating was measured to be slow: several Store installs were
still relaunching on 0.99.26 more than a day after 1.99.44.0 went live, and a
Store user was never told.

**How.** A worker thread joins the multi-threaded apartment for the length of
one call, takes `StoreContext::GetDefault()`, hands the main window's HWND to
`IInitializeWithWindow::Initialize` (Microsoft: a Win32 desktop app "must
configure the StoreContext object to specify which application window is the
owner window for modal dialogs"), and calls
`GetAppAndOptionalStorePackageUpdatesAsync`. The answer - how many packages,
whether any is mandatory - comes back by value. When the Store lists one, the
rail shows a banner (amber, or red for a package marked mandatory in Partner
Center) with **Install from the Microsoft Store**; pressing it runs
`RequestDownloadAndInstallStorePackageUpdatesAsync` on another worker, which
re-queries the updates itself so no WinRT object crosses a thread. Windows
shows its own two consent dialogs, and a completed install normally closes
FoxSDR. The outcome (installed / you cancelled / could not install: reason)
is shown in the banner. No version number is shown: the Store does not give
one. A failed check is shown only in Settings > Updates, never as a banner.
`store_update.cpp` cites the Microsoft pages behind the threading and owner
window decisions, including the one reading that is not yet proven against the
live Store (the "must be called on the UI thread" note on the Request* page).

Settings > Updates has its checkbox back, as **Ask the Microsoft Store for
updates at startup**, with the chips `CHECK` / `NEW` (or `IMPT`) / `OK` /
`IDLE` / `OFF` as for an ordinary install, plus `STORE` while an install
request is with Windows.

**The seam.** `FOXSDR_FAKE_STORE_UPDATE=none|available|mandatory|error` makes
both calls return canned answers without touching WinRT (and
`FOXSDR_FAKE_STORE_INSTALL=installed|cancelled|failed` picks the install's),
logging `store update: FOXSDR_FAKE_STORE_UPDATE=<value> - canned answer, the
Store was not asked`. It is also the one thing that lets a `--frames` run start
the check, which is how `tests/test_store_update_app.cpp` drives the banner,
the key and its outcome in the real application.

The CLI `--update-check` is deliberately **not** redirected. It is a support
tool the user invoked explicitly, and it asks foxsdr.com.

### 4.2 The plugin directory, and the probe that no longer runs

`PluginHost::defaultPluginDir()` normally chooses between the exe-adjacent
directory and `%LOCALAPPDATA%\foxsdr\plugins` by **writing a probe file**,
because an installed program directory looks perfectly writable until something
tries. Inside a package that probe would be a write into
`C:\Program Files\WindowsApps\<full name>`.

So under a package the probe is **skipped, not ignored**:

```cpp
if (cascade::core::runningInPackage() && !userDir.empty()) {
    return choosePluginDir(exeDir, userDir, false, true);
}
return choosePluginDir(exeDir, userDir, directoryIsWritable(exeDir), false);
```

The probe would have failed harmlessly, but it would still have been an
attempted write into a directory the OS protects, on every launch. The pure
`choosePluginDir` now takes a fourth `packaged` argument that defaults to
`false`, so the three rows pinned at `tests/test_plugin_host.cpp:909-914` keep
their exact meaning; `tests/test_package_identity.cpp` repeats them verbatim
and adds the packaged rows.

The directory is now logged at every scan, which it never was:

    plugins: <dir>                                  (unpackaged)
    plugins: <dir> (this is a Store package: <pfn>)  (packaged)

### 4.3 The test seam

`setPackageIdentityForTest()` for the unit tests, and the environment variable
`FOXSDR_FAKE_PACKAGE=<full name>` for a child process (`none` forces the
unpackaged answer). The environment hook is safe because both behaviours it can
reach are fail-safe: it can move the update check from foxsdr.com to the
Microsoft Store (which, for a copy the Store did not install, answers with an
error and offers nothing) and it can move the plugin directory to the per-user
one, which the unpackaged build already uses whenever it is installed to
Program Files. It cannot grant
anything, load anything, or send anything. Contrast `CASCADE_CONFIG_TEST`,
which is honoured **only** under `--frames` precisely because redirecting a
real session's config file *would* be a hazard.

---

## 5. The manifest, decision by decision

`AppxManifest.xml` is a template; `build-msix.ps1` substitutes the
at-sign-delimited placeholders and **refuses to pack if any are left**. It also
parses the result as XML before handing it to `makepri`, because `makepri`'s
answer to a malformed manifest is `PRI191: Appx manifest not found or is
invalid` buried in a screenful of usage text, with the real reason printed
separately and UTF-16 encoded. (The reason, twice, while writing this: an XML
comment may not contain a double hyphen, and this manifest's comments wanted to
mention command-line switches.)

### 5.1 Identity — Partner Center assigns it

`Name` and `Publisher` are issued when the product name is reserved and are not
free text:

> "If you've reserved your application name in the Microsoft Store, you can
> obtain the Name and Publisher by using Partner Center."
> — `.../desktop-to-uwp-manual-conversion` (`ms.date` 2023-01-04, `updated_at`
> 2026-04-15)

> "Values in the manifest are case-sensitive. Spaces and other punctuation must
> also match."
> — `.../msix/app-package-requirements`

Until then the script substitutes `FoxSDR.Test.Unsubmittable` and a local test
publisher, and says so in yellow on every run.

### 5.2 Version — the package major is the product major plus one

> "For Windows 10 or Windows 11 (UWP) packages, the last (fourth) section of
> the version number is reserved for Store use and must be left as 0 when you
> build your package… The other sections must be set to an integer between 0
> and 65535 (**except for the first section, which cannot be 0**)."
> — `.../msix/app-package-requirements` (re-read 2026-09-15, `updated_at`
> 2026-08-24; the sentence is unchanged)

**FoxSDR is 0.x, so `0.96.4.0` cannot be submitted.** Decided 2026-09-15, for
the first submission: the package version is the product version with the
first section **plus one** — product `0.96.4` packs as `1.96.4.0`, product
`0.97.0` as `1.97.0.0`, and product `1.0.0` will pack as `2.0.0.0`. Two
properties made this the choice over bumping the product to 1.0.0 (which
would have been a release of its own, and the listing says "still pre-1.0")
or an ad-hoc number: it is **monotonic across the 0.x → 1.0 boundary**, which
the Store's "highest package version wins" rule requires, and it is
**mechanical**, so a package version reads back to exactly one product
version. The number the Store shows and the number in the About line therefore
differ by one in the first section, and only there. `build-msix.ps1` still
takes the version from `cascade.exe`'s own version output, so the package
cannot be stamped with a number the binary does not report.

### 5.3 Application element

    uap10:RuntimeBehavior="packagedClassicApp"
    uap10:TrustLevel="mediumIL"
    desktop4:SupportsMultipleInstances="true"

The first two are the documented form for a packaged Win32 app and force
`MinVersion="10.0.19041.0"` ("uap10 was introduced in Windows 10, version 2004
(10.0; Build 19041)"). The third is **required by the schema** for the console
execution alias below — `makeappx` refuses the package without it — and is also
true of the product: FoxSDR has never been single-instance.

### 5.4 Capabilities, and the honest reason for two of them

`runFullTrust` is **required**:

> "a Medium IL app *needs* to declare the **runFullTrust** restricted
> capability… A *full trust* app is one that sets `uap10:TrustLevel` to
> *mediumIL*"
> — `learn.microsoft.com/windows/apps/package-and-deploy/app-capability-declarations`
> (`ms.date` 2026-09-08, `updated_at` 2026-09-08)

`internetClient` and `privateNetworkClientServer` are **not** required, and
saying otherwise would be wrong. The same page:

> "The **internetClient** and **enterpriseAuthentication** capabilities grant an
> application the ability to perform certain operations that the user can
> already do. So those are examples of capabilities that apply only to
> AppContainer apps. Conversely, a Medium IL app is already running as the
> user; so an app like that can already perform those operations without
> requiring those capabilities."

They are declared as **disclosure**: the Store shows a product's declared
capabilities to the customer on the listing page, and a radio receiver that
talks to the internet and to the local network should say so there rather than
leave it to be discovered. What each covers in FoxSDR:

**`internetClient`** — "apps can receive incoming data from the Internet.
Cannot act as a server. No local network access."
* the usage report and crash reports (`telemetry.foxsdr.com`)
* the plugin catalogue and plugin downloads (github.com)
* the update check — which inside the package asks the Microsoft Store through
  Windows (section 4.1), never foxsdr.com; the foxsdr.com code path is in the
  same binary
* satellite element sets from CelesTrak
* basemap tiles for the map view

**`privateNetworkClientServer`** — "provides inbound and outbound access to
home and work networks through the firewall… On Windows, this capability does
not provide access to the Internet."
* the ADALM-Pluto, a USB-attached network device at 192.168.2.1 driven over
  IIOD
* the web remote (`src/net/web_server.cpp`) and the CAT server
  (`src/net/cat_server.cpp`) — both **off** by default and bound to 127.0.0.1
  when switched on; this capability covers a user who deliberately widens the
  binding to the LAN
* USRP/UHD devices reached over Ethernet

**Not declared, deliberately: no location capability.** FoxSDR's receiver
position comes from a serial NMEA port the user names and opens by hand
(`src/core/gps_reader.hpp`), never from the Windows Location Service, and it is
never transmitted. Declaring a location capability would tell the customer
something untrue about where the position comes from. (Store Policy 10.5.7 is
about location collected *other than* through the Location Service API; the
privacy page and the certification notes are where that belongs — see the
Store-submission research notes.)

### 5.5 File types and protocols: none, checked

**FoxSDR registers no file type association and no URI scheme**, so the
manifest declares none. Checked rather than assumed: `installer\cascade.iss`
has no `[Registry]` section at all, and nothing in `src/` writes an
`HKCR`/`HKCU\Software\Classes` key or registers a protocol. Recordings
(`.wav`/`.iq`) and band plans (`.json`) are opened through the app's own file
dialogs. Declaring an association the unpackaged product does not have would
make the Store copy behave differently from every other copy.

### 5.6 The one extension: an execution alias

A packaged app is normally launched through the shell
(`shell:AppsFolder\<family>!FoxSDR`), which needs nothing declared. But FoxSDR
has a real command-line surface that support and testing depend on (`--version`,
`--frames N`, `--selftest`, `--soapy-check`, `--rtlsdr-check`,
`--update-check`), and a shell activation gives it neither arguments nor a
console.

    <uap5:Extension Category="windows.appExecutionAlias" …>
      <uap5:AppExecutionAlias desktop4:Subsystem="console">
        <uap5:ExecutionAlias Alias="foxsdr.exe" />

`desktop4:Subsystem="console"` matched the binary until 0.99.69: `cascade.exe`
was linked `/SUBSYSTEM:CONSOLE` (PE Subsystem field = 3, read from the header),
so it wrote its diagnostics to an inherited console rather than to nowhere. From
0.99.69 it is a windows-subsystem binary (Subsystem = 2) so that a Start Menu
launch has no console window, and it borrows its parent's console with
`AttachConsole` when a terminal started it (`src/core/console_owner.hpp`). **The
alias declaration was not changed and has not been tried against the new
binary**: whether an alias started from a terminal still leaves the process a
parent console to borrow, or needs `desktop4:Subsystem="windows"`, is a question
only an installed package answers - run `foxsdr --version` at a prompt on the
first install. The alias is also the mechanism by which a packaged run can be
driven and measured at all — see section 9.

---

## 6. Logo assets

`make-logos.py` imports `render(size)` from
`resources/icon/generate_icon.py` and draws every asset **at its own size**.
It does not resample the checked-in 256 px PNG, for a concrete reason: the
generator deliberately simplifies the mark below 32 px (four spectrum bars
become two, because four bars plus gaps across ~7 usable pixels is under a
pixel each), and a resample cannot know that — it would ship an unreadable
16 px icon.

It is the **same rendition** as the `.ico` the installer ships, the GLFW window
icon and the site's mark: padding, tile and all. Cropping the mark to its
bounding box to make it read larger at small sizes was tried on the website
favicon and rejected; the icon a user recognises has to be one icon
everywhere.

Sizes come from
`learn.microsoft.com/windows/apps/design/iconography/app-icon-construction`
(`ms.date` 2026-07-21, `updated_at` 2026-08-05):

| Manifest entry | Base | 100% | 125% | 150% | 200% | 400% |
|---|---|---|---|---|---|---|
| `Square44x44Logo` | 44 | 44 | 55 | 66 | 88 | 176 |
| `Square71x71Logo` | 71 | 71 | 89 | 107 | 142 | 284 |
| `Square150x150Logo` | 150 | 150 | 188 | 225 | 300 | 600 |
| `Square310x310Logo` | 310 | 310 | 388 | 465 | 620 | 1240 |
| `Wide310x150Logo` | 310x150 | 310x150 | 388x188 | 465x225 | 620x300 | 1240x600 |
| `StoreLogo` | 50 | 50 | 63 | 75 | 100 | 200 |

What that page marks **required to publish to the Store**: the `StoreLogo`
scale set ("Package logo (Microsoft Store logo) … These assets are required to
publish to the Microsoft Store"); the medium tile at 100% ("Windows 11 does not
use the tile assets, but currently at minimum the Medium tile assets at 100%
are required to publish to the Microsoft Store"); and the app-list target sizes
16/20/24/30/32/36/40/48/60/64/72/80/96/256 with their `_altform-unplated`
copies —

> "If you do not include the targetsize-\*-altform-unplated assets above your
> icon will scale to a smaller size and will get an undesirable backplate
> behind the icon on Taskbar and Start."

84 PNGs in total. The unplated copies are byte-identical to the plated ones,
deliberately: FoxSDR's mark is a filled slate tile with the fox cut into it, so
it is already its own plate, and supplying them is what stops Windows adding a
second one. The script reopens every file it wrote and asserts its dimensions
match the name it was given, because a silently mis-sized asset is the kind of
thing certification rejects days later.

`makepri` is **not optional**: the manifest names `Assets\Square44x44Logo.png`,
and the eighty-odd qualified variants beside it are only ever selected through
`resources.pri`.

`BackgroundColor="#1B1F26"` is `SLATE` from `generate_icon.py` — the same tile
colour the `.ico` and the window icon are drawn on.

---

## 7. Installing it locally to test — and the one thing that needs an
administrator

Sideloading a signed MSIX is allowed on this machine by default. What is not
allowed is trusting a self-signed certificate, and **that needs an elevated
shell**, because the package deployment service reads the *machine* trust
store, not the user's.

Measured on this machine (Windows 11 Pro 22631, standard non-elevated session):

* `Import-Certificate … -CertStoreLocation Cert:\CurrentUser\TrustedPeople`
  succeeds, and then `Add-AppxPackage` still fails with
  **`0x800B0109 — A certificate chain processed, but terminated in a root
  certificate which is not trusted by the trust provider`**. A per-user
  TrustedPeople entry is not enough.
* `Add-AppxPackage -Register …\Layout\AppxManifest.xml` (the documented
  "test before packaging" route) fails with **`0x80073CFF — To install this
  application you need either a Windows developer license or a
  sideloading-enabled system`**, because Developer Mode is off
  (`HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\AppModelUnlock` does not
  exist) and turning it on is also an administrator action.

Note which error came first: the signed package got past the *policy* check and
failed only on *trust*. So **one elevated command is the whole unlock**:

    # In an ADMINISTRATOR PowerShell. This adds a self-signed code-signing
    # certificate to the machine's Trusted People store. It is a trust-store
    # change: do it knowingly, and undo it below.
    Import-Certificate -FilePath "installer\msix\Output\FoxSDR-LOCAL-TEST.cer" `
                       -CertStoreLocation Cert:\LocalMachine\TrustedPeople

Then, back in an ordinary shell:

    Add-AppxPackage -Path "installer\msix\Output\FoxSDR-0.96.2-x64.msix"
    Get-AppxPackage FoxSDR.Test.Unsubmittable | Select-Object PackageFullName, InstallLocation

### Undo all of it

    Get-AppxPackage FoxSDR.Test.Unsubmittable | Remove-AppxPackage

    # elevated:
    Get-ChildItem Cert:\LocalMachine\TrustedPeople |
        Where-Object { $_.Subject -like "*FoxSDR MSIX Test Signing*" } | Remove-Item

    # ordinary - AND NOTE THE THIRD STORE. signtool prints "Done Adding
    # Additional Store" and quietly drops a copy of the signing certificate
    # into CurrentUser\CA as well, which a My + TrustedPeople sweep misses.
    # Search the whole hive rather than naming stores:
    Get-ChildItem Cert:\CurrentUser -Recurse |
        Where-Object { $_.Subject -like "*FoxSDR MSIX Test Signing*" } |
        ForEach-Object { Remove-Item -Path $_.PSPath -Force }

The test certificate expires 30 days after it is made regardless.

**Current state of this machine (2026-09-15):** no FoxSDR certificate exists in
any CurrentUser or LocalMachine store, and no FoxSDR appx package is
registered. The signed package and its `.cer` are on disk in `Output\`, and the
signature is self-contained (the chain is embedded in `AppxSignature.p7x`), so
the elevated `Import-Certificate` of that `.cer` plus `Add-AppxPackage` is all
that is still needed — the private key is gone, but nothing needs it unless the
package is rebuilt, and `build-msix.ps1 -TestSign` makes a fresh one if so.

---

## 8. Driving the packaged app once it is installed

**Close it through its window, never `Stop-Process`.** FoxSDR counts an
unclean exit as a crash (`telemetryCrashes`), so every forced kill inflates the
owner's own figures — that has happened before, and the rows cannot be deleted.
Since 0.99.64 a forced kill of a healthy session also leaves a `sentinel: ended from
outside` report in the reports folder (never uploaded: `docs/DIAGNOSTICS.md`, "The
sentinel"), and the packaged process starts a second copy of its own executable, with
no window, to write it. Whether a packaged full-trust process may do that was not
established from Microsoft's documentation (the packaged-app page is silent) and no
signed package has run it; the enumeration child already starts the same executable as
a child, so a package that blocked one would have blocked the other.

**Black-hole the endpoints before any launch.** A development build posting to
the live endpoint pollutes the product analytics, and Analytics Engine is
append-only:

    $env:FOXSDR_TELEMETRY_URL = "http://127.0.0.1:9"
    $env:FOXSDR_CRASH_URL     = "http://127.0.0.1:9"

Both are read with `GetEnvironmentVariableA` (`src/core/telemetry.cpp:221`,
`src/core/crash_upload.cpp:682`), i.e. from the OS copy, so a process that
inherits the environment gets them. **Whether a packaged app launched from
PowerShell inherits the environment at all is the thing to check first**, and
the execution alias is the reason there is a way to check:

    foxsdr --version          # does the alias work, and is there a console?
    foxsdr --frames 60        # hermetic: no config is loaded or saved

`--frames` runs are hermetic by design (`src/main.cpp:1142` — a bounded run
uses no config unless `CASCADE_CONFIG_TEST` is set), so they can be run before
anything is known about where the packaged app writes.

---

## 9. What is proven, and what is not

### Proven on this machine, 2026-09-15, FoxSDR 0.96.2 (commit e188ac4)

* The package **builds**: `makepri` indexes 84 assets, `makeappx` packs 107
  files into `FoxSDR-0.96.2-x64.msix` (3,397,686 bytes) and its **schema
  validation passes** — `makeappx` rejected two earlier manifests with named
  errors, so this is a check that can fail.
* The package **signs and verifies as signed**: `Get-AuthenticodeSignature`
  names the signer and reports the only defect as the untrusted self-signed
  root, which is the expected and correct state for a test certificate.
* The identity is **well formed**: `Add-AppxPackage` computed the full name
  `FoxSDR.Test.Unsubmittable_0.96.2.0_x64__7vfa77ky0r4tt` before it reached
  the trust check.
* Every logo asset is **the size its filename claims** (84/84).
* The **packaged code paths run**, exercised through the `FOXSDR_FAKE_PACKAGE`
  seam in a child process with `APPDATA`, `LOCALAPPDATA` and `FOXSDR_DIAG_DIR`
  redirected to a scratch tree and both endpoints black-holed:
  * `update check: running from a Store package - the Store delivers updates`
    in the log of an interactive launch, and no request to foxsdr.com;
  * `plugins: …\Local\foxsdr\plugins (this is a Store package: …)` — the
    per-user directory, chosen without a write probe;
  * `web: serving on port 8074`, and `GET http://127.0.0.1:8074/` answered
    HTTP 200 (8,640 bytes of HTML) and `/api/status` answered HTTP 200 with the
    receiver state;
  * the instance was closed through its own window, addressed by the PID that
    was started (never by process name — another FoxSDR was running on this
    desk at the time, and a name-based harness would have closed theirs).
* The suite: **123 tests, 122 pass.** The one failure is `test_soapy_enum_proc`
  and it is a **pre-existing flake unrelated to any of this**: on an md5-pinned
  binary with identical input it fails roughly three runs in five, always on
  the single wall-clock assertion `CHECK(r.elapsedMs >= 1500u)` against a
  1500 ms budget (`tests/test_soapy_enum_proc.cpp:845`), and it behaves the
  same way on the 0.96.0 build and the 0.96.2 one. That test references nothing
  changed here.
* The **RTL-SDR opens from an ordinary process** on this build: RTL2838UHIDIR
  serial 00000001 bound to WinUSB, R820T tuner, 7,225,344 samples in 3.0 s,
  0 timeouts, `PASS`. That is the control the packaged run has to be compared
  against.

### NOT proven — the package was never installed

**An administrator is needed and was not available** (section 7). Everything
below is therefore open, and none of it should be described as working:

1. **WinUSB from inside the package.** The whole product turns on this. A
   full-trust `mediumIL` app runs outside an app container, so
   `SetupDiGetClassDevsW` → `CreateFileW` → `WinUsb_Initialize` should behave
   exactly as unpackaged — **but that is reasoning, not a measurement.** The
   test, once installed, is one line: `foxsdr --rtlsdr-check`, compared against
   the control above.
2. **Whether AppData is redirected** (section 3.2). The test:
   `foxsdr --frames 3` interactively once, then look for
   `%LOCALAPPDATA%\Packages\<family>\LocalCache\Roaming\foxsdr\config.json`.
   If it is there, writes are virtualised; if instead the real
   `%APPDATA%\foxsdr\config.json` changed its timestamp, they are not. **Record
   the real file's size and mtime before doing this**, and be ready to restore
   it.
3. **Whether environment variables reach a packaged app** launched from
   PowerShell through the execution alias. If they do not, there is no way to
   black-hole telemetry for an interactive packaged launch, and the only safe
   interactive test is `--frames`, which arms no heartbeat at all
   (`src/gui/app_window.cpp:1246` — heartbeats are interactive-only).
4. **The plugin catalogue over the network** from inside the package.
5. **Band plans loading from the read-only package directory.** They are
   readable by every reading of the docs; it has not been observed.
6. **The web remote from inside the package**, including whether Windows
   prompts for a firewall exception differently for a packaged app.
7. **The SDRplay API**, loaded by `LoadLibrary` from outside the package.
8. **Uninstall behaviour** — what `Remove-AppxPackage` does and does not take
   with it, which is item 2 restated.

---

## 10. Partner Center: the exact steps for the MSIX route

Only the owner can do these; they involve identity, money or a legal
commitment.

1. **Open a developer account, starting at
   `https://storedeveloper.microsoft.com` and nowhere else.** The registration
   fee is currently waived in that flow for both account types, and only in
   that flow: "You must begin your journey at
   https://storedeveloper.microsoft.com. **This is the only supported entry
   point for the new flow.** Other paths … will show the **legacy flow**"
   (`.../publish/partner-center/open-a-developer-account`, `ms.date`
   2025-09-17, `updated_at` 2026-07-17). **Individual or Company cannot be
   changed later**; Store Policy 10.14 and the commercial licence point at
   Company.
2. **Reserve the product name "FoxSDR"**, in *Create a new app*. This must
   happen **before** the package is built: the identity is baked into the
   manifest.
3. **Copy the identity into the build.** Partner Center → your app →
   *Product management* → **Product identity**. Take
   `Package/Identity/Name` and `Package/Identity/Publisher` and pass them to
   the script:

       .\installer\msix\build-msix.ps1 -Force `
           -IdentityName      "<Package/Identity/Name>" `
           -IdentityPublisher "<Package/Identity/Publisher>"

   `Package/Properties/PublisherDisplayName` from the same page goes in
   `-PublisherDisplayName` if it differs from "Steven Fox".
4. **Settle the version question** (section 5.2) — `0.96.2.0` is not a
   submittable version because the first section cannot be 0.
5. **Create the submission and upload the `.msix`** on the *Packages* page.
   **Do not sign it.** Microsoft re-signs it after certification.
6. **Declare the non-Microsoft driver dependency in the certification notes.**
   This is the most likely cause of a certification failure for this app and it
   applies to both routes. Store Policy 10.2.4: "If your product has a
   dependency on non-Microsoft provided driver(s) or NT service(s), **you must
   disclose that dependency to Microsoft in the certification notes in
   Microsoft Partner Center**", and the dependency must also be disclosed "at
   the beginning of the description in metadata". FoxSDR's three: WinUSB
   binding via Zadig (WinUSB itself is Microsoft's in-box driver, which helps),
   the SDRplay API service, and UHD's driver for a USRP.
7. **Describe the plugin catalogue in the Store description itself**, not only
   in the notes. Store Policy 10.2.2 forbids dynamic code inclusion "not
   consistent with the described functionality" — the test is consistency with
   what is *described*, so the catalogue must be described. And **do not use
   the word "store" for it in the listing metadata**: if a certifier reads it
   as a storefront, Policy 11.13 attaches and brings an obligations list nobody
   wants. The in-app window can keep its name.
8. **Put the PolyForm Noncommercial text (or a URL) in *Additional license
   terms*.** App Developer Agreement v8.11 §4(i): without it, Microsoft's
   Standard Application License Terms apply instead.
9. **Privacy policy URL** — mandatory. Policy 10.5.1: "Product types that
   inherently have access to Personal Information must always have privacy
   policies. These include, but are not limited to, Desktop Bridge and Win32
   products." A packaged FoxSDR *is* a Desktop Bridge product, so this is now
   true on the face of the policy, not by inference.

   The **in-app** half of this is already done as of 0.96.1: App Developer
   Agreement v8.11 §4(h) wants "a prominent link to your privacy policy in a
   reasonable location, such as within your App (in addition to a link on the
   Store product detail page)", and `src/core/telemetry.hpp` now carries
   `kPrivacyPolicyUrl = "https://foxsdr.com/privacy.html"` as one constant so
   the panel, the listing and the site cannot drift apart. **Enter that exact
   URL in Partner Center**, and make sure the page is current before
   submitting, because the submitted URL is checked.
10. **IARC age rating questionnaire**, mandatory under Policy 11.11.
11. **Submit**, and expect up to three business days. Once publishing begins it
    cannot be cancelled.

### What changes for the user, and should be said in the listing

* The Store delivers updates. Since 0.99.53 the app also asks the Store at
  startup (when the box is ticked) and offers an update it finds, installed by
  Windows after the user confirms (section 4.1). That is the opposite of the
  EXE route, where the Store updates nobody and the in-app check is the only
  channel.
* Plugins install into `%LOCALAPPDATA%\foxsdr\plugins`.
* Depending on the answer to section 3.2, a user who also has the website build
  either shares their settings with it or does not. Say which, once it is
  known.

---

## 11. Files, and what the app build needed

New, in `src/core`:

* `package_identity.hpp` / `package_identity.cpp` — the query, the pure
  mapping, the two decisions, the seams.
* `store_update.hpp` / `store_update.cpp` (0.99.53) — the Microsoft Store
  update check and install request, their pure mappings, and the
  `FOXSDR_FAKE_STORE_UPDATE` seam.

Changed:

* `src/core/plugin_host.hpp` / `.cpp` — `choosePluginDir` gains a fourth
  `packaged` argument defaulting to `false`; `defaultPluginDir()` skips the
  write probe under a package.
* `src/gui/app_window.cpp` — the update check stands down and logs why; the
  Settings > Updates row gains a `STORE` state with no checkbox; the plugin
  directory is logged at every scan. (0.99.53 replaced the stand-down with the
  Microsoft Store check, its banner and install key, and gave the row its
  checkbox back - section 4.1.)

Tests:

* `tests/test_package_identity.cpp` — 42 checks. The pure decisions are
  covered in every branch; the live query is asserted in the only direction an
  unpackaged ctest run can prove (it must answer "not packaged"); the seams are
  exercised; and the three pre-existing `choosePluginDir` rows are repeated
  verbatim, because "the new default did not change the old answers" is the
  property that makes adding the argument safe.
* `tests/test_store_update.cpp` (0.99.53) — the pure mapping from Windows'
  final install state, the error text, and both calls through the seam.
* `tests/test_store_update_app.cpp` (0.99.53) — the real application under
  `FOXSDR_FAKE_PACKAGE` + `FOXSDR_FAKE_STORE_UPDATE`: banner, key, install
  outcome, no banner for "none" or "error", an unpackaged copy never asks the
  Store, and an unticked box asks nobody.

No change to `CMakeLists.txt` was needed for 0.96 (0.99.53 added the
`runtimeobject` link for the Windows Runtime) — both `src/core/*.cpp` and
`tests/test_*.cpp` are globbed with `CONFIGURE_DEPENDS`. (A file added after a
configure is registered but not built in the same pass with the Visual Studio
generator, so re-run the configure, or build twice.)

---

## 12. The companion applications inside the package (companions-shelf lane, 2026-11-16)

The companion plugins start separate open-source programs (the companion applications, source at
`https://github.com/wonderingStars/foxsdr-companions`). The website copy downloads them from the store's Companion
applications shelf; **the Microsoft Store copy never downloads a program** (Store policy 10.2.2 and 10.2.3, see
`D:/foxsdr-build/prep/store-bundle-licences.md`), so the package carries them.

Build it in two steps (neither step signs, submits or publishes anything):

    powershell -ExecutionPolicy Bypass -File installer\msix\collect-companions.ps1 `
        -SourceDir <public copy of foxsdr-companions> -BuildDir <its Release build folder> -OutDir <empty folder>
    powershell -ExecutionPolicy Bypass -File installer\msix\build-msix.ps1 -Force -CompanionsDir <that folder>

`collect-companions.ps1` copies each built program and the legal text files of its folder (selected by file name and
extension only; no source file is opened or copied; `hfserial` and `dvframes` are never collected).
`build-msix.ps1 -CompanionsDir` then puts into the package:

| In the package | What |
|---|---|
| `companions\<folder>\<program>.exe` | the built program |
| `companions\<folder>\legal\...` | its licence text, notices, additional terms and `UPSTREAM.md` (the project it is built from, the commit and the changes made) |
| `companions\companions.json` | the list the host reads: id, file, path, SHA-256, size of every program |
| `COMPANIONS.md` | each program, its licence, its upstream and the address of its source |
| `LICENSE.txt` | FoxSDR's licence text with a DRAFT section appended, marked as awaiting the owner's approval (`companions-licence-draft.txt`): the companions are under their own licences, not FoxSDR's |

The host (`src/core/companion_programs.hpp`) looks for a program inside `<package root>\companions\` first, checks it
against `companions.json`, copies it to `<plugins folder>\helpers\` where the bridge plugins look, and checks it again
before every start. A package build refuses a folder with a missing licence text, a missing `UPSTREAM.md`, a missing
OnAir additional-terms file (`hfmodes`, `weakmodes2`), a missing QSSTV `COPYING` (`hamdrm`), or a program named
`hfserial` or `dvframes`.

The source of the EXACT bundled builds must be public before a submission (GPL 3 section 6(d)); the owner's step.

---

## 13. The first-run setup in the Store package (lane IN1 wrote the list on 14 Dec 2026; lane ST1 settled it the same day)

The new first-run setup (0.99.121) is a window inside `foxsdr-slint.exe`, shown by the program itself on a new profile. The Windows installer starts that program at the end of the
install; a copy with no installer, such as this package, shows it on its first start. Until 0.99.120 this package shipped `cascade.exe` and no `foxsdr-slint.exe`. From 0.99.121 it
ships both (section 14). Each point is DONE (built and tested here), NEEDED (program work that is not in this folder: the exact finding is in section 14.4 and in
`REPORT-ST1.md`), or UNVERIFIED (no Microsoft document and no run settles it; the single check that would is named, and almost all of them are in `owner-local-check.ps1`).

| # | What setup needs in the Store copy | State | Source |
|---|---|---|---|
| 1 | `resources\setup\plugin-bands.json` and `antenna-reach.json` beside the program (`SetupData::defaultDir()` is `<program folder>\resources\setup`) | **DONE.** `build-msix.ps1` copies them (a note, never a failure, when the folder is absent: the rule `test_installer_setup_start` pins); `tests/test_msix_package.ps1` checks them in the staged layout and in the packed `.msix`. Both programs sit in the package root, so either finds them. Read-only inside the package, which is all setup needs of them | `installer/msix/build-msix.ps1`, `tests/test_msix_package.ps1` A2, A6 |
| 2 | A program that CONTAINS the setup window | **DONE for the package.** `foxsdr-slint.exe` + `slint_cpp.dll` are in the package; `cascade.exe` stays the entry point; the new window's program is a second, hidden `Application`. Program work that remains and is not this folder's: the Classic window's two stand-in hooks must be replaced by `classicSetupDone` / `classicRunSetup` (lane INT3's brief, item b) | section 14.1, 14.2 |
| 3 | The chosen look opens. `setup::launchTargetFor(look, storePackage)` returns `cascade.exe` and `lookHonoured=false` for a package | **DONE 2026-12-15 (ST1).** Finding F1 (`src/core/setup_flow.cpp:177-188`) and, for the later starts, finding F2. Until F1 is built the Look step tells a Store user "This version of FoxSDR opens in the classic window", which is no longer true | section 14.4 |
| 4 | Installing a driver | **DONE: never offered.** MSIX cannot do it and the Store refuses apps that need elevation (documents quoted in section 14.3); `Hooks::canInstallDriver = !packaged` (`src/slint/setup_win_run.cpp:257`), tested by `tests/test_setup_radio_check.cpp:888` (a Store copy treats the RTL-SDR like a radio whose driver is the maker's job). This holds only if the new window's program knows it is packaged: see item 10 | `REPORT-RK1.md` section 4 |
| 5 | The elevated helper (`--install-winusb`) started with "runas" from a packaged program | **UNVERIFIED and UNUSED, settled by never offering it.** No Microsoft page opened by lane ST1 mentions "runas" for a packaged full-trust program. The helper is reached only through the driver button (item 4), which a package never shows. Other "runas" calls exist (`src/source/sdrplay_service.cpp:585`, `src/gui/app_window_radio_setup.cpp:234`); they are not part of setup | section 14.3 |
| 6 | Where setup writes its files (`first-run-setup.json`, the done marker, the settings) | **UNVERIFIED.** On Microsoft's page a full-trust `packagedClassicApp` is not virtualised (section 3.2), so they land beside `config.json` in `%APPDATA%\foxsdr`. Nobody has run setup in a package. Single check: `owner-local-check.ps1` step 5 lists where the files landed | section 3.2, 14.6 |
| 7 | Installing plugins at the Plugins step | **Recommendation in section 14.5.** Policy sentences quoted there. Behaviour unchanged by this lane | section 14.5 |
| 8 | The Start menu entry and any shortcut | **DONE: nothing needed.** The tile is the `FoxSDR` application, unchanged; no per-person shortcut is rewritten | `fix121/BRIEF-IN1.md` |
| 9 | Elevated or different-account start | **UNVERIFIED.** The manifest declares `uap10:TrustLevel="mediumIL"` for both programs (checked by `tests/test_msix_package.ps1` B8) and no elevation capability (B11). Whether `checkRunIdentity()` finds nothing wrong inside a package is a run: `owner-local-check.ps1` step 6 (ordinary start) and step 7 (the elevated start, which only the owner can do) | `fix121/sm1/part-in1.md` |
| 10 | NEW (ST1): the new window's program, started by FoxSDR's own code with `CreateProcessW` from the package folder, is still a packaged program | **UNVERIFIED.** No Microsoft page opened says that a child of a packaged full-trust program has the package's identity (section 14.2). If it does not, the new window would offer a driver install and probe the package folder. Single check: `owner-local-check.ps1` step 4 prints the `Store package` log lines of each program; the second `Application` (section 14.1) is the documented way to start it with identity if the lines are missing | section 14.2 |

What a release run does for this package is unchanged: `build-msix.ps1` is run by the owner's release steps, and the package is built and submitted by nobody in this lane.

---

## 14. Both programs in the package (lane ST1, 14 Dec 2026)

Decision of the main session (not the owner's word; the owner said "Yes, start all three" for the Store package on 14 Dec 2026): the new window's program joins the Store package, so that a
Store copy shows the first-run setup, honours the chosen look and has the mode key, like the installer copy.

### 14.1 The entry point stays `cascade.exe`, and why

* The package's tile, pins and `foxsdr.exe` alias are the `Application` with `Id="FoxSDR"`, which starts `cascade.exe`. That is unchanged. Microsoft's `Application` page says changing an
  `Id` after publication "will disrupt the tile's position on the Start screen" (`.../uapmanifestschema/element-application`, updated 2026-06-17).
* An EXISTING Store profile has only ever opened `cascade.exe`. If the entry were `foxsdr-slint.exe`, the program's own rule would move every one of them into the new window at the update:
  `foxsdr-slint.exe` asks `readChoice()` (`src/core/window_handover.cpp:248`) and that answers "new" when no choice was ever recorded.
* A NEW profile meets the setup first because `cascade.exe` asks the setup model before it restores the profile (`src/main.cpp:75`, `src/gui/classic_first_start.hpp`) and, when setup is not
  done, starts the new window's program and ends (`src/core/setup_handover.cpp: classicRunSetup`). The new window's program shows the setup before its main window. An existing profile is never
  shown setup (`setupNeed` is `NotNeeded` when `config.json` exists, `src/core/setup_flow.cpp:340-362`).
* The new window's program is declared as a second `Application` (`Id="FoxSDRNewWindow"`, `AppListEntry="none"`). Microsoft's page: "Select none for entry points that do not need start menu
  tiles" (`.../uapmanifestschema/element-uap-visualelements`, updated 2026-06-17); the same page does not say in so many words that `none` hides the app from Start. A package may declare
  "anywhere from zero to one hundred applications" (`.../package-identity-overview`, updated 2026-07-11). It is declared as the documented fallback for item 10 and costs one hidden
  entry; it has no alias and no protocol. `makeappx` accepts the manifest (the packed package is built in `tests/test_msix_package.ps1`).

### 14.2 The hand-over between the programs inside a package

Both programs start the other with `CreateProcessW` on `<own folder>\<other>.exe` (`src/core/window_handover.cpp:60-80, 175`; `ownDir()` is the folder of `GetModuleFileNameW`, which in a package is
the package folder). Nothing is passed but the standard handles and the ordinary arguments; no restricted token, no elevation.

What Microsoft's pages say (all opened 14 Dec 2026): `desktop-to-uwp-behind-the-scenes` (updated 2026-10-12): "After deployment, package files are marked read-only", "Writes under
`C:\Program Files\WindowsApps\<package_full_name>` aren't allowed" and "Windows prevents apps from launching if those files are tampered with". `package-identity-overview`, the Application
element page, the execution-alias pages, `desktop-to-uwp-extensions` and the Inside MSIX posts (applications-are-not-packages, package-identity, is-this-a-packaged-process,
activation-via-command-line, activatable-extension-points) were read for: (a) whether a process started by `CreateProcess` from a packaged full-trust program, from an executable inside the
package, runs with the package's identity; (b) whether a packaged program may start another executable of its own package by full path; (c) whether "runas" works from a packaged program.
**None of them says anything about (a), (b) or (c).** The only close sentence, from the Inside MSIX post on activation: "Bringing a packaged process to life involves more than ordinary unpackaged
process creation", which speaks of activation, not of a child. A Microsoft Q&A thread about restricted-token children says the documentation does not guarantee identity for a child created
that way; it is a forum answer and is not used as a source.

So (a) to (c) are **UNVERIFIED**. What the code does: `CreateProcessW` of a file in the package folder, with the caller's own token; the same program already starts a copy of itself that way
(sentinel, device enumeration, software-renderer restart, README section 8). The single check that settles (a) and (b) is `owner-local-check.ps1` step 4: the new window's log carries
`plugins: <dir> (this is a Store package: <name>)` (`src/engine/engine.cpp:4978`) when it knows it is packaged, and the setup's Radio step shows no driver button. If the line is missing the
fix is program code: start the sibling through its declared `Application` (`IApplicationActivationManager::ActivateApplication` on its AUMID, the way Microsoft describes activation) instead
of `CreateProcessW`; nothing in this folder can do that.

### 14.3 Drivers and elevation (item 4 and 5)

`desktop-to-uwp-prepare` (updated 2025-06-10): "MSIX doesn't support Windows drivers." and "apps that require elevation for any part of their functionality won't be accepted into the Store."
Store Policies 7.20 (published 2026-09-15), 10.2.4: "dependency on non-Microsoft provided drivers or NT services is not allowed" with the case-by-case exception for WHCP certified drivers, and
"you must disclose that dependency to Microsoft in the certification notes in Microsoft Partner Center" for the non-integrated software the product may depend on. So a packaged setup shows the
maker's page and steps and never a driver button; that is `Hooks::canInstallDriver = false` when packaged. The manifest declares no `allowElevation` capability (test B11).

### 14.4 What the program had to change (findings F1 to F3), and what was done

Written against the joined tree at `b10e10a3`. **DONE 2026-12-15, lane ST1, on the joined tree `e41c2c87`:** F1 and F2 are built, each with a test that failed first and a break-it check (the F1 commit and the F2 commit on branch `fix121/store-package`; logs in `fix121/st1/p2-*.log`); F3 was already done in the join (`src/main.cpp` uses `classicSetupHooks`). The text below is the finding as first written.

* **F1. `src/core/setup_flow.cpp:177-188` `launchTargetFor(look, storePackage)`.** For `storePackage` it returns `cascade.exe` and `lookHonoured=false` for Simple and Standard, and the Look step
  says "This version of FoxSDR opens in the classic window." (`src/core/setup_host.cpp:846-847`). With the new window in the package it must return `foxsdr-slint.exe` and `lookHonoured=true`
  for every look, exactly as for an installed copy. `tests/test_setup_flow.cpp:447-450` pin the old answer and must change with it. (Red-first test: the same four lines with the new expectation.)
* **F2. Later starts of the Store tile.** The tile starts `cascade.exe`, which always opens the Classic window (`src/main.cpp:80-84` comment: "this program always opens the Legacy window").
  A Store user who chose Simple would see Simple once, at the end of setup, and Classic at every start after. The window-choice file
  (`<settings folder>\window-choice`, written by setup and by the mode key through `core::windowmode::setMode`) is what the installed copy's Start entry (the new window's program) reads. For a
  PACKAGED `cascade.exe` the start must read the same file, and when the file EXISTS and says "new", hand over to the new window exactly as the "Window layout" choice does
  (`handoverExit.set(r)` with `Window::Legacy -> New`, after the setup hook, before the engine starts). It must NOT use `readChoice()` alone: that answers "new" when there is no file, which would
  move every existing Store profile into the new window (section 14.1). So a `choiceRecorded(configPath)` (file exists) beside `readChoice` is needed. Package-only, because the installed copy's
  second Start entry "FoxSDR (Classic)" means "always Legacy". The loop guard exists (`boot.handover.present`: a window started by a hand-over never hands back).
* **F3. The two stand-in hooks** in `src/main.cpp:75` (`standInSetupHooks()`) become `classicSetupDone()` / `classicRunSetup()` (`src/core/setup_handover.hpp` says how). It is already in INT3's
  brief (item b); it is listed here because without it a Store copy shows no setup at all, whatever the package holds.

### 14.5 Item 7: may a Store copy fetch native plugin modules at the Plugins step?

The governing sentences, from Microsoft Store Policies version 7.20 (published 2026-09-15, effective 2026-10-22), `learn.microsoft.com/windows/apps/publish/store-policies`:

* 10.2.2: a product "must not attempt to fundamentally change or extend its described functionality" "through any form of dynamic inclusion of code", and it names code downloaded and then executed
  that is "not consistent with the described functionality".
* 10.1.5: a product "may, with user consent and after initial download of the primary product, enable acquisition of" other products by you also distributed through the Store, and
  "Add-ons or extensions, excluding non-Microsoft drivers or NT services, that enhance the functionality of the product."
* 10.2.3: it "must not offer to install secondary software that is not developed by you" where that "does not enhance the functionality of your product."

(The fetch of the policy page returned its first 39,918 of 54,460 characters verbatim; these sentences are in that part. Sections 10.13.13 on and 11.x were not read verbatim.)

What the released Store copy already does (README sections 4.2, 5.4, 10 and 12, and the code): the plugin catalogue is in the app, on a press the person installs a decoder module (a native DLL) from
github.com into `%LOCALAPPDATA%\foxsdr\plugins`; the Store copy NEVER downloads a program (the companion applications travel inside the package, section 12). The package gates no plugin download
(`runningInPackage()` is used for the plugin folder, the update check and the companions, not to stop the catalogue). The listing step (section 10, item 7) is to describe the catalogue.

**Recommendation.** The Plugins step adds no new KIND of download to the Store copy: it asks, once, whether to do what the catalogue already does by a press, and the person's answer is the user
consent 10.1.5 asks for. Keep the step as it is, with these conditions, all of which are already the owner's rules or can be: (1) the step names what will be installed (not only "Install all N"),
(2) the Store listing describes the plugin catalogue, as section 10 item 7 already says, so the plugins are "consistent with the described functionality", (3) no plugin that needs a program
outside the package is offered as one the Store copy fetches. The certification result of the submission now in certification (it carries the catalogue) is the best evidence; if it passes with the
catalogue described, the Plugins step is the same thing. UNVERIFIED: how the certifiers read a native-code module under 10.2.2. The owner's decision: whether to keep "Install all" in the Store copy.

### 14.6 The owner's local check

`installer/msix/owner-local-check.ps1` is the whole of it, in plain steps. It installs nothing by itself, never touches Windows' trust settings, asks before each start and copies the real settings
first. It is not run by any test or lane. Build the package to check with `build-msix.ps1 -TestSign` (which makes the throw-away certificate in your own certificate store; section 7), then follow the
script's own first step.
