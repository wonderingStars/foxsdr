# Privacy

FoxSDR sends usage counts unless you switch them off. With Usage reporting off
it sends nothing about your radios or your use, and with Usage reporting,
Diagnostics and the update check all off it contacts no server unless you press
something that needs one (the plugin store, a bug or feature report, an
installer download). Versions 0.99.109 to 0.99.114 also sent a report about a
radio that did not open whatever you had switched off; from 0.99.115 that report
follows the Usage reporting switch. This document lists exactly what it sends.

## The update check

Once per launch, FoxSDR asks `https://foxsdr.com/api/update` whether a newer
version exists. The whole request is:

    GET /api/update?v=0.55.0

That is the entire payload: the version running, plus `&channel=beta` if your copy is set to beta updates. No identifier of any kind is
sent, no cookie is stored, and the answer is not cached anywhere that could be
correlated with a later request. It is a separate thing from the usage report
and shares no state with it.

The answer names the newest build, its checksum, and what changed since your
version - which is shown to you in the application, so you can decide whether
an update is worth the interruption rather than being told only that one
exists.

**The answer may also carry a short message from the FoxSDR team** (since
0.99.79): a few lines written when something is wrong with the software or the
service, which the application shows at the top of its menu column whether or
not there is an update, until you press **Seen**. **Nothing new is sent to
receive it** - the request above is unchanged, one line with the version
running. The ids of the messages you have marked Seen are kept in your
`config.json`, on this computer, so that a message does not come back; they are
never sent anywhere, and the service cannot tell which messages anyone has
read. An id for a message the service has stopped sending is forgotten at the
next check. With the update check switched off nothing is asked and no message
is shown, and a copy from the Microsoft Store never receives one.

**The answer may also name releases the FoxSDR team has withdrawn** (since
0.99.96), because one turned out to have a problem. A withdrawn release is not
offered as an update, and FoxSDR will not offer one even from an out-of-date
answer. If the version you are running is one of them, FoxSDR shows a short
notice recommending you update - or, if no fixed version is ready yet, saying so.
**Nothing new is sent to receive any of this**: the request is still one line
with the version running, and the service works out the rest from that. The
notice is shown only while the update check is switched on and never to a copy
installed from the Microsoft Store.

**Nothing is downloaded or installed unless you press the button.** When you
do, the installer is fetched over https and its SHA-256 is checked against the
digest the server published *before* the file is given a name anything could
run. A download that does not match is deleted.

Turn it off under **Settings -> Updates**. With it off the application never
contacts the update service, and never learns that a new version exists.

**A copy installed from the Microsoft Store asks the Microsoft Store instead,
never foxsdr.com** (since 0.99.53). Once per launch, when **Settings ->
Updates -> Ask the Microsoft Store for updates at startup** is ticked, FoxSDR
asks Windows' own Store service
(`Windows.Services.Store.StoreContext.GetAppAndOptionalStorePackageUpdatesAsync`)
whether it has a newer package for this copy. Nothing of FoxSDR's is sent in
that request - no version string, no identifier, nothing: Windows identifies
the app to Microsoft by the package identity it already holds, as it does for
the Store's own background updates. The answer (whether an update exists, and
whether it is marked mandatory) stays in the application. Nothing is
downloaded or installed unless you press **Install from the Microsoft Store**
*and* confirm the dialog Windows shows; the download and install are then
Microsoft's, under Microsoft's privacy statement. Untick the box and the
Store is not asked.

Why it defaults to on: version 0.55.0 fixed a fault that stopped every earlier
build from detecting any radio at all. Of the 49 people who had downloaded one
of those builds, 46 never returned to the website, and there was no way to
reach them - the downloads are anonymous, which is the point. Most of them are
probably still running it. A check that defaulted to off would have reached
exactly as many.

## The short version

- **Usage reporting is ON by default, and you can turn it off.** It sends the
  anonymous counts listed below and nothing else. Switching it off stops all
  reporting, including the report about a radio that did not open, and deletes
  the identifier described below. With Usage reporting, Diagnostics and the
  update check all off, FoxSDR contacts no server of its own.
- **While the application is open it also sends a small "still running" beat
  every five minutes** — the install identifier, the version, and nothing
  else — so we can count how many copies are running at a given moment.
  It is governed by the same switch: reporting off means no beats, ever.
- **Each usage report is sent once.** To remember that it has, FoxSDR leaves
  an empty file named `telemetry-sent-` plus 16 hexadecimal characters beside
  `config.json`. The characters are a checksum of the report already
  described here; the file holds nothing, and the next report replaces it.
  A second small file, `telemetry-stalls`, appears there only if the display
  has frozen on you: it holds your install identifier and a count (see
  **Display stalls, in full** below) and is removed when you turn reporting off.
  A third, `telemetry-health` (since 0.99.64), holds your install identifier and
  the failure counts that have not yet been sent (see **Failures that are not
  crashes, in full** below) and is removed in the same way.
- **No personal data is collected**, and no IP address or location is recorded.
- **Crash and freeze reports are written to your machine, and — if you leave
  Diagnostics on — the report *text* is sent on the next start.** Not from
  inside the crash: the program that just failed cannot safely open a network
  connection, so the report waits on disk until the next time you open FoxSDR.
  Exactly what it contains is listed field by field below. Since 0.99.69 that
  includes the **file names** of other programs' components that are loaded into
  FoxSDR - an overlay or a hook another program put there - never a folder or a
  version; a file name can say that a piece of software is installed on your
  computer, so it is stated here. **A full memory dump
  is never sent, under any setting**, and switching Diagnostics off stops the
  sending as completely as it stops the writing.
- **Nothing about what you listen to is ever collected** — no frequencies, no
  positions, no decoded messages. Not when reporting is on, not ever. This is
  about FoxSDR's *own* reporting (usage, crash, feature and bug reports); a
  fitted plugin is separate code with its own network access and its own
  choices, and **Plugins and your receiver's position** below covers what one
  can read and do with it.
- **The update check is ON by default, and you can turn it off.** Once per
  launch the application asks foxsdr.com whether a newer version exists. It
  sends **the version you are running and nothing else** — no identifier, no
  install id, no cookie kept — and it is not the usage report; the two share
  nothing. Nothing is downloaded or installed without you pressing a button.
  The answer may carry a short message from the FoxSDR team (since 0.99.79),
  shown until you press **Seen**; the ids of the messages you marked Seen stay in
  `config.json` on this computer, and nothing new is sent to receive one.
  A copy from the Microsoft Store asks the **Microsoft Store** instead, once
  per launch when its box is ticked, and never foxsdr.com; nothing of ours is
  sent (see **The update check** above).
- The application makes two other network requests, both part of fetching the
  plugin catalogue: to GitHub (raw.githubusercontent.com) for the public list,
  the first time you open the plugin store window in a session and whenever
  you press **CHECK NOW** in it, whenever you press Install or Update (unless
  the list was read in the last 30 seconds), and once more if a download then
  fails — nothing is fetched at startup — and, since
  FoxSDR 0.99.47, to foxsdr.com for a short regional list of plugins offered
  only in some countries. A plugin on that list downloads from foxsdr.com
  instead of GitHub. foxsdr.com decides what to answer from the two-letter
  country code Cloudflare works out from your connection's address, and it
  stores neither the code nor the address and records nothing about the
  request. Neither request carries an identifier, and the foxsdr.com request
  is not made when you have pointed the store at a different catalogue.
- **Since 0.99.74 you can add other people's plugin catalogues ("plugin
  sites"), and each one you add is one more address this application
  contacts.** Only you add one: **SITES** in the plugin store's top bar, an
  address you paste, and a box you have to tick that says the site is not
  reviewed by FoxSDR. Nothing is added, and nothing contacted, by FoxSDR on its
  own. Each site is read at the same two moments as the public list above (the
  first time you open the store in a session, and whenever you press **CHECK
  NOW**), after it, with a few seconds to answer. The request carries the
  address and path you gave and nothing else from FoxSDR — no identifier, no
  cookie, and a client name (`cascade-plugin-repo/1.0`) that is the same for
  every copy — so the site sees your IP address, as any web server does. The
  public list comes from raw.githubusercontent.com; a site is wherever its
  address says. A site's plugin files and pictures are fetched only from the same host
  as its catalogue, and only when you press **GET** or **UPDATE** on one of its
  plugins or open its page. Each site's catalogue is kept, unchanged, as
  `catalogue-<16 characters>.json` (with `.json.time`) in the plugins folder,
  named from a hash of its address, read back at start-up and deleted when you
  press **REMOVE** on the site; the addresses themselves are in the
  configuration file (`pluginSites`). The failure counts below (`plug_cat`,
  `plug_inst`) are the public catalogue's: a site that cannot be reached, or one
  of its plugins that fails to install, is not counted.
- **Since 0.99.72 the plugin store shows a picture of a plugin at work, and
  keeps the last catalogue it read.**
  - *The pictures.* When — and only when — you open one plugin's page in the
    store, FoxSDR fetches that plugin's pictures, one after another, from the
    address the catalogue gives for each (on raw.githubusercontent.com, the
    same place as the public list). The request carries **nothing but that
    address** — no identifier, no cookie, nothing about you or your machine —
    and is made only over https. The list of plugins does not fetch any
    picture. Each picture is limited to 4 MiB and checked against the digest
    the catalogue publishes before it is used; one that does not match is
    thrown away. A picture is kept on your machine as
    `store-cache\<digest>.png` in the plugins folder, so the next time its
    page opens it is read from there and nothing is requested; a picture the
    catalogue stops listing is deleted the next time the catalogue is read.
    A plugin that comes from the regional list shows no pictures, so that
    list never makes FoxSDR contact another address.
  - *The kept catalogue.* After every successful read of the public
    catalogue FoxSDR writes it, unchanged, to `catalogue.json` in the plugins
    folder (beside `installed.json`), with the time of the read in
    `catalogue.json.time`. Nothing is sent: it is read back at start-up so
    the store opens with the list it had last time, and is shown with its
    date when the catalogue cannot be reached. A file that does not read as a
    catalogue is ignored. The regional list is never kept. Delete the two
    files and the next read writes them again.
- The Satellites plugin, when it is fitted and tracking, fetches orbital
  element sets from CelesTrak about every twelve hours, falling back to a
  copy at foxsdr.com/tle/all.tle when CelesTrak does not answer. The request
  carries no identifier.
- Street maps. The first-time setup installs the Map Imagery plugin, which fetches map pictures from OpenStreetMap (tile.openstreetmap.org). Each
  request tells that server your internet address and which area the map shows, down to about a street when you zoom right in. Your position itself
  is not sent. Map pictures you have already seen are kept on your computer. Turning the plugin off stops these requests.
- Aircraft decoder. FoxSDR installs the ADS-B Aircraft Decoder plugin by itself, at the first start or after an update, even if you skip or close
  the setup. While it runs, unless you untick Online aircraft info + photos in its settings, it asks foxsdr.com, api.adsbdb.com and
  api.planespotters.net about aircraft you see and open; removing the plugin stops these requests.
- **The Airband section's airport lookup makes no network request.** The
  airport frequency table (the FAA's for the United States, OurAirports' for
  everywhere else) is built into FoxSDR. "Nearest airports" compares your
  receiver position with that table on your machine. How long each frequency
  has been heard is written beside it in `bookmarks.json`, on your machine,
  and is never sent.
- **A plugin can read your receiver's approximate position only if it says so
  when fitted**, and the Fitted modules / Plugin store windows show which ones
  do. See **Plugins and your receiver's position** below.
- **A feature request is sent only when you press SEND on the REQUEST A
  FEATURE page.** It carries the text you typed, an optional contact line, and
  which build you are running - never an identifier, never a frequency, never
  the log, never anything from your config. Exactly what it contains is listed
  field by field below.
- **A bug report or a dislike is sent only when you press SEND on the REPORT A
  BUG / DISLIKE page.** It carries which of the two you chose, the text you
  typed, an optional contact line, and which build you are running - the same
  as a feature request plus that one choice, and nothing else. It is not a
  crash report and carries nothing a crash report does. Listed field by field
  below.
- **`foxsdr-engine`, the receiver with no window, never uploads a crash or
  freeze report, and runs no update check and no "still running" beat on its
  own.** It does send the usage report of its previous run when its settings
  file has usage reporting on. See the next section.

## `foxsdr-engine`, the receiver with no window

`foxsdr-engine` is the same receiver without the window, for a service or a
computer with no desktop (the Linux tarballs carry it beside `cascade`, from the
release after 0.99.84; see `docs/headless-service.md`). Nothing about what you
listen to is collected by it either. What it does and does not send:

- **Crash and freeze reports are never sent from it. They stay on your machine.**
  The part of the program that uploads them belongs to the window application and
  is not in `foxsdr-engine`. With Diagnostics on in its settings file it writes a
  report to the same reports folder the window uses (setting `FOXSDR_DIAG_DIR` to
  a folder makes it write there instead), and leaves it there: nothing sends it,
  so nothing waits on disk to be sent. The reports are read where they are, with
  `foxsdr-reports`.
- **No update check and no "still running" beat run on their own.** Neither is
  started by the engine. (The support command `foxsdr-engine --update-check`
  asks the update service once, when you type it, exactly as
  `cascade --update-check` does.)
- **Usage reporting follows the settings file it is given, and is on by default.**
  Started with a settings file (`--config PATH`, or `--use-config` for the window's
  own), it reads that file as the window does. Where usage reporting is on, which
  is the state of a file that does not exist yet, it counts the run, keeps an
  install identifier in the file, and sends the previous run's usage report, the
  one described in the next section, when it next starts. Given the window's own
  settings file it is the same identifier and the same switch as the window's, so
  switching reporting off there switches it off here. **To keep a service from ever
  sending it, write `{"telemetryEnabled": false}` as the settings file before its
  first start**: the engine then sends nothing and writes no identifier (tested on
  Windows). Started with no settings file (no `--config`) it reads nothing,
  writes nothing and sends nothing.

## Radio failure reports and the radio journal (since 0.99.109)

> Written from `docs/radio-reports-contract.md`
> (its section 10 lists what a switched-off install sends). Not legal advice.

**When a radio does not open and Usage reporting is on, FoxSDR sends ONE report
about that failure, every time it happens - whether or not Diagnostics is on.**
The Diagnostics switch does not govern it; the Usage reporting switch does. With
Usage reporting off nothing is built, written or sent. The report does not wait
for the next start; it is written to your computer first, so a crash cannot lose
it, and sent as soon as it can be. (FoxSDR 0.99.109 to 0.99.114 also sent it
with Usage reporting off.)

**What such a report contains:** the radio's driver and model; **its serial
number** (see below); the radio's firmware and library version where FoxSDR
knows them; the reason the driver gave, with serial numbers, account names,
computer names, addresses and frequencies taken out and every file path replaced
by `<path>`; a class word for the reason (`busy`, `bind`, `absent`, `timeout`,
...); which part of FoxSDR tried to open it (the start-up restore, a radio you
picked, a retry of the saved radio, a patch-page radio, the automatic reopen
after a driver fault or after the radio dropped off USB and came back);
how many times that radio has failed in this run; how
long the open took and the sample rate asked for; whether you had already moved
on to another source; how many reports for this radio were not sent because of
the daily limit; whether Diagnostics was on; up to 40 radio-related lines of the
log, scrubbed the same way; the FoxSDR version, install channel and update
channel; the operating system and build and the processor architecture; and the
seconds since FoxSDR started.

If an RTL-SDR will not open because FoxSDR does not drive its tuner chip, the failure report also says which: "E4000" or "unidentified".

**With Usage reporting off** no report about a radio is made or sent. (FoxSDR
0.99.109 to 0.99.114 sent one that carried **no install identifier, no session
identifier and no sequence number**, only a random number made for that one
message; the website still answers those versions but no longer keeps any radio report, radio journal entry or running-radio notice they send. From 0.99.115
FoxSDR does not send it.) As with every report, the network necessarily shows
your address to the server; the server does not read, log or store it.

