// find_table.cpp - see find_table.hpp. The names and the search words go through the translation catalogues (tools/i18n_keys.py finds the FOX_TR_NOOP literals); an anchor is the English text a
// heading or a control already carries, so it needs no key of its own.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "find_table.hpp"

#include <algorithm>
#include <cstddef>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace foxsdr::slintfind {

namespace {

constexpr int kSignal = 0, kDecode = 1, kTools = 2, kExtend = 3, kSystem = 4;

// ---- the row makers ----
Feature at(const char* id, const char* name, const char* words, bool op, int bank, int row, const char* anchor = "", const char* foldId = "") {
    return {id, name, words, op, Where::Section, bank, row, foldId, anchor, 0, ""};
}
// A heading or a closed group of a section, found by its own words and shown by them (they are in the catalogues already).
Feature group(const char* id, const char* heading, bool op, int bank, int row, const char* foldId = "") {
    return {id, heading, heading, op, Where::Section, bank, row, foldId, heading, 0, ""};
}
Feature on(const char* id, const char* name, const char* words, bool op, Where where, const char* anchor) {
    return {id, name, words, op, where, -1, -1, "", anchor, 0, ""};
}
Feature menuEntry(const char* id, const char* name, const char* words, bool op, int menu) {
    return {id, name, words, op, Where::AppMenu, -1, -1, "", "", menu, ""};
}
Feature how(const char* id, const char* name, const char* words, bool op, const char* sentence, int bank = -1, int row = -1) {
    return {id, name, words, op, Where::How, bank, row, "", "", 0, sentence};
}

const std::vector<Feature>& table() {
    static const std::vector<Feature> t = {
        // ------------------------------------------------------------------ the receiver strip, the picture, the bars
        on("run", FOX_TR_NOOP("Start / stop the receiver"), FOX_TR_NOOP("start, stop, run, play, pause"), true, Where::Strip, "Stop the receiver (Ctrl+F2)|Start the receiver (Ctrl+F2)"),
        how("tune-digits", FOX_TR_NOOP("Tune with the counter digits"), FOX_TR_NOOP("tune, frequency, digits, counter"), true, FOX_TR_NOOP("Turn the mouse wheel over a counter digit.")),
        how("tune-type", FOX_TR_NOOP("Type a frequency"), FOX_TR_NOOP("enter frequency, type, go to, set frequency"), true, FOX_TR_NOOP("Click a counter digit, or press T.")),
        on("mode", FOX_TR_NOOP("Choose the mode (AM, FM, SSB, CW)"), FOX_TR_NOOP("mode, AM, FM, SSB, USB, LSB, CW, demodulation"), true, Where::Strip, "@mode"),   // the compact strip has one key showing the mode in use, the wide strip a key per mode
        on("gain", FOX_TR_NOOP("RF gain / automatic gain"), FOX_TR_NOOP("gain, RF gain, sensitivity, automatic gain"), true, Where::Strip, "Gain"),
        on("chanplan", FOX_TR_NOOP("Channel plans (CB, PMR446, marine...)"), FOX_TR_NOOP("CB, PMR446, PMR, channel, channels, marine, FRS, GMRS, walkie talkie"), true, Where::Strip, "@channels"),   // the "Channels" control beside the tuned frequency
        on("squelch", FOX_TR_NOOP("Squelch"), FOX_TR_NOOP("squelch, noise gate"), true, Where::Strip, "Squelch"),
        on("volume", FOX_TR_NOOP("Volume"), FOX_TR_NOOP("volume, loudness, sound level, speakers"), true, Where::Strip, "VOLUME"),
        how("mute", FOX_TR_NOOP("Mute the sound"), FOX_TR_NOOP("mute, silence, quiet, sound off"), true, FOX_TR_NOOP("Press the M key.")),
        at("biastee", FOX_TR_NOOP("Bias tee (power up the antenna cable)"), FOX_TR_NOOP("bias tee, bias, LNA power, antenna power"), true, kSignal, 1, "Bias tee"),
        on("freqlock", FOX_TR_NOOP("Lock the tuned frequency"), FOX_TR_NOOP("lock, frequency lock"), true, Where::Strip, "Lock the frequency|Frequency locked - press to unlock"),
        how("copypaste", FOX_TR_NOOP("Copy / paste the frequency"), FOX_TR_NOOP("copy frequency, paste, clipboard"), true, FOX_TR_NOOP("Right-click the frequency counter.")),
        how("steplock", FOX_TR_NOOP("Make every digit step by the tune step"), FOX_TR_NOOP("step lock, tune step, delta"), true, FOX_TR_NOOP("Right-click the frequency counter.")),
        how("counterlook", FOX_TR_NOOP("Change the counter's look and size"), FOX_TR_NOOP("counter, digit size, font, nixie"), false, FOX_TR_NOOP("Right-click the frequency counter.")),
        how("clicktune", FOX_TR_NOOP("Click the spectrum or waterfall to tune"), FOX_TR_NOOP("click to tune, tune, spectrum, waterfall"), true, FOX_TR_NOOP("Click the spectrum or the waterfall.")),
        at("passdrag", FOX_TR_NOOP("Drag the passband to move or widen it"), FOX_TR_NOOP("passband, bandwidth, filter width"), true, kSignal, 2, "Passband"),
        on("zoom", FOX_TR_NOOP("Zoom the spectrum"), FOX_TR_NOOP("zoom, span, magnify, mouse wheel"), true, Where::Spectrum, "Full span"),
        how("wheeltune", FOX_TR_NOOP("Step the frequency with the wheel over the spectrum"), FOX_TR_NOOP("scroll to tune, mouse wheel, wheel"), true, FOX_TR_NOOP("Hold Shift and turn the mouse wheel.")),
        how("wfpan", FOX_TR_NOOP("Drag the waterfall to look along the band"), FOX_TR_NOOP("pan, drag waterfall, scroll sideways"), true, FOX_TR_NOOP("Drag the waterfall sideways.")),
        how("boxzoom", FOX_TR_NOOP("Drag a box to zoom into a part"), FOX_TR_NOOP("zoom selection, box zoom"), true, FOX_TR_NOOP("Hold Ctrl and drag on the spectrum.")),
        on("tracemode", FOX_TR_NOOP("Trace mode (peak hold, average, persistence)"), FOX_TR_NOOP("peak hold, average, persistence, trace"), true, Where::Spectrum, "Peak hold"),
        on("levelrange", FOX_TR_NOOP("Set the level range (brightness) of the display"), FOX_TR_NOOP("range, dB range, brightness, contrast"), true, Where::Spectrum, "Manual"),
        on("abmarkers", FOX_TR_NOOP("Spectrum measuring markers"), FOX_TR_NOOP("markers, marker, delta, measure"), true, Where::Spectrum, "Markers"),
        how("wfmarkers", FOX_TR_NOOP("Put markers on the waterfall"), FOX_TR_NOOP("marker, mark a signal, pin"), true, FOX_TR_NOOP("Right-click the waterfall.")),
        at("bandplanribbon", FOX_TR_NOOP("Band-plan strip on the spectrum"), FOX_TR_NOOP("band plan, bands, allocation"), false, kSystem, 0, "Band plan"),
        on("surface", FOX_TR_NOOP("3D waterfall"), FOX_TR_NOOP("3D, surface, three dimensional"), false, Where::Spectrum, "3D SURFACE"),
        how("meterstyle", FOX_TR_NOOP("Choose the meter (VU) style"), FOX_TR_NOOP("VU, meter, needle, VU meter"), false, FOX_TR_NOOP("Right-click a meter in SYSTEM, Display."), kSystem, 0),
        on("addradio", FOX_TR_NOOP("Run a second radio"), FOX_TR_NOOP("add radio, two radios, second radio, multi radio"), true, Where::StatusBar, "Add a radio"),
        on("layouts", FOX_TR_NOOP("Saved window layouts"), FOX_TR_NOOP("layout, arrangement, window"), false, Where::TitleBar, "Layouts"),
        how("switchwin", FOX_TR_NOOP("Switch to the classic or new window"), FOX_TR_NOOP("classic, old look, window layout, legacy"), false, FOX_TR_NOOP("Title bar: Layouts, then Classic.")),
        how("viewkey", FOX_TR_NOOP("Change the view: Simple, Standard or Classic"), FOX_TR_NOOP("easy mode, easy, beginner, normal, advanced, old look, change mode, simple, standard"), false, FOX_TR_NOOP("Title bar: the view key at the top left.")),
        on("report", FOX_TR_NOOP("Report a bug or ask for a feature"), FOX_TR_NOOP("bug, feature request, contact, feedback, problem"), false, Where::StatusBar, "Report a bug / dislike"),

        // ------------------------------------------------------------------ SIGNAL
        at("patch", FOX_TR_NOOP("Patch editor (wire the signal chain)"), FOX_TR_NOOP("patch, blocks, flowgraph, wiring"), false, kSignal, 0),
        at("source", FOX_TR_NOOP("Choose the radio or input"), FOX_TR_NOOP("source, device, radio, RTL-SDR, SDRplay, Airspy, HackRF, USRP, input"), true, kSignal, 1, "Source"),
        at("radiosetup", FOX_TR_NOOP("Radio setup page"), FOX_TR_NOOP("radio setup, antenna, settings, driver"), false, kSignal, 1, "RADIO SETUP"),
        at("rate", FOX_TR_NOOP("Sample rate, antenna port and gain stages"), FOX_TR_NOOP("sample rate, antenna, bandwidth, gain stages, LNA"), true, kSignal, 1, "Sample rate"),
        at("decim", FOX_TR_NOOP("Decimation (narrower span)"), FOX_TR_NOOP("decimation, narrow span"), false, kSignal, 1, "Decimation"),
        at("converter", FOX_TR_NOOP("Up-converter / down-converter offset"), FOX_TR_NOOP("converter, upconverter, downconverter, offset, transverter, LNB"), false, kSignal, 1, "Converter mode"),
        at("autoppm", FOX_TR_NOOP("Calibrate the frequency (ppm)"), FOX_TR_NOOP("auto ppm, calibrate, automatic correction"), false, kSignal, 7),   // there is no automatic measurement in this release (s5_logic.hpp): the typed ppm is what there is
        at("directsamp", FOX_TR_NOOP("RTL direct sampling (HF)"), FOX_TR_NOOP("direct sampling, HF, shortwave, short wave, RTL HF"), true, kSignal, 1, "Direct sampling", "s5:s"),
        at("rawstream", FOX_TR_NOOP("Take raw I/Q from the network"), FOX_TR_NOOP("raw stream, network IQ, UDP"), false, kSignal, 1, "Raw I/Q stream", "s5:s"),
        at("tunerpool", FOX_TR_NOOP("Tune a free radio automatically (tuner pool)"), FOX_TR_NOOP("tuner pool, free radio"), true, kSignal, 1, "Tuner pooling", "s5:s"),
        at("drvbw", FOX_TR_NOOP("Radio's own filter width and driver settings"), FOX_TR_NOOP("driver bandwidth, driver settings, analogue filter"), false, kSignal, 1, "Driver bandwidth and settings", "s5:s"),
        at("followrig", FOX_TR_NOOP("Follow a transceiver's tuning (CAT / OmniRig)"), FOX_TR_NOOP("OmniRig, follow rig, transceiver, panadapter"), true, kSignal, 1, "CAT: follow a rig", "s5:s"),
        at("iqcorr", FOX_TR_NOOP("I/Q correction and swap"), FOX_TR_NOOP("DC offset, IQ balance, swap, DC spike"), false, kSignal, 1, "I/Q correction", "s1:iq"),
        at("iqfile", FOX_TR_NOOP("Play an I/Q recording"), FOX_TR_NOOP("IQ file, playback, open recording, replay a file"), true, kSignal, 1, "Source"),
        at("rawfile", FOX_TR_NOOP("Open a raw I/Q file / draw a whole file"), FOX_TR_NOOP("raw file, cu8, whole-file waterfall"), true, kSignal, 1, "Open a raw I/Q file", "s3:src"),
        at("rtltcp", FOX_TR_NOOP("Connect to rtl_tcp or Pluto over the network"), FOX_TR_NOOP("rtl_tcp, network radio, remote dongle, Pluto"), true, kSignal, 1, "Source"),
        at("tunestep", FOX_TR_NOOP("Tune step"), FOX_TR_NOOP("tune step, step size, raster, channel spacing"), true, kSignal, 2, "Tune step"),
        at("stereo", FOX_TR_NOOP("FM stereo and RDS readout"), FOX_TR_NOOP("stereo, RDS, station name, FM"), true, kSignal, 2, "Stereo"),
        at("followplan", FOX_TR_NOOP("Follow the band plan's mode"), FOX_TR_NOOP("band plan mode, auto mode"), false, kSignal, 2, "Follow the band plan's mode when retuning"),
        at("filtershape", FOX_TR_NOOP("Filter width and shape"), FOX_TR_NOOP("filter, narrow, filter shape, filter width"), true, kSignal, 2, "Filter width and shape", "s1:pass"),
        at("edges", FOX_TR_NOOP("Passband edges / IF shift"), FOX_TR_NOOP("IF shift, passband tuning, filter edges"), true, kSignal, 2, "Passband edges and shift", "s1:edges"),
        at("amdet", FOX_TR_NOOP("AM detector (synchronous AM)"), FOX_TR_NOOP("synchronous AM, SAM, AM detector"), true, kSignal, 2, "AM detector", "s1:am"),
        at("ctcss", FOX_TR_NOOP("CTCSS / DCS tone squelch"), FOX_TR_NOOP("CTCSS, DCS, tone squelch, sub-tone"), true, kSignal, 2, "Noise and tone squelch", "s1:sql"),
        at("afc", FOX_TR_NOOP("Automatic frequency tracking"), FOX_TR_NOOP("AFC, drift, tracking"), true, kSignal, 2, "Frequency tracking and multiplex", "s1:afc"),
        at("rit", FOX_TR_NOOP("Receive clarifier (RIT)"), FOX_TR_NOOP("RIT, clarifier"), true, kSignal, 2, "Receive clarifier (RIT)", "m:c"),
        at("symrate", FOX_TR_NOOP("Symbol rate for digital signals"), FOX_TR_NOOP("symbol rate, baud"), true, kSignal, 2, "Symbol rate", "m:c"),
        at("cwpitch", FOX_TR_NOOP("CW pitch and peak filter"), FOX_TR_NOOP("CW pitch, sidetone, CW filter, Morse"), true, kSignal, 2, "CW pitch and peak filter", "s1:cw"),
        at("smeter", FOX_TR_NOOP("Signal meter units (S-meter)"), FOX_TR_NOOP("S meter, signal strength, dBm"), false, kSignal, 2, "Signal meter units", "s1:meter"),
        at("nr", FOX_TR_NOOP("Noise reduction and notch"), FOX_TR_NOOP("noise reduction, notch, hiss, noise"), true, kSignal, 3, "Noise reduction"),
        at("agc", FOX_TR_NOOP("AGC"), FOX_TR_NOOP("AGC, gain control, automatic gain control"), true, kSignal, 3, "AGC"),
        at("nblank", FOX_TR_NOOP("Noise blanker"), FOX_TR_NOOP("noise blanker, clicks, interference"), true, kSignal, 3, "Noise blanker"),
        at("audioadv", FOX_TR_NOOP("Equaliser, high/low-pass, notch bank, NR method"), FOX_TR_NOOP("equaliser, equalizer, high pass, low pass, notch bank, tone"), true, kSignal, 3, "Audio equaliser", "s1:eq"),
        at("cwsurround", FOX_TR_NOOP("CW surround (spread by pitch)"), FOX_TR_NOOP("CW surround, binaural"), true, kSignal, 3, "CW surround"),
        at("sound", FOX_TR_NOOP("Choose the speaker / sound output"), FOX_TR_NOOP("speakers, sound device, audio output, audio device, sound output, headphones, volume, sinks"), false, kSignal, 4, "Sound device"),
        at("audiobuf", FOX_TR_NOOP("Audio buffer (stutter)"), FOX_TR_NOOP("buffer, stutter, crackle, choppy audio"), false, kSignal, 4, "Audio buffer"),
        at("transmit", FOX_TR_NOOP("Transmit"), FOX_TR_NOOP("transmit, PTT, TX, send, transmitter"), true, kSignal, 5),
        at("record", FOX_TR_NOOP("Record audio or I/Q"), FOX_TR_NOOP("record, recording, save audio, recorder, WAV"), true, kSignal, 6),
        at("recnames", FOX_TR_NOOP("Recording file names"), FOX_TR_NOOP("file name, naming, folder"), false, kSignal, 6, "File names"),
        at("recformat", FOX_TR_NOOP("Recording sample format and file type"), FOX_TR_NOOP("16-bit, WAV, SigMF, sample format"), false, kSignal, 6, "Sample format"),
        at("passrec", FOX_TR_NOOP("Record only the passband"), FOX_TR_NOOP("passband recording, IF recording"), true, kSignal, 6, "Passband recording (IF)"),
        at("longrec", FOX_TR_NOOP("Split long recordings"), FOX_TR_NOOP("file size limit, split, long recording"), false, kSignal, 6, "Long recordings"),
        at("pertx", FOX_TR_NOOP("One file per transmission (voice recording)"), FOX_TR_NOOP("record on squelch, per transmission, VOX, voice recording"), true, kSignal, 6, "One file per transmission"),
        at("sessrec", FOX_TR_NOOP("Record sound and map together"), FOX_TR_NOOP("session, record map and sound, ADS-B recording, replay, play back"), true, kSignal, 6, "Record sound and map"),
        at("sessbuf", FOX_TR_NOOP("Rolling buffer, save the last minutes"), FOX_TR_NOOP("dash cam, buffer, save the last, rolling recording"), true, kSignal, 6, "Rolling buffer"),
        at("replay", FOX_TR_NOOP("Replay what was just heard"), FOX_TR_NOOP("replay, rewind, instant replay"), true, kSignal, 6, "Replay buffer"),
        at("timedrec", FOX_TR_NOOP("Timed (scheduled) recording"), FOX_TR_NOOP("timed, schedule, timer, delayed recording"), true, kSignal, 6, "Timed recordings"),
        at("ppm", FOX_TR_NOOP("Frequency correction (ppm)"), FOX_TR_NOOP("ppm, correction, calibrate, frequency error, drift"), false, kSignal, 7),

        // ------------------------------------------------------------------ DECODE
        at("store", FOX_TR_NOOP("Find and fit a decoder plugin"), FOX_TR_NOOP("decoder, plugin, FT8, get plugins, plugin store, add-on"), true, kDecode, 0),
        at("stopdec", FOX_TR_NOOP("Stop a running decoder"), FOX_TR_NOOP("stop decoder, disable, turn off, fitted modules, plugins tab"), true, kDecode, 1),
        at("decoders", FOX_TR_NOOP("The running decoders"), FOX_TR_NOOP("decoders, decode panel, running"), true, kDecode, 2),
        at("targets", FOX_TR_NOOP("Target details"), FOX_TR_NOOP("target, aircraft details"), true, kDecode, 3),
        at("maps", FOX_TR_NOOP("Maps of decoded targets"), FOX_TR_NOOP("map, aircraft map, ships"), true, kDecode, 4),
        at("decout", FOX_TR_NOOP("Read the decoders' text output"), FOX_TR_NOOP("output, decoded text, log, messages"), true, kDecode, 5),

        // ------------------------------------------------------------------ TOOLS
        at("demodscope", FOX_TR_NOOP("Audio oscilloscope"), FOX_TR_NOOP("oscilloscope, demod scope, waveform"), true, kTools, 0),
        at("radar", FOX_TR_NOOP("Aircraft radar scope"), FOX_TR_NOOP("radar, aircraft, ADS-B"), true, kTools, 1),
        at("bookmarks", FOX_TR_NOOP("Bookmarks (save a frequency)"), FOX_TR_NOOP("bookmark, memory, favourite, favorite, preset, save frequency"), true, kTools, 2),
        at("bmgroups", FOX_TR_NOOP("Bookmark groups"), FOX_TR_NOOP("group, folder, category"), true, kTools, 2, "Group filter"),
        at("bmonspec", FOX_TR_NOOP("Show bookmark names on the spectrum"), FOX_TR_NOOP("bookmark names, labels, on spectrum"), false, kTools, 2, "On the spectrum"),
        at("bmimport", FOX_TR_NOOP("Import a frequency list"), FOX_TR_NOOP("import, CSV, frequency list"), false, kTools, 2, "Import"),
        at("scanner", FOX_TR_NOOP("Scanner"), FOX_TR_NOOP("scan, scanner, search"), true, kTools, 3),
        at("lockout", FOX_TR_NOOP("Lock a frequency out of the scan"), FOX_TR_NOOP("lockout, skip, exclude"), true, kTools, 3, "Locked-out frequencies"),
        at("airband", FOX_TR_NOOP("Airband (air traffic control)"), FOX_TR_NOOP("airband, ATC, aircraft radio, aviation"), true, kTools, 4),
        at("wfexport", FOX_TR_NOOP("Save the waterfall as a picture or data"), FOX_TR_NOOP("screenshot, export waterfall, save picture"), true, kTools, 5, "Save waterfall picture"),
        at("levelstore", FOX_TR_NOOP("Keep waterfall levels for export"), FOX_TR_NOOP("level store, history"), false, kTools, 5, "Level store"),

        // ------------------------------------------------------------------ EXTEND
        at("web", FOX_TR_NOOP("Listen from a browser (web access)"), FOX_TR_NOOP("web, remote, browser, web access, phone"), false, kExtend, 0),
        at("cat", FOX_TR_NOOP("Let logging software control FoxSDR (CAT)"), FOX_TR_NOOP("CAT, rigctl, WSJT-X, Hamlib, logging software"), false, kExtend, 1),

        // ------------------------------------------------------------------ SYSTEM: display and the settings pages
        at("uisize", FOX_TR_NOOP("Interface size (bigger text)"), FOX_TR_NOOP("font size, text size, scale, bigger, zoom the window"), false, kSystem, 0, "Interface size"),
        at("theme", FOX_TR_NOOP("Theme (light / dark)"), FOX_TR_NOOP("theme, dark, light, dark mode, colour scheme, skin"), false, kSystem, 0, "Theme"),
        at("wfcolour", FOX_TR_NOOP("Waterfall colours"), FOX_TR_NOOP("colour map, waterfall colour, palette"), false, kSystem, 0, "Colour map"),
        at("wfspeed", FOX_TR_NOOP("Waterfall speed"), FOX_TR_NOOP("waterfall speed, scroll speed"), false, kSystem, 0, "Waterfall speed"),
        at("dispmore", FOX_TR_NOOP("Peak labels, trace averaging, reference trace, compact"), FOX_TR_NOOP("peak labels, smoothing, reference, compact window"), false, kSystem, 0, "Peak labels"),
        at("highcontrast", FOX_TR_NOOP("High contrast and colour-blind colours"), FOX_TR_NOOP("high contrast, colour blind, accessibility"), false, kSystem, 0, "High contrast"),
        at("language", FOX_TR_NOOP("Language and country"), FOX_TR_NOOP("language, country, region, translation"), false, kSystem, 1, "Language"),
        at("ppm2", FOX_TR_NOOP("Frequency correction of the radio's crystal"), FOX_TR_NOOP("ppm, crystal"), false, kSystem, 2),
        at("updates", FOX_TR_NOOP("Updates"), FOX_TR_NOOP("update, new version, upgrade"), false, kSystem, 3),
        at("serialgps", FOX_TR_NOOP("GPS position / serial ports"), FOX_TR_NOOP("GPS, serial port, position, location, COM port, CAT, rotator"), false, kSystem, 4),
        at("keybind", FOX_TR_NOOP("Key bindings"), FOX_TR_NOOP("keyboard, shortcuts, hotkey, keys"), false, kSystem, 5),
        at("diag", FOX_TR_NOOP("Diagnostics report"), FOX_TR_NOOP("diagnostics, crash, log"), false, kSystem, 6),
        at("usage", FOX_TR_NOOP("Usage reporting on/off"), FOX_TR_NOOP("usage, privacy, telemetry"), false, kSystem, 7),
        at("tester", FOX_TR_NOOP("Beta testing of early versions"), FOX_TR_NOOP("beta, tester, early versions"), false, kSystem, 8),
        at("backup", FOX_TR_NOOP("Back up, import or reset settings; profiles"), FOX_TR_NOOP("backup, export settings, reset, profile"), false, kSystem, 10, "Settings file"),
        at("speedtest", FOX_TR_NOOP("Speed test"), FOX_TR_NOOP("speed test, benchmark, performance"), false, kSystem, 11, "Speed test"),
        at("spoken", FOX_TR_NOOP("Spoken readout and signal tone"), FOX_TR_NOOP("screen reader, speech, tone, blind"), false, kSystem, 12, "Spoken readout"),
        at("controllers", FOX_TR_NOOP("Tuning knobs and controllers"), FOX_TR_NOOP("knob, controller, MIDI, jog wheel"), false, kSystem, 12, "Controllers"),

        // ------------------------------------------------------------------ SYSTEM: spectrum tools
        at("detector", FOX_TR_NOOP("Spectrum detector and limit mask"), FOX_TR_NOOP("detector, mask"), false, kSystem, 14, "Detector"),
        at("cursors", FOX_TR_NOOP("Spectrum cursors"), FOX_TR_NOOP("cursor, measure"), true, kSystem, 14, "Cursors"),
        at("fft", FOX_TR_NOOP("FFT size, window and rate"), FOX_TR_NOOP("FFT, resolution, frame rate"), false, kSystem, 14, "Spectrum detail and speed"),
        at("ifzoom", FOX_TR_NOOP("IF zoom view"), FOX_TR_NOOP("IF zoom, zoom FFT"), true, kSystem, 14, "Zoom on the passband (IF zoom)"),
        at("wfauto", FOX_TR_NOOP("Save the waterfall automatically"), FOX_TR_NOOP("autosave, waterfall save"), false, kSystem, 14, "Save the waterfall by itself"),
        at("powerlog", FOX_TR_NOOP("Log power / SNR over time"), FOX_TR_NOOP("log signal, power log, graph"), true, kSystem, 14, "Power and SNR log"),

        // ------------------------------------------------------------------ SYSTEM: tuning, scanning, recording, measurement
        group("g-channelplan", FOX_TR_NOOP("Channel plan"), false, kSystem, 15),
        at("history", FOX_TR_NOOP("Frequency history"), FOX_TR_NOOP("history, last frequency, back"), true, kSystem, 15, "Frequency history"),
        at("mkexport", FOX_TR_NOOP("Export / import markers"), FOX_TR_NOOP("export markers, import markers"), false, kSystem, 15, "Markers"),
        at("bmnotes", FOX_TR_NOOP("Notes on a bookmark"), FOX_TR_NOOP("notes, comment, tags"), false, kSystem, 15, "Bookmark notes and fields"),
        at("favviews", FOX_TR_NOOP("Favourite views"), FOX_TR_NOOP("favourite, favorite, presets, views"), true, kSystem, 15, "Favourites"),
        at("bmpacks", FOX_TR_NOOP("Ready-made frequency packs"), FOX_TR_NOOP("station list, frequency pack, presets"), false, kSystem, 15, "Bookmark packs"),
        at("bandmem", FOX_TR_NOOP("Band memory"), FOX_TR_NOOP("band memory, last used, memory"), true, kSystem, 15, "Band memory"),
        at("morekeys", FOX_TR_NOOP("Extra tuning keys"), FOX_TR_NOOP("keys, hotkeys"), false, kSystem, 15, "Keys"),
        at("centre", FOX_TR_NOOP("Centre tuning"), FOX_TR_NOOP("centre tuning, center tuning, fixed centre, scroll waterfall"), true, kSystem, 15, "Centre tuning"),
        at("vfoab", FOX_TR_NOOP("VFO A / B"), FOX_TR_NOOP("VFO, A/B, split"), true, kSystem, 15, "VFO A and B"),
        at("bandstack", FOX_TR_NOOP("Band stacking registers"), FOX_TR_NOOP("band stack, band buttons, ham band"), true, kSystem, 15, "Band stacking"),
        at("scanplan", FOX_TR_NOOP("Scan plan (ranges to sweep)"), FOX_TR_NOOP("scan range, scan plan"), true, kSystem, 16, "Scan plan"),
        at("scantrig", FOX_TR_NOOP("Scan trigger (what happens on a hit)"), FOX_TR_NOOP("trigger, record on signal"), true, kSystem, 16, "Trigger"),
        at("perentry", FOX_TR_NOOP("Per-bookmark scan thresholds"), FOX_TR_NOOP("threshold, priority"), false, kSystem, 16, "Per-entry thresholds"),
        at("spanscan", FOX_TR_NOOP("Scan the visible span"), FOX_TR_NOOP("span scan, search the band"), true, kSystem, 16, "Scan the whole span without retuning"),
        at("stationdb", FOX_TR_NOOP("Station database (what am I hearing)"), FOX_TR_NOOP("station, identify, schedule, EiBi"), true, kSystem, 16, "Station database"),
        at("dayfolders", FOX_TR_NOOP("Daily folders, FLAC, while-recording options"), FOX_TR_NOOP("FLAC, daily folders, MP3"), false, kSystem, 17, "Daily folders"),
        at("analyser", FOX_TR_NOOP("Analyse a recording; attachments"), FOX_TR_NOOP("analyse recording, attach"), true, kSystem, 17, "Analyser job"),
        at("fieldstr", FOX_TR_NOOP("Field strength"), FOX_TR_NOOP("field strength, dBuV"), true, kSystem, 18, "Field strength"),
        at("sigmeas", FOX_TR_NOOP("Measure a signal (power, bandwidth, SNR)"), FOX_TR_NOOP("SNR, channel power, occupied bandwidth, measure"), true, kSystem, 18, "Signal measurements"),
        at("bitview", FOX_TR_NOOP("Bit view"), FOX_TR_NOOP("bits, bit view"), true, kSystem, 18, "Bit view"),
        at("limitalarm", FOX_TR_NOOP("Alarm when a level is crossed"), FOX_TR_NOOP("alarm, limit"), true, kSystem, 18, "Limit alarm"),
        at("gpu", FOX_TR_NOOP("Compute the spectrum on the graphics card"), FOX_TR_NOOP("GPU, graphics"), false, kSystem, 18, "GPU spectrum"),
        at("sweepdev", FOX_TR_NOOP("Sweep with a sweep device"), FOX_TR_NOOP("sweep, spectrum analyser, wideband"), true, kSystem, 19, "Sweep port"),
        at("sweepown", FOX_TR_NOOP("Sweep with your own radio / heat map"), FOX_TR_NOOP("heat map, occupancy, panorama"), true, kSystem, 19, "Sweep one of your radios"),

        // ------------------------------------------------------------------ SYSTEM: network radios, outputs, libraries, web, ham
        at("netradios", FOX_TR_NOOP("Other network radios (Hermes, HPSDR, SpyServer)"), FOX_TR_NOOP("Hermes, HPSDR, SpyServer, Hermes Lite, network radio, KiwiSDR"), true, kSystem, 20),
        at("publist", FOX_TR_NOOP("Public listing of your receiver"), FOX_TR_NOOP("public list, publish receiver, directory"), false, kSystem, 21, "Public receiver listing"),
        at("macros", FOX_TR_NOOP("Macros"), FOX_TR_NOOP("macro, script"), true, kSystem, 21, "Macros"),
        at("listenlog", FOX_TR_NOOP("Listening log"), FOX_TR_NOOP("listening log, logbook, history, SWL"), true, kSystem, 21, "Listening log"),
        at("rotator", FOX_TR_NOOP("Antenna rotator"), FOX_TR_NOOP("rotator, antenna control"), true, kSystem, 21, "Antenna rotator"),
        at("tci", FOX_TR_NOOP("TCI server"), FOX_TR_NOOP("TCI"), false, kSystem, 21, "TCI interface"),
        at("audionet", FOX_TR_NOOP("Send audio over UDP / TCP"), FOX_TR_NOOP("audio stream, UDP audio, virtual cable"), false, kSystem, 21, "Audio over UDP"),
        at("rtlserver", FOX_TR_NOOP("Be an rtl_tcp server"), FOX_TR_NOOP("rtl_tcp server, share dongle, server"), false, kSystem, 21, "rtl_tcp server"),
        at("iqout", FOX_TR_NOOP("Send I/Q to other programs"), FOX_TR_NOOP("IQ out, network output"), false, kSystem, 21, "Network I/Q out"),
        at("mqtt", FOX_TR_NOOP("MQTT, InfluxDB, webhook outputs"), FOX_TR_NOOP("MQTT, InfluxDB, webhook, Home Assistant"), false, kSystem, 21, "MQTT"),
        at("keyword", FOX_TR_NOOP("Keyword alerts on decoded text"), FOX_TR_NOOP("alert, keyword, notify me"), true, kSystem, 21, "Keyword alerts"),
        at("deskalert", FOX_TR_NOOP("Desktop notifications"), FOX_TR_NOOP("notification, popup"), false, kSystem, 21, "Desktop notifications"),
        at("api", FOX_TR_NOOP("Program interface and MCP server"), FOX_TR_NOOP("API, MCP, automation"), false, kSystem, 21, "Program interface"),
        at("master", FOX_TR_NOOP("Follow a master program's tuning"), FOX_TR_NOOP("follow master, sync tuning"), false, kSystem, 21, "Follow a master"),
        at("sbs", FOX_TR_NOOP("SBS aircraft feed out"), FOX_TR_NOOP("SBS, BaseStation, feed"), false, kSystem, 21, "SBS output"),
        at("tracks", FOX_TR_NOOP("Store aircraft/ship tracks"), FOX_TR_NOOP("track history, tracks"), false, kSystem, 21, "Track store"),
        at("coverage", FOX_TR_NOOP("Reception coverage grid"), FOX_TR_NOOP("coverage, range plot"), true, kSystem, 21, "Coverage grid"),
        at("needlibs", FOX_TR_NOOP("Libraries a radio needs"), FOX_TR_NOOP("driver, library, missing DLL"), false, kSystem, 22),
        at("keepawake", FOX_TR_NOOP("Keep the PC awake; rescan radios"), FOX_TR_NOOP("sleep, keep awake, power"), false, kSystem, 23, "Power"),
        at("rdslog", FOX_TR_NOOP("Log RDS station data"), FOX_TR_NOOP("RDS log"), false, kSystem, 23, "RDS log"),
        at("storeorder", FOX_TR_NOOP("Plugin store sort order"), FOX_TR_NOOP("sort plugins, store order"), false, kSystem, 23, "Plugin store"),
        at("webhttps", FOX_TR_NOOP("Web access: HTTPS, listeners, sharing"), FOX_TR_NOOP("HTTPS, share receiver, listeners"), false, kSystem, 24, "Secure connection (HTTPS)"),
        at("contest", FOX_TR_NOOP("Contest exchange header"), FOX_TR_NOOP("contest"), true, kSystem, 25, "Contest header"),
        at("qsolog", FOX_TR_NOOP("QSO log and export"), FOX_TR_NOOP("QSO, logbook, ADIF"), true, kSystem, 25, "Log a QSO"),
        at("radioinfo", FOX_TR_NOOP("Follow a logger's radio information"), FOX_TR_NOOP("N1MM, radio info"), false, kSystem, 25, "Follow radio information"),
        at("answercat", FOX_TR_NOOP("Answer CAT on a serial port"), FOX_TR_NOOP("serial CAT, virtual COM"), false, kSystem, 25, "Answer CAT commands"),

        // ------------------------------------------------------------------ the App menu
        menuEntry("reclist", FOX_TR_NOOP("List and play past recordings"), FOX_TR_NOOP("recordings, play back, my files"), true, 607),
        at("about", FOX_TR_NOOP("About and licences"), FOX_TR_NOOP("about, version, licence, license"), false, kSystem, 9),
        menuEntry("help", FOX_TR_NOOP("Help topics and manual"), FOX_TR_NOOP("help, manual, how to"), false, 610),
        menuEntry("tour", FOX_TR_NOOP("The welcome tour"), FOX_TR_NOOP("tour, tutorial, getting started"), false, 611),
        menuEntry("sky", FOX_TR_NOOP("Sky positions (satellites, sun, moon)"), FOX_TR_NOOP("satellite, sky, moon, sun"), true, 650),
        menuEntry("antcalc", FOX_TR_NOOP("Antenna length calculator"), FOX_TR_NOOP("antenna, dipole, calculator"), true, 651),
        how("screenshot", FOX_TR_NOOP("Save a screenshot"), FOX_TR_NOOP("screenshot, picture"), true, FOX_TR_NOOP("App menu: Save a screenshot, or Ctrl+W.")),
        how("vehicle", FOX_TR_NOOP("Vehicle mode (big controls)"), FOX_TR_NOOP("vehicle, car, big buttons"), false, FOX_TR_NOOP("App menu: Vehicle mode.")),
        // the other headings and closed groups the sections draw (the guard test reads the source and asks for each)
        group("g-patch-editing", FOX_TR_NOOP("Patch editing"), true, kSignal, 0),
        group("g-i-q-file-playback", FOX_TR_NOOP("I/Q file playback"), true, kSignal, 1),
        group("g-where-in-the-recording", FOX_TR_NOOP("Where in the recording"), true, kSignal, 1),
        group("g-whole-file-waterfall", FOX_TR_NOOP("Whole-file waterfall"), true, kSignal, 1, "s3:src"),
        group("g-analogue-if-bandwidth", FOX_TR_NOOP("Analogue IF bandwidth"), false, kSignal, 1, "s5:s"),
        group("g-other-radios-and-servers", FOX_TR_NOOP("Other radios and servers"), true, kSignal, 1, "s5:s"),
        group("g-sdrplay-low-if", FOX_TR_NOOP("SDRplay low-IF"), false, kSignal, 1, "s5:s"),
        group("g-audio-high-pass-and-low-pass", FOX_TR_NOOP("Audio high-pass and low-pass"), true, kSignal, 3, "s1:hplp"),
        group("g-noise-reduction-method", FOX_TR_NOOP("Noise-reduction method"), true, kSignal, 3, "s1:nrm"),
        group("g-notch-bank", FOX_TR_NOOP("Notch bank"), true, kSignal, 3, "s1:notch"),
        group("g-stereo-placement", FOX_TR_NOOP("Stereo placement"), false, kSignal, 3, "s1:place"),
        group("g-i-q-take-file", FOX_TR_NOOP("I/Q take file"), false, kSignal, 6),
        group("g-new-timed-recording", FOX_TR_NOOP("New timed recording"), true, kSignal, 6),
        group("g-scan-hits", FOX_TR_NOOP("Scan hits"), true, kTools, 3),
        group("g-settings-of-one-airband-channel", FOX_TR_NOOP("Settings of one airband channel"), false, kTools, 4),
        group("g-trace-averaging", FOX_TR_NOOP("Trace averaging"), false, kSystem, 0),
        group("g-spectrum-on-the-gpu", FOX_TR_NOOP("Spectrum on the GPU"), false, kSystem, 6),
        group("g-profiles", FOX_TR_NOOP("Profiles"), false, kSystem, 10),
        group("g-start-again", FOX_TR_NOOP("Start again"), false, kSystem, 10),
        group("g-this-computer", FOX_TR_NOOP("This computer"), false, kSystem, 11),
        group("g-effects", FOX_TR_NOOP("Effects"), false, kSystem, 11),
        group("g-colours", FOX_TR_NOOP("Colours"), false, kSystem, 12),
        group("g-numbers", FOX_TR_NOOP("Numbers"), false, kSystem, 12),
        group("g-signal-tone", FOX_TR_NOOP("Signal tone"), true, kSystem, 12),
        group("g-for-a-screen-reader", FOX_TR_NOOP("For a screen reader"), false, kSystem, 12),
        group("g-limit-mask", FOX_TR_NOOP("Limit mask"), true, kSystem, 14),
        group("g-while-recording", FOX_TR_NOOP("While recording"), false, kSystem, 17),
        group("g-attachments", FOX_TR_NOOP("Attachments"), false, kSystem, 17),
        group("g-sigmf-annotation", FOX_TR_NOOP("SigMF annotation"), true, kSystem, 17),
        group("g-heat-map-and-occupancy", FOX_TR_NOOP("Heat map and occupancy"), true, kSystem, 19),
        group("g-read-the-sweep", FOX_TR_NOOP("Read the sweep"), true, kSystem, 19),
        group("g-sweep-history", FOX_TR_NOOP("Sweep history"), true, kSystem, 19),
        group("g-network-outputs-and-alerts", FOX_TR_NOOP("Network outputs and alerts"), false, kSystem, 21),
        group("g-influxdb", FOX_TR_NOOP("InfluxDB"), false, kSystem, 21),
        group("g-web-address", FOX_TR_NOOP("Web address"), false, kSystem, 21),
        group("g-audio-over-tcp", FOX_TR_NOOP("Audio over TCP"), false, kSystem, 21),
        group("g-mcp-server", FOX_TR_NOOP("MCP server"), false, kSystem, 21),
        group("g-plugin-setup", FOX_TR_NOOP("Plugin setup"), false, kSystem, 22),
        group("g-a-plugin-s-requests", FOX_TR_NOOP("A plugin's requests"), false, kSystem, 22),
        group("g-a-plugin-asks-you-to-open-something", FOX_TR_NOOP("A plugin asks you to open something"), false, kSystem, 22),
        group("g-share-this-receiver", FOX_TR_NOOP("Share this receiver"), false, kSystem, 24),
    };
    return t;
}

}  // namespace

