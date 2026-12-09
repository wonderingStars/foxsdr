# FoxSDR 0.99.119 — Windows

**0.99.119 is mainly a repair release. It makes the first start of 0.99.118 work as it was meant to, reopens a USB radio that dropped off and came back, opens your saved radio when you plug it in late, removes several freezes, repairs faults with RTL-SDR, SDRplay and Hermes Lite radios and with sound outputs, adds a Simple mode for the plugin menus and a Channels control beside the frequency, tightens the web remote and the program interface, and adds a few facts to what is sent (see "Changes to what FoxSDR sends").** Everything in the notes for 0.99.118 and earlier still applies, except where these notes say otherwise.

**Action may be needed if another computer uses the program interface (port 8074).** It now needs a token of its own, and does not listen for other computers until you make one: see "Web remote and program interface".

**Still not fixed.** The items listed as not fixed in the notes for 0.99.118 and earlier are unchanged, except those repaired below. In particular, no change is shown to cure the freezes seen with an RX888 and with a HackRF, the cause of settings lost on a first update is still not proven, and the two changes 0.99.118 left out (the corrected counting of a slow quit, and the counts for the first-launch tour) are still not in. These were worked on and **did not make this release**:

- **A freeze watchdog for the new window.** If the new window itself freezes, no freeze report is made; a freeze of the engine behind it is still reported.
- **The radio list and refusal messages:** one row for each radio, saying why a second or later radio refused, saying in both windows every time the test generator is standing in for something that did not open, and stopping a radio that failed to open from coming back as a test tone after a restart.
- **Search that finds every feature**, including two faults in the new window's Ctrl+K box: it does nothing after a frequency has been typed and entered, and when reopened it adds new typing to the old words.
- **Four hidden controls made visible:** the MUTE lamp as a key, a centre-tuning key, "Drop marker here" in the Markers list, and a meter style choice.
- **The decoder-thread change.** Decoder plugins that take the radio's signal directly still run on the signal-processing thread.
- **The freeze when an RTL-SDR is stopped.** Two log lines were added so that a further report says more. The freeze is not fixed.
- **Recordings and a busy disk.** Recordings are still written by the signal-processing thread, so a busy disk can lose samples.
- **The DAB plugin can still stop decoding after a gap in the signal.** The fault is in the plugin, not in the program.
- **RTL-SDR dongles with a tuner FoxSDR cannot identify** are no better served than in 0.99.118.

Where a change could only be tried with test signals or a stand-in, and not with real equipment or a real mouse, the sentence says so. **Nothing was tried on a real transmitter. There was no independent code review of these changes: the proof is failing-first tests, break-it checks, the full test run and runs on stand-ins.** The only real radio used for a change was an RTL-SDR (see "What was and was not tested").

---

## Radios

### RTL-SDR

- **Changing the sample rate no longer interrupts the stream.** In 0.99.118 a rate change lost the stream for a moment, restarted it and filed a problem report. Tried on a real RTL-SDR (R820T tuner, receive only, silent sound output): without the fix each of six rate changes lost the stream, with it none did. The changes were sent by a test program, not clicked.
- **A dongle that refuses a set-up command is asked once more.** The log also gains a line about the first refusal and the times of the open steps. **The fault where an RTL-SDR on some AMD computers will not change frequency is not shown to be cured.** Stand-in USB device only.
- **Play after Stop no longer loses the radio** when the dongle refuses the first step of starting the stream (for example after being unplugged and plugged back in while stopped). FoxSDR tries that step again and, if it is still refused, opens the radio again and puts its settings back. A dongle that is really gone is reported after about 5 seconds, with the error Windows gave. Stand-in USB device only.
- **A second RTL-SDR that is not plugged in now says so**, instead of "there is no RTL-SDR at that index". Stand-in device list only.

### SDRplay

None of these was tried on a real RSP.

