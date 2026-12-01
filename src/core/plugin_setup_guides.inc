// plugin_setup_guides.inc - THE GUIDES FOR SETUP THAT IS NOT SOFTWARE: the plugins that do nothing, or not their main job, until something is filled in,
// connected or supplied (included by plugin_setup.cpp). Read from the plugins repository, plugins/line-118b, on 2026-11-30; each setting key was found in
// that plugin's source. A field's label is the plugin's own words and is not translated. A PASSWORD setting is never a field here: the walkthrough neither
// shows nor checks a secret. No web address appears below: none of these pages was opened.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

SetupField tickField(const char* key, const char* label, bool required = true) {
    SetupField f;
    f.key = key;
    f.label = label;
    f.tick = true;
    f.required = required;
    return f;
}
SetupField textField(const char* key, const char* label, bool required = true) {
    SetupField f;
    f.key = key;
    f.label = label;
    f.required = required;
    return f;
}
SetupField optionalField(const char* key, const char* label) { return textField(key, label, false); }
SetupField optionalTick(const char* key, const char* label) { return tickField(key, label, false); }
SetupField oneOf(SetupField f, const char* group) {
    f.required = false;
    f.anyOf = group;
    return f;
}
SetupField when(SetupField f, const char* tickKey) {
    f.when = tickKey;
    return f;
}
SetupField existing(SetupField f, int fileOrFolder) {
    f.mustExist = fileOrFolder;
    return f;
}

struct SetupText {
    const char* why;
    std::vector<std::string> ready;   // step 2: what to have ready
    std::vector<std::string> steps;   // step 3
    const char* caution = "";
};

void addSetup(std::vector<Guide>& all, const char* id, const char* name, CheckKind kind, const char* pluginSource, SetupText text, std::vector<SetupField> fields) {
    Need n;
    n.libraryId = std::string("setup-") + id;
    n.check = kind;
    n.title = kind == CheckKind::SatelliteConfig ? FOX_TR_NOOP("Where you are, in satellite.cfg")
              : kind == CheckKind::Manual       ? FOX_TR_NOOP("What to connect or press")
                                                : FOX_TR_NOOP("Settings it needs");
    n.why = text.why;
    n.getNotes = std::move(text.ready);
    n.steps = std::move(text.steps);
    n.caution = text.caution;
    n.fields = std::move(fields);
    n.loadedByFoxSdr = false;
    n.pluginSource = pluginSource;
    all.push_back({id, name, {n}});
}