const std::vector<Feature>& features() { return table(); }

int featureIndex(const std::string& id) {
    const auto& t = table();
    for (std::size_t i = 0; i < t.size(); ++i) {
        if (id == t[i].id) { return static_cast<int>(i); }
    }
    return -1;
}

const std::vector<Section>& sections() {
    static const std::vector<Section> s = {
        {0, 0, FOX_TR_NOOP("Patch")}, {0, 1, FOX_TR_NOOP("Source")}, {0, 2, FOX_TR_NOOP("Radio")}, {0, 3, FOX_TR_NOOP("Audio filters")}, {0, 4, FOX_TR_NOOP("Sinks")}, {0, 5, FOX_TR_NOOP("Transmit")},
        {0, 6, FOX_TR_NOOP("Recorder")}, {0, 7, FOX_TR_NOOP("Frequency correction")},
        {1, 0, FOX_TR_NOOP("Plugin store")}, {1, 1, FOX_TR_NOOP("Fitted modules")}, {1, 2, FOX_TR_NOOP("Decoders")}, {1, 3, FOX_TR_NOOP("Target details")}, {1, 4, FOX_TR_NOOP("Maps")}, {1, 5, FOX_TR_NOOP("Decoder output")},
        {2, 0, FOX_TR_NOOP("Demod scope")}, {2, 1, FOX_TR_NOOP("Radar")}, {2, 2, FOX_TR_NOOP("Bookmarks")}, {2, 3, FOX_TR_NOOP("Scanner")}, {2, 4, FOX_TR_NOOP("Airband")}, {2, 5, FOX_TR_NOOP("Export")},
        {3, 0, FOX_TR_NOOP("Web access")}, {3, 1, FOX_TR_NOOP("CAT")},
        {4, 0, FOX_TR_NOOP("Display")}, {4, 1, FOX_TR_NOOP("Language & country")}, {4, 2, FOX_TR_NOOP("Frequency correction")}, {4, 3, FOX_TR_NOOP("Updates")}, {4, 4, FOX_TR_NOOP("Serial ports")},
        {4, 5, FOX_TR_NOOP("Key bindings")}, {4, 6, FOX_TR_NOOP("Diagnostics")}, {4, 7, FOX_TR_NOOP("Usage reporting")}, {4, 8, FOX_TR_NOOP("Beta tester")}, {4, 9, FOX_TR_NOOP("About")},
        {4, 10, FOX_TR_NOOP("Settings and backup")}, {4, 11, FOX_TR_NOOP("Performance")}, {4, 12, FOX_TR_NOOP("Accessibility")}, {4, 14, FOX_TR_NOOP("Spectrum tools")},
        {4, 15, FOX_TR_NOOP("Tuning and memories")}, {4, 16, FOX_TR_NOOP("Scanning")}, {4, 17, FOX_TR_NOOP("Recording and files")}, {4, 18, FOX_TR_NOOP("Measurement")}, {4, 19, FOX_TR_NOOP("Sweep")},
        {4, 20, FOX_TR_NOOP("Network radios")}, {4, 21, FOX_TR_NOOP("Outputs and tracks")}, {4, 22, FOX_TR_NOOP("Needed libraries")}, {4, 23, FOX_TR_NOOP("System")}, {4, 24, FOX_TR_NOOP("Web")}, {4, 25, FOX_TR_NOOP("Ham tools")},
    };
    return s;
}