**With Usage reporting on** (the default) FoxSDR also keeps a **radio journal**:
every event in the life of every radio - a radio FoxSDR saw (including one it
cannot open because no usable driver is bound to it), each open and what it
asked for, on Windows which USB controller the radio is plugged into (the maker
and model numbers of that part of your computer), how many hubs are between them
and which port it is in, the settings applied (sample rate, bandwidth, gain mode and value,
frequency correction in ppm, bias tee, antenna port name, direct sampling,
decimation, and **the band the radio was in by name, such as "fm-broadcast" -
never the frequency**), once a minute how the radio's stream is doing (samples
per second achieved, samples dropped, buffer fill, USB errors), each recovery,
and how and why the radio closed; when a radio stops other than at your request, whether the computer had slept while it was open (or in the 60 seconds before), and how many seconds after waking it stopped; if the same radio is seen again within two minutes of a close you did not ask for, how many seconds that took; and, when a setting is refused as outside what the radio can do, what asked for it (a typed figure, the band list, the scanner, a bookmark, a plugin preset or a restore of your settings), never the value - and, once a session, a description of the
machine around it: processor model (without its clock speed), thread count,
memory, graphics adapter and driver version, the USB host controllers' product
names, the audio system in use, how many displays and each one's scaling. The
journal and that description carry your install identifier. The first launch
of an install also sends a **first-session record** (the same anonymous counts
as the usage report, about a minute in, again when something fails, and once
more when you close that first run) so that
people who run FoxSDR once are counted.

If an SDRplay radio is slow to answer, FoxSDR's report says which operation it was, how long it waited in milliseconds, and whether you kept waiting, cancelled or restarted the SDRplay service.

Turning **Usage reporting** off stops the journal, the machine description, the
first-session record, the still-running beat, the usage report and the radio
failure report, deletes the install identifier, and deletes everything that was
queued to be sent, including any radio failure report waiting. It sends nothing
about your radios or your use. (In 0.99.109 to 0.99.114 it did **not** stop the
radio failure report.)

**Never in any of it:** a tuned or centre frequency, a bookmark, the name of a
file or recording, anything decoded, a position, an IP address or host name, a
user or computer name, a file path. FoxSDR removes these, or never writes them,
before it sends anything. The server checks again, but it can only check what it
can recognise. It refuses a message that has a field NAMED with any of: freq,
hertz, centre, center, tuned, bookmark, position, latitude, longitude, gps,
ipaddr, hostname, username, filename, folder, decoded, callsign, password,
secret, a name ending in hz, or exactly lat, lon, lng, ip, user, path, file or
token. It also refuses a message in whose reason, radio log lines, radio model,
firmware name, library name or hardware names (antenna port, USB host
controller, processor, graphics adapter) there is a Windows drive path (such as
C:\...), a network share path, a path in a user folder (\Users\..., /Users/...,
/home/...), an IPv4 address (except one starting 127), the radio's own serial
number, or a number followed by Hz, kHz, MHz or GHz. It cannot recognise, inside
a sentence, a person's or a computer's name, a host name, a file name without a
folder, a bookmark's name, decoded text, a position, a path that does not start
with a drive, a share or a user folder, or a frequency written without a unit:
for these, what FoxSDR removes or never writes is the protection.

**The serial number is collected.** A failure report carries the radio's serial
number, as its own field. It lets two reports, from two computers or two days,
be recognised as the same physical radio, so a faulty unit can be told from a
fault in FoxSDR or in a driver, and a radio can be found again when somebody
quotes its serial. It identifies a radio, not you; but with Usage reporting on
it is held with your install identifier, so it should be treated as personal
data. Serial numbers are still removed from everything else FoxSDR sends (the
usage report, the crash and freeze reports, the diagnostics bundle).

**How long it is kept:** radio failure reports and the radio journal are **kept
indefinitely** (crash reports are kept 90 days). **To have them deleted:** write
to the contact address on the website quoting your install identifier (Settings
shows it while Usage reporting is on) - every message from that install, and the
radios only that install reported, are erased. A failure report sent by FoxSDR
0.99.109 to 0.99.114 with Usage reporting off has no install identifier, so it
cannot be found by one; it is erased by quoting the radio's serial number.
FoxSDR 0.99.115 and later send no such report.

**If a daily limit stops a report,** the server is told: at most 100 failure
reports and 3,000 journal events are sent per install per day, the first of each
kind of failure of each radio is always sent, the newest later one is kept and
sent at the day's end, and the number not sent is stated in it.

**Where the data goes:** `https://telemetry.foxsdr.com` (the Worker in
`telemetry-worker/`), which forwards these messages to the FoxSDR site. Each
message is first written to the `radio-reports` folder beside `config.json` and
then sent; one that cannot be sent is kept there and tried again for up to 14
days, then deleted.

## What is sent when usage reporting is enabled

One report per launch, describing the session that just finished:

| Field | Example | Why |
|---|---|---|
| Install identifier | `4f9c…` (32 random hex characters) | Tells 100 users apart from one user launching 100 times. Generated at random on your machine on first run, and **deleted when you turn reporting off**, so a later change of mind cannot be joined back to it; not derived from your hardware, network or name. |
| Application version | `0.48.0` | Whether people update, and whether an auto-updater is needed. |
| Operating system | `Windows 10.0.22631` | Which platforms are actually used, Windows or Linux, and which OS versions still matter. |
| Architecture | `x64` | As above. |
| How it was installed | `installer` | One of `store` (Microsoft Store), `installer` (the Windows installer), `appimage`, `tarball` (the two Linux downloads) or `android`. Read from the running program, not recorded at install time. It cannot tell foxsdr.com from GitHub, because they serve the same files. |
| Update channel | `stable` | Since 0.99.96. The Updates setting that says which releases FoxSDR is offered: `stable` (the default) or `beta`. It is sent in the field `uch` and is one of those two words or empty - nothing else can be sent. It lets a version's crash and failure rates be read separately for the beta copies, so a problem in a release can be seen before it is offered to everyone on stable. |
| First run | `2026-09-29` | The day - never the time - your install identifier was created, in UTC. **Deleted with the identifier** when you turn reporting off. Tells new users from long-standing ones. Empty on copies whose identifier is older than FoxSDR 0.99.47. |
| First version | `0.99.47` | The version that created the identifier - which download you started from. Deleted with it, like the first run. |
| Launch count | `12` | Whether the software gets used more than once. |
| Crash count | `1` | How often it fails. It counts every session that ended without shutting down - a crash, but also a window ended from Task Manager, a power cut - so it is the sum of the four rows below plus any from before FoxSDR 0.99.69. |
| Unclean exits: died | `1` | Since 0.99.69. How many of those endings were a fault in FoxSDR: it crashed, or its window had stopped drawing and was then ended. A bare number, never reset, like the crash count. |
| Unclean exits: killed | `0` | Since 0.99.69. How many were ended from outside while FoxSDR was working normally - Task Manager, `taskkill`, an installer, a closed console window. A bare number. |
| Unclean exits: ended by the system | `0` | Since 0.99.69. How many were Windows closing the session (a log off or a shutdown). A bare number. |
| Unclean exits: unknown | `0` | Since 0.99.69. How many left nothing to tell them by (Diagnostics off, or a power cut). Every unclean exit is in exactly one of these four, so the four add up to the exits counted since 0.99.69. A bare number. |
| How far it had got | `shutdown-plugins` | Since 0.99.119. Only after a run that did not close properly: which stage that run had reached, one word from a fixed list. Sent only with Diagnostics on. |
| Display stalls | `0` | How many times the window froze because the display driver was waiting, not FoxSDR (a monitor switched off, a graphics-driver reset, a remote session reconnecting) - a bare number, with no stack, no driver name and no time of day, and zero for almost everyone. |
| Failure counts | `radio_fail.rtlsdr.busy=2` | How many times something quietly did not work, as counts of a **fixed list of kinds** (see **Failures that are not crashes, in full** below): a radio that would not open (the driver and one of eight reasons), no sound output, an update or a plugin install that failed, a plugin refused at load, a recording that could not start - and how many radios and outputs *did* open, so that a failure has something to be compared with. From 0.99.65 the same field also carries how many frames of the window took a quarter of a second or more and which part of the frame the time went in (`slow.rail.250ms=3`), and how many times FoxSDR met a fault at one of a fixed list of places and carried on (`recovered.audio=1`). Words from that list and numbers, never a device name, a serial number, a path, a frequency or any message text. Empty for most people. The field and the failure counts in it: since 0.99.64. Slow frames and recoveries in it: since 0.99.65. |
| Session length | `3600` seconds | Whether sessions are minutes or hours. |
| SDR model | `uhd b200` | Which radios to prioritise. **Serial numbers and network addresses are stripped** before sending. **Since 0.99.120** this is the model of the last real radio that opened successfully during the run (radio 1's if it opened one, otherwise the last one opened on another radio or on the Patch page), kept until you close the program, even if that radio has since been stopped, unplugged or replaced by the test generator; one model, never a list. Until 0.99.119 it was the model of the radio open on radio 1 at the moment the record was made, and empty if there was none. Empty when no real radio opened in the run (the test generator, a recording and a sound card do not count). Nothing is kept or sent while Usage reporting is off. Until 0.99.88 a radio opened from a row that was no longer in the Source list (an rtl_tcp or Pluto address typed after the last scan, or a radio reopened at startup) could be sent as the text it was opened with, which held its serial number or the address and name of the computer serving it; from 0.99.88 such a radio is sent by its family name (`RTL-SDR`, `rtl_tcp server (network)`), and the usage service itself has thrown away any serial or address in this field since 24 October 2026, whatever version sent it. |
| Most radios running at once | `3` | Since the multi-radio release. A bare whole number from 1 to 8: the highest number of receivers that were running at the same moment during the session (1 for everyone who uses one radio). Which radios, and what they were tuned to, are not sent. It tells how far the several-radio screen is used and how many radios a machine is asked to run. |
| Demodulators used | `WFM: 3000s` | Which modes justify further work. |
| Panels opened | `map, decoded` | Which features are used. |
| Which window | `new` | Since 0.99.109. Which of the two program windows the session used: `new` or `legacy`, and nothing else. |
| Plugin menus | `simple` | Since 0.99.119. Which of the two plugin menus the window was using: `simple` or `expert`, and nothing else. It is how we learn how many people use each. It says nothing about your plugins or about when you changed it. |
| Installed plugins | `ADS-B 1.0.0` | Which decoders justify further work. A plugin you installed from a plugin site you added (since 0.99.74) is a fitted plugin like any other: its name and version appear here, and the address of the site does not. |

That is the complete list. The payload is asserted field-by-field by an
automated test (`tests/test_telemetry.cpp`), in **both** directions, and the
same test reads this table: a field added to the report without a row here
fails it, and so does a row here that the report does not send. A new field
cannot be added without that test failing and this document being updated with
it.

**Display stalls, in full (since 0.99.62).** A freeze that FoxSDR's freeze detector decides was
the display driver waiting (see `kind: stall` under *Crash and freeze reports*)
is kept on your machine and never uploaded. What the usage report carries about
those is the number of them, and nothing else. To make sure a freeze you end
from the taskbar is still counted, the number is kept in a small file named
`telemetry-stalls` beside `config.json`, holding your install identifier and that
one number; it exists only once there has been a stall to count. After the
report that carries a number has been accepted by the server the number is taken
off; if the report could not be sent it stays and goes with the next one.
Switching usage reporting off removes the file, and a file left by an earlier
identifier is ignored. The detector is part of **Diagnostics**: with Diagnostics
off nothing is detected, so nothing is counted.

**How an unclean exit ended, in full (since 0.99.69).** The crash count has always
counted every session that never wrote its "closed normally" mark, and that is
four different things: FoxSDR failing, somebody ending it from outside, Windows
closing the session, and an ending nothing can explain. The usage report now
carries four more bare numbers (`exits_died`, `exits_killed`, `exits_ended`,
`exits_unknown`) that say which. They are lifetime counters kept in `config.json`
beside the crash count, never reset, and from 0.99.69 on every unclean exit
adds one to the crash count and one to exactly one of them. Nothing from the
failure itself is added: no report text, no exit code, no module name, no time.
The class is chosen on your machine, at the next start, from what **Diagnostics**
has already written there - the report the program's own crash handler wrote, or
the report the watcher process (the "sentinel", see below) wrote when the program
ended - by its kind and by the fixed sentence its reason begins with:

- **died** when the previous session left a crash report from FoxSDR itself; a
  sentinel report of a crash exit code, of a window that had stopped drawing, or
  of an ending before the first frame with a crash exit code; or a freeze report
  with nothing after it.
- **killed** when it left a sentinel report of an ending from outside while the
  window was drawing (Task Manager, `taskkill`, a closed console window); of an
  ending before the first frame with an exit code that is not a crash; or a
  display-stall report with nothing after it.
- **ended by the system** when it left a sentinel report that Windows was closing
  the session.
- **unknown** when it left none of those: Diagnostics off, a power cut, a previous
  run that did not record when it began, or no report.

With Diagnostics off nothing is read and every unclean exit is `unknown`. The
start time of the session is kept in `config.json` (`telemetrySessionStarted`) so
that only reports written since the previous session began are looked at; it is
not sent. The same sentence is written to the diagnostic log at start-up
(`previous session ended: killed (...)`), and nowhere else.

From FoxSDR 0.99.119, with Diagnostics on, the report also says in one word from a
fixed list how far that run had got, such as starting, running, or unloading
plugins while closing, and on Linux whether a signal ended it. FoxSDR keeps that
word as a number in a small file named `telemetry-exit-phase` beside your
settings.

### Failures that are not crashes, in full (since 0.99.64)

**Why.** Version 0.55.0 fixed a fault that stopped every earlier build from
detecting any radio at all - and 46 of the 49 people who had one never came
back, because the application did not crash: it simply did not work, and nothing
told us. A crash report cannot see that. So the usage report also carries *how
many times* something quietly failed, and nothing about what, where or on what.

**What is sent.** One extra field, `health`: a short text of `kind=count` pairs
from the **fixed list below**, for example
`radio_open.rtlsdr=1,radio_data.rtlsdr=1,radio_fail.rtlsdr.busy=2,sound_ok.wasapi=1`
(an RTL-SDR that opened once and delivered samples, failed to open twice because
another program had it, and sound that played through WASAPI). It is the empty
text when nothing failed. The field arrived in 0.99.64 with the failure counts;
slow frames and recoveries (the last two events below) ride in it from 0.99.65, so
a report from 0.99.64 or earlier says nothing about them either way.

**It cannot carry anything else.** FoxSDR builds each kind from a fixed table and
sends nothing that is not in it; the receiving server throws away anything that
is not in the same table, and refuses to keep more than 24 different failure kinds
(8 of them radio failures), 8 different slow-frame kinds, 8 different recoveries,
a count above 999, or a text longer than 832 characters.
Where a reason is read off what a driver said ("the radio is already in use by
another program"), FoxSDR reads it, picks one of the eight words below and
**throws the sentence away**: no message, device name, serial number, USB
address, file name, folder, frequency or position is ever kept or sent. A test
holds the code, the server and this page to the same list, in both directions: a
word cannot be added to one without the others.

**When it is counted.** Only while **Usage reporting** is on **and Diagnostics is
on** - the same rule as the display stalls - and nothing is counted on the
signal-processing or audio threads: each count is made where the decision is,
when a radio is opened, a sound output is opened, a download finishes. The saved
radio is the first thing FoxSDR opens, before it has read your settings; a
failure then is held in memory until it has, and dropped if reporting is off.
Some kinds are counted once a session however often they repeat (marked below).

**Where it is kept until it is sent.** In a small file named `telemetry-health`
beside `config.json`: your install identifier on the first line, then one
`kind=count` per line, and nothing else. It is written by a short thread of its
own so that the window never waits for the disk, and it is on disk almost at
once - so a failure in a session that then crashes, or is ended from the
taskbar, is still reported. It is removed when it holds nothing, and when you
switch usage reporting off (a file left by an earlier identifier is ignored). The
report sent at start-up describes the *previous* session, so it carries what
earlier sessions left in the file, and what this run counts goes with the next
report: a failure of this version is never filed under the last one. What a
report carried is taken off only once the server has accepted it; if it could
not be sent, the counts wait for the next one.

**Slow frames (since 0.99.65).** The window is drawn in frames, about 8
milliseconds each on a healthy machine. FoxSDR times each frame and the parts of
it with two clock readings a part (no text, no allocation, no disk), and a frame
that takes **250 milliseconds or more** is counted once: under the part of the
frame that took most of it (the scope table below - FoxSDR's own parts of the
window, such as `rail` or `spectrum`, never anything of yours) and under how slow
it was (`250ms` for 250 ms to under a second, `1s` for one second to under five,
`5s` for five seconds or more). So `slow.rail.250ms=3` is three stutters in the
rail's part of the frame. Time you spent answering a Windows prompt, or dragging
or resizing the window, is taken out and never counted: `user-wait` is the one
part of the frame that is **not** a word of the list. A frame while the window was
minimised or a display change was settling is not counted. It is counted on the
window's own thread, which hands the file write to the thread of its own (never the
signal-processing or audio threads), and a record carries at most the **eight
worst** kinds - the longer slowness first, then the higher count; what does not
fit stays in the file for the next record.

**What FoxSDR recovered from (since 0.99.65).** Where the program meets a fault
and carries on without telling you - the sound output died and was restarted, a
radio driver faulted and the radio was reopened, a settings file could not be
written - it counts that it did, with one fixed word for the place (the table
below). It never records what went wrong, on which device, or with what message.
A recovery that can repeat by itself is counted once a session (marked), the
others each time; a record carries at most eight different ones.

**How far a session got (since 0.99.96).** A radio that cannot be heard crashes nowhere,
so nothing used to count it. A session now says which of a few stages it reached -
the program started, the window drew, a radio was listed, a radio was opened, the
speakers played, a browser was served the spectrum - and whether it *worked*: a radio
open, sixty seconds of its samples flowing, and the speakers (or a browser) reached.
The website turns that into "what share of sessions achieved a working radio" and "where
sessions stop", per version. Each stage is one fixed word, counted once a session; the
record carries nothing else about it - no device, no driver, no time of day, no timing
but the one sixty-second rule.

**Events.** `<driver>`, `<api>`, `<why>`, `<class>`, `<scope>`, `<tier>` and
`<what>` are words from the tables that follow.

| Event | Counted when |
|---|---|
| `reached.<stage>` | Since 0.99.96. The session got as far as the stage the word names (the table below). Once a session for each stage. |
| `scan_none` | A scan of the radios found none at all - nothing from FoxSDR's own USB listing and nothing from SoapySDR. Once a session. |
| `radio_open.<driver>` | A radio opened: the saved radio at start-up, one chosen in the Source list, one on the patch page. |
| `radio_data.<driver>` | An opened radio's samples reached the display (the first spectrum picture made from them). |
| `radio_fail.<driver>.<why>` | A radio would not open. |
| `sound_ok.<api>` | The speakers played at some point in the session. Once a session. |
| `sound_fail.<api>.<why>` | The sound output could not be opened. Once a session for each kind. |
| `upd_check` | An update check did not complete (foxsdr.com, or the Microsoft Store for a Store copy). |
| `upd_dl` | An update download did not complete. |
| `upd_verify` | An update downloaded and did not match its published checksum, and was discarded. |
| `upd_run` | The installer could not be started, or the Microsoft Store's install request failed. |
| `upd_step.<step>` | Since 0.99.118. Which update steps happened: `shown` (a newer version was offered on screen), `download` (Download was pressed), `verified` (a download matched its published checksum), `install` (Install was pressed), `notnow` ("Not now" was pressed), `off` (the Updates tick is off). Once a session for each step. |
| `plug_cat` | The plugin catalogue could not be fetched or read. The public catalogue only: a plugin site (since 0.99.74) that cannot be reached is not counted. |
| `plug_inst.<class>` | A plugin install failed. The public catalogue's plugins only: a failed install of a plugin from a plugin site is not counted. |
| `plug_load.<class>` | A plugin was refused at load. Once a session for each kind. |
| `rec_fail` | A recording could not be started: its file could not be opened. |
| `setup.<kind>.<family>` | Since 0.99.107. What FoxSDR's first-run radio check found on this computer, one count for each radio it found on the USB bus (or one for none): whether the radio is usable, is on the wrong driver, is missing its vendor software, is set up but not listed by FoxSDR, or no radio was found at all. A check run again counts only a finding it has not already counted. Once a session for each finding. |
| `slow.<scope>.<tier>` | Since 0.99.65. A frame of the window took 250 ms or more: one count for each such frame, under the part of the frame that took most of it and the tier it reached. Not once a session - how many is the question. |
| `recovered.<what>` | Since 0.99.65. FoxSDR met a fault at the place the word names and carried on. |

When Usage reporting and Diagnostics are on, FoxSDR also counts which update steps happened, such as a newer version being shown or Download being pressed. These are counts only.

**Drivers.** The kind of radio driver, the same word the diagnostics already use.
A name FoxSDR does not know is `other`.

| Word | Which |
|---|---|
| `rtlsdr` | RTL-SDR dongles, through FoxSDR's own driver |
| `hackrf` | HackRF |
| `airspy` | Airspy R2 / Mini |
| `airspyhf` | Airspy HF+ |
| `sdrplay` | SDRplay RSP, through the SDRplay API |
| `mirisdr` | Mirics-based dongles |
| `rx888` | RX888 |
| `pluto` | ADALM-Pluto |
| `aor` | AOR digital I/Q interface |
| `hydrasdr` | HydraSDR RFOne |
| `rtltcp` | a remote RTL-SDR, through an rtl_tcp server on a network (since 0.99.70) |
| `soapy` | anything opened through a SoapySDR module |
| `soundcard` | a sound card used as the radio's input |
| `other` | none of the above |

**Why a radio would not open.** Read off what the driver said, then the text is
dropped. Anything not recognised is `other`.

| Word | Meaning |
|---|---|
| `busy` | another program has it |
| `driver` | the driver, the vendor's API or its service is missing or not running |
| `bind` | present but not reachable: not bound to WinUSB, or no permission on the device |
| `absent` | not there (any more): unplugged, or no radio at that address |
| `timeout` | it did not answer |
| `vendor` | the vendor's driver reported an error of its own |
| `rate` | it would not run at the sample rate asked |
| `control` | the radio refused or never completed a USB control transfer while being set up |
| `other` | none of the above |

**Audio host APIs.** The sound system's kind - never the name of the output
device, which is often a person's name. `none` means FoxSDR did not get as far as
one.

| Word | Which |
|---|---|
| `mme` | Windows MME |
| `dsound` | Windows DirectSound |
| `wasapi` | Windows WASAPI |
| `wdmks` | Windows WDM-KS |
| `asio` | ASIO |
| `alsa` | ALSA |
| `jack` | JACK |
| `oss` | OSS |
| `coreaudio` | Core Audio |
| `none` | no host API reached (no default output, PortAudio did not start) |
| `other` | none of the above |

**Why the sound output would not open.** From the sound system's own error code,
not its text.

| Word | Meaning |
|---|---|
| `nodevice` | no output device, or not the one asked for |
| `busy` | the device is in use or unavailable |
| `format` | the device would not take the rate or channel layout |
| `host` | the operating system's audio layer reported an error |
| `other` | none of the above |

**Plugin install failures.**

| Word | Meaning |
|---|---|
| `net` | the download did not complete |
| `hash` | the file did not match its published checksum and was discarded |
| `write` | the disk refused it (the folder, the temporary file, the final move) |
| `other` | refused before any download (not built for this FoxSDR, an unsafe file name) |

**Plugin refusals.**

| Word | Meaning |
|---|---|
| `abi` | built for a different plugin interface version than this FoxSDR (its description says so, or it declines this version) |
| `retired` | older than the catalogue's minimum supported version |
| `load` | could not be loaded as a module, or its description was refused |

A file in the plugins folder that is not a plugin at all is not counted.

**Setup kinds.** The first word of a `setup` event: the one fact the check reached.

| Word | Meaning |
|---|---|
| `usable` | the radio has the right driver and its vendor software, and FoxSDR can list it |
| `wrong-driver` | the radio is on the bus with the wrong driver, or none (an RTL-SDR still using the television driver Windows gives it, for one) |
| `vendor-missing` | the radio is on the bus but the vendor software it needs (the SDRplay service, UHD) is not installed |
| `not-visible` | the radio and its software look right but FoxSDR's own scan did not list it |
| `no-device` | no radio FoxSDR knows was found on the bus |
| `not-checked` | the bus could not be read, or this computer is not one the check reads (it reads Windows only) |

**Setup families.** The second word of a `setup` event: the kind of radio the finding is about. `none` is a finding about no particular radio (`no-device`, `not-checked`).

| Word | Which |
|---|---|
| `rtlsdr` | RTL-SDR dongles |
| `airspy` | Airspy R2, Mini, HydraSDR |
| `airspyhf` | Airspy HF+ |
| `hackrf` | HackRF |
| `sdrplay` | SDRplay RSP (and the Mirics chips behind it) |
| `usrp` | Ettus USRP |
| `lime` | LimeSDR |
| `none` | no particular radio |

The check itself - the USB listing it reads, the driver names and the ids it sees - stays on this computer and reaches only the page and the diagnostics log. What is counted is the two words above and nothing else: no device name, no driver name, no serial, no id.

**Slow-frame scopes.** The parts of a frame, FoxSDR's own names for them, spelt as
the application spells them. A scope's time is its own: time in a part opened
inside it belongs to the inner one. `user-wait` - time a person set the pace of -
is not in this table because it is never counted.

| Word | The part of the frame |
|---|---|
| `events` | the operating system's message pump |
| `frame-start` | a pending theme, language or scale change, and the start of the frame |
| `pre-draw` | key bindings and the requests of the web server and plugins |
| `plugin-panels` | the plugins' own windows |
| `toolbar` | the cabinet and the top bar |
| `rail` | the menu column |
| `spectrum` | the receiver's centre: spectrum and waterfall |
| `patch` | the patch page |
| `status` | the status column |
| `dialogs` | dialogs and menus |
| `polls` | the once-a-frame checks of radios, sound, updates, the catalogue and the like |
| `saves` | saving bookmarks, markers and the settings file |
| `render` | building and drawing the picture |
| `present` | handing the picture to the display, which on a synchronised display is mostly waiting for it |
| `recorder` | starting, stopping and arming a recording |
| `plugins-reload` | unloading every plugin and loading them again |
| `startup` | the first 30 frames of a run, which are known to be long |
| `other` | everything not inside any of the above |

**Slow-frame tiers.** How slow, as the widest of three bands the frame reached.

| Word | The frame took |
|---|---|
| `250ms` | 250 milliseconds to under one second |
| `1s` | one second to under five |
| `5s` | five seconds or more |

**Recovered from.** The places, one word each. A fault that is not at one of
these places is not counted at all. "Once a session" marks a place that can repeat
by itself, so a count of 1 means "this session had it".

| Word | FoxSDR met this and carried on |
|---|---|
| `audio` | the sound output stopped and the watchdog restarted it. Once a session. |
| `reopen` | a SoapySDR radio's driver faulted and FoxSDR reopened the radio by itself. Once a session. |
| `srcthread` | a radio driver's read never returned when the receiver was stopped, and FoxSDR let the thread go rather than freeze the window. |
| `vendorcall` | a call into a SoapySDR vendor module did not return in time and was let go. |
| `ringdrop` | the radio delivered samples faster than they were taken off and some were dropped. Once a session. Filed only for a minute that lost at least 0.05% of its samples: a blip of a few milliseconds at the start of a stream is logged on the machine but makes no report. |
| `dspexc` | the signal-processing thread threw an error that was caught, and the receiver stopped rather than the program. |
| `cfgsave` | the settings file could not be written. Once a session. |
| `enumchild` | the helper that lists SoapySDR radios died and was contained. Once a session. |
| `pluginapi` | a plugin's call into FoxSDR threw an error and was answered with a default. Once a session. |
| `webroute` | a web-interface handler threw an error and the server answered with a failure. Once a session. |
| `patchload` | a saved patch loaded with connections left out. |
| `sdrenum` | the SDRplay service did not answer a scan, and the scan was let go. Once a session. |
| `sdrlost` | the SDRplay API session was lost and SDRplay is shut for the rest of the session. Once a session. |
| `audiolead` | the audio buffer was made deeper, by itself, because this computer fell behind: a minute in which the sound card ran out of audio three times or more. Once a session. |
| `viewport` | the graphics driver refused FoxSDR a second window for a page torn off the main one, and every page was kept inside the main window instead. Once a session. |
| `readerleak` | a radio driver's reader did not stop when asked and was let go; the radio is left to the operating system until FoxSDR is restarted. Once a session. |
| `closeleak` | a sound device did not close in time and the close was left to finish on its own. Once a session. |
| `linkstranded` | the SDRplay driver was still delivering samples after it was told to stop, and its link was left behind rather than torn down under it. Once a session. |
| `streamrestart` | a radio's sample stream stopped and a restart was started. Once a session. (SoapySDR radios only since the outcome words below; older versions sent it for every restart.) |
| `tunerretry` | the RTL-SDR refused a command and accepted it on a retry. Once a session. |
| `latecall` | a radio driver took seconds to answer a request, and other changes were held until it did. Once a session. |
| `scanlimit` | the search for radios ran out of time: some drivers were skipped, or the bus was walked inside the application instead of in its helper. Once a session. |
| `usbstuck` | a USB device did not answer its probe and was left out of the list of radios. Once a session. |
| `ratesdefault` | a radio's firmware did not list its sample rates and a built-in default list was used instead. |
| `gainrefused` | the radio refused the remembered automatic gain and stays on manual gain. |
| `ppmrefused` | the radio refused its frequency correction, which is therefore not applied. |
| `iqfilegone` | the saved recording did not reopen at start-up and the signal generator runs instead. Once a session. |
| `cataloguebad` | a kept plugin catalogue was unreadable and was ignored until the next fetch. Once a session. |
| `catstop` | the CAT control server could not stop all of its connections in time and gave up waiting. |
| `filekept` | a damaged settings, bookmarks or markers file could not be set aside, so nothing is saved over it this session. Once a session. |
| `takeheader` | a recording could not be finalised when it ended and keeps the header it was opened with. |
| `sentinelgone` | the watcher that reports an ending FoxSDR cannot report itself did not start, or ended early, so such an ending this session would go unreported. Once a session. |
| `displaywatch` | FoxSDR could not subscribe to the screen's on and off state, so drawing continues while the screen is off. Once a session. |
| `devlatch` | the SDRplay service reported a stream failure and FoxSDR marked the radio as failed until it is started again. Once a session. |
| `softgl` | the window is drawn by FoxSDR's own software OpenGL renderer, because the graphics driver's could not be used (or because it was asked for). Once a session. |
| `pluginfault` | a call into a plugin faulted (an access violation, say) and FoxSDR absorbed it instead of dying with it: the plugin was switched off for the session and the program carried on. Counted each time. No plugin's name or version is in it. |
| `pluginquarantine` | FoxSDR switched a plugin off for the rest of the session because it faulted, threw, or never returned. Counted each time. No plugin's name is in it. |
| `pluginwedge` | a call into a plugin never returned within its allowance (or an unload timed out inside one), and FoxSDR let go of it, switched the plugin off and wrote a freeze report naming it. Counted each time. |
| `pluginoveruse` | a call into a plugin took longer than the allowance FoxSDR gives that kind of call, but returned. Once a session. |
| `threadwedge` | one of FoxSDR's own worker threads (the signal processing, the radio's reader, the settings keeper, a server, a disk job) stopped answering for longer than its allowance, and the watchdog wrote a freeze report naming it. Once for each time a thread stops; it is counted again only after the thread has answered again. |
| `companioncrash` | a program that one of your plugins runs beside FoxSDR (a decoder in a program of its own) ended unexpectedly, and the plugin carried on without it. Counted by how many times the plugin reports it, at most one report a minute for each plugin. No plugin's name and nothing the program said is in it. Not sent by any release until the usage Worker accepts the word. |
| `companionstall` | a program that one of your plugins runs beside FoxSDR stopped answering and the plugin stopped it. Counted the same way, and held back the same way. |
| `companionbreak` | the link between one of your plugins and a program it runs beside FoxSDR broke. Counted the same way, and held back the same way. |
| `companiongaveup` | one of your plugins stopped restarting a program it runs beside FoxSDR after it kept failing. Counted the same way, and held back the same way. |
| `streamback` | a radio's sample stream stopped, FoxSDR restarted it, and samples flowed again. Once a session. Counted when the restart has finished, not when it starts. |
| `streamfail` | a radio's sample stream stopped and restarting it did not bring it back; the radio was closed. Once a session. |
| `usbreopen` | a radio stopped answering on USB, FoxSDR closed and reopened it, and samples flowed again. Once a session. |
| `usbreopenfail` | a radio stopped answering on USB and reopening it did not bring it back; the radio was closed. Once a session. |
| `pluginload` | a plugin from FoxSDR's own catalogue would not load. Not counted under this word (`plug_load` counts it): with usage reporting and Diagnostics both on, a problem report names the plugin's catalogue id, its version and why (one fixed word), with no log lines, at most three plugins a session. Once a session. |

