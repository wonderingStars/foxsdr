# Radio pick: WIP checkpoint (2026-11-19, no code changed)

Branch fix/radio-pick (from origin/release/0.99.110). Nothing built, nothing pushed. Scratch runs: D:/foxsdr-build/radiopick (prof-0..9, run.sh, launch.ps1, r1/r2/r3/r3b/r3c scripts). Program: D:\foxsdr-build\stage-110 (0.99.110), hidden desktop, RTL-SDR only. The B200 was not used (R4 not run).

## Verdict: (c) looks true (about 75% sure; (d) cannot be excluded)
In the Slint window nothing scans for radios until the user presses Refresh. DropKey (src/slint/ui/signal_bank.slint ~line 482) has no "opened" callback. The engine's lazy scan op FOXAPP_OP_SCAN_DEVICES_ON_OPEN (src/slint/signal_logic.cpp:1486, opScanOnOpen) is defined but sent from nowhere in src/slint. The ImGui window sent it when the combo opened. A clean install has no saved radio, so no start-up scan either.
Evidence (r3c, prof-9): opened the Source list without Refresh and waited 200 ticks. The list stayed "Signal generator | IQ file | Sound card" and the log had no "listing native radios" line. (r3b, prof-8): choosing the RTL row failed because it was not in the list. This matches the owner's journal: no radio_found event and no source line at all.
After Refresh the list gains "RTL2838UHIDIR (serial 00000001) (native)", which is the row's full label.

## Runs (fresh scratch profile, generator start)
- R1 (prof-3): Refresh, choose RTL, Start receiver. The pick took and stayed. Log: "opened RTL2838UHIDIR (serial 00000001) natively, tuner R820T, 2.4000 MS/s" then "opened RTL2838UHIDIR (rtlsdr) at 2000000 S/s". State: rate 2000000, WFM, 100.3 MHz. No fallback. (Deviation: the radio opened at about 100 MHz, not 98, because the generator's default tuning carries over. Receive only.)
- R2 (prof-5): tuned 98 MHz on the generator, Refresh, pick RTL, Start receiver, then the ADS-B plugin's START. The radio stayed selected. Log: "dsp: input rate 2000000 S/s -> 2400000 S/s", "plugin: ADS-B started - applied its preset ADS-B  1090 MHz", then the same millisecond "plugin: site-667d48ee broke a rule of the plugin API (wrong-thread)". State: rate 2400000, RAW, 1090 MHz, decodersRunning 1. Wrong-thread reproduced on a real radio.
- R3 (prof-7): the owner's order. ADS-B START on the generator, then Refresh and pick RTL. The pick took. The radio opened at 2000000 S/s (carried over from the generator), RAW, 1090 MHz, decoder running. The preset's 2.4 MS/s is not re-applied on a later pick, so the RTL runs at 2.0 MS/s. The generator at 2.0 MS/s matches what the owner saw. Not run: whether the decoder works at 2.0.
- R4 (B200): not run. The B200 is present on USB (VID_2500 PID_0020), but neither the app's scan nor `cascade.exe --enumerate-json` listed it today.
- R5 (generated file control): not run.
- The Soapy scan never logged completion in about 60 s inside the app, though the helper alone takes 4.5 s. Not investigated.

## Wrong-thread
src/adsb/adsb_plugin.cpp (plugins repo, 1eed068): adsb_poll_text calls refreshHostState (line 335), which calls applySettings (line 267). That calls settings_get for "adsb.modeac" and "adsb.*" (lines 270 and 283). The host runs poll_text on the DSP thread (plugin_runner.cpp ~1543, inside Pipeline::dspThreadMain), so every call is refused with WRONG_THREAD. The plugin's comment assumes the host's poll thread. Cost: user settings are never read, so Mode A/C stays off and the shell options (including magvar) stay at defaults. The refused call itself does not stop decoding or the map. Fix not written.
Planned fix: read settings on a non-real-time thread (a small worker started in create and joined in destroy, feeding offerConfig and setModeAc). Bump 1.12.0 to 1.12.1 and add a plugin test that asserts settings_get is never called from process or poll_text. Record in docs/feature-records/adsb-thread.md.

## 2.0 vs 2.4 MS/s
The plugin preset asks for 2.4 MS/s (adsb_plugin.cpp presetGet, 2400000.0). The host honoured it on the RTL (R2). Decoding correctness at 2.0 versus 2.4 was not tested and no resampling code was checked.

## Next step
1. Fix the application: send opScanOnOpen when the Source list opens (a new callback in DropKey / SignalEvents, wired in signal_publish.cpp), or scan natively once at start-up. Add a drive test in src/slint/tests/drive: open the list with no Refresh and see the RTL row. Break-it check: remove the send and see RED.
2. Plugin fix as above.
3. Run R4 and R5, and the 2.0 versus 2.4 decode check with adsb-decoder.wav.