const char* bankWord(int bank) {
    static const char* const w[5] = {FOX_TR_NOOP("SIGNAL"), FOX_TR_NOOP("DECODE"), FOX_TR_NOOP("TOOLS"), FOX_TR_NOOP("EXTEND"), FOX_TR_NOOP("SYSTEM")};
    return bank >= 0 && bank < 5 ? w[bank] : "";
}

// ============================================================ matching ============================================================
namespace {

void put(std::string& out, unsigned int c) {
    if (c < 0x80u) { out += static_cast<char>(c); }
    else if (c < 0x800u) { out += static_cast<char>(0xC0u | (c >> 6)); out += static_cast<char>(0x80u | (c & 0x3Fu)); }
    else if (c < 0x10000u) { out += static_cast<char>(0xE0u | (c >> 12)); out += static_cast<char>(0x80u | ((c >> 6) & 0x3Fu)); out += static_cast<char>(0x80u | (c & 0x3Fu)); }
    else { out += static_cast<char>(0xF0u | (c >> 18)); out += static_cast<char>(0x80u | ((c >> 12) & 0x3Fu)); out += static_cast<char>(0x80u | ((c >> 6) & 0x3Fu)); out += static_cast<char>(0x80u | (c & 0x3Fu)); }
}

unsigned int lowerCp(unsigned int c) {
    if (c >= 'A' && c <= 'Z') { return c + 32; }
    if (c < 0xC0u) { return c; }
    if (c <= 0xDEu) { return c == 0xD7u ? c : c + 32; }                                    // Latin-1
    if (c >= 0x100u && c <= 0x17Fu) {                                                      // Latin Extended-A: pairs, upper first
        if (c <= 0x137u || (c >= 0x14Au && c <= 0x177u)) { return c | 1u; }
        if ((c >= 0x139u && c <= 0x148u) || (c >= 0x179u && c <= 0x17Eu)) { return (c & 1u) ? c + 1 : c; }
        return c;
    }
    if (c >= 0x1A0u && c <= 0x1B0u) { return (c == 0x1A0u || c == 0x1AFu) ? c + 1 : c; }   // Vietnamese O and U with horn
    if (c >= 0x218u && c <= 0x21Bu) { return c | 1u; }                                     // Romanian comma-below letters
    if (c >= 0x391u && c <= 0x3ABu) { return c + 32; }                                     // Greek
    if (c >= 0x410u && c <= 0x42Fu) { return c + 32; }                                     // Cyrillic
    if (c >= 0x400u && c <= 0x40Fu) { return c + 80; }
    if (c >= 0x490u && c <= 0x4BFu) { return c | 1u; }
    if (c >= 0x1E00u && c <= 0x1EFFu) { return c | 1u; }                                   // Vietnamese
    return c;
}

// the commas of the languages the catalogues hold
bool isComma(unsigned int c) { return c == ',' || c == 0x3001u || c == 0xFF0Cu; }

// folded, with runs of spaces made one and the ends trimmed
std::string tidy(const std::string& s) {
    const std::string f = fold(s);
    std::string out;
    for (const char c : f) {
        if (c == ' ' || c == '\t' || c == '\n') {
            if (!out.empty() && out.back() != ' ') { out += ' '; }
        } else {
            out += c;
        }
    }
    while (!out.empty() && out.back() == ' ') { out.pop_back(); }
    return out;
}

// without spaces, hyphens, dots and underscores: "ads-b", "ads b" and "adsb" are one word
std::string squash(const std::string& s) {
    std::string out;
    for (const char c : s) {
        if (c != ' ' && c != '-' && c != '.' && c != '_') { out += c; }
    }
    return out;
}

std::vector<std::string> wordsOf(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (const char c : s) {
        if (c == ' ' || c == '/' || c == '(' || c == ')' || c == ',' || c == ';' || c == ':' || c == '-') {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) { out.push_back(cur); }
    return out;
}

std::size_t lettersIn(const std::string& s) {
    std::size_t n = 0;
    for (const char c : s) { n += (static_cast<unsigned char>(c) & 0xC0u) != 0x80u ? 1u : 0u; }
    return n;
}

bool unspacedScript(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned int c = cascade::core::utf8Decode(s, i);
        if (c >= 0x3040u && c <= 0x9FFFu) { return true; }
        if (c >= 0xAC00u && c <= 0xD7AFu) { return true; }
    }
    return false;
}

// q and t are tidied
int tierOf(const std::string& q, const std::string& t) {
    if (q.empty() || t.empty()) { return -1; }
    const std::string sq = squash(q), st = squash(t);
    if (q == t || (!sq.empty() && sq == st)) { return 0; }
    if (t.compare(0, q.size(), q) == 0 || (!sq.empty() && st.compare(0, sq.size(), sq) == 0)) { return 1; }
    const std::vector<std::string> qw = wordsOf(q), tw = wordsOf(t);
    if (!qw.empty()) {
        bool every = true;
        for (const std::string& w : qw) {
            bool found = false;
            for (const std::string& x : tw) { found = found || x.compare(0, w.size(), w) == 0; }
            every = every && found;
        }
        if (every) { return 2; }
        if (lettersIn(sq) >= 3 || unspacedScript(q)) {
            every = true;
            for (const std::string& w : qw) { every = every && t.find(w) != std::string::npos; }
            if (every) { return 3; }
        }
    }
    return -1;
}

std::vector<std::string> termsOf(const std::string& list) {
    std::vector<std::string> out;
    std::string cur;
    std::size_t i = 0;
    while (i < list.size()) {
        const std::size_t from = i;
        const unsigned int c = cascade::core::utf8Decode(list, i);
        if (isComma(c)) {
            const std::string t = tidy(cur);
            if (!t.empty()) { out.push_back(t); }
            cur.clear();
        } else {
            cur += list.substr(from, i - from);
        }
    }
    const std::string t = tidy(cur);
    if (!t.empty()) { out.push_back(t); }
    return out;
}

int best(int a, int b) { return a < 0 ? b : (b < 0 ? a : std::min(a, b)); }

// The tier of a query against a name and a list of words, each in the language in force and in English. A query of several words may also take them from several of the terms.
int tierOfEntry(const std::string& q, const char* name, const char* words) {
    std::vector<std::string> terms = {tidy(name), tidy(cascade::i18n::tr(name))};
    for (const std::string& t : termsOf(words)) { terms.push_back(t); }
    for (const std::string& t : termsOf(cascade::i18n::tr(words))) { terms.push_back(t); }
    int tier = -1;
    std::string all;
    for (const std::string& t : terms) {
        tier = best(tier, tierOf(q, t));
        all += t;
        all += ' ';
    }
    if (tier < 0 && q.find(' ') != std::string::npos) {
        const int across = tierOf(q, tidy(all));
        if (across >= 2) { tier = across; }
    }
    return tier;
}

}  // namespace