void addSetupGuides(std::vector<Guide>& all) {
    addSetup(all, "call-uploader", "Call uploader (Rdio Scanner)", CheckKind::Settings, "src/rdioupload/rdio_plugin.cpp:684",
             {FOX_TR_NOOP("Finished call recordings are sent to your own Rdio Scanner server."),
              {FOX_TR_NOOP("A Rdio Scanner server that you run, and its API key from the server's settings."),
               FOX_TR_NOOP("The folder your finished call recordings appear in, and a talkgroup number.")},
              {FOX_TR_NOOP("Fill in the folder to watch, the server's address (a number or localhost) and the talkgroup number below."),
               FOX_TR_NOOP("If the server is another machine on your own network, tick the plain http box."),
               FOX_TR_NOOP("Type the server's API key in the plugin's own settings. The walkthrough never shows or checks a password."),
               FOX_TR_NOOP("Turn the upload on. Only files finished after that are sent.")},
              FOX_TR_NOOP("The plugin sends over plain http, without encryption. It sends nothing until its upload tick is on.")},
             {existing(textField("rdioup.folder", "Folder to watch"), 2), textField("rdioup.url", "Rdio Scanner address (http://)"), textField("rdioup.talkgroup", "Talkgroup number"),
              optionalTick("rdioup.lan_ok", "Plain http to private LAN"), tickField("rdioup.on", "Upload calls")});

    addSetup(all, "clip-uploader", "Clip uploader", CheckKind::Settings, "src/clipupload/clip_plugin.cpp:627",
             {FOX_TR_NOOP("Finished audio clips are sent to an address of your own."),
              {FOX_TR_NOOP("A program of yours that accepts uploads at an http address, and the folder your clips appear in.")},
              {FOX_TR_NOOP("Fill in the folder to watch and the address to send to."),
               FOX_TR_NOOP("If that address is on your own network and not this PC, tick the plain http box."),
               FOX_TR_NOOP("Turn the upload on. Clips already in the folder are not sent.")},
              FOX_TR_NOOP("The plugin sends over plain http, without encryption. It sends nothing until its upload tick is on.")},
             {existing(textField("clipupload.folder", "Folder to watch"), 2), textField("clipupload.url", "Send to (http:// only)"), optionalTick("clipupload.lan_ok", "Plain http to private LAN"),
              tickField("clipupload.on", "Upload clips")});

    addSetup(all, "dx-spots", "DX spots", CheckKind::Settings, "src/dxspots/dxspots_plugin.cpp:642",
             {FOX_TR_NOOP("Stations others have heard are marked on the spectrum."),
              {FOX_TR_NOOP("Nothing for the built-in sources. For a DX cluster node: its host, its port and your callsign.")},
              {FOX_TR_NOOP("Turn on the showing of spots. One source is on already; tick any others you want."),
               FOX_TR_NOOP("For a cluster node, turn it on and fill in its host, port and your callsign."),
               FOX_TR_NOOP("Tune to a band. Marks appear for spots inside the part of the band on screen.")},
              FOX_TR_NOOP("Nothing is fetched until the first tick is on. A cluster node receives your callsign as its login.")},
             {tickField("spots.enabled", "Show DX spots"), optionalTick("spots.hamqth", "HamQTH DX cluster"), optionalTick("spots.psk", "PSK Reporter"), optionalTick("spots.pota", "POTA spots (Parks on the Air)"),
              optionalTick("cluster.enabled", "Use a DX cluster node"), when(textField("cluster.host", "Cluster node host"), "cluster.enabled"), when(textField("cluster.port", "Cluster node port"), "cluster.enabled"),
              when(textField("cluster.login", "Cluster login callsign"), "cluster.enabled")});

    addSetup(all, "effect-chain", "Effect chain", CheckKind::Settings, "src/vsthost/vsthost_plugin.cpp:123",
             {FOX_TR_NOOP("The received audio runs through effects that you supply."),
              {FOX_TR_NOOP("Your own VST3 effects, directly inside one folder. The plugin ships none and downloads none.")},
              {FOX_TR_NOOP("Put your effects directly inside one folder, and fill in that folder below."),
               FOX_TR_NOOP("Press the plugin's key that scans the effects folder to see the file names."),
               FOX_TR_NOOP("Type the file names, in the order to run them, in the stages box (at most eight)."),
               FOX_TR_NOOP("Check each stage's state on the plugin's panel.")},
              FOX_TR_NOOP("An effect is a program that runs inside FoxSDR. Use only effects you trust.")},
             {existing(textField("fx.folder", "Effects folder"), 2), textField("fx.stages", "Stages in order")});

    addSetup(all, "event-outputs", "Event outputs", CheckKind::Settings, "src/eventout/eo_plugin.cpp:367",
             {FOX_TR_NOOP("Decoder events are written to your PostgreSQL database, or sent to you by e-mail."),
              {FOX_TR_NOOP("For the database: a PostgreSQL server of yours, with a table that you make yourself."),
               FOX_TR_NOOP("The table needs these columns: event_time timestamptz, kind text, source text, freq_hz float8, message text."),
               FOX_TR_NOOP("For mail: your mail server's name and port, a sender address and a recipient address.")},
              {FOX_TR_NOOP("Turn on the database output, the mail rule, or both, and fill in the boxes that belong to it."),
               FOX_TR_NOOP("For mail, also give an event kind (for example alert) or a word to match: without either, nothing is allowed to be sent."),
               FOX_TR_NOOP("Type any password in the plugin's own settings. The walkthrough never shows or checks a password.")},
              FOX_TR_NOOP("Events cross the network without encryption.")},
             {oneOf(tickField("pg.on", "PostgreSQL output"), "output"), oneOf(tickField("mail.on", "E-mail rule"), "output"), when(textField("pg.host", "PostgreSQL host"), "pg.on"),
              when(textField("pg.port", "PostgreSQL port"), "pg.on"), when(textField("pg.db", "PostgreSQL database"), "pg.on"), when(textField("pg.user", "PostgreSQL user"), "pg.on"),
              when(textField("pg.table", "PostgreSQL table"), "pg.on"), when(textField("mail.host", "Mail server host"), "mail.on"), when(textField("mail.port", "Mail server port"), "mail.on"),
              when(textField("mail.from", "Mail from address"), "mail.on"), when(textField("mail.to", "Mail to address"), "mail.on"), when(oneOf(textField("mail.kind", "Rule: event kind"), "rule"), "mail.on"),
              when(oneOf(textField("mail.text", "Rule: text contains"), "rule"), "mail.on")});

    addSetup(all, "falcon9-legacy", "Falcon 9 legacy telemetry (receive only)", CheckKind::Manual, "src/falcon9/f9_plugin.cpp:376",
             {FOX_TR_NOOP("It reads recordings of the old, unencrypted downlink only."),
              {FOX_TR_NOOP("An I/Q recording of the S-band downlink made before April 2021, at 5.5 million samples a second or more. FoxSDR does not supply one.")},
              {FOX_TR_NOOP("Open the recording as the receiver's I/Q file source."),
               FOX_TR_NOOP("Start the plugin and use its preset for the recording's frequency."),
               FOX_TR_NOOP("To keep the video, give a new file path in the plugin's settings. An existing file is never written over.")},
              FOX_TR_NOOP("The plugin reads no encrypted downlink. Its own page warns that intercepting and passing on messages can be an offence.")},
             {optionalField("falcon9.ts_path", "Video file (MPEG-TS)")});

    addSetup(all, "freq-counter", "Frequency Counter", CheckKind::Settings, "src/freqcount/freq_plugin.cpp:311",
             {FOX_TR_NOOP("The frequency of the carrier you are tuned to is measured."),
              {FOX_TR_NOOP("A carrier to measure. If you know your radio's clock error, have it to hand.")},
              {FOX_TR_NOOP("Turn the counter on."), FOX_TR_NOOP("Tune to the carrier, and set the search span wide enough for the error you expect.")}},
             {tickField("fcount.on", "Counter on"), optionalField("fcount.span", "Search span (+-Hz)"), optionalField("fcount.ppm", "Radio clock correction (ppm)")});

    addSetup(all, "metar", "METAR", CheckKind::Settings, "src/metar/metar_plugin.cpp:518",
             {FOX_TR_NOOP("Airport weather reports are fetched and shown."),
              {FOX_TR_NOOP("The four-letter ICAO codes of the airports you want (up to eight). No account or key is needed.")},
              {FOX_TR_NOOP("Type the airport codes, for example EGLL, KJFK, or tick the nearest-airport box (set FoxSDR's receiver position first)."),
               FOX_TR_NOOP("Turn the showing of reports on.")},
              FOX_TR_NOOP("It sends the codes you typed. With the nearest box it sends a rough area, never your exact position. Not for flight planning.")},
             {oneOf(textField("metar.stations", "Airports (ICAO ids)"), "where"), oneOf(tickField("metar.nearest", "Also nearest to the receiver"), "where"), tickField("metar.enabled", "Show METAR")});

    addSetup(all, "operator-log", "Operator log", CheckKind::Settings, "src/oplog/ol_plugin.cpp:570",
             {FOX_TR_NOOP("What your decoders hear is kept in a log, or sent on to a chart plotter."),
              {FOX_TR_NOOP("At least one of the ADS-B, AIS, ACARS, VDL2 or HFDL decoders running."), FOX_TR_NOOP("For a plotter: its address and port, or its serial port.")},
              {FOX_TR_NOOP("Turn on the log, the NMEA output, or both."), FOX_TR_NOOP("For a plotter, fill in where to send before you turn the output on."),
               FOX_TR_NOOP("Open the plugin's panel, or tell it to keep running.")},
              FOX_TR_NOOP("FoxSDR is not certified for navigation, collision avoidance or distress alerting. Others on a network can read the positions sent to them.")},
             {oneOf(tickField("log.on", "Keep an operator log"), "output"), oneOf(tickField("nmea.on", "Send NMEA 0183"), "output"), optionalField("log.dir", "Log folder"),
              when(optionalField("nmea.dest", "Send NMEA to"), "nmea.on")});

    addSetup(all, "packet-tnc", "Packet TNC (KISS)", CheckKind::Manual, "src/tnc/tnc_plugin.cpp:184",
             {FOX_TR_NOOP("A packet program of yours uses FoxSDR as its modem."),
              {FOX_TR_NOOP("A program that speaks KISS over TCP, such as a packet mail program, an APRS client or a packet terminal.")},
              {FOX_TR_NOOP("Tune to the packet frequency and open the plugin's window. The port is open only while the plugin runs."),
               FOX_TR_NOOP("In your program choose a KISS TNC over TCP, address 127.0.0.1 (this PC), and the port below."),
               FOX_TR_NOOP("These steps cover receiving. Transmitting needs a licence and the plugin's own transmit steps.")}},
             {optionalField("port", "KISS TCP port")});

    addSetup(all, "per-tester", "PER", CheckKind::Manual, "src/per/per_plugin.cpp:274",
             {FOX_TR_NOOP("The share of test packets that arrive wrong is counted."),
              {FOX_TR_NOOP("A test transmitter, or an I/Q file, that sends the PN9 or PN15 test pattern. FoxSDR's built-in signal generator carries no data.")},
              {FOX_TR_NOOP("Set the pattern, symbol rate and packet length below to match what is sent."), FOX_TR_NOOP("Tune in narrow FM with the squelch off or open."),
               FOX_TR_NOOP("Start the plugin.")}},
             {optionalField("per.pattern", "Pattern (PN9 or PN15)"), optionalField("per.baud", "Symbol rate (baud)"), optionalField("per.packet", "Packet length (bits)")});

    addSetup(all, "radio-email", "Radio Email (Winlink-compatible)", CheckKind::Settings, "src/winlink/winlink_plugin.cpp:2076",
             {FOX_TR_NOOP("Mail is collected and sent through a Winlink-compatible gateway."),
              {FOX_TR_NOOP("A Winlink account you already have. The plugin does not make one: an existing Winlink program does.")},
              {FOX_TR_NOOP("Type your callsign below."),
               FOX_TR_NOOP("Type your password once in the plugin's own settings and wait for the box to clear. The walkthrough never shows or checks a password."),
               FOX_TR_NOOP("Open the plugin's window and press its connect key. It works only while the window is open.")},
              FOX_TR_NOOP("Messages cross the internet without encryption. The server learns your address on the network, your callsign, your locator and your messages.")},
             {textField("callsign", "Callsign"), optionalField("grid", "Locator")});

    addSetup(all, "rf-measurements", "RF measurements", CheckKind::Settings, "src/rfmeas/rf_plugin.cpp:725",
             {FOX_TR_NOOP("Measurements are made from the received signal."),
              {FOX_TR_NOOP("For a noise figure: a noise source and its ENR figure from its calibration data.")},
              {FOX_TR_NOOP("Turn measuring on, then start the radio and the plugin."),
               FOX_TR_NOOP("For a noise figure, type the source's ENR, then use the HOT and COLD keys on the plugin's page and follow its panel.")}},
             {tickField("rf.on", "Measure"), optionalField("rf.enr", "Noise source ENR (dB)")});

    addSetup(all, "rig-link", "Rig Link", CheckKind::Settings, "src/riglink/riglink_plugin.cpp:422",
             {FOX_TR_NOOP("FoxSDR follows the frequency of your logging or rig program."),
              {FOX_TR_NOOP("DXLab Commander, N1MM+ or FLRig, running."), FOX_TR_NOOP("For FLRig: the port number its server settings show.")},
              {FOX_TR_NOOP("Turn on the program you use. For FLRig, also fill in its port."),
               FOX_TR_NOOP("For N1MM+, add its port to the broadcast data ports in N1MM+'s configuration. If DX spots uses the same port, change one of them."),
               FOX_TR_NOOP("Allow this plugin to tune the receiver, on its page under Fitted modules.")},
              FOX_TR_NOOP("It only reads your program: it never keys or changes a radio.")},
             {oneOf(tickField("rig.commander", "Follow DXLab Commander"), "source"), oneOf(tickField("rig.n1mm", "Follow N1MM+ (UDP on this PC)"), "source"), oneOf(tickField("flrig.on", "Follow FLRig (read-only)"), "source"),
              when(textField("flrig.port", "FLRig XML-RPC port"), "flrig.on"), optionalTick("rig.follow_mode", "Follow the rig's mode too")});

    addSetup(all, "satellites", "Satellites", CheckKind::SatelliteConfig, "src/satellite/satellite_plugin.cpp:2303",
             {FOX_TR_NOOP("Pass times and Doppler need to know where you are. The map works without it."),
              {FOX_TR_NOOP("Your latitude (north is positive), longitude (east is positive) and height in metres.")},
              {FOX_TR_NOOP("Start the Satellites plugin once, so that it writes its settings file."),
               FOX_TR_NOOP("Press Open that folder and open satellite.cfg in Notepad."),
               FOX_TR_NOOP("On the line that starts #observer, remove the # and put in your latitude, longitude and height."),
               FOX_TR_NOOP("Save the file, then stop and start the plugin.")},
              FOX_TR_NOOP("FoxSDR looks only for whether the line is there: it never shows, logs or sends your position from this check.")},
             {});

    addSetup(all, "sid-monitor", "SID monitor", CheckKind::Settings, "src/sidmon/sid_plugin.cpp:620",
             {FOX_TR_NOOP("The strength of very low frequency transmitters is watched for sudden changes."),
              {FOX_TR_NOOP("A receiver and antenna that cover very low frequencies, and the frequencies you want to watch. The plugin ships no list.")},
              {FOX_TR_NOOP("Type the frequencies in kHz, each with a name, for example 24.0 Alpha, 19.8 Bravo (at most eight)."),
               FOX_TR_NOOP("Turn the monitor on and tune so that they are inside the received band.")}},
             {textField("sid.carriers", "Carriers (kHz, a name each)"), tickField("sid.on", "Monitor on"), optionalTick("sid.log", "Write a CSV log file")});

    addSetup(all, "station-labels", "Station labels", CheckKind::Manual, "src/stationlabels/stationlabels_plugin.cpp:199",
             {FOX_TR_NOOP("Broadcast stations are named on the spectrum from a schedule."),
              {FOX_TR_NOOP("Either an internet connection for one download of the EiBi schedule, or an EiBi schedule file you already have.")},
              {FOX_TR_NOOP("Open the plugin's panel and press Update schedule, or give your own schedule file below."),
               FOX_TR_NOOP("Tune. Marks appear for stations on screen. While your own file is named, a download is saved but not used.")},
              FOX_TR_NOOP("Nothing is fetched until you press that key. The schedule is by EiBi (Eike Bierwirth), eibispace.de.")},
             {existing(optionalField("labels.file", "My schedule file"), 1)});

    addSetup(all, "tait-ccdi", "Tait CCDI Monitor", CheckKind::Settings, "src/taitccdi/taitccdi_plugin.cpp:93",
             {FOX_TR_NOOP("What a Tait radio reports on its data link is shown."),
              {FOX_TR_NOOP("A Tait 8000-series radio's CCDI serial link: a serial port, or a text file a serial logger writes.")},
              {FOX_TR_NOOP("Connect the radio's link, or start your serial logger."), FOX_TR_NOOP("Fill in the file's path or the port's name (for example COM7), and the speed for a port."),
               FOX_TR_NOOP("Stop and start the plugin.")},
              FOX_TR_NOOP("It only reads: it never sends to the radio or keys it.")},
             {textField("ccdi.source", "CCDI source (file or COMn)"), optionalField("ccdi.baud", "CCDI baud (COM only)")});

    addSetup(all, "touchstone-viewer", "Touchstone viewer", CheckKind::Settings, "src/touchstone/ts_plugin.cpp:314",
             {FOX_TR_NOOP("A sweep from your antenna analyser is drawn."),
              {FOX_TR_NOOP("A sweep saved from your analyser as a .s1p or .s2p file.")},
              {FOX_TR_NOOP("Save a sweep from your analyser."), FOX_TR_NOOP("Fill in the file below, or press its Choose key and pick it.")}},
             {existing(textField("touchstone.path", "Touchstone file (.s1p/.s2p)"), 1)});
}