**Stages reached.** One word each, in the order a session reaches them. `launched` is
counted by every session that measures the stages, so a record's `reached.launched` is
how many sessions it describes, and a record with no `reached` word at all comes from a
build that did not measure them - which is not the same as a session that got nowhere.

| Word | The session reached this |
|---|---|
| `launched` | FoxSDR started and read its settings. |
| `window` | the window drew its first frame. |
| `enumerated` | at least one radio was listed (a scan, or FoxSDR's own list, found one). |
| `streaming` | a radio was opened. |
| `audio` | the speakers played. |
| `webspectrum` | a browser was served a spectrum picture by FoxSDR's web interface. |
| `working` | a radio was open, sixty seconds of its samples flowed, and the speakers played or a browser was served the spectrum. |

### The "still running" beat

While the application is open, and only while usage reporting is on, it sends
one very small message every five minutes:

| Field | Example | Why |
|---|---|---|
| Install identifier | `4f9c…` (the same one as above) | So five beats from one copy count as one running copy, not five. |
| Application version | `0.65.0` | So "running now" can be split by version. |
| Beat marker | `1` | Tells the receiving end this is a beat, not a session report. |

Nothing from the session rides along: no modes, no panels, no radio model, no
durations. The launch report above exists because it cannot say who still has
the application open — a report is written when the application *starts* — and
the beat exists solely to answer that one question honestly. Beats are stored
apart from the session reports, so none of the usage figures change meaning.
This payload is held to exactly these three fields by the same automated test
as the launch report, and the same switch stops it: reporting off, no beats.

## Beta tester usage — what is sent when a tester code is set

This is a **separate, independent** switch from usage reporting above — a
different credential, a different purpose, and turning one on or off has no
effect on the other. It exists only for people who have joined the tester
list on foxsdr.com and been given a tester code or a tester link: pasting
that code into Beta tester (System) is what turns this on, and it is tied to
that one tester's own entry so the owner can tell which features they said
they would cover they actually used. **With no code entered, nothing on this
page is collected or sent, ever.**

**The link, and the confirmation prompt.** The tester portal's "Link FoxSDR"
button opens `foxsdr://beta?t=<app token>` in your browser, which Windows
hands to FoxSDR. The `foxsdr:` scheme is registered by the installer, not by
the application itself — for the ordinary, machine-wide install (the default;
it asks for administrator approval) it is registered **for the machine**,
so it works no matter which Windows account opens the link; only a
`/CURRENTUSER` install registers it for your own account alone
(`installer/cascade.iss`'s `[Registry]` section, `Root: HKA`). A Store install
declares the same activation in its manifest. **Nothing is stored the moment
the link is opened.** FoxSDR first asks the site who the token belongs to —
one network request, `GET /api/beta/app-token/me`, naming nothing but the
token itself — and only once that answers does it show an in-window prompt
naming that tester — *"Link this FoxSDR to beta tester NAME?"*, or, if one is
already linked, *"This FoxSDR is linked to OLDNAME. Replace with NAME?"* —
with **Link** and **Not now** buttons. Only pressing **Link** writes anything
to your configuration file; a token the site does not recognise shows an
error and stores nothing. This two-step design exists because a link opened
by *any* web page (not only the real portal) could otherwise bind your copy
to someone else's tester entry with no warning — showing the name first, and
requiring your own click, is what a silent bind would be missing. If FoxSDR
is not already running, the same file it would otherwise hand to a running
copy is read back and the same network request and the same prompt happen at
start-up instead — nothing is stored, and nothing is bound, before you see
the prompt and press Link, but the one lookup request happens first, not
after.

Testers who set up sharing by pasting the older 32-character code keep
working exactly as before: on the next launch, FoxSDR quietly exchanges that
code for the newer 40-character kind behind the scenes (the site recognises
it as the same tester every time this runs, so nothing changes if it happens
more than once), and the old code is then forgotten. Nothing about what is
collected or sent changes because of this exchange; it only changes the
shape of the one credential involved. If the exchange cannot reach the site,
your existing code keeps working and the exchange is retried at the next
launch; if the site says the code is no longer valid, it is cleared.

The hidden `--link-tester` command-line switch reveals the same paste box
this section always had, for a tester whose browser cannot hand FoxSDR a
`foxsdr://` link (Linux, today, or a blocked/dismissed browser prompt) — it
takes the code the portal's "Link FoxSDR" button displays and goes through
the exact same confirm-by-name prompt above. It does nothing on its own: run
with no code to paste, it shows an empty box and nothing more.

One report per session, saved when the session ends and **sent at the next
launch** — the same timing usage reporting's own launch report uses, and for
the same reason: a network call on the way out can hang the application while
you are trying to close it, so nothing here ever tries to send on the way out.
The code itself is shown on screen only masked (the first four and last four
characters, e.g. `4f9c…c2a1`) and the field that enters it hides what is typed
into it, the same way a password field does:

| Field | Example | Why |
|---|---|---|
| Tester code | `4f9c…c2a1` (shown masked; sent in full) | Your own tester-portal credential — either shape, the pasted 32-character code or the 40-character one a confirmed link produces — so the report can be linked to your entry. Never logged, never included in a diagnostics bundle or a crash report, and shown on screen only masked. |
| Application version | `0.99.x` | Which build the session ran. |
| Platform | `windows` | Which platform the session ran on. |
| Architecture | `x64` | As above. |
| Session start | `2026-09-28T12:34:56Z` | When the session began - the site stores this as when your tester entry was last used, so it is the one field here that updates something about your entry rather than only being logged. |
| Session length | `42` minutes | How long the session ran. |
| Features used | `spectrum, modes, bookmarks` | Which of the named beta areas you actually exercised this session, from a fixed list the site defines. |
| Plugins used | `pocsag 1.2.0, 6 minutes` | Which installed decoders ran, their version, and how long each was actually fed samples — never merely installed. A decoder this build cannot match to the published catalogue (a side-loaded or hand-built plugin) is reported under the fixed id `sideloaded` with no version, rather than under a name invented for it. A plugin installed from a plugin site you added (since 0.99.74) has an install record, so it is reported by its id and version like any other fitted plugin; the address of the site is not reported. |
| Radio kinds used | `rtlsdr` | Which radio hardware kinds were opened this session — never a serial number, never args. |

Exactly the same exclusions as usage reporting above apply here: **no
frequency, no decoded content, no position.** Your IP address is used only to
limit how often reports are accepted from one address and is not stored
alongside anything a report contains. The payload is asserted field-by-field
by an automated test (`tests/test_tester_usage.cpp`), so a new field cannot be
added without that test failing and this document being updated with it.

If the site answers that the code is no longer valid, sending stops
immediately and the app says so on screen; the code itself is kept so it can
be corrected rather than being silently cleared. Up to three reports that
could not be sent (a network failure, or the site asking to try later) are
kept and retried at the next launch; older ones are dropped first. A report
queued under a code that is later replaced or removed is discarded rather
than sent under the new one (or under none) — it would otherwise land on the
wrong tester's entry, or on nobody's. The one exception is an older pasted
code replaced by a link that FoxSDR has itself confirmed, earlier in the same
session, belongs to the same tester: those reports are kept under the link,
and the prompt says in advance which of the two will happen.

Removing the code, or pressing **Unlink** once a link has been confirmed,
deletes it from your configuration file, discards anything still queued to
send, and stops everything above immediately — nothing further is collected
from that point, and the SYSTEM > Beta tester section disappears again
unless `--link-tester` was used to reveal it. Unlike an invalid pasted code
(kept on screen so you can fix it), a link the site later says is no longer
valid is cleared outright — nothing is left to fix in place, and a fresh
link from the portal is what produces a new one.

## Crash and freeze reports — what they contain

If FoxSDR crashes or freezes it writes a file on your machine. With Diagnostics
switched on, the contents of that file are also sent to us on the **next**
start — never from inside the failure itself. The complete list of what is sent
is in *What is sent when a report is uploaded*, further down; the memory dump is
not in it and never will be.

Reports live in `%LOCALAPPDATA%\FoxSDR\crashes\`, and the rotating application
log in `%LOCALAPPDATA%\FoxSDR\logs\`. **Settings → Diagnostics** shows both
paths, turns the whole thing off, and has a **Copy diagnostics** button that
puts exactly the contents below on your clipboard so you can read it before you
send it to anyone.

A report contains these fields and no others:

| Field | Example | Why |
|---|---|---|
| `generated` | `2026-08-25 14:02:11` | When the bundle was made. |
| `version` | `0.61.0` | Which release. |
| `commit` | `5ba13f6d0c86`, or `5ba13f6d0c86-dirty` | Which build. A version names a release; only the commit names a build, and the offsets in a report are meaningless against the wrong one. The `-dirty` suffix means the tree had uncommitted changes, so that commit is the nearest tree rather than the exact one. |
| `os` | `Windows 10.0.22631` | Whether a fault is specific to a Windows version. |
| `arch` | `x64` | As above. |
| `mode` | `WFM` | What the receiver was doing. |
| `source` | `soapy` | Generator, I/Q file, or a real radio. |
| `sample-rate` | `2400000` | Faults that only appear at high rates. **This is the sample rate, not a tuned frequency** — see below. |
| `device-open` | `yes` | Whether a radio was in use. |
| `sdr-model` | `uhd b200` | Which radio. **Serial numbers are stripped**, exactly as in the usage report. |
| `ppm` | `+1.5 by retuning` | Whether the radio's crystal correction is switched on, its value in parts per million and how it is applied (`in the radio` or `by retuning`); `off` when it is not. A property of the radio's crystal, **not a frequency** - it says nothing about what you listen to. Since 0.99.56. |
| `plugin` | `ADS-B 1.1.0` | Plugins are third-party code running inside the application, and which one was loaded has already been the answer to real faults. |
| `log-path`, `crash-dir` | `%LOCALAPPDATA%\FoxSDR\logs/foxsdr.log` | So you know where the rest of it is. Since 0.99.33 the base directory is written as `%LOCALAPPDATA%` (`$HOME` or `$XDG_STATE_HOME` on Linux) rather than the real path, so your account name is not in it; a folder elsewhere is shown with the account name replaced by `<user>`. |
| `last-run-unclean` | `yes` | Whether the previous session ended without shutting down. |
| `launches`, `crashes` | `12`, `1` | The same two counters the usage report already keeps. |
| `log-lines-total` | `4011` | How much of the log the report is *not* carrying. |
| `sdrplay-service` | `stopped, manual start (SDRplayAPIService)` | Since 0.99.55: what Windows says the SDRplay API Service is doing — its state, its startup type and the name Windows knows it by — or `not installed`, or `not applicable` off Windows. SDRplay radios only work while that service runs, and it is the first thing to ask about when one will not open. It is read from the Windows Service Control Manager without administrator rights and says nothing about you or your radio. |
| `dsp-dropped` | `324608 of 2400000000 samples (0.01%)` | Since 0.99.86: how many samples the radio delivered this session that FoxSDR's own processing could not keep up with and had to drop, out of how many it delivered, and that share. Two counts and a percentage: **nothing about the signal, the frequency or the radio**. Lost samples are heard as crackle, and this says whether the loss happened inside FoxSDR rather than in the radio's driver or the USB link. The log says the same minute by minute, but only for a minute in which samples were lost (`dsp: 412000 samples dropped between the source and the DSP in the last minute (0.17%)`). |
| `dsp-ring` | `1048576 samples (262 ms), high water 61%, longest DSP block 4.0 ms` | Since 0.99.101: the depth of the buffer between the thread that reads the radio and the thread that processes the samples, in samples and in milliseconds of the radio's rate; the fullest it has been this session, as a share of that depth; and the longest the processing thread spent on one block of samples. Sizes and times only: **nothing about the signal, the frequency or the radio**. Read beside `dsp-dropped`, it says how near the buffer came to overflowing and whether a loss was the processing side stalling or the radio's samples arriving late, in a run. The log says the same for a minute in which samples were lost, on a second line after the drop line (`dsp: ring high water 100% of 1048576 samples, 14 writes cut, longest DSP block 3 ms`). |
| `audio-output` | `open, MME, 2 channels` | Since 0.99.61: whether a sound output is open and serving its stream, through which Windows audio driver model (`MME`, `Windows WASAPI`...) and in what layout; `opening`, `stopped - the stream died and is being reopened` or `none - no output device has opened` otherwise, and `, restarted N times` after the watchdog has had to reopen it. **The device's own name is never written** — Windows hands the application labels such as `Headset (Alice's AirPods Pro)`, which are often a person's name. The first thing to ask when someone reports no sound from a radio that is plainly receiving. |
| `volume` | `80%` | Since 0.99.61: the volume control. A volume of nothing is silence from a healthy receiver. |
| `audio-muted` | `no`, `you`, `a decoder plugin` | Since 0.99.61: whether the audio is muted and WHO muted it — `you` (the Mute key), `a decoder plugin` (an I/Q decoder holds the audio down while the receiver is on one of its presets), `transmit key`, or several joined with `+`. A plugin is described and **not named**, because its name would say which band the receiver was tuned to. |
| `squelch` | `-50 dB, closed (signal -63 dB)` | Since 0.99.61: the squelch threshold, whether the gate is open, and the signal level the gate is judging when the receiver has measured one. Decibels against full scale: a **level, not a frequency** — it says nothing about what you listen to. A gate that stays closed is complete silence from a healthy receiver. |
| `patch-radios` | `none`, `1 (rtlsdr)`, `2 (rtlsdr, soapy)` | Since 0.99.62: how many radios the patch page has running, and the **driver kind** of each - `rtlsdr`, `soapy`, `sdrplay`, `iqfile` (a recording) or `siggen` (the generator) - or `none`. **Kinds only**: never a radio's name, its serial number, the address or arguments it was opened with, the name of a recording, or a frequency - the line is built from the part of the patch node's device key before its first vertical bar, reduced to lower-case letters and digits, so the part after it is never read. `source` describes the receiver, whose radio the patch page may have been handed, so a fault on a patch radio's thread otherwise reads as a fault with no radio at all (a 0.99.59 report of one said `source: siggen` and `device-open: no`). It is in the report file on your machine and in the bundle; it is **not** one of the fields the automatic crash report sends (see *What is sent when a report is uploaded*). |
| `foreign-modules` | `NahimicOSD.dll, RTSSHooks64.dll`, or `(none)` | Since 0.99.69: the **file names** of other programs' components that are loaded into FoxSDR - every loaded module that is neither Windows' own, nor part of FoxSDR (its program folder, its plugins, the C++ runtime), nor an SDR vendor's driver files that FoxSDR loads on purpose - alphabetical, each once, at most about 480 characters and then `+N more`. **A file name and nothing else: never a folder, a version or anything else about the file.** **This discloses the names of other software's DLLs** - an audio driver's on-screen overlay, a frame-rate counter, an antivirus or input tool's hook - and a file name can say that a piece of software is installed on your computer, so it is stated here; files in the Windows folder are left out so that the list is short and means something. Each name is reduced to ASCII letters, digits and a few punctuation marks (any other character is written `?`) and cut at 63 characters. It exists because two reports of FoxSDR ending inside the graphics driver's hand-off - where programs that inject themselves into every process hook in - carried no way to tell what else was in the process. `(none)` when nothing is, and a fixed sentence when FoxSDR cannot say: `(not scanned yet)` in the first moments of a run, `(not applicable)` on Linux, `(not recorded)` for a process that does not look. The log carries it too, as two kinds of line (the `log` row below). It is in the report file on your machine, in the bundle, **and in the automatic crash report** (as `foreignModules`; see *What is sent when a report is uploaded*). |
| `update-channel` | `stable`, `beta`, or `(not recorded)` | Since 0.99.96: the **Updates setting** that says which releases FoxSDR is offered, `stable` (the default) or `beta`. It is a choice you made in the Updates section, not something about your computer. It is in the report file on your machine, in the bundle, **and in the automatic crash report** (as `updateChannel`), so a fault in a beta copy can be read against the beta copies' own rate. Any other value is written as `(not recorded)`. |
| `slow-frames` | `none`, `recorder 2/0/0, plugins-reload 0/1/0` | Since 0.99.64: how many times, since the program started, a frame of the window took 250 ms or more to draw, and **which part of the frame took most of it**. Each entry is a scope from a fixed list of lower-case words (`events`, `frame-start`, `pre-draw`, `plugin-panels`, `toolbar`, `rail`, `spectrum`, `patch`, `status`, `dialogs`, `polls`, `saves`, `render`, `present`, `recorder`, `plugins-reload`, `startup`, `other`) followed by three counts: frames of 250 ms up to 1 s, of 1 s up to 5 s, and of 5 s or more; a frame is counted once, in the highest of the three it reached, and scopes with no count are left out. **Counts and fixed words only**: never the name of a plugin, a file or a folder, a frequency, a device or a time of day. Frames that were slow because the window was minimised or hidden, because the display was being changed, because you were dragging the window, because Windows was asking you something or because the computer was asleep are not counted. The log carries the same facts as one line per scope at most every 30 seconds (`frame: 412 ms, 388 ms of it in rail`) and one summary line when the program exits, under the log's own rules above. It is in the bundle; it is **not** in the report file a crash or a freeze writes and **not** one of the fields the automatic crash report sends. |
| `recent-faults` | `none`, `FEDCBA9876543210 hang, 0123456789ABCDEF stall` | New with the report page's evidence lines (stub campaign B14, owner-approved 2026-10-27): the **signature id and kind** of the newest crash and freeze reports in the reports folder on your machine, newest first, at most ten and then `+N more`, so a bug report you write lands beside the machine report it belongs to. The id is the sixteen-digit grouping hash each report already carries (the same one the automatic report is filed under) and the kind is one of `crash`, `hang`, `stall` or `issue` (a fault the program met and recovered from); a report that names no usable id is `unsigned`. **Ids and kinds only**: never a time, a path, a module or function name, a reason or any text from inside a report (the section below, `the reports on this machine`, lists more of each, under the same rules). Where the folder cannot be read the line says so in words (`(not read - diagnostics are off)`, `(still being read)`, `(the reports folder could not be read)`) and never claims there is nothing. It is in the bundle; it is **not** in the report file a crash or a freeze writes and **not** one of the fields the automatic crash report sends. |
| `recovered` | `none`, `audio 1, ringdrop 3`, `(not counted - usage reporting is off)` | New with the report page's evidence lines (stub campaign B14, owner-approved 2026-10-27): what FoxSDR recovered from **this session** without telling you, as fixed words and counts - the same closed list, counted by the same ledger, as the `recovered` entries of the anonymous usage report (`audio`, `reopen`, `srcthread`, `vendorcall`, `ringdrop`, `dspexc`, `cfgsave`, `enumchild`, `pluginapi`, `webroute`, `patchload`, `sdrenum`, `sdrlost`, `audiolead`), each followed by how many times. **Words and counts only**: never the name of a plugin, a radio, a file or a path, a frequency or a time of day. The ledger counts only while anonymous usage reporting is on and the Diagnostics switch is on; when it is not counting the line says `(not counted - usage reporting is off)` or `(not counted - diagnostics are off)` and never `none`, because not counting is not the same as nothing recovered. Turning this on does not start any counting that was off. It is in the bundle; it is **not** in the report file a crash or a freeze writes and **not** one of the fields the automatic crash report sends. |
| the log | the last 256 lines | State changes — source opened, rate set, plugin started — never signal content, and **never the name or path of a file you opened**. Since 0.99.61 it also says when a sound output opens or is refused (`audio: output opened - MME, 2 channels, 48000 S/s, system default`): the driver model, the layout and the rate, **never the name of your sound device**. When an I/Q file fails to reopen the log records that it did not reopen; the file name stays on screen, where you already know it. Since 0.99.78 the start of the window is in it, one line per step, each beginning `window:`: which window systems this build of the window library supports, whether `DISPLAY` and `WAYLAND_DISPLAY` are set (**set or not set - never their values**, which can name a computer or a session), the session type when it is one of `x11`, `wayland`, `tty`, `mir` or `unspecified`, which window system was chosen, the window library's own error messages (with the display's name left out of "Failed to open display"), and the graphics driver's own vendor, renderer and version strings (`window: GL vendor NVIDIA Corporation; renderer NVIDIA GeForce RTX 4090/PCIe/SSE2; version 4.6.0 NVIDIA 610.88`) - the make and model of the graphics adapter and its driver, which a graphics fault cannot be told apart without, and nothing about you. Since 0.89.0 the log also records what the radio driver said (`soapy:` lines) and what its libraries printed to the standard error stream (`vendor:` lines), with serial numbers stripped and the digits of any line mentioning a frequency masked — see the `log` row under *What is sent when a report is uploaded* for the exact rule. Since 0.99.33 the bundle's log is scrubbed by exactly that rule, the same as an uploaded report's, because a bundle is made to be pasted somewhere. Since 0.99.59 that rule also replaces every network address and computer name with `<host>`, keeping the port after it, and the number of a serial port with `#` (`COM#`, `/dev/ttyUSB#`) - see the same row for where it looks. Since 0.99.69 it also says which other programs' components are loaded into FoxSDR, as file names only: once, when the window is up, `modules: 2 foreign - NahimicOSD.dll, RTSSHooks64.dll` (or `modules: none foreign`), and `module arrived: NahimicOSD.dll (12.3 s)` - the seconds since FoxSDR started - when one is loaded later. Nothing is written when one is unloaded, a name is written once a session, and a session writes at most 32 arrival lines. These are the same names as the `foreign-modules` row above, and nothing else about them. Since 0.99.70 the rtl_tcp source (a remote RTL-SDR) writes `rtltcp: opened R820T on port 1234 - 29 tuner gain steps` when it connects: the tuner the server reported and the **port**, and never the address you typed or the server's name - the address is on the screen and in your settings file, and nowhere in the log. Since 0.99.103 it also says when a page is given a window of its own and when it comes back (`viewports: page "ADS-B Map" in its own window 0x8a3f2b1c - 1026x699 at 588,202 on monitor 2 of 2 (DELL U2720Q, 100%); window 3 this session, 1 outside`): the page's title, where the window is on your screen, and the **model name of the monitor** it is on as the display driver reports it - the same kind of hardware name as the graphics adapter's above, never a serial number; how many tooltips and menus were given windows of their own over such a page, as a count (`viewports: 41 pop-up windows ... since the last line; 42 this session`), never which; and, a few times an hour, what FoxSDR itself is holding of what Windows hands out in limited numbers (`resources: gdi 412, user 97, handles 1234, memory 812 MB, video 356 of 3900 MB - ten minutes on`): FoxSDR's own object, handle and memory counts, nothing about any other program. |
| the previous session's log | the last 80 lines of the session before this one, scrubbed | Since 0.99.62, under a heading of its own after the log: the end of the log of the session BEFORE this one, read from the log files on your machine (`foxsdr.log`, `foxsdr.1.log` and `foxsdr.2.log`, in the folder the Diagnostics section shows). At most 80 lines and 12 KiB, the newest kept; sessions are told apart by the line FoxSDR writes when it starts, which names its version and build. It exists because a window that froze, was ended from the taskbar and was then restarted is gone from the log of the session you report from. **Every line goes through the same scrub as the log above** - serial numbers, account names in paths, network addresses and computer names, quoted names, and every number on a line that mentions a frequency - and the heading says in words when there is no earlier session, or when it cannot be found (for instance when Diagnostics was switched on part-way through this session). **With Diagnostics off nothing is read and neither this row nor the next is added**, not even a heading. Only ever in the bundle you copy or choose to attach; never in the automatic crash report. |
| the reports on this machine | one line per report, the newest ten | Since 0.99.62, under a heading of its own: for each of the newest ten `crash-*`, `hang-*` and `issue-*` files in the reports folder, its kind (`crash`, `hang`, `stall` or `issue`), how long ago it was written, the version that wrote it, how long that session had been running, how long the interface was stalled (a freeze) or the reason and code (a crash), its grouping signature, and what became of sending it - `sent`, `duplicate`, `local-only`, `backoff`, `rate-limited`, `failed`, `abandoned`, `too-large`, `expired`, `refused`, or `none` when nothing has swept it. It is the answer to "did the watchdog fire, and did the report reach you". **No stack, no log lines, no module list, no context block, no file name and no path**: nothing is read from a report beyond those fields, and a memory dump or a saved copy of this bundle in the same folder is never opened. Each line is passed through the same scrub as the log. Since 0.99.69, for a report that was marked `local-only` the list is followed by one fixed sentence per reason saying why it stays on your computer (a display-driver stall, or FoxSDR being ended from outside while it worked normally, neither of which is a fault in FoxSDR; neither is ever sent) and that the file is in the reports folder - sentences the program wrote, never text from the report. Only ever in the bundle you copy or choose to attach; never in the automatic crash report. |

A crash or freeze report written by the application itself carries the same
context block as the table above — the same bytes, so the two cannot drift —
and adds a header of its own. **A crash report:**

| Field | Example | Why |
|---|---|---|
| `kind` | `crash` | Which of the two documents this is. |
| `reason` | `access violation` | What went wrong, in words. |
| `code` | `0xC0000005` | The same thing as a number, because the words are a lookup table and the number is not. |
| `address` | `0x00007FF6…` | Where it faulted. An address inside program code. |
| `signature` | `A31F…` (16 hex digits) | Groups repeats of one bug together. Derived from the fault kind, the faulting module and the offset inside it — never from the time and never from anything about you. |
| `thread` | `24180` | Which thread faulted. An operating-system thread number, meaningless outside that dead process. |

**Crash reports are also written by a session that did not die**, and they
carry exactly the fields above and nothing extra. The `reason` line says which.
The first is a fault raised inside a third-party radio driver while the
application was looking for hardware, which is caught and turned into "no
devices found" instead of a crash. The second is the device search itself,
which runs in a small separate process so that a driver falling over cannot
take the session with it — when that process dies, the session records what
happened to it, including when the search then succeeded on a second try. When that happens the
report carries NO call stack at all, and says so: the fault was in the other
process, and this one has nothing to show. It adds the two `child-` lines in
the process block below and nothing else, and no memory dump is written for it.
Since 0.99.34 its `reason` line also names the radio driver that was being
asked when the process died (an installed driver's short name, such as `uhd` or
`sdrplay` - never a device, a serial number or anything about you), or, for the
search that asks every driver at once, the drivers still being asked when it
stopped; and its `signature` is derived from that driver name in place of a
faulting module, so each driver's failures group on their own. The `reason`
line can also end with what that small process's own crash handler said it
died of, in one short line - the kind of fault, its code, and the program
module and offset it happened at (for example `access violation 0xC0000005 at
libusb-1.0.dll+0x10490`). Those are the same facts its own report carries, and
nothing else.
That
small process can also write a report of its own, into the same folder and with
the same fields, and only when diagnostics are switched on: it is handed the
folder by the session that started it and is told nothing at all when the
setting is off. Since 0.99.62 the session writes its own report of that
death only when the small process's report does not already cover it, so one
death is one report rather than up to three, and the small process's own
report says on the end of its `reason` line the things the session's used to:
which search it was asked for (every driver, one named driver, or the list of
drivers), which try it was, and that the application survived it - for example
`access violation - enumeration child, driver=uhd, attempt 1 (contained)`, the
driver being the same installed driver's short name as above. That is the same
`reason` field, so nothing is added to what is sent. These used to be either a
dead application or nothing at all;
none of them adds a field, and all are governed by the same switch in
**Settings → Diagnostics** as every other report on this page.

**An issue report (since 0.99.100):** something went wrong for you and FoxSDR carried
on - the same places the *Recovered from* table above names (a sound output that had to
be restarted, a radio driver that faulted and was reopened, the graphics driver refusing
a second window...). Each is written once a session, the first time it happens, into the
same reports folder, under the same Diagnostics switch, and sent the same way - because a
fault the program survives is still a fault you met, and until 0.99.100 none of them ever
reached us. Unlike a crash report it does not wait for the next start: since 0.99.101 it is
sent in the session that wrote it, as soon as it is written, under the same switch, the same
once-a-day-per-fault rule and the same five-a-day limit - a session that is never followed by
another would otherwise never be heard from. It carries this header and no other:

| Field | Example | Why |
|---|---|---|
| `kind` | `issue` | Which of the three documents this is. |
| `reason` | `issue: viewport - the graphics driver refused a second window for a page torn off the main one, and every page is kept inside the main window instead` | One fixed word from the *Recovered from* table and one fixed sentence for it. Never a device, a file, a frequency or a driver's own message. |
| `signature` | `3B9A…` (16 hex digits) | Derived from the word alone, so every report of one issue, from every machine and every version, is one row. |

After the header come the same application-context lines as the table above, the
`uptime-sec` line of the process block, and the last lines of the log - and no call
stack and no module list: nothing faulted, so there is none to show. The header is held
by `tests/test_issue_report.cpp` in both directions, like the other two.

The five words of the program's own watchdogs (`pluginfault`, `pluginquarantine`,
`pluginwedge`, `pluginoveruse`, `threadwedge`) are *Recovered from* words like any other,
so each also files an issue report, once a session, with a fixed sentence that names no
plugin and no thread. Which plugin or which thread it was is in the crash or freeze
report the same fault writes (`blamed-plugin`, `thread`), never in the issue report's
header; its log lines are the same few lines every other report ends with.

If a plugin from FoxSDR's catalogue will not load, and Usage reporting and Diagnostics are both on, FoxSDR sends a problem report naming that plugin's catalogue id, its version and one fixed word saying why.
That report's reason line also carries those three, its signature is made from them, and it has no log lines.

**A freeze report:**

| Field | Example | Why |
|---|---|---|
| `kind` | `hang` or `stall` | As above. `stall` means the wait was inside the display driver or the window system rather than inside FoxSDR - a monitor switched off, a resolution change, a remote session, or on Linux a window the compositor is not showing. Those are kept on your machine and never sent; only a bare count of them is in the usage report (*Display stalls*, above). |
| `note` | `the gui thread did not complete a frame within the threshold` | The same distinction in one sentence, so a report says what it is without anyone having to know the codes. |
| `stalled-ms` | `7213` | How long the interface had been unresponsive. |
| `threshold-ms` | `5000` | What it was measured against, so the number above can be judged. |
| `signature` | `7C04…` | As above. |
| `threads` | `9` | How many stacks follow. |
| `frame-scope` | `rail` | Since 0.99.64. Which part of drawing the window was under way when it stopped, as one word from a fixed list of nineteen: `events`, `frame-start`, `pre-draw`, `plugin-panels`, `toolbar`, `rail`, `spectrum`, `patch`, `status`, `dialogs`, `polls`, `saves`, `render`, `present`, `recorder`, `plugins-reload`, `startup`, `user-wait`, `other`. It names a part of the program, never a plugin, a file, a radio or a frequency. |
| `thread` | `gui` or `dsp` | Since the per-thread watchdog. Which thread stopped: `gui` for the window's own, or one word from a fixed list of FoxSDR's worker threads (`dsp`, `source`, `patch-source`, `transmit`, `keeper`, `web-listen`, `web-idle`, `cat-accept`, `cat-client`, `tci-accept`, `tci-client`, `udp-audio`, `image-feed`, `server-host`, `password-hash`, `disk-job`, `config-write`, `record-open`, `link-poll`, `driver-install`, `gps`, `device-scan`, `device-open`, `patch-open`, `soundcard-scan`, `soundcard-open`). It names a thread of the program, never a plugin, a file, a radio or a frequency. A report about a worker is the same kind of file as a freeze report and is written under the same switch, with the name `hang-<number>-w<number>.txt`. |
| `thread-phase` | `plugin-process` | Since the per-thread watchdog. The last step that thread said it had reached, one lower-case word written in the program (`read`, `spectrum`, `plugin-iq`, `audio-lock`, `sink-write`...), or `none`. A step of the program, never data. |
| `thread-wait` | `none` | Since the per-thread watchdog. When the thread was waiting on purpose past its allowance (today only the driver installer's window), one word naming the wait; otherwise `none`. |
| `transmitting` | `no` | Since the per-thread watchdog. Whether the radio was keyed when the report was taken: `yes`, `no`, or `unknown` where no radio engine is running. One fact about the transmitter, never a frequency, a callsign or a modulation. |
| `blamed-plugin` | `pocsag-decoder`, `site-3f9a1c20` or `none` | Since the plugin containment (docs/engine-stage4.md 6.28). When the freeze is a call into a plugin that never returned: the plugin's name - the id of an official plugin, or `site-` and eight hexadecimal digits (a one-way hash) for any other, so that a plugin from a site you added is never named on this machine's behalf; `none` for every other freeze. |
| `blamed-plugin-entry` | `poll-text` or `none` | Since the plugin containment. Which of the program's calls into the plugin it was, as one word from the program's fixed list of twenty (`create`, `destroy`, `poll-text`, `poll-image`, `unload`, ...); `none` for every other freeze. A call of the program, never data. |
| `watchdog` | `window`, `control`, `shutdown`, `worker`, `plugin-call` | Since the freeze diagnosis. Which of the program's own watchdogs filed the report: the window's, the engine's control thread's, the shutdown's, the thread monitor's (a worker that stopped beating) or the plugin-call monitor's. A word from that fixed list of five. |
| `thread-role` | `window`, `control`, `dsp`, `source`, `other` | Since the freeze diagnosis. What kind of thread stalled, from a fixed list of five that each thread of the program registers itself under; `other` for a thread that did not. |
| `pass-phase` | `plugins`, `none` | Since the freeze diagnosis. For a report about the engine's control thread: which step of its pass it was in, one word of a fixed list of seventeen (`gps`, `frame`, `inputs`, `remote`, `plugins`, `patch`, `publish`, `mute`, `workers`, `audio`, `extra`, `schedule`, `macros`, `wire`, `smeter`, `receiver-stop`, `idle`; `receiver-stop` is the pass performing a receiver stop, a source switch, a sample-rate change or a radio's removal: waits that are each bounded on purpose, judged against their own longer threshold); `none` for every other report. A step of the program, never data. |
| `outcome` | `pending` | Since the freeze diagnosis. Always `pending` in the file as first written; if the stall ends, the watchdog adds a final section `--- outcome ---` with `recovered-after-ms:` and the number of milliseconds it lasted. A report with no such section is one whose program ended while it was stalled. |
| `waiting-lock` | `plugin-runner` or `none` | Since the freeze diagnosis. The program's own lock the stalled thread was waiting for, one word of a fixed list of three (`plugin-runner`, `radio-reporter`, `diag-log-file`); `none` when it waited for none. |
| `lock-holder-role` | `control` or `none` | Since the freeze diagnosis. The kind of thread that held that lock, from the same fixed list of five as `thread-role`; `none` when there was no such lock. |
| `lock-site` | `start` or `none` | Since the freeze diagnosis. Where in the program the holder took the lock, one word of a fixed list of ten (`rebuild`, `start`, `stop`, `clear`, `process-iq`, `process-audio`, `audio-chain`, `poll-images`, `press`, `other`); `none` when there was no such lock. |
| `lock-held-ms` | `5012` | Since the freeze diagnosis. For how many milliseconds the holder had held it; `0` when there was no such lock. A number, never data. |
| `blamed-plugin-version` | `0.4.0` or `none` | Since the freeze diagnosis. The version the plugin declares, for the plugin `blamed-plugin` names; `none` when it names none. |
| `blamed-plugin-how` | `in-call`, `lock-holder` or `none` | Since the freeze diagnosis. How the plugin was found: the stalled thread was inside a call into it (`in-call`), or was waiting for a lock that a thread inside a call into it held (`lock-holder`). For every freeze, not only a call-budget report: `blamed-plugin` and `blamed-plugin-entry` above now name the plugin and the entry whenever the stalled thread is in a call into one. |
| `reload-phase` | `unload` | Since 0.99.84. When `frame-scope` says `plugins-reload`: which step of reloading the plugins was under way, as one of a fixed list of eight step names - `check`, `decoders`, `patch`, `panels and map`, `unload`, `inventory`, `load`, `restart` - and `none` for every freeze outside a reload. It names a step of the program, never a plugin, a file, a radio or a frequency. |

A freeze report - the window's or a worker's - also has a short `--- beats ---` section after the process block: one line for every registered worker with how long ago it last answered (`dsp age-ms=12 phase=sink wait=none`) - names, whole milliseconds and the same fixed words as above, nothing else. It is not part of what a report sends: the upload reads only the fields listed under it.

Both kinds of report also end their application-context lines with two more, after
the plugin list, so a stall in drawing the window can be told from one in the window
system: `window-state: visible, not minimised, focused, updated 142 s before this
report` and `window-system: wayland`. The first is three yes/no facts about FoxSDR's
own window (shown or hidden, minimised, has keyboard focus) as the program last saw
them, and how many whole seconds ago that was; the second is which window system the
program is running under, one of `wayland`, `x11`, `win32`, `cocoa`, `null` or
`unknown`. Nothing about what is on screen, where the window is, which other programs
are running, or what you are listening to. They are not part of what a report sends:
the upload reads only the fields listed under it.

After that header both add the call stacks — every thread for a freeze, the
faulting one for a crash — and the list of loaded modules with their build
identifiers. Those are addresses inside program code and identifiers of
compiled files. They describe FoxSDR, not you.

Since 0.99.63 a freeze report also names a frame inside a module that was loaded
after that list was last refreshed - a graphics driver the system reloaded, a
vendor DLL, a shell extension - by the module's file name (never a path) and the
distance into it, as it names every other frame. Before, such a frame was a bare
address. The module is not added to the list. A file name can say that a piece of
software is installed on your computer, so it is stated here; it is the same kind
of name the list and the frames above already carry for drivers loaded at
start-up.

Since 0.89.0 both also carry a short **process** block, after the stack in a
crash report and before the stacks in a freeze report:

| Field | Example | Why |
|---|---|---|
| `uptime-sec` | `2731` | How many seconds the application had been running. A fault forty seconds after a rate change and one three hours in are different bugs at the same address. |
| `fault-thread-own` | `yes`, `no` or `unknown` | Crash reports only. Whether any frame of the faulting thread's stack lies in FoxSDR's own executable: `no` means a thread a radio driver created and ran entirely in its own code, which a report could not previously say. `unknown` when the stack could not be walked. |
| `blamed-plugin` | `pocsag-decoder`, `site-3f9a1c20` or `none` | Since the plugin containment (docs/engine-stage4.md 6.28). Crash reports only. When a plugin's module is on the faulting thread's stack, or a call into a plugin was in flight on it: the plugin's name as above (an official plugin's id, or `site-` and a one-way hash). `none` when the death is not a plugin's. |
| `blamed-plugin-version` | `1.2.3` or `none` | Since the plugin containment. Crash reports only. The version the plugin declares. |
| `blamed-plugin-origin` | `official`, `site`, `unrecorded` or `none` | Since the plugin containment. Crash reports only. Whether FoxSDR's plugin store, a site you added, or neither installed the file. One word; never an address. |
| `blamed-plugin-how` | `stack`, `in-flight` or `none` | Since the plugin containment. Crash reports only. How the plugin was found: its module on the stack, or a call into it in flight on the faulting thread. |
| `blamed-plugin-entry` | `create`, `poll-tracks` or `none` | Since the plugin containment's second batch (docs/engine-stage4.md 6.29). Crash reports only. Which of the program's calls into the plugin was in flight on the faulting thread, as one word from the same fixed list of twenty as in a freeze report; `none` when no call was (a death in the signal path, which the program does not wrap). A call of the program, never data. It stays in the report on this machine: the upload (`context`, below) does not carry it. |
| `trail` | `412:src-open.rtlsdr;405:mode.wfm;3:rescan.unload` | Since 0.99.96, in crash and freeze reports. What the application did just before: up to the last thirty changes of state, oldest first, each as the whole seconds before the report and one word from a fixed list - `src-open.<driver>` and `src-close.<driver>` (a radio opened; the receiver stopped), `mode.<name>` (the demodulator: `nfm`, `wfm`, `am`, `dsb`, `usb`, `cw`, `lsb`, `raw`), `rescan.<step>` (a step of a plugin reload, the same steps as `reload-phase`, with hyphens for spaces), `rec-start`, `rec-stop`, `plug-fit` and `plug-unfit`. The driver is one of the fourteen driver words the failure counts use, never a device name or a serial number. **Never a frequency, a file, a path, a plugin's name or an address**: the words are fixed in the program, and the upload checks every entry against the same list again before it is sent, so a report that was edited by hand cannot carry anything else. It is kept in memory only; it reaches disk and the network only inside a fault report, and only when Diagnostics is on. `none` when nothing had happened yet. |
| `child-exit-code` | `0xC0000005` | Child-process faults only (0.96.4). What the small device-search process died of - the same number Windows gave it. |
| `child-attempt` | `1` | Child-process faults only. Which try it was, since the search is retried once. |