- **A working RSP is no longer told to replace its driver.** An RSP1, RSP1A or RSP2 on SDRplay's own driver could be listed as "not bound to WinUSB", with advice to use Zadig. Stand-in list of USB devices.
- **A stopped or missing SDRplay service is said first** when an RSP does not open, with what to do, and Radio setup no longer asks you to install the SDRplay API when it is installed and only stopped. Stand-ins.
- **"SelectDevice failed" now says what may be wrong:** another program, or another radio in FoxSDR, may be holding the RSP. Only the words changed.
- **The LNA control offers only the steps the radio has at the tuned frequency**, so the service no longer refuses a step a band does not have. Tested against a stand-in using the limits in SDRplay's published specification.
- **A slow answer while stopping no longer turns SDRplay off until a restart.** FoxSDR now waits up to 10 seconds in the background. Stand-in.
- **The RSPduo's Hi-Z input can be chosen** ("Hi-Z" in the antenna list, tuner 1). The LNA control has fewer steps there. Stand-in.

### HPSDR / Hermes Lite network radios

Everything here was tried against stand-in radios. **Nothing was tried on a real Hermes Lite 2 or any other real network radio.**

- **FoxSDR now says why an HPSDR protocol 1 radio did not open, and what to do.** The key could say "done" while the receiver stayed on the signal generator or the radio never sent anything. It now says "done" only for a running radio and tells apart the cases it can. A radio that says it is in use is left alone unless you type `takeover=1` after its address. A newly opened radio starts at 7.1 MHz instead of 0 Hz. Scripted runs in both windows.
- **The page where you type a radio's address now shows the radios the search found** (new window), each with a key that opens its setup screen. Scripted windows.
- **Gain controls move in the steps the radio accepts.** On a Hermes Lite 2 almost every move of the LNA gain was refused, because the control sent fractions of a decibel. Both windows now send a gain on the radio's own step, for every radio. Scripted windows.
- **The radio type chosen under "Network radios" is remembered** after a restart (new window). The typed address is not saved. Scripted window.

### Native USB radios and others

- **A USB radio that drops off and comes back is opened again** (RTL-SDR, HackRF, Airspy, HydraSDR, Airspy HF+, Mirics and RX888). FoxSDR waits at least 60 seconds between two such reopens and makes at most three in 10 minutes, then suggests another port, cable or powered hub. A recording running at the drop is ended and not restarted. A fault in which Windows never sees the radio leave and return is not covered. Stand-in radios, and both windows with a stand-in Mirics; **not tried on a real radio.**
- **A radio you used last time is opened when you plug it in after FoxSDR has started**, unless you have chosen another source meanwhile. A saved sound card is not covered. Stand-in radios.
- **One failed USB read no longer closes a Mirics, Airspy HF+ or RX888:** the connection is cleared and the stream started again, a limited number of times. Stand-in radios.
- **A radio that is slow, or refuses settings, no longer freezes FoxSDR while you drag the gain or tune** (RTL-SDR, SDRplay and SoapySDR radios). There is now one wait of at most a quarter of a second per radio in each screen update. With a stand-in radio that refused every change, the longest hold was 6.5 seconds without the new limit and 0.28 seconds with it.
- **A radio that opens but sends nothing is now said on screen** after ten seconds without a sample (the first radio only). Stand-in radio; not seen in a real window.
- **A HackRF Pro is called "HackRF Pro"**, not "HackRF One". Stand-in USB device; **not tried on a real HackRF Pro.**
- **Mirics and RX888: "no device found" now gives the steps**, including the driver steps. Stand-ins.
- **"No radio hardware found" no longer says that every radio needs a SoapySDR module.** It says which radios FoxSDR drives itself and points to Radio setup. Window tests; not looked at on screen.
- **If FoxSDR finds no radio it can use, the new window opens Radio setup by itself**, on at most three launches, unless the tour is showing or you ticked "Don't show this again". With Usage reporting off, an older installation with no radio can see it on its first three launches after the update. Scripted windows with a made-up list of devices.

---

## Sound

