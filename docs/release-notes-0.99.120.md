# FoxSDR 0.99.120 — Windows

**DAB.** With 0.99.119 it was reported that DAB radio showed "Muted" and could not be unmuted. Two repairs for that are in this release. Decoders that take the radio's raw samples, DAB among them, now run on their own threads, so DAB is no longer denied samples because the signal-processing thread is busy. And when a plugin holds the sound, the window names the plugin and says why ("Sound is held by DAB / DAB+ Radio, which is not playing anything."), with a key to stop that plugin, where it used to say Muted. On a real RTL-SDR the DAB plugin ran for five minutes on a live stream and was refused none of it, and the new wording showed. **Not proved: that a DAB programme plays.** No DAB signal could be received at the test aerial, so no programme was decoded off air for this release; see "Checked on real radios" below.

**0.99.120 follows 0.99.119 within a day.** Besides the DAB repair above it adds what was left out of 0.99.119 because it was not finished then, and the repairs to faults reported since: a freeze watchdog for the new window; one row for each radio in the radio list, with clearer refusals; a search that finds every feature; four hidden controls made visible; plugins that run on their own threads, stop when their window is closed, and say why they hold the sound; recordings written off the radio's thread; repairs for stopping an RTL-SDR, for silent and stalled radio streams and for a radio that VMware is holding; an offer to close plugins that nothing is using when the computer is short of processor time; and one small repair to the translation suggestion box. Everything in the notes for 0.99.119 and earlier still applies, except where these notes say otherwise.

**Still not fixed.** The items listed as not fixed in the notes for 0.99.119 and earlier are unchanged, except those repaired below. In particular, no change is shown to cure the freezes seen with an RX888 and with a HackRF, the cause of settings lost on a first update is still not proven, and the two changes 0.99.118 left out (the corrected counting of a slow quit, and the counts for the first-launch tour) are still not in. Also not in this release, although worked on:

- **A Hermes-Lite 2 that showed 21.100.500 MHz when 21.074.000 was expected is not fixed.** The fault could not be reproduced: with a stand-in radio the frequency the program sent to the radio, the counter and the drawn signal agreed in every case tried (start-up, sample rates, the converter, a second radio, the FT8 15 m preset, saved offsets). The number is exactly what a saved offset of +26.500 kHz would show with the radio correctly tuned to 21.074.000 MHz, but that was not shown to be the cause. No program code was changed for it; only checks were added. No real Hermes-Lite 2 was used.
- **A freeze when a plugin starts** (reported with the RTTY plugin) is only partly dealt with. A cause that matches the reports was found, reproduced with a stand-in plugin and repaired (see Plugins), but the real RTTY plugin never froze in 100 start-ups here, so the freeze itself is not shown to be cured.
- **A change to when the program thins a decoder's stream** (so that a decoder that can keep up is not thinned, aimed at DAB) is **not in this release.** It was written and tested on a model but not with the real DAB module.
- **A line in the new window saying what you are hearing**, and a note under the sound mix that names the test generator. It made the sound mix taller and pushed controls out of view in the smallest window.
- **The dropped-samples warning** is still not in the program.
- **The new window's folder listing can stall the window.** The new window now reports its own freezes (below). It still reads the folder of saved settings bundles on the same thread as the window every third tick, and on a slow disk that can stall the window long enough to be reported as a freeze. It was seen on this test computer. It was not changed in this release.
- **The checks of the new window's freeze watchdog are incomplete.** One of its tests (the one that holds the window in Windows' size mode) takes the mouse pointer and was **not run** for this release; another (a stopped process) is not stable on the test computer. See "What was and was not tested".

---

## The new window

- **A freeze of the new window itself is now recorded.** Until now only a freeze of the engine behind the window was recorded, and a freeze of the new window left no report. The new window now sits under the same freeze watchdog as the classic window, with the same rules (a file dialog, a window being dragged or resized, a display change, a sleeping display, a minimised window and the closing of the program are not counted as freezes). The report is the same kind as the classic window's, with the same fields; it is written only when **Diagnostics** is on. Held for ten seconds on purpose with a test switch, one report was written with the stall and the time it took to recover, and nothing was sent (the upload address was a closed port on the same computer). Not tried with real sleep and resume, or a real change of display. A second freeze in one run no longer overwrites the report of the first.
- **A graphics driver that answers slowly no longer stops the new window.** The counter behind the Performance meter is now read in the background; with the counter held for five seconds the window's slowest step was under half a second instead of more than five seconds.
- **Links the new window opens are opened in the background.**
- **The MUTE lamp is a key** (both windows). A press does what the M key does: it turns your own mute on or off. The lamp now lights only for your own mute. When a plugin or the transmitter is the reason for the silence, the key's hint says which and what a press does.
- **A centre-tuning key** sits under the spectrum's "Full span" key (new window), with the same state as the row in SYSTEM. It shows only with one radio's layout.
- **The BIAS TEE key covering the volume slider** (reported from 0.99.117 in German with two radios) was already repaired in 0.99.118. This release adds a check of the key and the three sliders in English and all 33 translated languages with 1, 2 and 8 radios; no program change.
- **"Drop marker here"** is at the foot of the Markers sheet (new window); its hint names the frequency it will mark. (The hint over the waterfall was already there.)
- **A "Meter style" choice** in SYSTEM > Display, above the two meters (new window), for each meter; the same four styles as the meters' right-click.
- **Search finds every feature.** Ctrl+K and the Help search of the new window now answer every word of a list of 448 words a survey tried; 293 of them found nothing before. One table of 219 entries serves both. Choosing a result opens the page and the section, brings the control into view and marks it for four seconds; for a gesture or a key it opens a Help entry that says how. Searching for FT8, AIS, ADS-B, aircraft, ships or pager offers "Get: <plugin>" from the catalogue the program already holds (nothing is fetched or installed by a search). Transmit can be found; a search result only opens the page and never keys, arms or changes anything. Two faults of the Ctrl+K box are repaired: it did nothing after a frequency had been typed and entered, and when reopened it added new typing to the old words. The classic window has no Ctrl+K and is unchanged. Tried in a scripted window, entry by entry; not with a real mouse.