Both are about the program. Neither is about you.

Every one of those three lists — the bundle, the crash header and the freeze
header — is asserted field-by-field by an automated test, in **both**
directions: a field added to a report fails the test just as loudly as a field
this document claims and the report stopped emitting. The bundle is held by
`tests/test_diagnostics.cpp`; the crash header by `tests/test_crash_capture.cpp`,
against a report from a real fault in a real child process; the freeze header by
`tests/test_diag_hang.cpp`, against a report from a real stall. The first of
those also asserts the absence of the things below.

**A sentinel report (since 0.99.64).** Some endings nothing inside FoxSDR can
report: a fast-fail that skips every handler, a stack overflow, a window frozen
so hard that the freeze watchdog is stuck too, a death before the handlers are
armed, a window that froze and was then ended from the taskbar. In an
interactive session, with Diagnostics on, FoxSDR starts a second copy of its own
program, with no window, that does nothing but wait for the first to end - the
*sentinel*. It is given a handle that lets it wait for FoxSDR and read how it
ended (its exit code and when it started and stopped - not its memory, and no
dump), and a small shared page of numbers that FoxSDR keeps up to date: which
stage it is in (starting, building the application, creating the window, waiting
for the first frame, running, or one step of shutting down), whether a radio is
being opened or plugins are being loaded, how many frames it has drawn and when
it last drew one, which part of drawing the window is under way (a number for
one of the nineteen words listed under `frame-scope` above), whether the window
is being dragged or resized or a menu is open, and whether Windows has said the
session is closing. **The page
has no room for text, with one exception since 0.99.119, on Windows: the file
name of a module that asked FoxSDR to end (*Who ended it*, below). It can never
hold a folder, a path, a frequency, a network address or anything you typed.**
When FoxSDR ends, the sentinel writes ONE report in the same folder
and format as the others - and none at all when FoxSDR ended normally, or already
wrote a report of this ending itself. The sentinel sends nothing: its report is
sent, like every other, at the next start, under the same switch and the same
limits. With Diagnostics off it is not started, and it is ended if you switch
Diagnostics off during a session. FoxSDR's log says once, in one line, when it
starts one (with the sentinel's process number, an operating-system number that
means nothing once it has ended) and once if it ends before FoxSDR does. A
sentinel report carries exactly these lines and no others:

| Line | Example | Why |
|---|---|---|
| `kind` | `crash` | The same kind as a crash report, so nothing that reads reports changes. |
| `reason` | `sentinel: crash exit code, no report from the process - fast-fail (abort or failed integrity check); phase running; silent 0 s` | One fixed sentence per class (the second table below), then what the exit code means, the stage FoxSDR was in, while it was running the part of drawing the window that was under way (`; in rail` - one of the words listed under `frame-scope` above), and how many whole seconds its drawing had been silent. The exit code's meaning, the stage, the part and the number come from closed lists - `access violation`, `fast-fail`, `heap corruption`, `stack overflow`, `unknown exit code` (or, on Linux since 0.99.78, `exit code 3 (the process ended itself)` or `killed by signal 11 (SIGSEGV)` - the number is the only part that varies, the signal's name comes from a list of twelve - and, when the process wrote nothing down, `exit status not available on this platform (no exit record; not its parent)`), and the stages above - never from text on your machine. |
| `code` | `0xC0000409` | The exit code Windows recorded for the process, as a number. **On Linux (since 0.99.78)** the watcher is not the process's parent and cannot ask the kernel how it ended, so FoxSDR writes that down itself into the same 64-byte page of numbers as it ends - the status of an exit, or the number of a signal - and the code is that number behind a fixed tag: `0x50580103` is an exit with status 3, `0x5058020B` a signal numbered 11 (the first four hex digits are always `5058`, the next two say exit or signal, the last two are the number). `unknown` when nothing was written, which is what an ending by `SIGKILL` (the out-of-memory killer, `kill -9`) leaves. A code, not content. |
| `address` | `ucrtbase.dll+0x7F6FE` | **Only when Windows' own record of the crash names it (since 0.99.66, Windows only; the paragraph after the second table).** The file name of the module the crash happened in - never its folder - and the distance into it in hex, written as the crash reports above write their address. Left out altogether when Windows' record is not there. |
| `address-source` | `Windows' crash record of this process (Application Error event 1000), not a stack` | Present exactly when `address` is, and always this one fixed sentence: it says the address is Windows' own record and not a stack FoxSDR read. Not part of what is sent. |
| `modules` (`base`, `size`, `pdb`, `build`) | `  cascade.exe base=0x00007FF6… size=0x25000 pdb=cascade.pdb build=651FD5EB…` | **Only with `address`, and only when the address is inside FoxSDR's own program file (since 0.99.66, Windows only).** The one line of the module list that every crash report already carries for that file; `--- modules ---` is a block of just this line: the file's name (never its folder), where the sentinel's copy of the program was loaded and how large it is, the name of its debugging-symbols file and the identifier of that compiled file. It is what lets the reader find the matching symbols for the address. A fault in any other module (a graphics driver, a radio's driver) gets no such line. |
| `signature` | `A31F…` | Groups repeats of one kind of ending together: derived from the class, the exit code, the stage and the part of drawing the window - and, when `address` is present, from that module and distance as well - never from the time and never from anything about you. |
| `version`, `commit`, `os`, `arch` | `0.99.64`, `Windows 10.0.22631` | As in every report. |
| `receiver` | `not known to the sentinel` | A fixed sentence in place of the receiver lines (mode, source, radio, plugins): the sentinel cannot read them, and says so instead of leaving them blank. |
| `foreign-modules` | `NahimicOSD.dll, RTSSHooks64.dll`, or `(not recorded)` | Since 0.99.69: the same list of **file names** as the line of that name in the first table of this page - the other programs' components that were loaded into FoxSDR; never a folder or a version; a file name can say that a piece of software is installed on your computer, so it is stated here - but rebuilt from FoxSDR's own log, because the sentinel reads none of FoxSDR's memory: it takes the `modules:` line and the `module arrived:` lines FoxSDR wrote to its log file (from the whole of that session, not only the last 256 lines) and re-checks every name. `(not recorded)` when the log has neither - Diagnostics was switched on part-way through the session, or the log has been rotated past them. |
| `uptime-sec` | `2731` | How many seconds FoxSDR had been running. |
| `fault-thread-own` | `unknown` | Always `unknown`: the sentinel sees no stack. |
| the log | the last 256 lines | The end of this session's log, read back from the log file - the same lines a crash report carries from memory, scrubbed by exactly the same rule when it is uploaded. On Windows since 0.99.119 its last line can be the exit record (*Who ended it*, below), which the sentinel writes itself. When two copies of FoxSDR run at once they share one log file, so the tail is the end of that shared file. |

Which endings are **sent** and which are **kept on your machine**, by the
sentence the `reason` begins with:

| Class | The reason begins | What is done with it |
|---|---|---|
| `crash` | `sentinel: crash exit code, no report from the process` | sent |
| `frozen` | `sentinel: window had stopped drawing when it ended` | sent |
| `startup` | `sentinel: ended before the first frame` | sent |
| `outside` | `sentinel: ended from outside, window was drawing` | kept here |
| `session` | `sentinel: ended as the session closed` | kept here |

**Who ended it (since 0.99.119, Windows only).** When something inside FoxSDR's
process ends it with an ordinary `exit` or `ExitProcess` call - FoxSDR itself, or a
plugin, a driver or any other component loaded into it - FoxSDR notes which of the
two calls it was, **the file name of the module that made it (never its folder) and
the distance into that file**, and whether it was the thread that draws the window.
If that happens before FoxSDR's own close has got as far as closing the window,
and the exit code is not a crash code, the sentinel's report ends its log with one
line saying so, for example
`sentinel: exit record: the program ended itself: ExitProcess was called from some_plugin.dll+0x104B on another thread, directly or by that module's own copy of the C runtime's exit`,
or saying that there was no exit record. That line is sent with the log when the
report is one that is sent (the table above), under the same switch and limits. A
file name can say that a piece of software is installed on your computer, so it is
stated here; it is the same kind of name the module list, the frames and the
`foreign-modules` line already carry. A name that is not a plain file name is
written as `an unknown module`. Nothing is noted with Diagnostics off, or at the
end of an ordinary close.