- **"System default" on the older Windows sound system (MME) now follows Windows' default output.** FoxSDR stayed on the output that had been the default when it started, and after that output went away the sound could stay on another one. Tried on one real Windows 11 computer with its real outputs, silently; a pulled plug, a Bluetooth drop and a driver restart were not tried.
- **Choosing a sound output that will not start no longer stops the sound you were hearing.** The old output is closed only after the new one has opened, a line says so, and more Windows (WASAPI) outputs can be chosen because Windows is asked to convert the sample rate. Stand-ins and one computer's real outputs, silently; the new line was not seen in a running window.
- **A sound card that Windows refuses now says more** than "Invalid device": Windows' own error code, and, when access is denied, a pointer to the microphone privacy settings. Stand-ins; that the privacy switch causes this error was not reproduced.
- **A plugin's own sound is no longer shown as muted.** While a plugin that mutes the receiver plays decoded speech, the window now says "Playing sound from" and the plugin's name. Both windows, with a stand-in speech library and a made-up signal.

---

## The new window

- **The first start now does what it was meant to.** In 0.99.117 and 0.99.118 the setup screen, the tour offer and the automatic first FM station did not appear on a real first start. The tour offer also depends on a switch on the website. The classic window now finds the strongest FM station too, and a source you choose yourself during that first start is no longer replaced. The first station was found on a real RTL-SDR in both windows, with nothing audible; the classic window's part was changed once more afterwards and tested with a stand-in only. The setup screen and tour card were not looked at in a real first start.
- **Channels are beside the tuned frequency** (both windows): CB, PMR446, marine VHF, FRS, GMRS and MURS, with previous, next, mouse wheel and a typed channel number. In the new window you can also type "cb 19" or "pmr 8" into the frequency box or Ctrl+K. FoxSDR never retunes by itself. The UK's own CB channels are not among them. **The frequency lock now also stops channel changes.** Scripted windows; no real radio or mouse.
- **The "slow radio" message has its own strip** above the status bar instead of lying over the page. Made-up rows; not a real slow radio.
- **Saved layouts remember which radio panes show the 3D waterfall.** Layouts saved before are left as they are. Scripted window.
- **Long file paths are no longer cut short**: a long I/Q file path now opens from the Add a radio card, and a sentence too long to show in full ends with "...". Tests, and one long path opened in a real window.

---

## Plugins

- **A Simple mode for the plugin menus.** A switch at the top of the DECODE panel chooses "Simple" (one list of your plugins with Start and Stop, and one page for each) or "Expert" (the screens as they were). A new installation starts in Simple; an existing one stays in Expert. Tried in both modes with three published plugins, one decoding a recording.
- **A plugin that asks to open a web page or its folder now asks you where you are**: a card names the plugin and the full address or folder, and nothing opens until you press the key. Scripted windows with a trial plugin.
- **The plugin store no longer clears "I have read the maker's notice" by itself.** Stand-in catalogue.
- **The radar scope and the map pages start your tracking plugins a few at a time.** This is not claimed to cure any break in the sound. Made-up tracker plugins.

---

## Freezes and crashes, including those from the fault feed of 7 and 8 December

- **GET EVERYTHING / UPDATE ALL loads each new plugin as it arrives** instead of all at the end. In a real window with 71 stand-in plugins made slow to load, the longest hold fell from about 40 seconds to 0.6 seconds. The users' own computers were not reproduced.
- **Tuning with several sound decoders fitted: two causes of a stall were removed.** The reported freeze was not reproduced, so it is not shown to be cured.
- **Adding or removing a radio, or a speaker on the Patch page, no longer waits for the Windows sound driver**, and neither does the new window's signal tone. An added radio's sound can now be restarted if it stops. Stand-in driver; not a real stuck one.
- **Two faults in "Move it here" between two FoxSDR windows are fixed**, one of them a crash. They were found while looking at a freeze report; that freeze was not reproduced and is not shown to be fixed.
- **A freeze inside the graphics driver is now remembered, as a crash in it already was** (classic window only), so the next start can use the software renderer. Stand-in driver.
- **Saved passwords and tokens are no longer left unprotected in the settings file** when something else is reading the protected copy at the moment of a save. Simulated hold, not a real antivirus.

---

## Recordings

- **With "Daily folders" on, a slow or sleeping disk no longer pauses the program while the day's folder is made.** Stand-in slow disk.
- **Stopping an IF or FM multiplex recording no longer pauses the program while the file is closed.** The file is complete a moment after the stop. Stand-in slow disk.

---

## Web remote and program interface