std::string fold(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size());
    std::size_t i = 0;
    while (i < utf8.size()) { put(out, lowerCp(cascade::core::utf8Decode(utf8, i))); }
    return out;
}

int matchTier(const std::string& query, const std::string& text) { return tierOf(tidy(query), tidy(text)); }

const char* railName(int bank, int row) {
    // The DECODE panel's rows are the plugin kit's (kit_publish.cpp), which words them otherwise than the section list the other banks draw from.
    if (bank == kDecode) {
        if (row == 1) { return FOX_TR_NOOP("Plugins"); }
        if (row == 2 || row == 5) { return FOX_TR_NOOP("Turn on and off plugins"); }
        if (row == 4) { return FOX_TR_NOOP("Target maps"); }
    }
    for (const Section& s : sections()) {
        if (s.bank == bank && s.row == row) { return s.name; }
    }
    return "";
}

std::vector<Hit> searchFeatures(const std::string& query) {
    std::vector<Hit> out;
    const std::string q = tidy(query);
    if (q.empty()) { return out; }
    const auto& t = table();
    for (std::size_t i = 0; i < t.size(); ++i) {
        const int tier = tierOfEntry(q, t[i].name, t[i].words);
        if (tier >= 0) { out.push_back({static_cast<int>(i), tier}); }
    }
    // a feature whose own name was typed whole comes before one that only lists those words
    const auto named = [&t, &q](const Hit& h) {
        const char* n = t[static_cast<std::size_t>(h.feature)].name;
        return h.tier == 0 && (tidy(n) == q || tidy(cascade::i18n::tr(n)) == q);
    };
    std::stable_sort(out.begin(), out.end(), [&t, &named](const Hit& a, const Hit& b) {
        if (a.tier != b.tier) { return a.tier < b.tier; }
        const bool na = named(a), nb = named(b);
        if (na != nb) { return na; }
        const bool oa = t[static_cast<std::size_t>(a.feature)].operating, ob = t[static_cast<std::size_t>(b.feature)].operating;
        return oa && !ob;
    });
    return out;
}