**Windows' own record of a crash (since 0.99.66, Windows only).** When FoxSDR ends
with a Windows crash code that nothing inside it could report - the first two
classes in the table above - the sentinel also reads the one thing Windows itself
wrote about that ending. Windows Error Reporting records every application crash in
the Application event log (an "Application Error" entry, number 1000): the program,
the module the crash was in, and the distance into it. **FoxSDR reads Windows' own
record of FoxSDR's own crash, through Windows' documented event-log interface, as
you and without administrator rights, and keeps only three things from it: the
module's file name (never its folder), the distance into it, and the crash code**
(which the report already carries as `code`). The entry is used only if it names
this very run of FoxSDR - its process number and the time it started, both - so an
entry about another program, another copy of FoxSDR or an earlier run is never
used. The entry also holds the full path of FoxSDR (which can contain your account
name), the module's full path and other details; none of that is read into
anything FoxSDR keeps or sends. What is kept is checked: the file name must be a
plain file name of at most 63 letters, digits and the characters `.` `_` `-` `+`,
the distance must be hex digits, and anything else is dropped. A file name can say
that a piece of software is installed on your computer, so it is stated here; it is
the same kind of name the module list and the frames above already carry for
drivers. If Windows wrote no such entry (Windows Error Reporting is switched off by
a policy, the log is disabled or full, the program ended another way), if the entry
cannot be read, or if it does not appear within eight tenths of a second, the
report is written exactly as it was before, with neither line. It is not looked for
at all after an ending from outside, a closing session or a freeze. FoxSDR changes
no Windows setting for this, and nothing of the kind exists on Linux. When the
address is inside FoxSDR's own program file, the report also carries one line for
that file in a `--- modules ---` block, so the address can be matched to the
symbols of that exact build: **it is FoxSDR's own file and FoxSDR's own build
identifier, the same line every crash report already carries for it** (the
sentinel is a second copy of the same file, so its identifier is the program's).
The load address and size on that line are those of the sentinel's copy and stay on
your machine; only the build identifier is sent, in the `buildId` field every crash
report already has. A report with no address has no such block. The report is
written first and replaced by the one with the address only if the entry turns up.
When the report is sent, the address travels in the `module` and `offset` fields
that every crash report already has (the table of what is sent, below);
`address-source` is not sent.

An ending from outside while the window was drawing (you ended FoxSDR from Task
Manager, or from a script), an ending from outside while you were holding the
window - dragging or resizing it, with a menu open, or reading a prompt of
Windows' own, when it draws nothing and nothing is wrong (the stage then reads
`held by the user`) - and an ending as Windows closed your session are
**never uploaded**: they are not faults in FoxSDR, and a healthy FoxSDR that you
end that way must not use up the five reports a day a crash needs. They stay in
the reports folder and in the *reports on this machine* list of the bundle, with
the class in the reason. Nothing new is personal in any of it: codes, fixed
words, whole seconds, and the log lines a crash report already carries.

**A full memory dump is off by default.** If you switch it on
(Settings → Diagnostics) a `.dmp` file is written *beside* the text report. A
memory dump is a copy of the program's memory and can contain file names, window
titles and received signal data, so it is written **locally only** and is never
sent by the application under any setting. If it is ever useful, you will be
asked for it and you can decide. The uploader opens files named `crash-*.txt`
and `hang-*.txt` and nothing else, which `tests/test_crash_upload.cpp` asserts by
putting a `.dmp` full of recognisable bytes beside a report and requiring that
none of them appear in any request.

## What is sent when a report is uploaded

One request per report, on the **next** start after the failure, to
`https://foxsdr.com/api/crash`. It is the report text above, as JSON:

| Field | Example | Why |
|---|---|---|
| `schema` | `1` | Which version of this list the request follows. |
| `kind` | `crash`, `hang` or `issue` | Which of the three documents it is (`issue` since 0.99.100: *An issue report*, above - a fault FoxSDR met and carried on from). A freeze whose `kind` is `stall` - the display driver was waiting, not FoxSDR - is never uploaded at all; it stays on your machine, and only how many there were reaches the usage report. |
| `version` | `0.62.0` | Which release. |
| `commit` | `98a9d7d617a7` | Which build. Only the commit names a build; the offsets below are meaningless against the wrong one. |
| `buildId` | `651FD5EB…C528` | Which *link*. Two builds of one version have different code at the same offsets. This identifies the compiled file, not you or your machine. |
| `module`, `offset` | `cascade.exe`, `1179648` | Where it failed, as a file name and a distance into that file. Not an address in your memory. For a sentinel report (above) these are empty, except since 0.99.66 when Windows' own record of the crash named the module: then they are that module's file name and the distance into it, nothing more. |
| `signature` | `A31F…` (16 hex digits) | Groups repeats of one bug. Derived from the fault kind, the faulting module and the offset — never from the time and never from anything about you. |
| `os`, `arch` | `Windows 10.0.22631`, `x64` | Whether a fault is specific to a Windows version. |
| `reason` | `access violation`, or `fault in a third-party SDR module, absorbed…` | The report's own reason line, verbatim. This is what separates a fault the application **survived** (a driver fault absorbed by the vendor-call guard) from one that killed it — without it the two are indistinguishable rows. A freeze report has no such line: until 0.99.64 this was empty for a freeze, and since 0.99.64 it is the fixed sentence `freeze: the frame was in ` followed by the report's `frame-scope` word (above) - and only when that word is one of the nineteen on the list; anything else is dropped, not sent. Since 0.99.64 it can also be a **sentinel** reason (*A sentinel report*, above): a fixed sentence beginning `sentinel: `, then the meaning of the exit code, the stage, the part of drawing the window and the seconds of silence - again from closed lists. The two classes kept on the machine are never uploaded. Since 0.99.100 an issue report's reason is its own fixed line, `issue: <word> - <sentence>` (*An issue report*, above). |
| `code` | `0xC0000005` | The Windows exception code, verbatim from the report. A code, not content. Empty for a freeze report. |
| `installId` | `4f9c…`, **or empty** | The same anonymous identifier the usage report uses, so the receiving end can stop one machine flooding it. **If usage reporting is off there is no identifier and this is sent empty** — a crash report never creates one. |
| `plugins` | `[{name, version, buildId}]` | Plugins are third-party code running inside the application, and which one was loaded has already been the answer to real faults. |
| `context` | `mode`, `source`, `sampleRate`, `deviceOpen`, `sdrModel`, `uptimeSec`, `faultThreadOwn`, `foreignModules`, `reloadPhase`, `blamedPlugin`, `blamedPluginVersion`, `blamedPluginOrigin`, `trail`, `updateChannel`, `watchdog`, `threadRole`, `passPhase`, `stalledMs`, `thresholdMs`, `outcome`, `lockWait`, `blamedPluginHow` | What the receiver was doing. **`sampleRate` is the sample rate, not a tuned frequency.** Serial numbers are stripped from `sdrModel`, exactly as in the usage report. `uptimeSec` (since 0.89.0) is how many seconds the application had been running — a fault forty seconds in and one three hours in are different bugs. `faultThreadOwn` is `"true"` when the thread that faulted was running FoxSDR's own code, `"false"` when it was a thread a radio driver created and ran entirely in its own code, and empty for a freeze report or a stack that could not be walked. Neither says anything about you. `foreignModules` (since 0.99.69) is the report's `foreign-modules` line: the **file names** of other programs' components that were loaded into FoxSDR - an overlay or a hook another program put there - alphabetical, nothing but names (never a folder, a version or any other fact about the file), `(none)` when there were none, and empty when the report does not say. **It discloses the names of other software's DLLs**, which can show what software is installed on your computer; the *bundle* table above says what is counted and why. It is checked again as the request is built: anything in it that is not a plain file name is dropped. `blamedPlugin`, `blamedPluginVersion` and `blamedPluginOrigin` (since the plugin containment, docs/engine-stage4.md 6.28) are the report's `blamed-plugin`, `blamed-plugin-version` and `blamed-plugin-origin` lines (above): which plugin a crash or a freeze was about, as an official plugin's id or `site-` and a one-way hash, the version the plugin declares, and whether it came from the plugin store or a site you added. Each is checked again as the request is built - only lower-case letters, digits, `-`, `_` and `.` (and, in a version, capitals and `+`) survive, within a short length, and anything else is sent empty; they are empty for every report that is not about a plugin. `reloadPhase` (since 0.99.84) is the freeze report's `reload-phase` word (above): which step of reloading the plugins the freeze was captured in - and only when that word is one of the eight on that fixed list; `none`, every crash report, and anything else send it empty. A step of the program, never a plugin, a file, a radio or a frequency. `trail` (since 0.99.96) is the report's `trail` line (the process-block table above): up to thirty entries of what the application did just before the fault, oldest first, `seconds:word` joined by `;`, every entry a member of the fixed list described there and checked against it again as the request is built - a driver word, a demodulator name, a reload step, or a bare event word, and nothing else. Empty when the report has none. `updateChannel` (since 0.99.96) is the report's `update-channel` line (the bundle table above): `stable` or `beta`, the Updates setting, and empty for anything else. The next eight are for a **freeze** report only (since the freeze diagnosis) and each is empty (or `0`) for every other report: `watchdog`, `threadRole` and `passPhase` are the report's `watchdog`, `thread-role` and `pass-phase` words (the freeze table above), each checked against its fixed list again as the request is built; `stalledMs` and `thresholdMs` are the report's `stalled-ms` and `threshold-ms` - how many milliseconds the thread had been stalled and the limit it was held to - digits only, at most nine; `outcome` is `recovered:` and the milliseconds the stall lasted when it ended, `not-recovered` when the report was written and the program ended while stalled, and empty otherwise; `lockWait` is the report's `waiting-lock`, `lock-holder-role`, `lock-site` and `lock-held-ms` as one string `lock|holder|site|milliseconds` (every part from its fixed list or a number), empty when the thread waited for none; `blamedPluginHow` is `in-call` or `lock-holder`, with a colon and the entry word (`create`) when the report names one - how the plugin in `blamedPlugin` was found. None of them is a path, a name, a frequency or text from your computer. |
| `log` | the last log lines | State changes — source opened, rate set, plugin started — never signal content, and **never the name or path of a file you opened**. Since 0.89.0 this also includes what the **radio driver** said (lines beginning `soapy:`) and what the driver's libraries printed to the standard error stream (lines beginning `vendor:`), because a radio going quiet is diagnosed from those lines and from nothing else. They are recorded as the driver wrote them, with two exceptions applied before anything is kept: a serial number after the word "serial" is replaced by `<stripped>`, and every digit on a line that mentions a frequency, tuning or hertz is replaced by `#`, so a driver's own "setting center frequency" line cannot carry what you were listening to. At most twenty such lines a second are kept; the rest are counted and the count is logged. **Since 0.99.33 every line is scrubbed again as the report is put together, whoever wrote it** — FoxSDR's own lines as well as the driver's: serial numbers (after the word "serial", after `SN:` or `S/N:`, after SoapySDR's ` :: ` in a device label) and the last part of a Windows USB device id (`USB\VID_…&PID_…\<this>`) become `<stripped>`; the account name in a file path becomes `<user>`; anything in single quotes — the names you give patch nodes and speakers — becomes `'<name>'`; and on any line that mentions hertz, a frequency, tuning, a centre, the VFO, a range, an offset, a carrier, a preset, transmitting or keying, every number becomes `#` unless it is marked as a sample rate, a time, a level, a size or a count, is a version, an id or an error code, or is part of a name such as `R820T`. Since 0.99.44 the names of the plugins the same report already lists under `plugins` (such as `406 MHz Beacons 1.0.0`) are left as they are wherever a line mentions them - a plugin's name is not something you tuned to - and every other number on that line is judged by the rule above. **Since 0.99.59 network addresses and computer names are scrubbed too**: every IPv4 or IPv6 address becomes `<host>`, and so does a computer or host name where FoxSDR and the network radio drivers write one - after a URL scheme such as `tcp://`, `rtsp://` or `https://` (a user name and password with it), after `ip:`, `host=`, `hostname=`, `remote=`, `rtltcp=`, `server=`, `uri=`, `addr=` or `address=`, after "at", "to" or "from" when it is plainly a host name, in double quotes after the word "host", under a local-network suffix such as `.local` or `.lan`, and at the start of a Windows network path (`\\<host>\share`). The port number after an address is kept, because it says which service was asked, not who asked; so is this computer's own loopback address (`127.0.0.1`, `0.0.0.0`, `::1`, `localhost`), which names nobody. Since 0.99.59 the number of a serial port is masked as well: `COM5` is sent as `COM#` and `/dev/ttyUSB0` as `/dev/ttyUSB#` - a report needs to know that a port was tried, opened or refused, not which number your computer gave it. A version number is not mistaken for an address: a four-part version such as `1.99.58.0` is kept when it is joined to a name or follows the word "version", "package", "firmware" or "build". Lines in which the USB driver lists the devices plugged into your computer are left out, with one line saying how many. The diagnostic log lines that travel with a crash, freeze or problem report also say how your computer was doing at the time: whether it was on battery or power saver, how many processors it has, how fast the processor was running as a percentage of its top speed, whether the window was hidden or the screen off, how much memory was in use, and how long FoxSDR's own processing took. |
| `threads` | `[{id, frames:[{module, buildId, offset}]}]` | The call stacks, as file names and offsets. Addresses inside program code; they describe FoxSDR, not you. Since 0.99.63 a frame inside a module loaded after start-up (a graphics driver the system reloaded, a vendor DLL, a shell extension) carries that file's name, never a path, and an offset; before, it carried an empty module and an address inside the process. |

That is the complete list. It is asserted **in both directions** by
`tests/test_crash_upload.cpp`: a field added to the request fails the test just
as loudly as a field this table claims and the request stopped sending. The same
test also reads **this document** and requires the two lists to match, so a field
cannot be added to the code and the table without the sentence explaining it, or
removed from the code and left in the table.

**What is never in it:** the memory dump, any frequency you tuned to, anything
decoded, your position, your IP address, your name, your machine name, or any
file path.

**What happens if it cannot be sent.** Nothing is lost and nothing is retried
for ever. Each report gets a small `.upload` file beside it saying what happened
in plain words — `sent`, `duplicate`, `backoff`, `failed`, `abandoned`. A report
that fails is retried on later starts up to three times and then left alone,
with the report itself untouched so you can still read it or send it yourself.

**How often.** At most five reports a day from one machine, and the same fault
only once a day however many times it happens — so a machine stuck in a crash
loop stops sending on its own rather than being told to. If the server does ask
us to wait, we wait.

**Switching Diagnostics off stops all of it**: no report is written, no
directory is created, no `.upload` file appears, and no connection is made.

### Reading the reports back

The reports are stored as the module names and offsets above. Turning an offset
into a function and a line needs the debug database from that exact build, which
is kept on our own machines and **is never uploaded anywhere** — the resolution
happens locally, in `tools/report-reader`, not on the server.

## Feature requests

The main screen has a **REQUEST A FEATURE** key near the foot of the STATUS
column, above the REPORT A BUG / DISLIKE key and the maker's plate. Pressing it opens a page with a text box, an optional
"Email or callsign" line, and a SEND key. Nothing is sent until you press
SEND - not while you type, not when you open the page, and never in the
background - and there is no queue: a request that fails to send is still
sitting in the text box exactly as you typed it, so you can try again rather
than being told it will be retried for you.

The typed text and the typed contact line live in memory only, for as long as
the page is open. Neither is ever written to `config.json`, and neither
reaches the diagnostics log - the log records only that a send happened, how
many characters it carried and what the server answered
(`feature request: sent, 42 characters, HTTP 200`, or the failure in the same
shape), never the words themselves.

### What is sent when you request a feature

One request, to `https://foxsdr.com/api/feature-request`, only when you press
SEND:

| Field | Example | Why |
|---|---|---|
| `schema` | `1` | Which version of this list the request follows. |
| `text` | `Please add a squelch tail hang timer` | What you typed, trimmed of leading and trailing blank space. Between 10 and 100000 characters. |
| `contact` | `g4xyz@example.com`, or empty | An email address or callsign, ENTIRELY OPTIONAL, so we can follow up. Up to 120 characters. Kept on screen after a successful send, in case you file a second request. |
| `version` | `0.99.0` | Which release, so a request against an old build is not chased in the current one. |
| `platform` | `windows`, `linux` or `android` | Which build filed it. |
| `arch` | `x64` or `arm64` | As above. |

That is the complete list. No install identifier, no hardware, no log, no
config, no frequency, no location, no plugin list - a feature request carries
nothing this application knows about your machine or your session, only what
you just typed and which build you are running. It is asserted **in both
directions** by `tests/test_feature_request.cpp`: a field added to the
request fails the test just as loudly as a field this table claims and the
request stopped sending, and the same test reads this document and requires
the two lists to match.

**How the server answers.** Success or a readable sentence explaining why
not - the same sentence is shown on the page. If the server asks us to wait
(too many requests from this connection), FoxSDR waits and disables SEND for
that long; otherwise SEND is disabled again for 30 seconds after every
attempt, successful or not, so filing five requests in five seconds is not
something the button lets you do by accident.

**What we keep on our end.** The text, the contact line if you gave one, the
version, the platform, the architecture, when it arrived, and your country if
our server's existing geolocation resolves one from the connection - **never
your IP address itself**. Third-party text is HTML-escaped before it is shown
on our admin page, because it is exactly that: something you wrote, not
something we generated.

## Bug reports and dislikes

Directly under REQUEST A FEATURE is a **REPORT A BUG / DISLIKE** key, the
same size, on the same terms. Its page asks first what you are reporting -
**Something is broken (bug)** or **Something I dislike** - with neither
chosen until you choose one, then has the same text box, the same optional
"Email or callsign" line, an **"Attach the diagnostics log"** box, and the
same SEND key. Nothing is sent until you press SEND, and the typed text and
contact line live in memory only: never in `config.json`. Nothing you typed
is ever queued, kept across a restart, or retried on its own - the ONE
exception, and it never touches your words, is described further down: if
you attached the log and the site refuses it, FoxSDR resends the same report
without it, once, immediately. The diagnostics log line records only which
kind was sent, how many characters the message carried and what the server
answered (`problem report (bug): sent, 42 characters, HTTP 200`, or the
failure in the same shape) - it never records the words you typed, whether
or not you attached the log itself.

Earlier versions of this page said the report carried no log - it never did,
but people kept believing it did, and telling us so made bugs harder to fix,
not easier. Since 2026-09-28 you can choose to attach it: **ticked by default
when you report a bug, unticked for a dislike**, and yours to change either
way. A **"Show what will be sent"** toggle shows the exact text - the same
words the SYSTEM > Diagnostics **Copy diagnostics** button copies - before you
press SEND, so nothing about it is a surprise. That text is the bundle
described in full under *Crash and freeze reports — what they contain*
above (the `log-path`/`crash-dir` row there is what says exactly how your
account name is handled in it), and is additionally capped here at 65536
bytes - a log longer than that keeps its header and its newest lines, and
says plainly that older lines were dropped.

It is **not** a crash or freeze report. A report typed here carries no stack
and no crash report; if FoxSDR crashed, the crash report described above is a
separate thing with its own switch. The diagnostics log, when you choose to
attach it, is the same context a crash report carries (version, commit,
operating system, mode, the loaded plugins, whether a device was open) plus
your recent log lines, the end of the previous session's log and one line per
crash or freeze report on your machine (the last two rows of the bundle's table
above; with Diagnostics off the bundle has neither) - never a frequency, never a
hardware serial, never the install identifier telemetry uses.

### What is sent when you report a bug or a dislike

One request, to `https://foxsdr.com/api/problem-report`, only when you press
SEND:

| Field | Example | Why |
|---|---|---|
| `schema` | `1` | Which version of this list the report follows. |
| `kind` | `bug` or `dislike` | Which of the two you chose at the top of the page: something that does not work, or something that works as designed and that you would rather it did not. |
| `text` | `The waterfall freezes when I change the sample rate` | What you typed, trimmed of leading and trailing blank space. Between 10 and 100000 characters. |
| `contact` | `g4xyz@example.com`, or empty | An email address or callsign, ENTIRELY OPTIONAL, so we can ask a follow-up question. Up to 120 characters. Kept on screen after a successful send. |
| `version` | `0.99.44` | Which release, so a bug already fixed is not chased again. |
| `platform` | `windows`, `linux` or `android` | Which build sent it. |
| `arch` | `x64` or `arm64` | As above. |
| `diagnostics` | the same text **Copy diagnostics** produces, or ABSENT | OPTIONAL. Present only when you left "Attach the diagnostics log" ticked when you pressed SEND - absent, not an empty string, otherwise. It is exactly the bundle above (*Crash and freeze reports*), with the same `<user>` handling that table's `log-path`/`crash-dir` row describes, additionally capped here at 65536 bytes (the newest lines kept, the oldest dropped, and said so). Never anything the diagnostics bundle does not already contain: no install identifier, no plugin list beyond what that bundle lists - with ONE addition you choose separately: when you have run the SDRplay diagnostic and ticked "Attach the SDRplay diagnostic too", that file follows the bundle inside this same field (described under *The SDRplay diagnostic* below), within the same 65536 bytes. |
| `attachments` | a list of one `{class, version, text}`, or ABSENT | OPTIONAL, since 0.99.69. Present only when the message you typed or pasted CONTAINS a FoxSDR crash, freeze or sentinel report - the text a report file in the reports folder holds, which starts `kind: crash`, `kind: hang` or `kind: stall` and has a `signature:` line and a `--- context ---` block - and absent, not an empty list, otherwise. It exists because people paste such a report into the box by hand, and this lets the site file it as one. It adds **nothing you are not already sending**: `text` above carries the same words unchanged, and the attachment is a copy of the part of them that is the report. `class` says which kind it is, one of `crash`, `hang`, `stall`, `sentinel:crash`, `sentinel:frozen`, `sentinel:startup`, `sentinel:outside` or `sentinel:session`; `version` is the `version:` line of the report's own context block (the build that WROTE it, which may not be the one you are running); `text` is the report from its `kind:` line, with line endings made uniform and at most 65536 bytes (a longer paste is cut at a line and says so). FoxSDR tells you on the page, before you press SEND, when it has recognised one ("A report was recognised and attached as ..."). Nothing is recognised by reading a file: only the text in the box is looked at. |

That is the complete list: a feature request's six fields plus `kind`, plus
the two optional fields above, `diagnostics` and `attachments`. No install identifier, no
hardware serial, no config beyond what the diagnostics log already lists when
attached, no frequency, no location. It is asserted **in both directions** by
`tests/test_problem_report.cpp`, which also reads this table and requires the
two lists to match. The server answers, rate-limits and waits exactly as it
does for a feature request (above), and keeps the same record plus the kind
and, when you attached them, the log and the recognised report: never your IP
address.

**If the site does not yet know the `diagnostics` or `attachments` field** (an
older release, or a moment before this contract's own change reaches it), it
refuses the whole request rather than silently ignoring the field. FoxSDR
notices that exact refusal and tries again, once, immediately, with both left
out - and says so plainly on the page when the log was one of them - rather than
leaving your bug report unsent over a field the site does not yet accept. The
words of a recognised report are in `text` either way, so nothing is lost.

### The SDRplay diagnostic

**SYSTEM > Diagnostics > Run SDRplay diagnostic** (or `cascade --sdrplay-probe
<file>`) steps an SDRplay RSP through its sample rates, bands, LNA states,
antennas and IF modes once, times every call to the SDRplay API, and writes
one text file on YOUR machine, in the reports folder. Nothing is sent by
running it. The file holds the FoxSDR version, the operating system, the API
version, the radio's model and hardware number, **a hash of its serial number
(never the serial itself)**, the settings the API reported, the timing and
answer of every API call, how many samples arrived, and the service's own
events (gain changes, overloads). No frequency you tuned to, nothing
received, and paths go through the same `<user>` masking as the bundle. It
leaves the machine only if you tick **"Attach the SDRplay diagnostic too"** on
the report page, inside the `diagnostics` field above, and "Show what will be
sent" shows it first. The bias tee is switched on during the test only if you
tick it AND answer a second question that says it powers the antenna socket.

## What is never sent

These are design constraints, not current policy:

- **Frequencies you tune to.** What somebody listens to is the most sensitive
  thing this software knows. In the United Kingdom, intercepting a message you
  are not authorised to receive, or disclosing its contents, is an offence
  under section 48 of the Wireless Telegraphy Act 2006. This applies to crash
  and freeze reports as strictly as it does to usage reports: no tuned
  frequency, no bookmark and no centre frequency appears in one, which
  `tests/test_diagnostics.cpp` asserts by searching for them.
- **The names of files you open.** A recording's file name is your own data —
  it can name a service, a place, or a frequency. `tests/test_diagnostics.cpp`
  checks this against the **real** log written by the **real** application,
  not against log lines the test supplied itself: it starts FoxSDR with a saved
  I/Q file that is no longer there, which is the most ordinary way to reach
  that path, and requires no part of the name to appear. That test exists
  because the failure message used to be logged verbatim, and it contained the
  full path.
- **Anything decoded** — pager messages, satellite traffic, aircraft, vessels.
- **Your position**, or the position of anything you receive. Reading the
  receiver position from a GPS (0.86.0) logs the port name, the baud rate,
  sentence and satellite counts and any error — never the position and never
  the text of an NMEA sentence. Only a port NAME is logged ("COM3",
  "/dev/ttyUSB0"): the port field accepts any text, and anything that is not
  shaped like a port — a typed file path, a pipe — is logged as its kind and
  length ("(a typed device path, 27 chars)"), so a path with your user name in
  it cannot ride into a report. `tests/test_gps_reader.cpp` asserts both
  against the log ring and `tests/test_gps_app.cpp` against the log file the
  real application wrote. Since 0.99.59 a report or a diagnostics bundle
  carries even the port name without its number ("COM#", "/dev/ttyUSB#"); the
  log on your own computer keeps it.
- **Your IP address or any location derived from it.** A network request
  necessarily reaches the server from an address, because that is how the
  internet works; nothing records or stores it, the receiving endpoint reads no
  connection information, and it writes no request logs.
- **Hardware serial numbers - except in a radio failure report and the radio
  journal.** The SDR model is useful; the serial identifies your individual
  radio, and is removed from the usage report, the crash and freeze reports and
  the diagnostics bundle. (since 0.99.109 a
  radio that does not open is reported with its serial number, and the radio
  journal carries it - see **Radio failure reports and the radio journal**.)
- Your name, your machine's name, your user account, or any file path.
- **Patch presets.** The patch page's named presets and its "(previous
  patch)" slot — their names and the patches in them — are stored only in
  `config.json` on your own machine, and nothing about them is sent anywhere.

## Plugins and your receiver's position

Everything above is about what FoxSDR itself sends. A fitted plugin is
separate, third-party code that runs inside the application with every
privilege the application has (see the plugin ABI's own licence notice and
the Plugin store's "Declared by the maker, not enforced" notice) - it is not
sandboxed, and this section is about what one CAN reach, not a guarantee of
what any particular one DOES with it.

- **Only a plugin that declares it can read your receiver's position, and
  only that one gets to.** The plugin interface added a separate permission
  bit for this (`CASCADE_CAP_RECEIVER_LOCATOR`, FoxSDR 0.99.43) precisely so
  that a plugin which only wants to decode a signal, or only wants to move the
  tuning dial, is never handed it - it has to ask, in its own published
  description, before the host will ever give it one. Which fitted plugins
  ask is shown as **"Can read your receiver's locator"** on that plugin's own
  card in the Fitted modules window and the Plugin store, wherever its other
  permissions (such as moving the receiver) are shown.
- **What it gets is a 6-character Maidenhead grid square, not a point.** That
  is a rectangle roughly 5 minutes of longitude by 2.5 minutes of latitude -
  a few kilometres across at temperate latitudes, not an address and not a
  precise fix. It reflects wherever the receiver's position was last set -
  a GPS fix, "Set RX here" on the map, or a position you typed in - and is
  empty whenever none has been set.
- **What a plugin does with it is up to the plugin**, exactly like anything
  else it decodes or computes: some may keep it entirely on your machine,
  and some report it onward. The plugin this permission was added for is a
  PSK Reporter-style FT8 reporting plugin, whose whole purpose is to publish
  your callsign, grid square and what you decoded to a public spotting
  service (pskreporter.info) - which is exactly how that kind of reporting
  works, and exactly why the permission is visible rather than silent.
  **Nothing is sent anywhere by it until you both fill in a callsign and turn
  reporting on** - a plugin field left at its default never becomes a network
  request, per the plugin ABI's own rule for exactly this shape of setting.
- **A plugin that can transmit** (`CASCADE_CAP_TX_AUDIO`, FoxSDR 0.99.74) is
  shown as **"Can transmit through FoxSDR"** in the same two places. It can key
  your transmitter only if you pressed **GRANT TRANSMIT** on its page **and**
  armed the TRANSMIT page for 5, 15 or 60 minutes (see Transmitting). The grant
  is stored in `config.json` on your own machine by the plugin's file name and is
  never sent anywhere; the arming window is never stored at all. The diagnostic
  log records the keying: `tx: armed 15 min`, `tx: plugin <name> keyed`,
  `tx: plugin <name> unkeyed (<why>)`, `tx: disarmed (<why>)` - the plugin's
  declared name, a reason from a fixed list and a number of minutes, **never a
  frequency**. Those lines are scrubbed like every other log line when a bundle
  or a report is put together.
- Aircraft Info, and the ADS-B decoder from 1.13.0 unless you untick Online aircraft info + photos in its settings (it is ticked when you install it), send an aircraft's six-character ICAO address to foxsdr.com and, when foxsdr.com does not know it or cannot be reached, to api.adsbdb.com. When you open an aircraft's details, the ADS-B decoder also asks api.planespotters.net for a photo and fetches the picture from the address it returns. Each service asked sees your internet address and which aircraft was asked about.
- A plugin can mark what it decodes as private; the pager decoders do. FoxSDR then keeps those decoded lines off its web page and out of remote sessions, wherever the decoder runs. Before FoxSDR 0.99.118 that did not hold for a decoder in the patch.
- **FoxSDR's own reporting (above) never carries it.** The usage, crash,
  feature and bug reports have no field for it and never will; this section
  is only about what a plugin's OWN code may read and do, through the
  interface every plugin uses, separate from anything this application
  reports about itself.

## Turning it off

**Settings → Usage reporting**, and untick it. Reporting is on by default, so
this is the switch that stops it. Turning it off deletes the install
identifier, so if you ever turn it back on you get a new one that cannot be
linked to the old one. It also stops the five-minute "still running" beat,
which is armed only while the identifier exists.

The other transmissions have their own switches, described in their own
sections above: **Settings → Diagnostics** for crash and freeze reports,
**Settings → Updates** for the version check, and **Settings → Beta tester**
for the tester usage report — remove the code there and nothing further is
collected. Unlike usage reporting, beta tester usage starts OFF and stays off
until a code is entered; there is nothing to turn off on a machine where one
never was.

Nothing else in the application is affected: no feature depends on any of
them being on, and nothing nags you about having turned one off.

## Where the data goes

To `https://telemetry.foxsdr.com`, a Cloudflare Worker operated by the FoxSDR
project, which aggregates the counters above. The source is in
`telemetry-worker/` in this repository so you can read what the receiving end
does with it.

Beta tester usage goes to `https://foxsdr.com/api/tester-usage` instead, on
the site itself rather than the anonymous-counters Worker, because it is
linked to your tester entry there rather than aggregated anonymously. Opening
a tester link or using `--link-tester` additionally reaches
`https://foxsdr.com/api/beta/app-token/me` (to look up the name shown in the
confirmation prompt) and, once, `https://foxsdr.com/api/beta/app-token` (to
exchange an older pasted code for the newer kind) — both carry the token
being asked about and nothing else. The one-shot file a tester link writes to
hand the token to an already-running FoxSDR (`link-request`, beside
`config.json`) never leaves your machine and is deleted the moment it is
read.

## Data protection

(radio failure reports and the radio
journal are different - they carry a radio's serial number and your install
identifier (they exist only while Usage reporting is on), are kept indefinitely,
and can be
erased on request; see **Radio failure reports and the radio journal**.)

The usage and crash reports contain no personal data, so there is nothing to
request access to, correct or erase — there is no record anywhere that can be
connected to you. If you would like the install identifier removed from
future reports, turn usage reporting off; if you would like it removed from
past ones, contact us with the identifier and it will be deleted.

Beta tester usage is **not** anonymous — it is linked, by the code you
pasted, to your own entry on the tester list, and foxsdr.com's own privacy
notice for that list covers what is kept and for how long. Removing the code
from Beta tester stops any further report; to have past ones associated with
your entry removed, ask through the tester portal the same way you would ask
to be removed from the list itself.