- **The program interface (port 8074), when opened to other computers, now needs a token of its own.** The web page's user name and password are no longer used for it. In the new window, under SYSTEM > Outputs > Program interface, press "Make a new token" and give it to your program; it is shown only once. It still crosses your network without encryption. Use on this computer only is unchanged. The headless engine cannot make a token itself.
- **With no web password, "*" in the allowed web origins is no longer honoured**, other web sites can no longer read the receiver through your browser, and chat and room controls are read-only. Set a password, or list sites by name.
- **The limit on wrong passwords is applied more strictly**, the web page keeps answering when many connections are open and silent, a failed request no longer shows internal error text, and **only the owner can now read the `/metrics` page**.
- **Long text given to other programs is no longer cut without warning.**

The web changes were tried with the real web server on one computer, not from a browser on another.

---

## Changes to what FoxSDR sends

The quoted lines are the words of FoxSDR's privacy notice (PRIVACY.md).

**Who ended it (Windows).**

> **Who ended it (since 0.99.119, Windows only).** When something inside FoxSDR's process ends it with an ordinary `exit` or `ExitProcess` call - FoxSDR itself, or a plugin, a driver or any other component loaded into it - FoxSDR notes which of the two calls it was, **the file name of the module that made it (never its folder) and the distance into that file**, and whether it was the thread that draws the window. If that happens before FoxSDR's own close has got as far as closing the window, and the exit code is not a crash code, the sentinel's report ends its log with one line saying so,

> That line is sent with the log when the report is one that is sent (the table above), under the same switch and limits. A file name can say that a piece of software is installed on your computer, so it is stated here; it is the same kind of name the module list, the frames and the `foreign-modules` line already carry. A name that is not a plain file name is written as `an unknown module`. Nothing is noted with Diagnostics off, or at the end of an ordinary close.

**How far a run that ended badly had got.**

> From FoxSDR 0.99.119, with Diagnostics on, the report also says in one word from a fixed list how far that run had got, such as starting, running, or unloading plugins while closing, and on Linux whether a signal ended it. FoxSDR keeps that word as a number in a small file named `telemetry-exit-phase` beside your settings.

**The first-session record** is now sent

> about a minute in, again when something fails, and once more when you close that first run

**Which plugin menus are in use.**

> Since 0.99.119. Which of the two plugin menus the window was using: `simple` or `expert`, and nothing else. It is how we learn how many people use each. It says nothing about your plugins or about when you changed it.

**Which window.** The notice now lists a fact that was already sent:

> Since 0.99.109. Which of the two program windows the session used: `new` or `legacy`, and nothing else.

**A plugin that will not load.**

> If a plugin from FoxSDR's catalogue will not load, and Usage reporting and Diagnostics are both on, FoxSDR sends a problem report naming that plugin's catalogue id, its version and one fixed word saying why.

> That report's reason line also carries those three, its signature is made from them, and it has no log lines.

**The radio journal** now also holds

> on Windows which USB controller the radio is plugged into (the maker and model numbers of that part of your computer), how many hubs are between them and which port it is in

**The RTL-SDR retry count** now reads

> the RTL-SDR refused a command and accepted it on a retry. Once a session.

**Radio failure reports** say which part of FoxSDR tried to open the radio, which now includes

> the automatic reopen after a driver fault or after the radio dropped off USB and came back

**The name of a sound device no longer reaches the log or a report.** Versions 0.99.109 to 0.99.118 could send the name of a sound device inside a radio failure report and its log lines (and report log lines from 0.99.38), and it is not known whether a name was ever received. For a sound card on the Patch page that stopped, the radio journal could carry the name too. The name is now written as `<sound device>`; the screen still shows it. Log files and unsent reports written by earlier versions may still hold a name, and 0.99.119 still sends an unsent report from an earlier version as it is. A name shorter than three characters, or one that is only an ordinary sound word such as "default" or "Microphone", is masked only where it stands in double quotes. Stand-in sound card; no real one.

**A network radio's address.** In 0.99.118, with Usage reporting on, a radio report about a network radio that FoxSDR had found on your network, and that you opened from the list, could carry that radio's local address as part of the radio's name. It is not known whether one was ever received. The address is now removed before the report is made, and so is a mistyped radio address in error reports and their log lines. Made-up addresses in tests.

