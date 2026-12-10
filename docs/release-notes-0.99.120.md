# FoxSDR 0.99.120 — Windows

DAB-FIX-PARAGRAPH: (the main session writes this paragraph: the DAB plugin plays sound again, what the fix is, how it was proved on a real RTL-SDR, and what is still not proved.)

**0.99.120 follows 0.99.119 within a day.** Besides the DAB repair above it adds what was left out of 0.99.119 because it was not finished then: a freeze watchdog for the new window, one row for each radio in the radio list with clearer refusals, a search that finds every feature, four hidden controls made visible, and one small repair to the translation suggestion box. Everything in the notes for 0.99.119 and earlier still applies, except where these notes say otherwise.

**Still not fixed.** The items listed as not fixed in the notes for 0.99.119 and earlier are unchanged, except those repaired below. In particular, no change is shown to cure the freezes seen with an RX888 and with a HackRF, the cause of settings lost on a first update is still not proven, and the two changes 0.99.118 left out (the corrected counting of a slow quit, and the counts for the first-launch tour) are still not in. Also not in this release, although worked on:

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
- **"Drop marker here"** is at the foot of the Markers sheet (new window); its hint names the frequency it will mark. (The hint over the waterfall was already there.)
- **A "Meter style" choice** in SYSTEM > Display, above the two meters (new window), for each meter; the same four styles as the meters' right-click.
- **Search finds every feature.** Ctrl+K and the Help search of the new window now answer every word of a list of 448 words a survey tried; 293 of them found nothing before. One table of 219 entries serves both. Choosing a result opens the page and the section, brings the control into view and marks it for four seconds; for a gesture or a key it opens a Help entry that says how. Searching for FT8, AIS, ADS-B, aircraft, ships or pager offers "Get: <plugin>" from the catalogue the program already holds (nothing is fetched or installed by a search). Transmit can be found; a search result only opens the page and never keys, arms or changes anything. Two faults of the Ctrl+K box are repaired: it did nothing after a frequency had been typed and entered, and when reopened it added new typing to the old words. The classic window has no Ctrl+K and is unchanged. Tried in a scripted window, entry by entry; not with a real mouse.

## Plugins and recordings

- **Decoders that take the radio's raw samples now run on their own threads.** A heavy decoder (DAB) no longer loses samples or slows the others, and one that cannot keep up loses only its own stream.
- **A plugin that is slow to start can no longer hold up the window** while it reads plugin data.
- **Closing a plugin's own window now stops that plugin.** It stays stopped at the next start until you start it again.
- **Recordings are written by their own thread**, so a slow disk can no longer stall the radio. If the disk cannot keep up, the gap is counted, logged and marked in the recording.
- **When a plugin holds the sound, FoxSDR now says which plugin and offers to stop it, instead of showing Muted.** A decoder that is being denied part of the radio's stream is named.
- **A data decoder such as ADS-B that silences the receiver now says "Sound is off while <plugin> is decoding; it has no sound to play" instead of "Muted"**; plugins with their own sound say "held". The Stop plugin key in the new window now stops the plugin it names (it used to send the plugin's display name where the module file is wanted).
- **When the computer is short of processor time FoxSDR offers to close plugins that nothing is using.** You decide; nothing is closed by itself. The offer can be switched off in Settings.

## Radios

Everything here was tried with stand-ins. **No real radio was used for these changes.**

- **Stopping an RTL-SDR can no longer freeze the program for seconds.**
- **A radio whose sample stream goes silent** (Airspy HF+, Mirics, RX888) is restarted instead of staying silent. **A stalled HackRF or other native radio that is still plugged in is reopened.** Neither was tried with the real radio.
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

## What was and was not tested

TEST-PARAGRAPH: (written after the gate round: what ran, what failed, what was run alone, what was not run.)

- **No independent code review was made.** The proof of each change is failing-first tests, break-it checks, the test runs and runs on stand-ins, generated signals and scripted windows.
- **Nothing was transmitted.** No real radio was used for the changes above.
- The installer is not code-signed, so Windows shows its "Windows protected your PC" warning. Check the download: the SHA-256 below must match what `Get-FileHash <file>` prints in PowerShell.

---

**SHA-256 of `foxsdr-setup-0.99.120.exe`:**
`TBD`