## Plugins and recordings

- **Decoders that take the radio's raw samples now run on their own threads.** A heavy decoder (DAB) no longer loses samples or slows the others, and one that cannot keep up loses only its own stream. Each decoder's thread runs at the program's ordinary priority and keeps 500 ms of the stream; on a computer with fast and slow processor cores (hybrid), the decoder, the radio's sample thread and the signal thread ask Windows to stay on the fast cores. Computers without that mix are unchanged.
- **A plugin that is slow to start can no longer hold up the window** while it reads plugin data.
- **Closing a plugin's own window now stops that plugin.** It stays stopped at the next start until you start it again.
- **Recordings are written by their own thread**, so a slow disk can no longer stall the radio. If the disk cannot keep up, the gap is counted, logged and marked in the recording.
- **When a plugin holds the sound, FoxSDR now says which plugin and offers to stop it, instead of showing Muted.** A decoder that is being denied part of the radio's stream is named.
- **A data decoder such as ADS-B that silences the receiver now says "Sound is off while <plugin> is decoding; it has no sound to play" instead of "Muted"**; plugins with their own sound say "held". The Stop plugin key in the new window now stops the plugin it names (it used to send the plugin's display name where the module file is wanted).
- **When the computer is short of processor time FoxSDR offers to close plugins that nothing is using.** You decide; nothing is closed by itself. The offer can be switched off in Settings.

## Radios

Everything here was tried with stand-ins, except what "Checked on real radios (receive only)" below lists, and each item says where a real radio was used.

- **Stopping an RTL-SDR can no longer freeze the program for seconds.** Tried with a real RTL-SDR: 200 stop-and-start cycles, none failed, the slowest stop 1.5 seconds.
- **A radio whose sample stream goes silent** (Airspy HF+, Mirics, RX888) is restarted instead of staying silent. **A stalled HackRF or other native radio that is still plugged in is reopened.** Neither was tried with the real radio: a ten-minute run on a real RTL-SDR had no stall to recover from, so the recovery itself was not exercised, and unplugging and re-plugging a real radio was not tried.
- **FoxSDR now says when VMware's USB service is holding a USB device**, which stops any program opening the radio, and what to do.

- **Each radio is listed once** in Source, with FoxSDR's own driver first. A SoapySDR row for a radio FoxSDR drives itself is kept aside, and is offered again if FoxSDR's own open fails, or if that radio is the open one, saved, used by a patch, or asked for by name. This includes an SDRplay's second row.
- **"Add a radio" updates while it is open** (new window).
- **A saved frequency the radio refuses at start is now said**, in the words a typed one already got. A frequency inside the radio's range that is refused stays silent, as before.
- **A second or later radio that refuses something now says so.** Radios 2 to 8 used to keep their refusals to themselves, and the Source section of a selected second radio showed the first radio's lines.
- **When the signal generator stands in for something that did not open** (a saved recording, or a saved sound card), both windows now say so; the classic window's receiver card says GENERATOR, and the new window's status line follows the radio you have selected.
- **An added radio that failed to open no longer returns after a restart as a test tone.** A test radio you added yourself still plays a tone, as it did.

## Translation suggestions

- **A translation suggestion cannot be sent with nothing written.** The text "Translation (xx):" with no words after it keeps SEND off, in both windows, and says "Write your suggested wording after the colon, and say which sentence it is for."

## Languages

New and changed interface sentences are translated into the 33 catalogues by machine. No speaker has read them, and many were not seen on screen.

---

## Changes to what FoxSDR sends

**One thing that is sent has changed in meaning, nothing else.** The usage record's existing radio-model field now names the last real radio you opened during the run, not only the one open when the record was made. A network source with no model is still "other", and a sound card is never named. No new field, no new address. **Usage reporting off still sends nothing.** The privacy notice has that one row ("SDR model") changed to say so; nothing else in it changed. Checked against the code of this release: the collecting service's code and the programme interface header are the same as in 0.99.119, and the one other change to a place where a report is built (the list of radios found by a search) reports the same list as before.

One consequence to know: with **Diagnostics** on, a freeze of the *new* window can now be recorded and is sent as the freeze reports of the classic window are, in the same form. The usage count of "stalls" now also carries values from the new window. Nothing is sent with Diagnostics off.

---

## Checked on real radios (receive only)

RTL-SDR: 200 stop-and-start cycles, none failed; the slowest stop took 1.5 seconds. RTL-SDR, ten minutes of FM reception: no samples lost, no restarts, no faults. USRP B200 at 8 MS/s with 13 decoders running: the radio's own stream stayed clean; three wideband decoders (UAT 978 MHz, Short-Range Frames, LoRa Monitor) could not keep up at that rate and lost part of their own input only. DAB: the DAB / DAB+ Radio plugin ran on a live RTL-SDR stream for five minutes without being refused any of it, and where the window used to say Muted it now says "Sound is held by DAB / DAB+ Radio, which is not playing anything."

Not checked: a real DAB broadcast. No DAB signal could be received at the test aerial (blocks 12B, 11D and 12A, three gain settings), so decoding a programme off air was not checked for this release.

Known, not fixed in this release: on a PC whose processors are all fully busy, the DAB decoder is refused about 40 percent of the stream and sound can stutter; in one of four such starts the program paused for five seconds and then carried on. With the processors free this did not happen in seven runs.

---

## What was and was not tested

- **The full test run** (every registered test, on the program built from commit `3b92b0f9`, a computer with radios plugged in, nothing audible): 2,071 tests. Of the 1,318 that need no window, 1,310 were not red and 8 failed. Of the 753 that open the new window, 752 were not red and 1 failed. **Six of those 752 were skipped, not run**: three decoder window scripts (their plugin modules were not in the test plugin folder), one script that needs a 1600 x 900 window where the test desktop gave 1600 x 696, and two window-watchdog tests that take the mouse pointer.
- **The eight failures without a window were repaired after the run, and each was run again alone**: a check of the radio-state publish that exposed a real extra memory allocation in the program on every pass while plugins held the sound (the program was repaired, and the same check also had a waiting gap, below); three forms of one command check that had not yet been taught the new plugin-offer command; three checks (the receiver-state check, a stored reference file and the program's interface description) that had not been taught the two new sound-holder fields, where the reference file was checked by writing it again from the program and came out identical; one bias-tee check whose stand-in radio stayed on the USB list after it was meant to be dead (the program now reopens a stalled radio that is still plugged in, so the check was changed and a new one added for that case); and the memory-allocation check's waiting gap: it did not wait for the radio's first samples, so about one run in seven counted the one list rebuild they cause. After the repairs, these were run again on the final commit: the bias-tee key checks 10 times in each of their three forms, the allocation check 30 times, and the others twice, all passing. The repaired program was run through the full set of tests that need no window once more (see below).
- **One window test fails on the test computer and is not counted as passed:** the script that folds the Source section's "Advisories" card expects the program to find no radio when "Refresh" is pressed. A radio is plugged in here, so the card is shorter than the script expects. The same test fails the same way on 0.99.118, so it is not a new fault. It was not changed.
- **The set of tests that need no window was run again in full on the final program** (commit `92fe8240`, which includes the repairs above): 1,318 tests, 1,316 passed and 2 failed. Both failures were checks that compare the commit the program says it was built from with the repository's commit, and their test programs had been built before the last commits, so they named an older commit. Rebuilt on the clean tree they passed, twice alone. The window tests were not run again after the repairs; the window part of the full run above was made on the program from `3b92b0f9`, and the three program files that changed after it (the engine's publish code) are covered by the no-window set only.
- **The classic window program (`cascade.exe`) was linked again from the same commit (`92fe8240`) after the test runs above**, when two test programs were rebuilt; only its link time differs from the file the real-radio runs used. The 113 tests that start it, or the engine program beside it, as a process were run once more on the new file: 111 passed and 2 failed. The two are the commit-stamp checks (`test_diagnostics`, `test_diagnostics_free`), which compare the commit stamp built into the programs (`92fe8240`, the same in all three) with the repository's current commit; the commit of these notes came after the programs were built, so they name `92fe8240` and the repository names the notes commit.

- **No independent code review was made.** The proof of each change is failing-first tests, break-it checks, the test runs and runs on stand-ins, generated signals and scripted windows.
- **Nothing was transmitted.** Real radios were used, receive only, for the runs listed under "Checked on real radios (receive only)": an RTL-SDR and a USRP B200. No other real radio was used for the changes above.
- The installer is not code-signed, so Windows shows its "Windows protected your PC" warning. Check the download: the SHA-256 below must match what `Get-FileHash <file>` prints in PowerShell.

---

**SHA-256 of `foxsdr-setup-0.99.120.exe`:**
`d22dc940967ff6928642882e31482a77f75a56d128223393c7e9946d55607997`