**Smaller changes in the same reports:**

- When a Windows sound card refuses to open as a radio, the failure reason now includes Windows' own error code.
- A HackRF Pro is now reported under that name.
- A failure reason is sent in English whatever language the program is shown in, although log lines may still be translated.
- A radio opened from the Patch page is recorded like any other; a rate change no longer records a false loss of samples; retries of a busy radio no longer leave opens with no result; and the counts of radios opened and radios that delivered samples now cover every radio.
- Reports still being sent when you close FoxSDR no longer hold back that session's last radio records.
- The log tail that reports carry gains a few lines about radios and sound.

---

## Linux

- **Ctrl+C, closing the terminal and `kill` now close FoxSDR as its close button does**, so settings are saved. With the AppImage, `kill` and logging out behave as before, on purpose.
- **The code builds on Linux again**; the 0.99.118 code did not.

These were built and run under Windows' Linux subsystem on an earlier state of this release, with no radio and no real desktop. **The finished 0.99.119 code was not built on Linux, and no Linux or Raspberry Pi file is part of this release.**

## Languages

New and changed interface sentences are translated into the 33 catalogues by machine. No speaker has read them, and many were not seen on screen.

---

## What was and was not tested

**The test run, in two parts, and what it does not cover.**

- **The one full run of every test was made on the code as it stood before the last eight commits:** 2,014 tests (1,291 without a window, four at a time; 723 window tests, one at a time). 14 failed and 5 were skipped. Ten of the fourteen were tests, test tables and test scripts that had not followed the changes of this release or the test environment, and one was a check on the length of a start-up file; these eleven were put right in seven commits. The other three are described below. One of those seven moves five lines of program code to another file without changing what they do; the other six change tests only. The eighth commit adds these notes.
- **On the files this installer is made from:** each of the 14 was run alone twice. 13 passed both times. The fourteenth, a window test that needs a computer with no radio plugged in, failed twice with radios plugged in and passed twice with them unplugged. The tests without a window were then all run again, four at a time: 1,291 tests, 1,289 passed, 1 failed, 1 skipped. 29 tests around the moved code, the first start, the tour and Radio setup (25 with a window, 4 without) were run once and passed, and one test loaded all 112 catalogue plugins. Seven tests were each run ten times alone: six passed ten of ten and one passed nine of ten.
- **Two tests are known to fail sometimes and were not changed for this release.** A check of the direction-finding measurement on a generated signal failed in both runs when four tests ran at once, and passed fourteen of fourteen alone; whether only the test or the measurement itself is sensitive to a busy computer is not known. A window test of the waterfall speed choice failed once in ten runs alone: its script waits too short a time for the new speed to take effect.
- **Not run on the files this installer is made from:** most of the 723 window tests (all of them were run only in the full run above, before the last eight commits), any check with a real radio, and the installer on a real computer. Skipped throughout: three tests of plugins that are no longer in the catalogue, one tour test, one plugin compatibility test, and two cases that would take the mouse pointer.

- **No independent code review was made.** The proof of each change is failing-first tests, break-it checks, the full test run and runs on stand-ins, generated or made-up signals and scripted windows.
- **Real radio:** one RTL-SDR (R820T), receive only, with a silent sound output: the sample-rate fault and its repair, the first FM station in both windows, and a tuning run from 24.9 to 1700 MHz with Usage reporting on and off. These were made on earlier states of the code; **no live radio check was run on the finished build.**
- **No SDRplay, HPSDR, HackRF, Mirics, Airspy or RX888 was used, and nothing was transmitted.**
- **Real sound outputs** of one computer were used, silently, for the two sound-output repairs.
- The installer is not code-signed, so Windows shows its "Windows protected your PC" warning. Check the download: the SHA-256 below must match what `Get-FileHash <file>` prints in PowerShell.

---

**SHA-256 of `foxsdr-setup-0.99.119.exe`:**
`047410f5605ca42ba8653f5f6e23e26c751f7e8b0fb3e8224935031c472116dc`