std::string nameOf(const Feature& f) { return cascade::i18n::tr(f.name); }

std::string whereOf(const Feature& f) {
    switch (f.where) {
        case Where::Strip: return cascade::i18n::tr("The strip at the top");
        case Where::Spectrum: return cascade::i18n::tr("The keys of the spectrum and waterfall");
        case Where::TitleBar: return cascade::i18n::tr("The title bar");
        case Where::StatusBar: return cascade::i18n::tr("The status bar at the foot");
        case Where::AppMenu: return cascade::i18n::tr("The App menu, at the left of the title bar");
        case Where::How:
        case Where::Section: break;
    }
    if (f.bank < 0) { return *f.how != '\0' ? std::string(cascade::i18n::tr(f.how)) : std::string(); }
    std::string out = cascade::i18n::tr(bankWord(f.bank));
    const char* row = railName(f.bank, f.row);
    if (*row != '\0') {
        const std::string name = cascade::i18n::tr(row);
        out += " > " + name;
        if (f.anchor[0] != '\0') {
            const std::string a = cascade::i18n::tr(f.anchor);
            if (a != name) { out += " > " + a; }
        }
    }
    return out;
}

// ============================================================ decoders ============================================================
const std::vector<Decoder>& decoders() {
    static const std::vector<Decoder> d = {
        {"adsb-decoder", "ADS-B Aircraft Decoder", FOX_TR_NOOP("ADS-B, aircraft, planes, flights, 1090")},
        {"ais-decoder", "AIS Ship Tracking Decoder", FOX_TR_NOOP("AIS, ships, boats, vessels")},
        {"ft8-decoder", "FT8, JT65 and WSPR Decoder", FOX_TR_NOOP("FT8, FT4, WSPR, JT65, weak signal modes")},
        {"pocsag-decoder", "POCSAG Pager Decoder", FOX_TR_NOOP("POCSAG, pager, paging")},
        {"flex-decoder", "FLEX Pager Decoder", FOX_TR_NOOP("FLEX, pager, paging")},
        {"tetra-decoder", "TETRA Monitor (data only)", FOX_TR_NOOP("TETRA")},
        {"dmr-monitor", "DMR and D-STAR Monitor (voice off by default)", FOX_TR_NOOP("DMR, D-STAR, digital voice")},
        {"p25-trunk", "P25 Trunk Follower", FOX_TR_NOOP("P25, trunking")},
        {"aprs-decoder", "APRS / AX.25 Packet Decoder", FOX_TR_NOOP("APRS, packet radio, AX.25")},
        {"acars-decoder", "ACARS Aircraft Datalink Decoder", FOX_TR_NOOP("ACARS, aircraft messages")},
        {"vdl2-decoder", "VDL Mode 2", FOX_TR_NOOP("VDL2, aircraft data")},
        {"hfdl-decoder", "HFDL Aircraft Datalink Decoder", FOX_TR_NOOP("HFDL")},
        {"apt-decoder", "NOAA Weather Pictures (APT)", FOX_TR_NOOP("APT, NOAA, weather satellite, satellite pictures")},
        {"lrpt-decoder", "Meteor-M LRPT Weather Pictures", FOX_TR_NOOP("LRPT, Meteor, weather satellite")},
        {"goes", "GOES Weather Satellites (HRIT / LRIT)", FOX_TR_NOOP("GOES, HRIT, weather satellite")},
        {"radiosonde-decoder", "Radiosondes", FOX_TR_NOOP("radiosonde, weather balloon, sonde")},
        {"sstv-decoder", "SSTV and KG-STV Image Decoder", FOX_TR_NOOP("SSTV, slow scan television")},
        {"wefax-decoder", "WEFAX Weather Fax Decoder", FOX_TR_NOOP("WEFAX, weather fax, fax")},
        {"cw-decoder", "Morse (CW) Decoder and Skimmer", FOX_TR_NOOP("Morse, CW decoder, skimmer")},
        {"rtty-decoder", "RTTY Teleprinter Decoder", FOX_TR_NOOP("RTTY, teleprinter")},
        {"hf-keyboard-modes", "PSK31, Olivia, MFSK16 and DominoEX Decoder", FOX_TR_NOOP("PSK31, PSK, Olivia, MFSK")},
        {"dab", "DAB / DAB+ Radio", FOX_TR_NOOP("DAB, DAB+, digital radio")},
        {"navtex-dsc-decoder", "NAVTEX & DSC (marine)", FOX_TR_NOOP("NAVTEX, DSC")},
        {"satellites", "Satellites", FOX_TR_NOOP("satellite tracking, passes")},
        {"metar", "METAR Airport Weather", FOX_TR_NOOP("METAR, airport weather")},
        {"weather-decoder", "433 MHz Sensors, Remotes and X10", FOX_TR_NOOP("433, sensors, weather station, remotes")},
        {"lora-monitor", "LoRa Monitor", FOX_TR_NOOP("LoRa")},
        {"ble-advertising", "Bluetooth LE Advertising", FOX_TR_NOOP("Bluetooth, BLE")},
        {"selcal-decoder", "SELCAL Decoder", FOX_TR_NOOP("SELCAL")},
        {"dtmf-decoder", "DTMF Decoder", FOX_TR_NOOP("DTMF, touch tones")},
    };
    return d;
}

std::vector<PluginHit> searchPlugins(const std::string& query, const std::vector<CatalogueRow>& catalogue) {
    std::vector<PluginHit> out;
    const std::string q = tidy(query);
    if (lettersIn(q) < 2) { return out; }
    const auto add = [&out](const std::string& id, const std::string& name, bool fitted, int tier) {
        for (PluginHit& h : out) {
            if (h.id == id) { h.tier = best(h.tier, tier); return; }
        }
        out.push_back({id, name, fitted, tier});
    };
    // by the words: a whole word or the start of one (never the middle: "air" must not offer a plugin because of "repair")
    for (const Decoder& d : decoders()) {
        const int tier = tierOfEntry(q, d.name, d.words);
        if (tier < 0 || tier > 2) { continue; }
        if (catalogue.empty()) { add(d.id, d.name, false, tier); continue; }
        for (const CatalogueRow& c : catalogue) {
            if (c.id == d.id) { add(c.id, c.name, c.installed, tier); }
        }
    }
    // by the catalogue's own names
    for (const CatalogueRow& c : catalogue) {
        const int tier = tierOf(q, tidy(c.name));
        if (tier >= 0 && (tier <= 2 || lettersIn(q) >= 4)) { add(c.id, c.name, c.installed, tier); }
    }
    std::stable_sort(out.begin(), out.end(), [](const PluginHit& a, const PluginHit& b) { return a.tier < b.tier; });
    return out;
}

}  // namespace foxsdr::slintfind
