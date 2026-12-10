// Implementation of the web server. See net/web_server.hpp for the design, and
// net/web_policy.hpp for the bind rules this file obeys rather than restates.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "net/web_server.hpp"
#include "net/web_wire_c.hpp"   // wire-c
#include "net/web_guard.hpp"     // R1: the Host and Origin check

#include "core/health_events.hpp"
#include "core/thread_beats.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <set>
#include <thread>
#include <unordered_map>

#include <nlohmann/json.hpp>

// CPPHTTPLIB_OPENSSL_SUPPORT is defined here on non-Windows to match every
// OTHER translation unit in this program that includes httplib.h
// (plugin_repo.cpp, crash_upload.cpp, telemetry.cpp - all built with it for
// their own HTTPS clients). This server is still constructed as a plain
// httplib::Server, never an SSLServer, so nothing about its behaviour
// changes; what changes is that httplib::ClientImpl's class layout, which
// this macro affects, now agrees between every .cpp file the linker sees. It
// must NOT disagree: a client built with the macro and a server built
// without it, linked into the same binary, was reproduced (via ASan) to
// corrupt the client's request state through shared inline/weak httplib
// symbols and SEGV inside ClientImpl::create_client_socket. Windows is
// unaffected either way (OpenSSL is not a Windows dependency - see
// CMakeLists.txt - and the guard keeps this header un-openssl'd there,
// exactly as before).
#if !defined(_WIN32)
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#endif
#include <httplib.h>
#include "core/font_blobs.hpp"
#include "net/net_sock.hpp"
#include "net/web_conn_guard.hpp"

namespace cascade::net {
namespace {

// The session cookie. SameSite=Strict rather than Lax because every request
// this API serves is same-origin by construction, and Strict is what stops a
// page on another origin navigating the browser into a state-changing request
// with the cookie attached. HttpOnly keeps it away from any script that manages
// to run on the page. Secure is added exactly when HTTPS is on (cookieAttributes): on plain HTTP a
// Secure cookie would never come back.
constexpr char kCookieName[] = "foxsdr_session";
// R1: the sentence a refused change carries and the page shows while the server has no password.
constexpr char kReadOnlyText[] = "This page is read-only because no web password is set. Set a password in the program's web settings to control the receiver from here.";

// Bodies this API accepts are small JSON objects. A cap this low means a
// hostile client cannot make the server buffer anything worth mentioning.
constexpr std::size_t kMaxPayloadBytes = 8 * 1024;

// EVERY dump() IN THIS FILE PASSES error_handler_t::replace, and that is a
// correctness requirement rather than a nicety.
//
// nlohmann's default behaviour is to THROW on a string that is not valid
// UTF-8. Much of what this server serialises is text produced by decoder
// plugins from radio noise — POCSAG and RTTY turn whatever is on the air into
// characters, and the Inmarsat-C decoder is published knowing its constants
// are unverified, so producing rubbish is its expected behaviour. A single
// byte above 127 in one decoded line would therefore throw inside the status
// handler and take the ENTIRE browser interface down — not that one line, the
// whole readout — until the offending line aged out of the log. Third-party
// plugin output must never be able to do that, so invalid sequences become
// U+FFFD and the response still goes out.

std::string cookieAttributes(bool secure) {
    // Secure only while HTTPS is on: on plain HTTP a Secure cookie would never be sent back and nobody could sign in.
    return std::string("; Path=/; HttpOnly; SameSite=Strict") + (secure ? "; Secure" : "");
}

// Extracts one cookie value from a Cookie header. Deliberately small and
// strict: it matches "<name>=" only at a value boundary, so a cookie called
// "evil_foxsdr_session" cannot be read as "foxsdr_session".
std::string cookieValue(const std::string& header, const std::string& name) {
    std::size_t pos = 0;
    while (pos < header.size()) {
        while (pos < header.size() && (header[pos] == ' ' || header[pos] == ';')) {
            ++pos;
        }
        const std::size_t eq = header.find('=', pos);
        if (eq == std::string::npos) {
            return std::string();
        }
        const std::string key = header.substr(pos, eq - pos);
        std::size_t end = header.find(';', eq + 1);
        if (end == std::string::npos) {
            end = header.size();
        }
        if (key == name) {
            return header.substr(eq + 1, end - eq - 1);
        }
        pos = end + 1;
    }
    return std::string();
}

// Quantises a dB spectrum to one byte per bin over the fixed display range.
// One byte is exactly what a waterfall needs, and it keeps a 1024-bin frame at
// about 1.4 KB base64 — small enough to poll at video rates over a LAN and
// still reasonable through a tunnel.
std::vector<std::uint8_t> quantiseSpectrum(const std::vector<float>& db) {
    std::vector<std::uint8_t> out;
    out.reserve(db.size());
    const float span = kSpectrumDbMax - kSpectrumDbMin;
    for (float v : db) {
        float t = (v - kSpectrumDbMin) / span;
        if (!(t > 0.0f)) {  // also catches NaN, which must not become 255
            t = 0.0f;
        } else if (t > 1.0f) {
            t = 1.0f;
        }
        out.push_back(static_cast<std::uint8_t>(std::lround(t * 255.0f)));
    }
    return out;
}

// WHAT A LISTENER IS SHOWN. The status is the owner's readout; a listener (net/web_users.hpp) may look and listen, and is not shown what
// identifies this computer or the people around it: where the antenna is (a home), the folder recordings go to, the radios' serial numbers
// and device arguments, the plugin files' names, the installer's reports and the raw error texts (which carry paths and device names). The
// signal itself - frequency, mode, level, decoded text, tracks - is what the page is for and stays.
void redactForListener(RadioStatus& s) {
    constexpr char kOwnerOnly[] = "(details are shown to the owner)";
    s.rxPositionSet = false;
    s.rxLatDeg = 0.0;
    s.rxLonDeg = 0.0;
    s.recordDir.clear();
    if (!s.recordError.empty()) { s.recordError = kOwnerOnly; }
    if (!s.recordNotice.empty()) { s.recordNotice = kOwnerOnly; }
    if (!s.sourceError.empty()) { s.sourceError = kOwnerOnly; }
    if (!s.faultMessage.empty()) { s.faultMessage = kOwnerOnly; }
    s.soapyArgs.clear();
    s.devices.clear();
    s.sourceName = s.sourceKind;   // (a device label carries its serial number)
    s.antennas.clear();
    s.catalogue.clear();
    s.catalogueStatus.clear();
    s.catalogueError.clear();
    s.installReport.clear();
    s.installError.clear();
    for (RadioStatus::Plugin& p : s.plugins) {
        p.fileName.clear();
        if (!p.error.empty()) { p.error = kOwnerOnly; }
    }
}

// --- Static client -----------------------------------------------------------
// Served from three routes rather than one inlined blob so the page can carry a
// strict Content-Security-Policy: with the script and stylesheet at their own
// origins-relative URLs, neither 'unsafe-inline' nor 'unsafe-eval' is needed.

constexpr char kIndexHtml[] = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>FoxSDR</title>
<link rel="stylesheet" href="/app.css">
</head>
<body>

<section id="login" class="hidden">
  <div class="loginbox">
    <h1>FoxSDR</h1>
    <h2>Sign in</h2>
    <form id="loginForm">
      <label>User <input id="user" autocomplete="username" required></label>
      <label>Password <input id="pass" type="password" autocomplete="current-password" required></label>
      <button type="submit" class="primary">Sign in</button>
    </form>
    <p id="loginError" class="error"></p>
    <p id="loginHint" class="dim hidden">To listen without controlling the receiver, give a name of your own choosing and the listener password.</p>
  </div>
</section>

<div id="app" class="hidden">

  <header id="toolbar">
    <span class="brand">FoxSDR</span>
    <button id="playstop" class="primary">Start</button>
    <div id="master"><span class="cap">Master</span><span class="lampset"
      ><i class="lamp" id="lampRun"><b>RUN</b></i
      ><i class="lamp" id="lampDec"><b>DEC</b></i
      ><i class="lamp" id="lampMute"><b>MUTE</b></i
      ><i class="lamp" id="lampFail"><b>FAIL</b></i
    ></span></div>
    <div id="tuned"><span class="cap">Tuned &middot; Hertz</span>
      <div class="housing">
        <div id="freqDigits" title="scroll a digit to tune, like the desktop readout"></div>
        <span class="unit">Hz</span>
      </div>
    </div>
    <button id="listen">Listen</button>
    <button id="mute" aria-pressed="false" title="silence the radio's audio at the receiver, like the window's MUTE key">Mute</button>
    <div id="volume"><span class="cap">Volume</span>
      <div class="knobwrap">
        <div id="volKnob" class="knob" role="slider" tabindex="0"
             title="drag up or down, or scroll, to set the volume"><i></i></div>
        <input id="vol" type="range" min="0" max="1" step="0.01" class="offpanel">
      </div>
      <span id="volVal" class="val"></span></div>
    <div id="meters"><div class="meter"><span class="cap">Sample rate</span>
      <div class="dial"><i id="srNeedle"></i></div>
      <span id="srMeter" class="val"></span></div></div>
    <span class="spacer"></span>
    <span id="mutedBy" class="badge warn hidden"></span>
    <span id="remote" class="badge hidden">remote access</span>
    <span id="readonly" class="badge warn hidden"></span>
    <span id="roleBadge" class="badge hidden"></span>
    <span id="link" class="badge warn hidden">disconnected</span>
    <button id="logout" class="hidden">Sign out</button>
  </header>

  <aside id="side">
    <div id="sideGrip" title="drag to resize the control column"></div>

    <details open><summary>Source</summary><div class="sec">
      <label>Device<select id="srcSel"></select></label>
      <div class="row">
        <button id="scan">Scan for devices</button>
        <span id="srcBusy" class="dim"></span>
      </div>
      <div id="devRow" class="hidden colgap">
        <label>Antenna<select id="antenna"></select></label>
        <label>Sample rate<select id="srate">
          <option value="1000000">1 MS/s</option><option value="2000000">2 MS/s</option>
          <option value="4000000">4 MS/s</option><option value="8000000">8 MS/s</option>
        </select></label>
        <label class="check"><input id="agc" type="checkbox"> Hardware AGC</label>
      </div>
      <div id="gainRow" class="hidden colgap"></div>
      <p id="srcError" class="error"></p>
    </div></details>

    <details open><summary>Radio</summary><div class="sec">
      <div id="modes" class="modes"></div>
      <div class="row tight">
        <label class="grow">Centre (MHz)<input id="centre" type="number" step="0.000001"></label>
        <button id="tune">Tune</button>
      </div>
      <label>VFO offset <span id="vfoVal" class="val"></span><input id="vfo" type="range" min="-500" max="500" step="1"></label>
      <label>Bandwidth <span id="bwVal" class="val"></span><input id="bw" type="range" min="0" max="5" step="1"></label>
      <label>Squelch <span id="sqVal" class="val"></span><input id="sq" type="range" min="-120" max="0" step="1"></label>
      <label>De-emphasis<select id="deemph">
        <option value="0">50 us</option><option value="1">75 us</option><option value="2">off</option>
      </select></label>
      <label class="check"><input id="stereo" type="checkbox"> Stereo</label>
      <p id="ctlError" class="error"></p>
    </div></details>

    <details open><summary>Display</summary><div class="sec">
      <label>Min dB <span id="dbMinVal" class="val"></span><input id="dbMin" type="range" min="-160" max="-20" step="1"></label>
      <label>Max dB <span id="dbMaxVal" class="val"></span><input id="dbMax" type="range" min="-100" max="20" step="1"></label>
    </div></details>

    <details><summary>Audio filters</summary><div class="sec">
      <label class="check"><input id="nr" type="checkbox"> Noise reduction</label>
      <label>Strength <span id="nrVal" class="val"></span><input id="nrStrength" type="range" min="0" max="1" step="0.01"></label>
      <label class="check"><input id="notch" type="checkbox"> Notch</label>
      <label>Notch <span id="notchVal" class="val"></span><input id="notchFreq" type="range" min="10" max="8000" step="10"></label>
      <label class="check"><input id="autoNotch" type="checkbox"> Auto-notch <span id="anState" class="dim"></span></label>
    </div></details>

    <details><summary>Recorder</summary><div class="sec">
      <div class="row"><button id="recIq">Record IQ</button><button id="recAudio">Record audio</button></div>
      <div id="recInfo" class="dim"></div>
      <p id="recError" class="error"></p>
    </div></details>

    <details><summary>Bookmarks</summary><div class="sec">
      <div class="row tight">
        <label class="grow">Name<input id="bmName" placeholder="name this frequency"></label>
        <button id="bmAdd">Add</button>
      </div>
      <div id="bookmarks"></div>
    </div></details>

    <details><summary>Scanner</summary><div class="sec">
      <div class="row tight">
        <label>From (MHz)<input id="scanFrom" type="number" step="0.001"></label>
        <label>To (MHz)<input id="scanTo" type="number" step="0.001"></label>
      </div>
      <div class="row tight">
        <label class="grow">Step (kHz)<input id="scanStep" type="number" step="1"></label>
        <button id="scanToggle">Start scan</button>
        <button id="scanSkip" hidden>Skip</button>
      </div>
      <span id="scanState" class="dim"></span>
    </div></details>

    <details><summary>Plugins</summary><div class="sec">
      <div id="plugins"></div>
      <div class="row"><button id="pluginFetch">Get plugins</button><span id="catStatus" class="dim"></span></div>
      <p id="catError" class="error"></p>
      <p id="installReport" class="ok"></p>
      <div id="catalogue"></div>
    </div></details>

    <details><summary>Transmit</summary><div class="sec">
      <button id="ptt" class="ptt" disabled
              title="hold to transmit - it releases the moment you let go, and by itself if this browser stops asking">PTT</button>
      <span id="pttState" class="dim">no transmitter</span>
      <p class="dim">This transmits. An ADALM-Pluto puts out about +7 dBm - roughly five milliwatts - and whether you may radiate it on the frequency you have set is your responsibility and your country's licensing authority's, not this software's.</p>
    </div></details>

  </aside>

  <main id="main">
    <div id="scope">
      <button class="pop" id="popScope" data-view="scope"
              title="open the spectrum in its own window">&#x29c9;</button>
      <canvas id="spectrum" title="click to tune the VFO here"></canvas>
      <div id="splitScope" class="hsplit" title="drag to resize"></div>
      <canvas id="waterfall"></canvas>
    </div>
    <div id="rds" class="hidden"></div>
    <div id="splitPanels" class="hsplit hidden" title="drag to resize"></div>
    <div id="panels">
      <div id="room" class="panel hidden">
        <h3>Listeners <span id="roomCount" class="dim"></span></h3>
        <div id="roomNote" class="hidden"></div>
        <div id="chatBox" class="hidden">
          <div id="chatLog"></div>
          <form id="chatForm"><input id="chatText" maxlength="200" autocomplete="off" placeholder="say something (text only, 200 characters)">
            <button type="submit">Send</button></form>
          <p id="chatError" class="error"></p>
        </div>
        <div id="adminBox" class="hidden">
          <table id="listenerList"></table>
          <form id="noteForm"><input id="noteText" maxlength="200" autocomplete="off" placeholder="a note to show every listener">
            <button type="submit">Set note</button> <button type="button" id="noteClear">Clear</button></form>
          <div id="banList" class="dim"></div>
          <p id="adminError" class="error"></p>
        </div>
      </div>
      <div id="mapWrap" class="panel hidden">
        <h3>Map <button class="pop" data-view="map"
                        title="open the map in its own window">&#x29c9;</button></h3>
        <div id="mapRow">
          <canvas id="map"></canvas>
          <div id="trackList" title="drag the left edge to resize"></div>
        </div>
      </div>
      <div id="imagesWrap" class="panel hidden">
        <h3>Pictures <button class="pop" data-view="images"
                             title="open the pictures in their own window">&#x29c9;</button></h3>
        <div id="images"></div>
      </div>
      <div id="decodedWrap" class="panel hidden">
        <h3 id="decodedHead">Decoded <button class="pop" data-view="decoded"
                title="open the decoder output in its own window">&#x29c9;</button></h3>
        <pre id="decoded"></pre>
      </div>
    </div>
  </main>

  <footer id="status"></footer>
</div>

<script src="/app.js"></script>
</body>
</html>
)HTML";

// THE STYLE SHEET IS SPLIT ACROSS TWO LITERALS, for the same reason the client
// script below is split across eight: MSVC caps a SINGLE string literal at
// 16380 bytes, and this sheet reached 16073 of them when the whole page was
// brought onto the bench palette. Three hundred bytes of headroom is not
// headroom, it is a fuse - the next rule anybody adds here would have failed
// the build with C2026, an error that names the limit and not the file.
//
// The split point is arbitrary and chosen for readability: layout above,
// controls and everything after below. Nothing may rely on either piece being
// independently valid CSS, and they are joined once, at first request, by
// appCss().
constexpr char kAppCss1[] = R"CSS(
/* THE 1960s BENCH, from src/gui/theme.hpp - the palette the desktop window
   draws from, so this is a third view of one instrument and not a second
   product. These tokens GOVERN: a colour below that is not a var() is drift.
   Fourteen of the fifteen are theme.hpp values exactly. The fifteenth is
   --glass, which is spectrum_view.cpp's kBackground: the cool near-black green
   the three display tubes share, and the one colour on the bench with no name
   in theme.hpp (the palette's own darkest ground, kVoid, is a WARM near-black
   for brass and would put the wrong cast behind a trace). It is a literal
   there and a literal here, and both say so. */
:root { color-scheme: dark;
  /* Brass is panel, key and rail; enamel and glass are anything recessed. */
  --bg:#1f1b14; --panel:#4a4234; --edge:#6e6552; --key:#6e6552;
  --accent:#8b8069; --well:#2a251c; --glass:#050a06;
  /* Ivory letters a CONTROL; engraved ink is a caption. */
  --fg:#efe7d2; --dim:#9c9078; --faint:#7d7360;
  /* Amber is a READING, phosphor is WHAT THE RADIO HEARD, rust is TROUBLE. */
  --read:#f0a840; --read-dim:#8a5a2a; --trace:#8fd9a0;
  --fault:#b8552f; --fault-ink:#e07a4e;
  --side:310px; --bar:78px; }
* { box-sizing: border-box; }
html, body { height:100%; }
/* THE THREE FACES, from src/gui/fonts.hpp, served by this same process from
   the bytes ImGui already draws with. The roles are the desktop's, one for one:
   ui is everything a hand operates and all prose, legend is an engraved caption
   or a section plate, reading is DIGITS and very nearly nothing else - a
   monospaced face so a counter's figures stop jittering sideways as they
   change. Until these arrived the page asked for system-ui, so it carried the
   bench's palette exactly and was still lettered in whatever the visitor's
   machine happened to have. */
@font-face { font-family:"FoxSDR UI"; src:url("/font/ui.ttf") format("truetype");
             font-weight:500; font-display:swap; }
@font-face { font-family:"FoxSDR Legend"; src:url("/font/legend.ttf") format("truetype");
             font-weight:600; font-display:swap; }
@font-face { font-family:"FoxSDR Reading"; src:url("/font/reading.ttf") format("truetype");
             font-weight:400; font-display:swap; }

body { margin:0; background:var(--bg); color:var(--fg);
       /* 15px, not the desktop's 21: Saira Condensed is CONDENSED, so it buys
          back the width a larger size costs, but this layout was drawn around
          a 13px system face and every fixed height in it (--bar, --side) was
          chosen against that. Raising the face and the size together, blind,
          is how you overflow a status strip on somebody else's screen. This is
          the size that changes the lettering without moving the furniture; the
          rest of the way is a change to make with the page in front of you. */
       font:15px/1.45 Georgia, "FoxSDR UI", "Times New Roman", serif;
       overflow:hidden; }
.hidden { display:none !important; }

/* The desktop's shape: a toolbar across the top, a fixed control column down
   the left, the spectrum filling everything else, a status strip beneath. */
#app { display:grid; height:100vh;
       grid-template-columns: var(--side) 1fr;
       grid-template-rows: var(--bar) 1fr auto;
       grid-template-areas: "bar bar" "side main" "foot foot"; }

#toolbar { grid-area:bar; display:flex; align-items:center; gap:.6rem;
           padding:0 .75rem; background:var(--panel);
           border-bottom:1px solid var(--edge); }
.brand { font-family:Georgia, "FoxSDR Legend", "Times New Roman", serif;
         font-weight:600; letter-spacing:.02em; margin-right:.25rem; }
.spacer { flex:1 1 auto; }
.unit { color:var(--dim); font-size:.75rem; margin-left:-.3rem; }
label.inline { flex-direction:row; align-items:center; gap:.4rem; color:var(--dim); }
label.inline input[type=range] { width:8rem; }

#side { grid-area:side; background:var(--panel); border-right:1px solid var(--edge);
        overflow-y:auto; overflow-x:hidden; position:relative; }
/* The control column's own width handle, on its right edge. */
#sideGrip { position:sticky; top:0; float:right; width:7px; height:100vh;
            margin-bottom:-100vh; cursor:ew-resize; z-index:5; touch-action:none; }
#sideGrip:hover, #sideGrip.active { background:var(--accent); }

/* Open-in-its-own-window buttons. Small and quiet: they decorate headers, and
   the header is not about them. */
button.pop { background:transparent; border:0; color:var(--dim); font-size:.85rem;
             padding:0 .25rem; cursor:pointer; line-height:1; }
button.pop:hover { color:var(--fg); background:transparent; }
#scope { position:relative; }
#popScope { position:absolute; top:.3rem; right:.35rem; z-index:5; }

/* A pop-out window shows ONE region full-height and nothing else. The page is
   the same page - same script, same polling, same session - just dressed down
   to a single panel, which is what makes "open the map on the other monitor"
   free instead of a second application. */
body[data-view] #toolbar, body[data-view] #side, body[data-view] #status,
body[data-view] #rds, body[data-view] .hsplit, body[data-view] button.pop
  { display:none !important; }
body[data-view] #app { grid-template-columns:1fr; grid-template-rows:1fr;
                       grid-template-areas:"main"; }
body[data-view="scope"] #panels { display:none !important; }
body[data-view="map"] #scope, body[data-view="map"] #imagesWrap,
body[data-view="map"] #decodedWrap { display:none !important; }
body[data-view="images"] #scope, body[data-view="images"] #mapWrap,
body[data-view="images"] #decodedWrap { display:none !important; }
body[data-view="decoded"] #scope, body[data-view="decoded"] #mapWrap,
body[data-view="decoded"] #imagesWrap { display:none !important; }
body[data-view="map"] #panels, body[data-view="images"] #panels,
body[data-view="decoded"] #panels
  { flex:1 1 auto; max-height:none; height:auto; }
body[data-view="map"] #map { flex:1 1 auto; }
body[data-view="decoded"] #decodedWrap { display:flex; flex-direction:column;
                                         flex:1 1 auto; min-height:0; }
body[data-view="decoded"] #decoded { flex:1 1 auto; max-height:none; }
#side details { border-bottom:1px solid var(--edge); }
#side summary { cursor:pointer; padding:.5rem .75rem; font-weight:600; font-size:.85rem;
                letter-spacing:.02em; user-select:none; }
#side summary:hover { background:var(--key); }
.sec { padding:.15rem .75rem .7rem; display:flex; flex-direction:column; gap:.5rem; }
.colgap { display:flex; flex-direction:column; gap:.5rem; }

#main { grid-area:main; display:flex; flex-direction:column; min-width:0;
        min-height:0; overflow:hidden; padding:.5rem; gap:.5rem; }
/* Spectrum above waterfall, sharing the frequency axis - the pair fills
   whatever height is left, exactly as the desktop's centre panel does. */
/* min-height:0 on every one of these is load-bearing. A canvas's INTRINSIC
   size comes from its pixel buffer, and fitCanvas() sets that buffer from the
   rendered box - so with flex's default min-height:auto the two feed each
   other and the canvases grow without bound (measured: 972 px and 1360 px
   tall inside an 818 px panel). min-height:0 lets flex shrink them below
   their content size, which breaks the loop. */
#scope { flex:1 1 auto; display:flex; flex-direction:column; min-height:0; }
#spectrum { flex:0 0 42%; width:100%; min-height:0; display:block; background:var(--glass);
            border:1px solid var(--edge); border-bottom:0;
            border-radius:3px 3px 0 0; cursor:crosshair; }
#waterfall { flex:1 1 auto; width:100%; min-height:0; display:block; background:var(--glass);
             border:1px solid var(--edge); border-radius:0 0 3px 3px; }
#panels { flex:0 0 auto; max-height:42%; overflow-y:auto; display:flex;
          flex-direction:column; gap:.5rem; }
/* Drag handles between the stacked regions, the desktop's splitters. The
   handle is 7px of grab area with a short visible pill in the middle. */
.hsplit { flex:0 0 7px; cursor:ns-resize; position:relative; user-select:none; touch-action:none; }
.hsplit::after { content:''; position:absolute; left:44%; right:44%; top:2px;
                 bottom:2px; border-radius:2px; background:var(--edge); }
.hsplit:hover::after, .hsplit.active::after { background:var(--accent); }
/* Panels must not SHRINK inside their scroll area - when the area is smaller
   than the content, the right answer is the scrollbar, not squashed panels.
   The map panel alone also GROWS, so dragging the splitter up gives the extra
   height to the map rather than to a gap. */
.panel { background:var(--panel); border:1px solid var(--edge); border-radius:3px;
         padding:.5rem .6rem; flex:0 0 auto; }
#mapWrap { display:flex; flex-direction:column; flex:1 0 auto; min-height:0; }
.panel h3 { margin:0 0 .4rem; font-size:.8rem; color:var(--dim);
            text-transform:uppercase; letter-spacing:.06em; }

#status { grid-area:foot; display:flex; flex-wrap:wrap; gap:.9rem;
          padding:.35rem .75rem; background:var(--panel);
          border-top:1px solid var(--edge); font-size:.78rem; }
#status .cell { display:flex; gap:.35rem; align-items:baseline; }
#status .k { color:var(--dim); text-transform:uppercase; letter-spacing:.05em;
             font-size:.68rem; }
#status .v { color:var(--read); font-family:"FoxSDR Reading", ui-monospace, monospace;
             font-variant-numeric:tabular-nums; }
)CSS";

// The second half: type, form controls, panels and the responsive rules.
constexpr char kAppCss2[] = R"CSS(
h1 { font-size:1.1rem; margin:0 0 .5rem; }
h2 { font-size:.95rem; margin:0 0 .6rem; }
label { display:flex; flex-direction:column; gap:.15rem; color:var(--dim);
        font-size:.75rem; }
label .val { color:var(--read); font-family:"FoxSDR Reading", ui-monospace, monospace;
             font-variant-numeric:tabular-nums; }
input, select { background:var(--well); border:1px solid var(--edge); color:var(--fg);
                padding:.3rem; border-radius:3px; font:inherit; width:100%;
                accent-color:var(--read); }
input[type=range] { padding:0; }
input[type=checkbox] { width:auto; }
button { background:var(--key); color:var(--fg); border:1px solid var(--edge);
         padding:.32rem .7rem; border-radius:3px; font:inherit; cursor:pointer; }
button:hover:not(:disabled) { background:var(--accent); }
button:disabled { opacity:.5; cursor:default; }
button.primary { background:var(--accent); color:var(--bg); border-color:var(--accent);
                 font-weight:600; }
button.on { background:var(--fault); border-color:var(--fault); color:var(--fg); }
.row { display:flex; gap:.5rem; align-items:flex-end; flex-wrap:wrap; }
.row.tight { flex-wrap:nowrap; }
.grow { flex:1 1 auto; }
label.check { flex-direction:row; align-items:center; gap:.4rem; color:var(--fg);
              font-size:.8rem; }
.dim { color:var(--dim); font-size:.75rem; }
.error { color:var(--fault-ink); margin:0; font-size:.78rem; }
.ok { color:var(--trace); margin:0; font-size:.78rem; }
.badge { background:var(--fault); color:var(--fg); padding:.15rem .5rem; border-radius:3px;
         font-size:.7rem; text-transform:uppercase; letter-spacing:.06em; }
.badge.warn { background:var(--read); color:var(--bg); }

/* Frequency readout: big, tabular, one element per digit so each can be
   scrolled independently. */
#freqDigits { display:inline-flex; gap:1px; font-variant-numeric:tabular-nums;
              font-size:1.5rem; font-weight:600; letter-spacing:.01em;
              cursor:ns-resize; user-select:none; color:var(--read); }
#freqDigits span { padding:0 .04em; border-radius:2px; }
#freqDigits span.d { touch-action:none; }
#freqDigits span.d:hover { background:var(--accent); }
#freqDigits span.lead { color:var(--read-dim); }
/* THE THREE FACES (GitHub issue #1), chosen at the desk and carried here in
   the status payload. The default is the readout this page has always had -
   the amber "read" ink of the Nixie plate - so a remote whose desk never
   touched the setting is unchanged. The two others letter the SAME spans
   larger and higher-contrast, because the request was about reading the
   number, and CSS has a real blur, so the neon glow is text-shadow rather
   than the offset copies the desk has to fake. */
#freqDigits[data-style="neon"] { font-size:2.1rem; color:#d6feff;
    text-shadow:0 0 4px #00d0ff, 0 0 12px #00d0ff, 0 0 26px rgba(0,208,255,.6); }
#freqDigits[data-style="neon"] span.lead { color:rgba(214,254,255,.3);
    text-shadow:none; }
#freqDigits[data-style="plain"] { font-size:2.1rem; color:#fff; text-shadow:none; }
#freqDigits[data-style="plain"] span.lead { color:rgba(255,255,255,.32); }

.modes { display:grid; grid-template-columns:repeat(4,1fr); gap:.25rem; }
.modes button { padding:.28rem 0; font-size:.78rem; }
.modes button.on { background:var(--accent); border-color:var(--accent);
                   color:var(--bg); font-weight:600; }

#rds { flex:0 0 auto; background:var(--panel); border:1px solid var(--edge);
       border-radius:3px; padding:.4rem .6rem; display:grid; gap:.2rem;
       grid-template-columns:repeat(auto-fit,minmax(10rem,1fr)); font-size:.78rem;
       color:var(--trace); }
#rds .rt { grid-column:1/-1; font-variant-numeric:tabular-nums; }

#bookmarks { display:flex; flex-direction:column; gap:.2rem; }
.bm { display:flex; align-items:center; gap:.4rem; background:var(--well);
      border:1px solid var(--edge); border-radius:3px; padding:.25rem .4rem;
      font-size:.75rem; }
.bm .f { font-variant-numeric:tabular-nums; color:var(--dim); }
.bm .n { flex:1 1 auto; color:var(--fg); overflow:hidden; text-overflow:ellipsis;
         white-space:nowrap; }
.bm button { padding:.15rem .4rem; font-size:.72rem; }
.bm button.del, button.del { background:var(--fault); border-color:var(--fault); color:var(--fg); }

/* THE TRACK LIST SITS BESIDE THE MAP, not under it — the desktop's layout,
   and the one that makes a wide window useful instead of leaving the list
   pushed off the bottom of a short panel. */
#mapRow { display:flex; gap:.5rem; flex:1 1 auto; min-height:0; min-width:0; }

/* A FIXED flex-basis, never content-derived: the canvas's intrinsic size is
   its pixel buffer, which fitCanvas() sets from the rendered box, and letting
   the two feed each other is the runaway documented at #scope. min-width:0 is
   the same guard on the OTHER axis, and it is load-bearing now the canvas
   flexes horizontally: without it the canvas's own buffer width becomes its
   min-content width, so it can grow and never shrink. Grow soaks up whatever
   the splitter grants the panel area. */
/* touch-action:none because the pan is OURS. Without it a finger dragged
   across the map is claimed by the browser as a page scroll before a single
   pointermove reaches the page, so on a phone - which is what this UI is for -
   the map cannot be panned at all. */
#map { flex:1 1 auto; min-width:0; min-height:180px; background:var(--glass);
       border:1px solid var(--edge); border-radius:3px; touch-action:none; }
/* Beside the map, scrolling on its own, and resizable by its edge —
   resize:horizontal puts the browser's own grab handle on it, so the split
   between map and list needs no splitter of its own. width (not flex-basis)
   because that is what the resize handle writes. */
#trackList { display:flex; flex-direction:column; gap:.15rem;
             flex:0 0 auto; width:23rem; min-width:12rem; max-width:60%;
             overflow:auto; resize:horizontal; }
/* Narrow windows (a phone held upright) have no room for two columns, so the
   list goes back under the map and the map keeps a usable height. */
@media (max-width: 900px) {
  #mapRow { flex-direction:column; }
  #trackList { width:auto; max-width:none; height:11rem; resize:vertical; }
}
.tr { display:flex; flex-wrap:wrap; gap:.15rem .5rem; background:var(--well);
      border:1px solid var(--edge); border-radius:3px; padding:.2rem .45rem;
      font-size:.75rem; cursor:pointer; }
.tr.sel { border-color:var(--accent); background:var(--panel); }
/* Followed: the map re-centres on this one every poll, so it gets a stronger
   mark than a selection — a persistent state deserves to look persistent. */
.tr.fol { border-color:var(--trace); }
.tr.fol .id::before { content:'\25c9\00a0'; color:var(--trace); }
.tr .ac { flex:1 1 100%; color:var(--dim); font-size:.72rem; }
.tr .id { font-variant-numeric:tabular-nums; color:var(--dim); min-width:5.5rem; }
.tr .pos { margin-left:auto; color:var(--dim); font-variant-numeric:tabular-nums; }

#images { display:flex; flex-wrap:wrap; gap:.6rem; }
.img { background:var(--well); border:1px solid var(--edge); border-radius:3px; padding:.35rem; }
.img img { display:block; max-width:100%; image-rendering:pixelated; background:var(--glass); }
/* The stand-in for a decoder slot that has produced no pixels. Dashed, and
   plainly empty, because the one thing it must not resemble is a picture. */
.img .none { display:flex; align-items:center; justify-content:center;
             width:10rem; height:6.5rem; background:var(--glass);
             border:1px dashed var(--edge); color:var(--dim); font-size:.72rem; }
.img .cap { color:var(--dim); font-size:.72rem; margin-top:.2rem; }

#decoded { background:var(--glass); color:var(--trace);
           border:1px solid var(--edge); border-radius:3px;
           padding:.45rem; height:14rem; max-height:none; overflow:auto;
           font-size:.76rem; white-space:pre-wrap; word-break:break-word;
           margin:0; resize:vertical; }

#plugins { display:flex; flex-direction:column; gap:.25rem; }
.pl { background:var(--well); border:1px solid var(--edge); border-radius:3px;
      padding:.3rem .45rem; font-size:.78rem; }
.pl.bad { border-color:var(--fault); }
.pl .meta, .cat .meta { color:var(--faint); font-size:.72rem; }
.pl button { margin-top:.25rem; padding:.15rem .45rem; font-size:.72rem; }
.pl button.preset { display:block; width:100%; text-align:left;
                    background:var(--well); border-color:var(--edge); color:var(--fg); }
.pl button.preset:hover { background:var(--key); }
#catalogue { display:flex; flex-direction:column; gap:.3rem; }
.cat { background:var(--well); border:1px solid var(--edge); border-radius:3px; padding:.4rem .5rem; }
.cat .hd { display:flex; gap:.4rem; align-items:baseline; flex-wrap:wrap; }
.cat .hd .nm { font-weight:600; font-size:.8rem; }
.cat .notice { background:var(--well); border:1px solid var(--read-dim); color:var(--read);
               border-radius:3px; padding:.3rem .45rem; margin:.3rem 0; font-size:.75rem; }
.cat button { margin-top:.3rem; padding:.18rem .5rem; font-size:.75rem; }

#login { display:grid; place-items:center; height:100vh; }
.loginbox { background:var(--panel); border:1px solid var(--edge); border-radius:4px;
            padding:1.5rem; width:min(22rem,90vw); }
.loginbox form { display:flex; flex-direction:column; gap:.6rem; }

/* Narrow screens - a phone gets the spectrum first and the controls below it,
   because on a phone the picture is the point and the panel is a menu. */
@media (max-width: 820px) {
  body { overflow:auto; }
  #app { height:auto; grid-template-columns:1fr;
         grid-template-rows:auto auto auto auto;
         grid-template-areas:"bar" "main" "side" "foot"; }
  #side { border-right:0; border-top:1px solid var(--edge); overflow:visible; }
  #main { height:auto; overflow:visible; }
  #scope { min-height:300px; }
  #panels { max-height:none; overflow:visible; }
  #toolbar { flex-wrap:wrap; height:auto; padding:.4rem .75rem; }
  #freqDigits { font-size:1.2rem; }
  label.inline input[type=range] { width:6rem; }
}
)CSS";

// Third literal for the same reason there is a second: MSVC caps a single
// string literal at 16380 bytes (C2026), and the bench chrome and its
// instruments took kAppCss2 past it. The split is a compiler limit, not a
// grouping - appCss() joins all three and the browser sees one sheet.
constexpr char kAppCss3[] = R"CSS(
/* ============================================================================
   THE BENCH ITSELF, ported from the desktop's chrome.
   Everything above this point styles CONTROLS. This styles the INSTRUMENT they
   are mounted in: a milled panel screwed into a dark case, with the displays
   sunk into it behind bezels. The palette was already exact; what was missing
   was that the page had no depth - a flat form in the right colours reads as a
   web page wearing a costume, which is precisely the complaint.
   ========================================================================= */

:root { --ground:#100d08; --screwhead:#6a6252; --screwslot:#2a251c; }

/* The case the panel is screwed into. */
html, body { background:var(--ground); }
body { padding:9px; box-sizing:border-box; }

/* The panel: brass, milled, lit from above, with four screws holding it down.
   The screws are background layers rather than elements so no markup changes
   and nothing can catch a pointer. */
#app { height:calc(100vh - 18px); border-radius:13px;
       border:1px solid #241f17;
       background:
         radial-gradient(circle at 15px 15px, var(--screwslot) 0 1.5px, var(--screwhead) 1.6px 4.2px, transparent 4.6px),
         radial-gradient(circle at calc(100% - 15px) 15px, var(--screwslot) 0 1.5px, var(--screwhead) 1.6px 4.2px, transparent 4.6px),
         radial-gradient(circle at 15px calc(100% - 15px), var(--screwslot) 0 1.5px, var(--screwhead) 1.6px 4.2px, transparent 4.6px),
         radial-gradient(circle at calc(100% - 15px) calc(100% - 15px), var(--screwslot) 0 1.5px, var(--screwhead) 1.6px 4.2px, transparent 4.6px),
         linear-gradient(180deg, #574e3d 0, #4a4234 46%, #403829 100%);
       box-shadow: inset 0 1px 0 rgba(255,241,208,.13),
                   inset 0 -1px 0 rgba(0,0,0,.45),
                   0 12px 34px rgba(0,0,0,.6);
       overflow:hidden; }

/* The header is part of the panel, parted from it by a scribed line rather
   than by a block of different colour. */
#toolbar { background:transparent; border-bottom:1px solid rgba(0,0,0,.42);
           box-shadow:0 1px 0 rgba(255,241,208,.07); }

/* The control column likewise: a scribed edge, not a slab. */
#side { background:transparent; border-right:1px solid rgba(0,0,0,.42);
        box-shadow:1px 0 0 rgba(255,241,208,.06); }

/* ENGRAVED SECTION PLATES. The desktop letters these small, wide and dim -
   they are cut into the panel, not printed on it, so they take the engraved
   ink colour and a highlight below the stroke. */
#side > details > summary {
    font-family:Georgia, "FoxSDR Legend", "Times New Roman", serif;
    font-size:.72rem; letter-spacing:.16em; text-transform:uppercase;
    color:var(--faint); text-shadow:0 1px 0 rgba(255,241,208,.06);
    border-bottom:1px solid rgba(0,0,0,.3); }

/* THE DISPLAYS, SUNK IN. A tube sits behind a bezel with the panel edge
   catching the light at the top and the glass falling away into shadow. */
#spectrum, #scope, canvas.wf, #panels canvas, #map {
    border-radius:5px;
    box-shadow: inset 0 0 0 1px #241f17,
                inset 0 2px 7px rgba(0,0,0,.75),
                0 1px 0 rgba(255,241,208,.08); }

/* THE MAKER'S PLATE. The desktop wears one; this is the same idea, riveted to
   the foot of the panel where the status strip already runs. */
#status { position:relative; }
#status::after {
    content:"TYPE 71 \00B7 MK II";
    position:absolute; right:.6rem; top:50%; transform:translateY(-50%);
    font-family:Georgia, "FoxSDR Legend", "Times New Roman", serif;
    font-size:.66rem; letter-spacing:.18em; color:var(--faint);
    border:1px solid rgba(0,0,0,.4); border-radius:3px;
    padding:.1rem .45rem;
    background:linear-gradient(180deg, rgba(255,241,208,.05), rgba(0,0,0,.12));
    text-shadow:0 1px 0 rgba(255,241,208,.06); }

/* ---- THE HEADER INSTRUMENTS ---------------------------------------------
   A bench header is not a row of web controls. It is a STOP button you could
   hit with the heel of your hand, a cluster of lamps that says what the thing
   is doing, and a counter sunk into the panel behind glass. Each of these is
   captioned in the engraved face, because on the desktop every instrument is
   labelled on the metal above it. */

#toolbar { gap:1.1rem; padding:0 1rem; }

/* Every caption on the panel: small, wide, engraved, and sitting ON the brass
   rather than in a box. */
#toolbar .cap {
    display:block; font-family:Georgia, "FoxSDR Legend", "Times New Roman", serif;
    font-size:.62rem; letter-spacing:.19em; text-transform:uppercase;
    color:var(--faint); text-align:center; margin-bottom:.22rem;
    text-shadow:0 1px 0 rgba(255,241,208,.07); }

/* THE STOP BUTTON. Domed, lacquered, and lit from the upper left the way a
   real one is - the highlight is off-centre because a sphere's is. */
#toolbar #playstop.primary {
    width:56px; height:56px; border-radius:50%; padding:0;
    font-family:Georgia, "FoxSDR Legend", "Times New Roman", serif;
    font-size:.72rem; letter-spacing:.12em; color:#2a1109;
    border:1px solid #35170c;
    background:
      radial-gradient(circle at 36% 30%, rgba(255,225,200,.62) 0 12%, rgba(255,170,130,.20) 26%, transparent 52%),
      radial-gradient(circle at 50% 118%, rgba(0,0,0,.5) 0 40%, transparent 70%),
      linear-gradient(180deg, #e2643a 0, #c4472a 52%, #9c3320 100%);
    box-shadow: inset 0 1px 0 rgba(255,220,190,.5),
                inset 0 -3px 6px rgba(0,0,0,.42),
                0 3px 0 #4a1c10, 0 6px 12px rgba(0,0,0,.55);
    text-shadow:0 1px 0 rgba(255,210,180,.45); }
#toolbar #playstop.primary:active {
    box-shadow: inset 0 2px 7px rgba(0,0,0,.55), 0 1px 0 #4a1c10;
    transform:translateY(2px); }

/* THE MASTER LAMP CLUSTER. Dark glass until it is lit; a lit lamp glows onto
   the panel around it, which is the whole reason to draw a lamp rather than a
   coloured square. */
#master .lampset { display:flex; gap:.62rem; }
#master .lamp { display:flex; flex-direction:column; align-items:center; gap:.18rem;
                font-style:normal; }
#master .lamp::before {
    content:""; width:11px; height:11px; border-radius:50%;
    background:radial-gradient(circle at 38% 32%, #3a3428 0 30%, #1b1810 75%);
    box-shadow: inset 0 1px 1px rgba(0,0,0,.7), 0 1px 0 rgba(255,241,208,.09); }
#master .lamp b { font-family:Georgia, "FoxSDR Legend", "Times New Roman", serif;
                  font-weight:600; font-size:.54rem; letter-spacing:.1em;
                  color:var(--faint); }
#master .lamp.on::before { background:radial-gradient(circle at 38% 32%, #d6ffe0 0 22%, var(--trace) 55%, #2f5f38 100%);
                           box-shadow:0 0 7px rgba(143,217,160,.75), inset 0 1px 1px rgba(255,255,255,.35); }
#master .lamp.on b { color:var(--trace); }
#master .lamp.warn::before { background:radial-gradient(circle at 38% 32%, #ffe6b8 0 22%, var(--read) 55%, #7a4a1c 100%);
                             box-shadow:0 0 7px rgba(240,168,64,.7), inset 0 1px 1px rgba(255,255,255,.35); }
#master .lamp.warn b { color:var(--read); }
#master .lamp.bad::before { background:radial-gradient(circle at 38% 32%, #ffcdb8 0 22%, var(--fault-ink) 55%, #5e2513 100%);
                            box-shadow:0 0 8px rgba(224,122,78,.8), inset 0 1px 1px rgba(255,255,255,.3); }
#master .lamp.bad b { color:var(--fault-ink); }

/* THE COUNTER. Digits on glass, each in its own milled cell, the whole thing
   sunk into the panel. The commas sit between the cells on the brass, not in
   them, exactly as they do on a real counter. */
#tuned .housing { display:flex; align-items:center; gap:.42rem;
                  padding:.3rem .5rem; border-radius:5px;
                  background:linear-gradient(180deg, #0a0d09 0, #0d120e 100%);
                  box-shadow: inset 0 0 0 1px #241f17,
                              inset 0 2px 8px rgba(0,0,0,.8),
                              0 1px 0 rgba(255,241,208,.09); }
#freqDigits { font-size:1.45rem; gap:3px; }
#freqDigits span.d {
    min-width:1.05ch; padding:.05rem .16rem; border-radius:2px; text-align:center;
    background:linear-gradient(180deg, #1a1b14 0, #101309 100%);
    box-shadow: inset 0 1px 2px rgba(0,0,0,.8), 0 1px 0 rgba(255,241,208,.05);
    text-shadow:0 0 7px rgba(240,168,64,.5); }
#freqDigits span.d:hover { background:linear-gradient(180deg,#2b2a1c 0,#1d1c12 100%); }
#tuned .unit { margin-left:.1rem; font-size:.62rem; letter-spacing:.12em;
               text-transform:uppercase; color:var(--faint); }

/* ---- KNOB AND METER ------------------------------------------------------
   The two instruments a bench header has that a web page never does. Both are
   built from the range input and the status the page already had; the input is
   moved off-panel rather than removed, so every keyboard and assistive path it
   carried still works and the knob is the visual on top of it. */

.offpanel { position:absolute; width:1px; height:1px; margin:-1px;
            clip-path:inset(50%); overflow:hidden; }

#volume { display:flex; flex-direction:column; align-items:center; }
#volume .knobwrap { position:relative; }
#volume .val { font-family:"FoxSDR Reading", ui-monospace, monospace;
               font-size:.62rem; color:var(--read); margin-top:.12rem; }

/* Turned aluminium: a milled edge, a domed face, a lit top-left, and a pointer
   scribed into it. --turn is degrees, set from the input's value. */
.knob { --turn:0deg; width:40px; height:40px; border-radius:50%; cursor:ns-resize;
        background:
          radial-gradient(circle at 36% 30%, rgba(255,241,208,.30) 0 16%, transparent 46%),
          conic-gradient(from 0deg, #554c3b, #6e6552 12%, #4a4234 26%, #6e6552 40%,
                         #514835 54%, #6e6552 68%, #47402f 84%, #554c3b 100%);
        box-shadow: inset 0 0 0 1px #241f17, inset 0 -2px 5px rgba(0,0,0,.5),
                    0 2px 5px rgba(0,0,0,.5), 0 1px 0 rgba(255,241,208,.1);
        position:relative; }
.knob::after { content:""; position:absolute; inset:7px; border-radius:50%;
               background:radial-gradient(circle at 38% 30%, #4f4736 0, #3a3327 70%);
               box-shadow:inset 0 1px 0 rgba(255,241,208,.12); }
.knob i { position:absolute; left:50%; top:5px; width:2px; height:12px;
          margin-left:-1px; border-radius:1px; background:var(--ivory,#efe7d2);
          box-shadow:0 0 4px rgba(239,231,210,.5); z-index:1;
          transform-origin:50% 15px; transform:rotate(var(--turn)); }
.knob:focus-visible { outline:1px solid var(--accent); outline-offset:3px; }

/* The meter: a cream dial in a bezel, a red needle, a scale scribed across it.
   Cream and red because that is what the bench uses and they are the only two
   colours on it that are not brass, enamel or phosphor. */
#meters { display:flex; gap:.8rem; margin-left:auto; }
.meter { display:flex; flex-direction:column; align-items:center; }
.meter .val { font-family:"FoxSDR Reading", ui-monospace, monospace;
              font-size:.6rem; color:var(--faint); margin-top:.1rem; }
.dial { --sweep:0deg; position:relative; width:62px; height:32px; overflow:hidden;
        border-radius:5px 5px 2px 2px;
        background:
          repeating-conic-gradient(from 202deg at 50% 100%,
            rgba(60,50,35,.55) 0 .7deg, transparent .7deg 13deg),
          linear-gradient(180deg, #efe7d2 0, #d8cfb4 100%);
        box-shadow: inset 0 0 0 1px #241f17, inset 0 2px 5px rgba(0,0,0,.28),
                    0 1px 0 rgba(255,241,208,.1); }
.dial i { position:absolute; left:50%; bottom:2px; width:1.5px; height:24px;
          margin-left:-.75px; background:linear-gradient(180deg,#b8552f,#7d2f18);
          transform-origin:50% 100%; transform:rotate(var(--sweep));
          transition:transform .35s ease-out; }
.dial::after { content:""; position:absolute; left:50%; bottom:-3px; width:7px;
               height:7px; margin-left:-3.5px; border-radius:50%;
               background:#3b3529; box-shadow:0 0 0 1px rgba(0,0,0,.4); }

/* THE TRANSMIT KEY. Big, because it is held rather than clicked and because a
   key you can miss under a thumb is a key that stays down when you meant to
   let go. touch-action:none for the same reason the map has it: without it the
   browser claims the press as a page scroll and the pointerdown never
   arrives, which on a phone is a key that does nothing at all. user-select
   stops a long press selecting the word instead of keying. */
.ptt { width:100%; padding:.9rem 0; font-size:1rem; font-weight:600;
       letter-spacing:.08em; touch-action:none; user-select:none;
       -webkit-user-select:none; }
.ptt.on { background:var(--fault); border-color:var(--fault); color:var(--fg);
          box-shadow:0 0 10px rgba(0,0,0,.45) inset; }

/* THE ROOM (feat/web-secure): a listener sees the page without the controls, and the owner sees who is listening. */
body.listener #side, body.listener #playstop, body.listener #mute, body.listener #volume, body.listener #master
  { display:none !important; }
body.listener #app { grid-template-columns:1fr; grid-template-rows:var(--bar) 1fr auto;
                     grid-template-areas:"bar" "main" "foot"; }
body.listener.notune #freqDigits, body.listener.notune #spectrum, body.listener.notune #waterfall { pointer-events:none; }
#room { display:block; }
#roomNote { background:var(--read); color:var(--bg); padding:.3rem .5rem; border-radius:3px; margin:.25rem 0; }
#chatLog { max-height:9rem; overflow-y:auto; font-size:.85rem; margin:.25rem 0; }
#chatLog div { padding:.05rem 0; }
#chatLog b { color:var(--accent); font-weight:600; margin-right:.35rem; }
#chatForm, #noteForm { display:flex; gap:.35rem; margin:.25rem 0; }
#chatForm input, #noteForm input { flex:1 1 auto; min-width:0; }
#listenerList { width:100%; border-collapse:collapse; font-size:.85rem; }
#listenerList td { padding:.1rem .35rem; border-top:1px solid var(--edge); }
#listenerList button, #banList button { padding:0 .4rem; }
/* A FINGER IS NOT A MOUSE: where the primary pointer is coarse, every key, field and divider gets a target of at least 44 px (Apple's and Material's own minimum is 44 and 48), the dividers
   a wider grab area with the same pill in the middle, and a double tap on a key is not a zoom. The mouse's layout above is untouched. */
@media (pointer: coarse) {
  button, select, input[type=text], input[type=password], input[type=number], input:not([type]) { min-height:44px; }
  button { min-width:44px; touch-action:manipulation; }
  #side summary { min-height:44px; display:flex; align-items:center; }
  .hsplit { flex-basis:24px; }
  .hsplit::after { top:10px; bottom:10px; left:38%; right:38%; }
  #sideGrip { width:18px; }
  #freqDigits span.d { min-width:1.2em; text-align:center; padding:.2em 0; }
}
)CSS";

// The joined style sheet, built once on first use - the pieces are
// compile-time constants, so there is nothing to invalidate.
const std::string& appCss() {
    static const std::string joined = std::string(kAppCss1) + kAppCss2 + kAppCss3;
    return joined;
}

// THE CLIENT SCRIPT IS SPLIT ACROSS SEVERAL LITERALS because MSVC caps a single
// string literal at 16380 bytes and this one outgrew it. The split points are
// arbitrary — chosen at section boundaries for readability — and the pieces are
// joined once, at first request, by appJs() below. Nothing may rely on a piece
// being independently valid JavaScript.
constexpr char kAppJs1[] = R"JS(
'use strict';
const $ = (id) => document.getElementById(id);
let seq = 0, timer = null;

function showError(msg) { $('loginError').textContent = msg || ''; }

// EVERY network call goes through here or through control()/startListening(),
// and every one of them catches. The receiver is an application the user can
// close, so "the server went away" is an ORDINARY state of this page, not an
// exceptional one: without the catch, fetch rejects and — because the pollers
// run from setInterval, which does not await anything — each failure became an
// unhandled promise rejection, four a second, for as long as the tab stayed
// open. The page now simply shows "disconnected" and keeps trying, so it
// recovers by itself when the application comes back.
function setLinkUp(up) {
  const el = $('link');
  if (el) el.classList.toggle('hidden', up);
}

// EVERY POLL IS TIMED OUT, and that is not belt-and-braces. fetch() has no
// timeout of its own: when the application goes away mid-request - which it
// does on every upgrade, and which the receiver being an app the user can
// close makes ordinary - the browser can leave the promise pending
// indefinitely. A poller that awaits it while holding a "one at a time" guard
// then never runs again, so the spectrum and waterfall freeze for good while
// the status poll keeps updating and the page still looks connected. Measured
// responses here are 2-5 ms, so four seconds is far beyond any real answer and
// still recovers quickly.
const POLL_TIMEOUT_MS = 4000;
async function getJson(url) {
  const ac = new AbortController();
  const timer = setTimeout(() => ac.abort(), POLL_TIMEOUT_MS);
  try {
    const r = await fetch(url, { credentials: 'same-origin', signal: ac.signal });
    if (r.status === 401) { stopPolling(); await refreshSession(); return null; }
    setLinkUp(true);
    if (!r.ok) return null;
    return await r.json();
  } catch (e) {
    setLinkUp(false);
    return null;
  } finally {
    clearTimeout(timer);
  }
}

function fmtHz(hz) {
  if (!isFinite(hz)) return '-';
  if (Math.abs(hz) >= 1e6) return (hz / 1e6).toFixed(4) + ' MHz';
  if (Math.abs(hz) >= 1e3) return (hz / 1e3).toFixed(2) + ' kHz';
  return hz.toFixed(0) + ' Hz';
}

// R5 (security review 2): text that came from the air (RDS names and radio text), from a radio driver (gain stage and device names), from a decoder (a track's id and
// label) or from the catalogue (a plugin's name, version and licence) is HTML-escaped before it goes into markup. (Fields set with textContent need none.)
function esc(x) {
  return String(x === null || x === undefined ? '' : x)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

function cell(k, v) {
  return '<div class="cell"><span class="k">' + esc(k) + '</span><span class="v">' + esc(v) + '</span></div>';
}

)JS";

constexpr char kAppJs2[] = R"JS(
// --- Controls ---------------------------------------------------------------
// The wire vocabulary, which the server validates against dsp::modeFromName —
// so a name that drifts out of step here comes back as an explicit 400 rather
// than a button that quietly does nothing.
const MODES = ['NFM', 'WFM', 'AM', 'DSB', 'USB', 'LSB', 'CW', 'RAW'];
// The bandwidth slider steps through the same presets the desktop panel offers,
// widest first, so the two surfaces expose the same choices.
const BWS = [200000, 150000, 12500, 10000, 6000, 3000];
let currentMode = '';

async function control(patch) {
  $('ctlError').textContent = '';
  let r;
  try {
    r = await fetch('/api/control', {
      method: 'POST',
      credentials: 'same-origin',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(patch),
    });
  } catch (e) {
    setLinkUp(false);
    $('ctlError').textContent = 'Not connected to the receiver.';
    return false;
  }
  setLinkUp(true);
  if (r.status === 401) { stopPolling(); await refreshSession(); return false; }
  if (!r.ok) {
    let msg = 'Rejected.';
    try { const j = await r.json(); if (j && j.error) msg = j.error; } catch (_) {}
    $('ctlError').textContent = msg;
    return false;
  }
  // Accepted, not applied: the radio moves on the application's next frame and
  // the change shows up through the ordinary status poll. Nudging it here keeps
  // the page feeling immediate without pretending we know the outcome.
  setTimeout(pollStatus, 120);
  return true;
}

function buildModes() {
  const box = $('modes');
  if (box.childElementCount) return;
  MODES.forEach((m) => {
    const b = document.createElement('button');
    b.textContent = m;
    b.dataset.mode = m;
    b.addEventListener('click', () => control({ mode: m }));
    box.appendChild(b);
  });
}

// Only write a control the user is not currently holding: pushing a slider back
// under the thumb mid-drag is the classic remote-UI bug.
function syncControl(el, value) {
  if (document.activeElement === el) return;
  el.value = value;
}

// The device list, the open device's ports and gains, and whichever of them
// the receiver currently holds. Rebuilt only when the underlying list CHANGES,
// so a dropdown the user has open is not torn down under them four times a
// second.
let lastDevKey = '', lastAntKey = '', lastGainKey = '';

// IS THIS SOURCE KIND A RADIO? One list, because the answer is asked twice
// below and the list has grown from one entry to nine - a page that knew
// about eight of them would hide the gain and antenna rows for whichever it
// had missed, and nothing would say why.
const RADIO_KINDS = ['soapy', 'rtlsdr', 'hackrf', 'airspy', 'airspyhf',
                     'sdrplay', 'mirisdr', 'rx888', 'pluto', 'hydrasdr', 'rtltcp'];
function isRadioKind(k) { return RADIO_KINDS.indexOf(k) >= 0; }

// HOW A GAIN IS LETTERED, and it is the desktop's own rule
// (gui::formatGainValue): "30 dB" for a real gain, a bare "7" for a stage
// the radio counts in register steps. One function, because the value is
// written in two places - while a slider is being dragged, and from each
// poll - and a page where those two disagreed would change units as soon as
// the user let go.
function gainText(v, unit) { return unit === 'step' ? String(v) : (v + ' dB'); }

function reflectSource(s) {
  $('srcBusy').textContent = s.sourceBusy ? 'working...' : '';
  $('scan').disabled = s.sourceBusy;
  $('srcError').textContent = s.sourceError || '';

  const devKey = s.devices.map(d => (d.kind || 'soapy') + ':' + d.args).join('~') +
                 '#' + s.sourceKind + '#' + s.soapyArgs;
  if (devKey !== lastDevKey) {
    lastDevKey = devKey;
    const sel = $('srcSel');
    sel.innerHTML = '';
    const gen = document.createElement('option');
    gen.value = ''; gen.textContent = 'Signal generator';
    sel.appendChild(gen);
    s.devices.forEach((d) => {
      const o = document.createElement('option');
      // KIND AND ARGS TOGETHER as the option's value. A native RTL-SDR row
      // and the SoapySDR row for the same dongle can both carry
      // "serial=00000001", so the args alone no longer say which driver the
      // browser is asking for. The separator is a character neither grammar
      // uses; the handler splits on the FIRST one.
      o.value = (d.kind || 'soapy') + '|' + d.args;
      o.textContent = d.label + (d.kind && d.kind !== 'soapy' ? ' (native)' : '');
      sel.appendChild(o);
    });
    // An IQ file may be OPEN (restored from the config, or chosen in the
    // desktop window); it simply cannot be chosen from here. Showing it keeps
    // the readout honest rather than implying the generator is running.
    if (s.sourceKind === 'file') {
      const o = document.createElement('option');
      o.value = '__file__'; o.textContent = 'IQ file (choose in the app)';
      o.disabled = true;
      sel.appendChild(o);
      sel.value = '__file__';
    } else if (s.sourceKind === 'soundcard') {
      // The same for a sound card: shown as what is running, chosen only in
      // the desktop window (its device list lives there).
      const o = document.createElement('option');
      o.value = '__soundcard__'; o.textContent = (s.sourceName || 'Sound card') + ' (choose in the app)';
      o.disabled = true;
      sel.appendChild(o);
      sel.value = '__soundcard__';
    } else {
      sel.value = isRadioKind(s.sourceKind) ? (s.sourceKind + '|' + s.soapyArgs) : '';
    }
  }

  const isDevice = isRadioKind(s.sourceKind);
  $('devRow').classList.toggle('hidden', !isDevice);
  $('gainRow').classList.toggle('hidden', !isDevice);
  if (!isDevice) return;

  const antKey = s.antennas.join('|') + '#' + s.antenna;
  if (antKey !== lastAntKey) {
    lastAntKey = antKey;
    const a = $('antenna');
    a.innerHTML = '';
    s.antennas.forEach((n) => {
      const o = document.createElement('option');
      o.value = n; o.textContent = n;
      a.appendChild(o);
    });
    a.value = s.antenna;
  }
  syncControl($('srate'), String(Math.round(s.sampleRateHz)));
  $('agc').disabled = !s.agcSupported;
  if (document.activeElement !== $('agc')) $('agc').checked = s.agc;

  // A GAIN'S NUMBER IS NOT ALWAYS DECIBELS. The native Airspy R2/Mini's five
  // are the R820T's register steps and libairspy's table indices, so this
  // row said "LNA 7 dB" for step 7 until 0.92.0 - the desktop's own
  // gui::formatGainValue, in the browser. An older status with no unit field
  // is decibels, which is what it always was.
  const gainKey = s.gains.map(g => g.name + ':' + (g.unit || 'dB')).join('|');
  if (gainKey !== lastGainKey) {
    lastGainKey = gainKey;
    const row = $('gainRow');
    row.innerHTML = '';
    s.gains.forEach((g) => {
      const label = document.createElement('label');
      label.innerHTML = esc(g.name) + ' <span class="gv"></span>';
      const inp = document.createElement('input');
      inp.type = 'range'; inp.min = '0'; inp.max = '76'; inp.step = '1';
      inp.dataset.gain = g.name;
      inp.dataset.unit = g.unit || 'dB';
      inp.addEventListener('input', () => {
        label.querySelector('.gv').textContent = gainText(inp.value, inp.dataset.unit);
      });
      inp.addEventListener('change', () => {
        control({ gainName: g.name, gainDb: parseFloat(inp.value) });
      });
      label.appendChild(inp);
      row.appendChild(label);
    });
  }
  s.gains.forEach((g) => {
    const inp = document.querySelector('#gainRow input[data-gain="' + g.name + '"]');
    if (!inp) return;
    syncControl(inp, Math.round(g.db));
    const gv = inp.parentElement.querySelector('.gv');
    if (gv) gv.textContent = gainText(g.db.toFixed(0), g.unit || 'dB');
  });
}

)JS";

// The map itself. Split from kAppJs2: MSVC caps a string literal at 16380
// bytes and the tile + icon work pushed the section over it.
constexpr char kAppJs2t[] = R"JS(
// EQUIRECTANGULAR, matching the desktop's default projection. Mercator would
// misplace polar orbits, and this one inverts cheaply — which is what a
// click-to-centre would need later.
const TRACK_COLOURS = { 1: '#ff5a4a', 2: '#4fd08a', 3: '#4fb0ff', 4: '#ffd24f' };

function reflectTracks(s) {
  mapStatus = s;   // so a drag can redraw between polls
  const bm = s.basemap || { active: false };
  const has = s.tracks.length > 0;
  $('mapWrap').classList.toggle('hidden', !has);
  if (!has) { mapHits = []; mapProj = null; return; }
  // A selection whose track has gone is over, not remembered.
  if (selectedTrackId && !s.tracks.some((t) => t.id === selectedTrackId)) {
    selectedTrackId = '';
  }

  const c = $('map');
  fitCanvas(c);
  const ctx = c.getContext('2d');
  const w = c.width, h = c.height;
  ctx.clearRect(0, 0, w, h);

  // Fit the view to what is actually being heard, with a margin, so a single
  // aircraft is not a dot in the middle of an empty world map — UNLESS the
  // user has taken the view with a drag or the wheel, in which case it is
  // theirs until a double-click hands it back.
  if (!mapView.user) {
    let minLat = 90, maxLat = -90, minLon = 180, maxLon = -180;
    s.tracks.forEach((t) => {
      minLat = Math.min(minLat, t.latDeg); maxLat = Math.max(maxLat, t.latDeg);
      minLon = Math.min(minLon, t.lonDeg); maxLon = Math.max(maxLon, t.lonDeg);
    });
    const padLat = Math.max(0.5, (maxLat - minLat) * 0.25);
    const padLon = Math.max(0.5, (maxLon - minLon) * 0.25);
    minLat -= padLat; maxLat += padLat; minLon -= padLon; maxLon += padLon;
    mapView.centreLat = (minLat + maxLat) / 2;
    mapView.centreLon = (minLon + maxLon) / 2;
    // The span that shows both extents, in whichever vertical scale is about
    // to draw the frame.
    const needVert = bm.active ? (mercYn(minLat) - mercYn(maxLat)) * 360 * (w / h)
                               : (maxLat - minLat) * (w / h);
    mapView.lonSpan = Math.min(360, Math.max(0.2, maxLon - minLon, needVert));
  }
  // FOLLOW, before the projection is set up so the whole frame uses the new
  // centre — a followed target that only re-centred on the next poll would
  // visibly lag its own marker. A followed track that stops being reported
  // releases the follow rather than pinning the map to a ghost.
  if (followTrackId) {
    const f = s.tracks.find((t) => t.id === followTrackId);
    if (f) {
      mapView.user = true;
      mapView.centreLat = f.latDeg;
      mapView.centreLon = f.lonDeg;
    } else {
      followTrackId = '';
    }
  }
  const centreLat = mapView.centreLat, centreLon = mapView.centreLon;
  const lonSpan = mapView.lonSpan;
  const wrapLon = (lon) => {
    let dx = lon - centreLon;
    if (dx > 180) dx -= 360;
    if (dx < -180) dx += 360;
    return dx;
  };

  // WEB MERCATOR while the application has a basemap plugin supplying tiles —
  // tiles are Mercator by construction, exactly as on the desktop map — and
  // centre-plus-span equirectangular otherwise.
  let xOf, yOf, haveTiles = false;
  if (bm.active) {
    const pixPerWorld = w * 360 / lonSpan;
    const cy = mercYn(centreLat);
    xOf = (lon) => wrapLon(lon) / lonSpan * w + w / 2;
    yOf = (lat) => (mercYn(lat) - cy) * pixPerWorld + h / 2;
    mapProj = { merc: true, w: w, h: h, lonSpan: lonSpan, pixPerWorld: pixPerWorld };
    haveTiles = drawMapTiles(ctx, w, h, { lonSpan, centreLon, cy, xOf }, bm);
    pruneTiles();
  } else {
    const latSpan = lonSpan * h / w;
    xOf = (lon) => wrapLon(lon) / lonSpan * w + w / 2;
    yOf = (lat) => (centreLat - lat) / latSpan * h + h / 2;
    mapProj = { merc: false, w: w, h: h, lonSpan: lonSpan, latSpan: latSpan };
  }

  ctx.font = '11px system-ui, sans-serif';
  if (!bm.active) {
    // A graticule, so the picture has a scale rather than being floating
    // dots. Not drawn over tiles: the imagery is its own reference.
    const latSpan = lonSpan * h / w;
    ctx.strokeStyle = '#3b3529'; ctx.lineWidth = 1;
    for (let i = 0; i <= 4; i++) {
      const y = (i / 4) * h, x = (i / 4) * w;
      ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(w, y); ctx.stroke();
      ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, h); ctx.stroke();
    }
    ctx.fillStyle = '#7d7360';
    ctx.fillText((centreLat + latSpan / 2).toFixed(2) + 'N', 4, 12);
    ctx.fillText((centreLat - latSpan / 2).toFixed(2) + 'N', 4, h - 4);
    ctx.fillText((centreLon - lonSpan / 2).toFixed(2) + 'E', 4, h - 18);
    ctx.fillText((centreLon + lonSpan / 2).toFixed(2) + 'E', w - 60, h - 18);
  }

  const hits = [];
  s.tracks.forEach((t) => {
    // Faded targets still draw and are still clickable; a fully dropped one is
    // skipped ENTIRELY - no marker, no hit, no row - so what can be clicked is
    // exactly what can be seen.
    const alpha = trackAlpha(t.ageMs, t.kind);
    if (alpha <= 0) return;
    const x = xOf(t.lonDeg), y = yOf(t.latDeg);
    hits.push({ id: t.id, x: x, y: y });
    ctx.globalAlpha = alpha;
    const col = (t.flags & 1) ? '#ff2020' : (TRACK_COLOURS[t.kind] || '#c8d0dc');
    const sel = t.id === selectedTrackId;
    if (t.kind === 1) {
      // Aircraft are a plane silhouette rotated to the course; the selected
      // one is the silhouette knocked out of a filled disc.
      if (sel) {
        ctx.fillStyle = col;
        ctx.beginPath(); ctx.arc(x, y, 13, 0, Math.PI * 2); ctx.fill();
        tracePlane(ctx, x, y, t.courseDeg, 8);
        ctx.fillStyle = '#0d0b07'; ctx.fill();
      } else {
        tracePlane(ctx, x, y, t.courseDeg, 9);
        ctx.fillStyle = col; ctx.fill();
        // A dark edge so the pale icon stays an icon over pale street tiles.
        ctx.strokeStyle = 'rgba(0,0,0,0.55)'; ctx.lineWidth = 1; ctx.stroke();
      }
    } else {
      ctx.fillStyle = col;
      ctx.beginPath(); ctx.arc(x, y, 4, 0, Math.PI * 2); ctx.fill();
      // Course, when the source reported one — null means not reported, and a
      // heading line drawn for an unknown course would be an invention.
      if (t.courseDeg !== null && isFinite(t.courseDeg)) {
        const a = (t.courseDeg - 90) * Math.PI / 180;
        ctx.strokeStyle = col;
        ctx.beginPath(); ctx.moveTo(x, y);
        ctx.lineTo(x + Math.cos(a) * 14, y + Math.sin(a) * 14); ctx.stroke();
      }
      if (sel) {
        ctx.strokeStyle = col; ctx.lineWidth = 2;
        ctx.beginPath(); ctx.arc(x, y, 9, 0, Math.PI * 2); ctx.stroke();
      }
    }
    // Labels are outlined so they read over pale tiles as well as dark ocean.
    const lbl = t.label || t.id, lx = x + (sel ? 16 : 8);
    ctx.lineWidth = 3; ctx.strokeStyle = 'rgba(0,0,0,0.7)';
    ctx.strokeText(lbl, lx, y - 6);
    ctx.fillStyle = '#efe7d2';
    ctx.fillText(lbl, lx, y - 6);
    // Restored per target: the attribution box and the next frame's tiles draw
    // through this same context and must not inherit one aircraft's staleness.
    ctx.globalAlpha = 1;
  });
  mapHits = hits;

  // The attribution travels with the tiles or the tiles do not travel: shown
  // whenever imagery is actually on screen (ODbL requires it, and the desktop
  // refuses a basemap without one for exactly this reason).
  if (haveTiles && bm.attribution) {
    ctx.font = '10px system-ui, sans-serif';
    const tw = ctx.measureText(bm.attribution).width;
    ctx.fillStyle = 'rgba(13,11,7,0.72)';
    ctx.fillRect(w - tw - 10, h - 16, tw + 10, 16);
    ctx.fillStyle = '#9c9078';
    ctx.fillText(bm.attribution, w - tw - 5, h - 5);
  }

  const box = $('trackList');
  box.innerHTML = '';
  // Filtered BEFORE the cap, not after: sixty rows of which some are dropped
  // would hide live targets behind ones the map is no longer drawing.
  s.tracks.filter((t) => trackAlpha(t.ageMs, t.kind) > 0).slice(0, 60).forEach((t) => {
    const row = document.createElement('div');
    row.className = 'tr' + (t.id === selectedTrackId ? ' sel' : '') +
                    (t.id === followTrackId ? ' fol' : '');
    // The row fades with its marker, so the list and the map say the same
    // thing about how current each target is.
    row.style.opacity = trackAlpha(t.ageMs, t.kind).toFixed(3);
    row.title = 'click to go to it on the map, double-click to follow it';
    const alt = (t.altM === null || !isFinite(t.altM)) ? '-' : Math.round(t.altM) + ' m';
    const spd = (t.speedMps === null || !isFinite(t.speedMps)) ? '-'
                                                              : Math.round(t.speedMps) + ' m/s';
    row.innerHTML = '<span class="id">' + esc(t.id) + '</span>' +
                    '<span>' + esc(t.label || '') + '</span>' +
                    '<span class="pos">' + t.latDeg.toFixed(4) + ', ' +
                    t.lonDeg.toFixed(4) + '  ' + alt + '  ' + spd + '</span>';
    // Who it is, when the track-info plugin has answered. textContent, never
    // innerHTML: these strings come from a third-party registry.
    if (t.infoState === 1) {
      const ac = document.createElement('span');
      ac.className = 'ac';
      ac.textContent = [t.reg, t.acType, t.acOperator, t.acCountry]
          .filter((x) => x).join('  ·  ');
      if (ac.textContent) row.appendChild(ac);
    }
    // Click SELECTS and goes to it — deliberately not a toggle, because a
    // double-click fires two clicks first and a toggle would leave the
    // followed aircraft deselected. Clear a selection by clicking the map
    // background instead.
    row.addEventListener('click', () => {
      selectedTrackId = t.id;
      goToTrack(t);
    });
    row.addEventListener('dblclick', () => {
      followTrackId = (t.id === followTrackId) ? '' : t.id;
      redrawMap();
    });
    box.appendChild(row);
  });
}

// Decoded pictures. The <img> src carries the REVISION, so the browser's own
// cache does the work: it refetches once per change and not once per poll,
// which is what keeps a megapixel SSTV frame off the 4 Hz status path.
//
// A SLOT WITH NO PICTURE GETS NO <img>. Every image-decoder instance is
// published as a slot, including one that has decoded nothing yet, and
// /api/image/<n> answers 404 for a slot the server holds no bitmap for. This
// used to point an <img> at it regardless and caption it "(receiving)", so a
// freshly fitted decoder showed a broken-image icon under a line claiming a
// picture was arriving - two false statements about the same empty slot,
// before a single sample had been decoded. hasPicture is read from the very
// vector the image handler serves from, so the tile and the endpoint cannot
// disagree about whether there is anything to show.
let lastImageKey = '';
function reflectImages(s) {
  const key = s.images.map(i => i.plugin + i.width + 'x' + i.height + '@' + i.revision +
                                (i.hasPicture ? '+' : '-')).join('|');
  if (key === lastImageKey) return;
  lastImageKey = key;
  const has = s.images.length > 0;
  $('imagesWrap').classList.toggle('hidden', !has);
  if (!has) return;
  const box = $('images');
  box.innerHTML = '';
  s.images.forEach((im, i) => {
    const d = document.createElement('div');
    d.className = 'img';
    if (im.hasPicture) {
      const el = document.createElement('img');
      el.src = '/api/image/' + i + '?rev=' + im.revision;
      el.alt = im.plugin + ' picture';
      el.width = Math.min(im.width || 320, 480);
      d.appendChild(el);
    } else {
      // The slot is real - a decoder is fitted and waiting - so it keeps its
      // place in the panel. What it must not do is look like a picture.
      const wait = document.createElement('div');
      wait.className = 'none';
      wait.textContent = 'no picture yet';
      d.appendChild(wait);
    }
    const cap = document.createElement('div');
    cap.className = 'cap';
    // "0x0" is not a size and "(receiving)" is not true of a decoder nothing
    // has reached, so an empty slot gets neither: its caption names the
    // decoder and the tile above says what there is to see. Not "decoded
    // nothing", which would be a claim about the plugin - all the page knows
    // is that the host has no picture from it.
    cap.textContent = im.hasPicture
        ? im.plugin + '  ' + im.width + 'x' + im.height +
          (im.complete ? '' : '  (receiving)')
        : im.plugin;
    d.appendChild(cap);
    box.appendChild(d);
  });
}

// PER-DIGIT WHEEL TUNING, the desktop readout's gesture. Each digit is its own
// element carrying its decade, so scrolling one moves the centre by exactly
// that decade — which is the only way to get from 100 MHz to 433 MHz in a
// sane number of notches.
const FREQ_DIGITS = 10;   // 9,999,999,999 Hz covers everything this receives
let freqShownHz = -1;

function renderFreqDigits(hz) {
  const box = $('freqDigits');
  const whole = Math.max(0, Math.round(hz));
  const text = String(whole).padStart(FREQ_DIGITS, '0');
  if (box.childElementCount !== FREQ_DIGITS + 3) {
    box.innerHTML = '';
    for (let i = 0; i < FREQ_DIGITS; i++) {
      const decade = FREQ_DIGITS - 1 - i;
      const d = document.createElement('span');
      d.className = 'd';
      d.dataset.decade = decade;
      d.addEventListener('wheel', (e) => {
        e.preventDefault();
        const step = Math.pow(10, parseInt(d.dataset.decade, 10));
        control({ centerHz: Math.max(0, Math.round(freqShownHz + (e.deltaY < 0 ? step : -step))) });
      }, { passive: false });
      attachDigitTouch(d);
      box.appendChild(d);
      // Thousands separators, so the readout groups like the desktop's.
      if (decade === 9 || decade === 6 || decade === 3) {
        const sep = document.createElement('span');
        sep.textContent = ',';
        box.appendChild(sep);
      }
    }
  }
  freqShownHz = whole;
  let leading = true;
  let k = 0;
  Array.from(box.children).forEach((el) => {
    if (!el.classList.contains('d')) return;
    const ch = text[k++];
    if (ch !== '0') leading = false;
    el.textContent = ch;
    // Dim the leading zeros rather than hiding them: the digit still has to be
    // scrollable, which is how you tune UP into an empty decade.
    el.classList.toggle('lead', leading);
  });
}

let lastCatKey = '';
function reflectCatalogue(s) {
  $('catStatus').textContent = s.catalogueBusy ? 'working...' : (s.catalogueStatus || '');
  $('pluginFetch').disabled = s.catalogueBusy;
  $('catError').textContent = s.catalogueError || s.installError || '';
  $('installReport').textContent = s.installReport || '';

  const key = s.catalogue.map(e => e.id + e.version + e.installed + e.blockedReason).join('|');
  if (key === lastCatKey) return;
  lastCatKey = key;
  const box = $('catalogue');
  box.innerHTML = '';
  s.catalogue.forEach((e) => {
    const d = document.createElement('div');
    d.className = 'cat';
    const hd = document.createElement('div');
    hd.className = 'hd';
    hd.innerHTML = '<span class="nm">' + esc(e.name) + '</span>' +
                   '<span class="meta">' + esc(e.version) + '  ' + esc(e.licence || '') + '</span>';
    d.appendChild(hd);
    if (e.summary) {
      const sm = document.createElement('div');
      sm.className = 'meta';
      sm.textContent = e.summary;
      d.appendChild(sm);
    }
    let ack = null;
    if (e.legalNotice) {
      const n = document.createElement('div');
      n.className = 'notice';
      n.textContent = e.legalNotice;
      d.appendChild(n);
      const lab = document.createElement('label');
      lab.className = 'check';
      ack = document.createElement('input');
      ack.type = 'checkbox';
      lab.appendChild(ack);
      lab.appendChild(document.createTextNode(' I have read this'));
      d.appendChild(lab);
    }
    const btn = document.createElement('button');
    if (e.installed) {
      btn.textContent = 'Installed';
      btn.disabled = true;
    } else if (e.blockedReason) {
      btn.textContent = 'Unavailable';
      btn.disabled = true;
      btn.title = e.blockedReason;
    } else {
      btn.textContent = 'Install';
      btn.addEventListener('click', () => {
        lastCatKey = '';
        control({ pluginInstall: e.id, acknowledgeNotice: !ack || ack.checked });
      });
    }
    d.appendChild(btn);
    if (e.blockedReason && !e.installed) {
      const why = document.createElement('div');
      why.className = 'meta';
      why.textContent = e.blockedReason;
      d.appendChild(why);
    }
    box.appendChild(d);
  });
}

)JS";

// kAppJs2t was at the string-literal limit: the digits' touch handling lives here, a piece of its own (joined in the same order below).
constexpr char kAppJs2x[] = R"JS(
function attachDigitTouch(d) {
  // TOUCH: a wheel does not exist under a finger, so a digit that could only be scrolled could not be tuned on a phone. A tap on the upper half of a digit steps it up, a tap on the
  // lower half steps it down, and a vertical swipe on it steps once per 14 px (up = up). A mouse keeps the wheel and is not changed by a click.
  let touchY = null;
  d.addEventListener('pointerdown', (e) => {
    if (e.pointerType === 'mouse') return;
    touchY = { y: e.clientY, id: e.pointerId, steps: 0 };
    try { d.setPointerCapture(e.pointerId); } catch (_) {}
  });
  d.addEventListener('pointermove', (e) => {
    if (!touchY || e.pointerId !== touchY.id) return;
    const steps = Math.trunc((touchY.y - e.clientY) / 14);
    if (steps !== touchY.steps) {
      const n = steps - touchY.steps;
      touchY.steps = steps;
      const step = Math.pow(10, parseInt(d.dataset.decade, 10));
      control({ centerHz: Math.max(0, Math.round(freqShownHz + n * step)) });
    }
  });
  const touchEnd = (e) => {
    if (!touchY || e.pointerId !== touchY.id) return;
    const t = touchY;
    touchY = null;
    if (e.type === 'pointerup' && t.steps === 0 && Math.abs(e.clientY - t.y) < 8) {
      const r = d.getBoundingClientRect();
      const step = Math.pow(10, parseInt(d.dataset.decade, 10));
      control({ centerHz: Math.max(0, Math.round(freqShownHz + (e.clientY < r.top + r.height / 2 ? step : -step))) });
    }
  };
  d.addEventListener('pointerup', touchEnd);
  d.addEventListener('pointercancel', touchEnd);
}
)JS";

constexpr char kAppJs2c[] = R"JS(
let lastPluginKey = '';
function reflectPlugins(s) {
  const key = s.plugins.map(p => p.name + p.version + p.loaded + p.stopped + p.error +
                                 p.tuneAllowed + (p.presets || []).length).join('|');
  if (key === lastPluginKey) return;
  lastPluginKey = key;
  const box = $('plugins');
  box.innerHTML = '';
  if (!s.plugins.length) {
    box.innerHTML = '<div class="pl"><span class="meta">no plugins installed</span></div>';
    return;
  }
  s.plugins.forEach((p) => {
    const d = document.createElement('div');
    d.className = 'pl' + (p.loaded ? '' : ' bad');
    const head = document.createElement('div');
    head.textContent = (p.name || '(unnamed)') + (p.version ? ' ' + p.version : '');
    const meta = document.createElement('div');
    meta.className = 'meta';
    meta.textContent = p.loaded ? (p.licence || 'licence not stated')
                                : ('refused: ' + (p.error || 'reason not reported'));
    d.appendChild(head);
    d.appendChild(meta);

    // STOPPED, said plainly. Without it a plugin the user stopped in the
    // window reads here as a normal running one, and the browser would be
    // claiming output that cannot arrive. There is no Stop/Start BUTTON here —
    // that stays in the window — but the preset buttons below take the same
    // path the desktop's do, and that path starts a stopped plugin before it
    // tunes. Hence the label: pressing a preset on a row that says this will
    // clear it, and the page must not have implied otherwise.
    if (p.loaded && p.stopped) {
      const st = document.createElement('div');
      st.className = 'meta';
      st.style.color = '#f0a840';
      st.textContent = 'stopped - loaded but running nothing';
      d.appendChild(st);
    }

    // RECEIVER CONTROL. Only offered for a plugin that declares it can ask;
    // the grant is DENIED by default and this is the only way to give it, so
    // without this row a satellite tracker's Doppler correction is unreachable
    // from the browser exactly as it was from the window before 0.20.0.
    if (p.canRequestTune) {
      const lab = document.createElement('label');
      lab.className = 'check';
      const cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.checked = p.tuneAllowed;
      cb.addEventListener('change', () => {
        lastPluginKey = '';
        // The MODULE FILE, not the display name: the grant is keyed on the
        // one thing a plugin cannot change by renaming itself.
        control({ pluginTuneName: p.fileName, pluginTuneAllowed: cb.checked });
      });
      lab.appendChild(cb);
      lab.appendChild(document.createTextNode(' may tune the receiver'));
      d.appendChild(lab);
    }

    // One button per declared preset — the browser's copy of the desktop's
    // one-click rows.
    (p.presets || []).forEach((ps, i) => {
      const b = document.createElement('button');
      b.className = 'preset';
      b.textContent = ps.label || ((ps.frequencyHz / 1e6).toFixed(4) + ' MHz');
      b.title = 'Tune to ' + (ps.frequencyHz / 1e6).toFixed(4) +
                ' MHz and set up this plugin';
      b.addEventListener('click', () => {
        control({ pluginPresetName: p.name, pluginPresetIndex: i });
      });
      d.appendChild(b);
    });

    if (p.fileName) {
      const rm = document.createElement('button');
      rm.className = 'del';
      rm.textContent = 'Remove';
      rm.addEventListener('click', () => {
        // Two clicks, like the desktop's confirm row: removing a plugin
        // deletes a file, and a single stray click should not.
        if (rm.dataset.armed === '1') {
          lastPluginKey = '';
          control({ pluginRemove: p.fileName });
        } else {
          rm.dataset.armed = '1';
          rm.textContent = 'Really remove?';
        }
      });
      d.appendChild(rm);
    }
    box.appendChild(d);
  });
}

)JS";

// The browser map's basemap tiles and aircraft icons. Its own literal: MSVC
// caps a string literal at 16380 bytes and the neighbours are close to it.
constexpr char kAppJs2d[] = R"JS(
// --- staleness --------------------------------------------------------------
// THE SAME RULE THE DESKTOP MAP APPLIES, with the same numbers - see
// core/plugin_ui.hpp for why each cadence is what it is. The host has already
// dropped anything past its kind's drop threshold before the snapshot is
// built, so what is left for the browser is the FADE half: a target the host
// still publishes but has not heard from recently reads as faint rather than
// as current. Without it every marker on this page looks equally live, which
// is the one thing a target display must never do.
//
// Pure, and no clock of its own: the answer depends only on the ageMs the
// snapshot carries, so a target heard again reports a small ageMs on the very
// next poll and is back at full strength on that frame - reappearance needs no
// "I faded this one" memory to undo.
const TRACK_FADE_MS = { 1: 30000, 2: 300000, 3: 1800000, 4: 120000 };
const TRACK_DROP_MS = { 1: 60000, 2: 600000, 3: 3600000, 4: 600000 };
const TRACK_MIN_ALPHA = 0.30;
function trackAlpha(ageMs, kind) {
  // An unrecognised kind gets the STATION rule, the most forgiving one there
  // is, for the host's reason: the page cannot know the reporting cadence of
  // something it has no name for, and dimming it on an aircraft's schedule
  // would fade a source that is behaving perfectly.
  const fade = TRACK_FADE_MS[kind] !== undefined ? TRACK_FADE_MS[kind] : TRACK_FADE_MS[3];
  const drop = TRACK_DROP_MS[kind] !== undefined ? TRACK_DROP_MS[kind] : TRACK_DROP_MS[3];
  if (ageMs >= drop) return 0;
  if (ageMs < fade) return 1;
  // Linear, because the quantity being shown is elapsed silence and a curve
  // would make equal silences look unequal.
  return 1 - (ageMs - fade) / (drop - fade) * (1 - TRACK_MIN_ALPHA);
}

// --- basemap tiles ----------------------------------------------------------
// Normalised Web Mercator: the whole world is 0..1 in both axes, so a tile
// index is the coordinate times 2^z — the same form the desktop uses.
function mercYn(lat) {
  const l = Math.max(-85.05112878, Math.min(85.05112878, lat));
  const s = Math.sin(l * Math.PI / 180);
  return 0.5 - Math.log((1 + s) / (1 - s)) / (4 * Math.PI);
}

// Tiles the page holds, keyed 'z/x/y'. A 202 from the server means "asked the
// radio, ask me again" — the entry is KEPT with a retry time, and the next
// draw after that time refetches. TIME-based, never draw-based: a drag
// redraws at 60 fps, and an early version that deleted the entry on 202
// refetched every pending tile every frame — hundreds of requests a second,
// until Chrome's per-origin queue filled and EVERY fetch on the page
// (spectrum and waterfall included) died with ERR_INSUFFICIENT_RESOURCES.
// The in-flight cap bounds the damage of any future mistake of that shape.
// 404 means the tile will never exist and is remembered so nobody asks again.
const tileCache = new Map();
let tileFrame = 0;
let tileInFlight = 0;
function tileFor(z, x, y) {
  const key = z + '/' + x + '/' + y;
  let e = tileCache.get(key);
  if (e) {
    e.used = tileFrame;
    if (e.state === 'ready') return e.bmp;
    if (e.state !== 'pending' || performance.now() < e.retryAt) return null;
    // Pending and due: fall through into a fresh fetch of the same entry.
  } else {
    e = { state: 'pending', bmp: null, used: tileFrame, retryAt: 0 };
    tileCache.set(key, e);
  }
  // Chrome allows SIX concurrent connections to one HTTP/1.1 origin, and the
  // audio stream holds one for as long as anyone listens. Tiles get three, so
  // status + spectrum always have a free lane - a map that starves the
  // readouts of their connections is 30 seconds of waterfall lag, measured.
  if (tileInFlight >= 3) return null;   // a later draw will get to it
  e.state = 'loading';
  tileInFlight++;
  fetch('/api/tile/' + z + '/' + x + '/' + y, { credentials: 'same-origin' })
    .then(async (r) => {
      if (r.status === 200) {
        const blob = await r.blob();
        e.bmp = await createImageBitmap(blob);
        e.state = 'ready';
      } else if (r.status === 404) {
        e.state = 'missing';
      } else {
        e.state = 'pending';
        e.retryAt = performance.now() + 500;
      }
    })
    .catch(() => {
      e.state = 'pending';
      e.retryAt = performance.now() + 2500;   // the server is away; be calm
    })
    .finally(() => { tileInFlight = Math.max(0, tileInFlight - 1); });
  return null;
}
function pruneTiles() {
  tileFrame++;
  if (tileCache.size <= 384) return;
  const dead = [];
  tileCache.forEach((e, k) => { if (e.used < tileFrame - 4) dead.push(k); });
  dead.forEach((k) => {
    const e = tileCache.get(k);
    if (e && e.bmp && e.bmp.close) e.bmp.close();
    tileCache.delete(k);
  });
}

// Draws every visible tile at the zoom whose pixels land nearest native size.
// Returns whether anything was actually drawn, because the attribution must be
// shown exactly when imagery is on screen.
function drawMapTiles(ctx, w, h, view, bm) {
  const pixPerWorld = w * 360 / view.lonSpan;
  let z = Math.round(Math.log2(pixPerWorld / (bm.tileSize || 256)));
  z = Math.max(bm.minZoom, Math.min(bm.maxZoom, z));
  const n = Math.pow(2, z);
  const y0 = view.cy - (h / 2) / pixPerWorld, y1 = view.cy + (h / 2) / pixPerWorld;
  const lonL = view.centreLon - view.lonSpan / 2;
  const lonR = view.centreLon + view.lonSpan / 2;
  let tx0 = Math.floor((lonL + 180) / 360 * n), tx1 = Math.floor((lonR + 180) / 360 * n);
  let ty0 = Math.max(0, Math.floor(y0 * n)), ty1 = Math.min(n - 1, Math.floor(y1 * n));
  if (tx1 - tx0 > 32) tx1 = tx0 + 32;   // a degenerate view must not ask for thousands
  if (ty1 - ty0 > 32) ty1 = ty0 + 32;
  let drew = false;
  for (let ty = ty0; ty <= ty1; ty++) {
    for (let tr = tx0; tr <= tx1; tr++) {
      const tx = ((tr % n) + n) % n;   // wrap x across the antimeridian; y ends at the poles
      const bmp = tileFor(z, tx, ty);
      if (!bmp) continue;
      // Placed from the tile's own edges, rounded, so neighbours share pixels
      // instead of leaving hairline gaps.
      const ax = Math.round(view.xOf(tr / n * 360 - 180));
      const bx = Math.round(view.xOf((tr + 1) / n * 360 - 180));
      const ay = Math.round((ty / n - view.cy) * pixPerWorld + h / 2);
      const by = Math.round(((ty + 1) / n - view.cy) * pixPerWorld + h / 2);
      ctx.drawImage(bmp, ax, ay, bx - ax, by - ay);
      drew = true;
    }
  }
  return drew;
}

// --- aircraft icon ----------------------------------------------------------
// Right half of a plane silhouette, nose up, unit box; the left half is the
// mirror walked backwards. Same table as the desktop's, so the two maps agree.
const PLANE_HALF = [
  [0.00, -1.00], [0.13, -0.70], [0.13, -0.26], [0.98, 0.16], [0.98, 0.38],
  [0.13, 0.20], [0.13, 0.62], [0.48, 0.88], [0.48, 1.02], [0.08, 0.94],
  [0.00, 0.96]];
function tracePlane(ctx, x, y, courseDeg, scale) {
  const a = (courseDeg === null || !isFinite(courseDeg)) ? 0 : courseDeg * Math.PI / 180;
  ctx.save();
  ctx.translate(x, y); ctx.rotate(a); ctx.scale(scale, scale);
  ctx.beginPath();
  PLANE_HALF.forEach((p, i) => { if (i) ctx.lineTo(p[0], p[1]); else ctx.moveTo(p[0], p[1]); });
  for (let i = PLANE_HALF.length - 2; i >= 1; i--) ctx.lineTo(-PLANE_HALF[i][0], PLANE_HALF[i][1]);
  ctx.closePath();
  // Restored BEFORE fill/stroke so the path is in device pixels and a stroke
  // is one pixel wide, not one times the icon scale.
  ctx.restore();
}

function mercLatN(y) {
  return Math.atan(Math.sinh(Math.PI * (1 - 2 * y))) * 180 / Math.PI;
}

)JS";

// Navigation and the splitters. Split from kAppJs2d for the same reason
// kAppJs2t was split from kAppJs2: MSVC caps a string literal at 16380 bytes,
// and the pointer-event pan pushed the previous section past it (C2026,
// "string too big, trailing characters truncated"). Keep every one of these
// sections well clear of the cap - the boundaries are arbitrary, so the right
// answer to a section that has grown is another split, never a squeeze.
constexpr char kAppJs2e[] = R"JS(
// --- view state and navigation ----------------------------------------------
// The view auto-fits to the targets until the user takes it with a drag or
// the wheel; from then on it is theirs. Double-click hands it back to the
// auto-fit. mapProj is the projection of the LAST DRAWN frame, which is what
// the handlers must convert pixels through — using anything newer would move
// the map against a picture the user is not looking at yet.
const mapView = { user: false, centreLat: 54, centreLon: -2, lonSpan: 20 };
let mapProj = null;
let mapStatus = null;
let mapRedraw = 0;
// The track the map is following, empty when none. While set, every status
// poll re-centres on it, so a target being watched stays put instead of
// flying off the edge — the desktop's double-click behaviour.
let followTrackId = '';

// GO TO ONE TARGET: centre on it, and tighten the zoom if the view is wider
// than `spanDeg`. TIGHTENED ONLY, never loosened — someone zoomed right into
// an approach path who then clicks a flight in that same area wants to go to
// it, not to be yanked back out to a county view.
function goToTrack(t, spanDeg) {
  if (!t) return;
  mapView.user = true;          // this is an explicit instruction about where
  mapView.centreLat = t.latDeg; // to look, so it overrides the auto-fit
  mapView.centreLon = t.lonDeg;
  const want = spanDeg || 2;
  if (mapView.lonSpan > want) mapView.lonSpan = want;
  redrawMap();
}
function redrawMap() {
  if (mapRedraw) return;
  mapRedraw = requestAnimationFrame(() => {
    mapRedraw = 0;
    if (mapStatus) reflectTracks(mapStatus);
  });
}

// Selecting is a highlight: the circled icon on the map and the lit row in the
// list. Click either to select; click again to clear. A drag is not a click —
// the moved flag is what keeps letting go of a pan from toggling a selection.
let selectedTrackId = '';
let mapHits = [];   // [{id,x,y}] in canvas pixels, from the last draw
let mapDrag = null;
let mapDragMoved = false;

// POINTER events, not mouse events, and that is the whole of the touch story:
// a browser synthesises mousedown/mouseup from a TAP, but a one-finger DRAG it
// keeps for itself as a scroll and synthesises nothing at all - so a map wired
// to mousemove pans under a mouse and is inert under a finger. Measured on the
// page: a ten-step touch drag across the canvas left mapView bit-identical.
// One pointer path covers mouse, finger and pen, and setPointerCapture also
// fixes the mouse case where the button is released outside the window.
$('map').addEventListener('pointerdown', (ev) => {
  if (ev.button !== 0 || !ev.isPrimary) return;
  mapDrag = { x: ev.clientX, y: ev.clientY, moved: false, id: ev.pointerId };
  // Capture so the rest of the gesture is delivered here even when it leaves
  // the canvas - and so the pointerup arrives, which is what clears the drag.
  try { ev.target.setPointerCapture(ev.pointerId); } catch (_) {}
});
window.addEventListener('pointermove', (ev) => {
  if (!mapDrag || !mapProj || ev.pointerId !== mapDrag.id) return;
  const dx = ev.clientX - mapDrag.x, dy = ev.clientY - mapDrag.y;
  // A few pixels of slop, so an ordinary click on a target does not count as
  // a pan and lose itself.
  if (!mapDrag.moved && Math.hypot(dx, dy) < 4) return;
  mapDrag.moved = true;
  const c = $('map');
  const r = c.getBoundingClientRect();
  const px = dx * c.width / r.width, py = dy * c.height / r.height;
  mapView.user = true;
  mapView.centreLon -= px / mapProj.w * mapProj.lonSpan;
  if (mapView.centreLon > 180) mapView.centreLon -= 360;
  if (mapView.centreLon < -180) mapView.centreLon += 360;
  // Vertical pixels convert through the projection that drew the frame: under
  // tiles a degree of latitude is not a constant number of pixels.
  if (mapProj.merc) {
    mapView.centreLat = mercLatN(mercYn(mapView.centreLat) - py / mapProj.pixPerWorld);
  } else {
    mapView.centreLat += py / mapProj.h * mapProj.latSpan;
  }
  mapView.centreLat = Math.max(-85, Math.min(85, mapView.centreLat));
  mapDrag.x = ev.clientX; mapDrag.y = ev.clientY;
  redrawMap();
});
// pointercancel as well as pointerup: a gesture the browser takes away (a
// system edge swipe, a second finger) ends with a cancel and no up, and a drag
// left armed would then follow the pointer with nothing held down.
['pointerup', 'pointercancel'].forEach((t) => {
  window.addEventListener(t, (ev) => {
    if (mapDrag && ev.pointerId !== mapDrag.id) return;
    mapDragMoved = !!(mapDrag && mapDrag.moved);
    mapDrag = null;
  });
});

$('map').addEventListener('wheel', (ev) => {
  if (!mapProj) return;
  ev.preventDefault();
  const c = $('map');
  const r = c.getBoundingClientRect();
  const mx = (ev.clientX - r.left) * c.width / r.width;
  const my = (ev.clientY - r.top) * c.height / r.height;
  const p = mapProj;
  // Zoom about the CURSOR, exactly as the desktop does: the world point under
  // it before the zoom must still be under it after.
  const lonB = mapView.centreLon + (mx - p.w / 2) / p.w * p.lonSpan;
  const latB = p.merc
      ? mercLatN(mercYn(mapView.centreLat) + (my - p.h / 2) / p.pixPerWorld)
      : mapView.centreLat - (my - p.h / 2) / p.h * p.latSpan;
  mapView.user = true;
  mapView.lonSpan = Math.max(0.02, Math.min(360,
      mapView.lonSpan * Math.pow(0.85, ev.deltaY < 0 ? 1 : -1)));
  const lonSpan2 = mapView.lonSpan;
  const lonA = mapView.centreLon + (mx - p.w / 2) / p.w * lonSpan2;
  mapView.centreLon += lonB - lonA;
  if (p.merc) {
    const ppw2 = p.w * 360 / lonSpan2;
    const atY = mercYn(mapView.centreLat) + (my - p.h / 2) / ppw2;
    mapView.centreLat = mercLatN(mercYn(mapView.centreLat) + (mercYn(latB) - atY));
  } else {
    const latSpan2 = lonSpan2 * p.h / p.w;
    const latA = mapView.centreLat - (my - p.h / 2) / p.h * latSpan2;
    mapView.centreLat += latB - latA;
  }
  mapView.centreLat = Math.max(-85, Math.min(85, mapView.centreLat));
  redrawMap();
}, { passive: false });

$('map').addEventListener('dblclick', () => {
  mapView.user = false;   // back to following the targets
  redrawMap();
});

// --- splitters ---------------------------------------------------------------
// The desktop's draggable dividers, for the browser: one between spectrum and
// waterfall, one between the waterfall and the panel area (drag UP to give the
// map the height the waterfall loses). Sizes are a per-device display
// preference, so they live in localStorage, not in the radio's config.
function dragSplit(handle, getStart, onMove) {
  // POINTER events, not mouse events: a finger drag fires no mousemove, so a divider bound to the mouse alone could not be moved on a phone (the same reason the map
  // uses pointer events). One path covers mouse, finger and pen; the capture keeps the drag while the finger leaves the thin handle.
  let st = null;
  handle.addEventListener('pointerdown', (ev) => {
    if (ev.pointerType === 'mouse' && ev.button !== 0) return;
    ev.preventDefault();
    st = { y: ev.clientY, v: getStart(), id: ev.pointerId };
    handle.classList.add('active');
    try { handle.setPointerCapture(ev.pointerId); } catch (_) {}
  });
  window.addEventListener('pointermove', (ev) => {
    if (!st || ev.pointerId !== st.id) return;
    onMove(ev.clientY - st.y, st.v);
  });
  ['pointerup', 'pointercancel'].forEach((t) => {
    window.addEventListener(t, (ev) => {
      if (st && ev.pointerId === st.id) { st = null; handle.classList.remove('active'); }
    });
  });
}
(function setupSplitters() {
  const spec = $('spectrum'), scope = $('scope'), panels = $('panels');
  const mapC = $('map');
  const savedSpec = localStorage.getItem('foxsdr.splitSpec');
  if (savedSpec) spec.style.flexBasis = savedSpec;
  const takePanels = (px) => {
    panels.style.flexBasis = px + 'px';
    panels.style.height = px + 'px';
    panels.style.maxHeight = 'none';
  };
  const savedPan = localStorage.getItem('foxsdr.splitPanels');
  if (savedPan) takePanels(parseInt(savedPan, 10));
  const savedMap = localStorage.getItem('foxsdr.mapH');
  if (savedMap) mapC.style.flexBasis = parseInt(savedMap, 10) + 'px';
  dragSplit($('splitScope'),
    () => spec.getBoundingClientRect().height,
    (dy, start) => {
      // Bounded so neither trace can be dragged out of existence.
      const px = Math.max(60, Math.min(scope.clientHeight - 80, start + dy));
      const pct = (px / scope.clientHeight * 100).toFixed(1) + '%';
      spec.style.flexBasis = pct;
      localStorage.setItem('foxsdr.splitSpec', pct);
    });
  dragSplit($('splitPanels'),
    () => ({ p: panels.getBoundingClientRect().height,
             m: mapC.getBoundingClientRect().height }),
    (dy, start) => {
      // Dragging UP (negative dy) grows the panel area at the scope's
      // expense — and the MAP CANVAS grows by the same amount, because the
      // area is a scroll container: with other panels below, spare height
      // becomes scroll room, so growing the area alone never grows the map,
      // which is the thing the user is dragging for.
      const mainEl = $('main');
      const px = Math.round(Math.max(120, Math.min(mainEl.clientHeight - 160, start.p - dy)));
      takePanels(px);
      localStorage.setItem('foxsdr.splitPanels', String(px));
      const mapPx = Math.round(Math.max(180, start.m + (px - start.p)));
      mapC.style.flexBasis = mapPx + 'px';
      localStorage.setItem('foxsdr.mapH', String(mapPx));
      redrawMap();
    });
})();
// The panel splitter only exists when there is a panel to resize.
function reflectSplitters() {
  const any = ['mapWrap', 'imagesWrap', 'decodedWrap']
      .some((id) => !$(id).classList.contains('hidden'));
  $('splitPanels').classList.toggle('hidden', !any);
}

// --- pop-out windows ---------------------------------------------------------
// ?view=<region> dresses this same page down to one region; the buttons open
// that in a fresh browser window. Same origin, same session cookie, same
// polling - the pop-out is not a second client, just a second viewport.
const POPOUT_VIEW = new URLSearchParams(location.search).get('view') || '';
if (['scope', 'map', 'images', 'decoded'].indexOf(POPOUT_VIEW) >= 0) {
  document.body.dataset.view = POPOUT_VIEW;
  document.title = 'FoxSDR - ' + POPOUT_VIEW;
}
document.querySelectorAll('button.pop').forEach((b) => {
  b.addEventListener('click', (ev) => {
    ev.stopPropagation();
    window.open('/?view=' + b.dataset.view, 'foxsdr-' + b.dataset.view,
                'width=1000,height=700,noopener');
  });
});

// --- the control column's width ----------------------------------------------
(function setupSideGrip() {
  const saved = localStorage.getItem('foxsdr.sideW');
  if (saved) document.documentElement.style.setProperty('--side', saved);
  const grip = $('sideGrip');
  if (!grip) return;
  let st = null;
  grip.addEventListener('pointerdown', (ev) => {
    if (ev.pointerType === 'mouse' && ev.button !== 0) return;
    ev.preventDefault();
    st = { x: ev.clientX, w: document.getElementById('side').getBoundingClientRect().width, id: ev.pointerId };
    grip.classList.add('active');
    try { grip.setPointerCapture(ev.pointerId); } catch (_) {}
  });
  window.addEventListener('pointermove', (ev) => {
    if (!st || ev.pointerId !== st.id) return;
    const w = Math.round(Math.max(220, Math.min(window.innerWidth * 0.6, st.w + (ev.clientX - st.x))));
    document.documentElement.style.setProperty('--side', w + 'px');
    localStorage.setItem('foxsdr.sideW', w + 'px');
  });
  ['pointerup', 'pointercancel'].forEach((t) => {
    window.addEventListener(t, (ev) => {
      if (st && ev.pointerId === st.id) { st = null; grip.classList.remove('active'); }
    });
  });
})();

$('map').addEventListener('click', (ev) => {
  if (mapDragMoved) { mapDragMoved = false; return; }
  const c = $('map');
  const r = c.getBoundingClientRect();
  const mx = (ev.clientX - r.left) * c.width / r.width;
  const my = (ev.clientY - r.top) * c.height / r.height;
  let best = null, bestD = 18 * (c.width / r.width);
  mapHits.forEach((p) => {
    const d = Math.hypot(p.x - mx, p.y - my);
    if (d < bestD) { bestD = d; best = p; }
  });
  selectedTrackId = (best && best.id !== selectedTrackId) ? best.id : '';
  redrawMap();
});
)JS";

constexpr char kAppJs2b[] = R"JS(
function fmtBytes(n) {
  if (n >= 1e9) return (n / 1e9).toFixed(2) + ' GB';
  if (n >= 1e6) return (n / 1e6).toFixed(1) + ' MB';
  if (n >= 1e3) return (n / 1e3).toFixed(0) + ' kB';
  return n + ' B';
}

let lastBmKey = '', lastDecodedKey = '';

// THE VOLUME KNOB. A range input cannot be made to look like a turned knob, so
// the input is moved off-panel and this drives it: drag, wheel and the arrow
// keys all end in the same setter the slider used, and the input stays the one
// source of the value. Dispatching a real 'input' event means every listener
// that was already attached to the slider keeps working untouched.
let knobPaint = null;
function knobSetup() {
  const knob = document.getElementById('volKnob');
  const input = document.getElementById('vol');
  if (!knob || !input) return;
  const paint = () => {
    const f = (parseFloat(input.value) - input.min) / (input.max - input.min);
    // 270 degrees of travel, centred: the same sweep the meter uses.
    knob.style.setProperty('--turn', (-135 + f * 270).toFixed(1) + 'deg');
    knob.setAttribute('aria-valuenow', input.value);
  };
  const nudge = (delta) => {
    const v = Math.max(parseFloat(input.min),
                       Math.min(parseFloat(input.max), parseFloat(input.value) + delta));
    input.value = v;
    input.dispatchEvent(new Event('input', { bubbles: true }));
    paint();
  };
  knob.addEventListener('wheel', (e) => { e.preventDefault(); nudge(e.deltaY < 0 ? 0.02 : -0.02); },
                        { passive: false });
  knob.addEventListener('keydown', (e) => {
    if (e.key === 'ArrowUp' || e.key === 'ArrowRight') { e.preventDefault(); nudge(0.02); }
    if (e.key === 'ArrowDown' || e.key === 'ArrowLeft') { e.preventDefault(); nudge(-0.02); }
  });
  knob.addEventListener('pointerdown', (e) => {
    e.preventDefault();
    knob.setPointerCapture(e.pointerId);
    let lastY = e.clientY;
    const move = (ev) => { nudge((lastY - ev.clientY) * 0.005); lastY = ev.clientY; };
    const up = () => { knob.removeEventListener('pointermove', move);
                       knob.removeEventListener('pointerup', up); };
    knob.addEventListener('pointermove', move);
    knob.addEventListener('pointerup', up);
  });
  input.addEventListener('input', paint);
  knobPaint = paint;
  paint();
}

function reflectExtras(s) {
  // WHY THE STREAM IS SILENT, beside the Listen button that started it. A
  // browser hearing nothing has no other way to tell a muted radio from a
  // dead stream, and this page has no Stop button for a plugin - that stays
  // in the window - so the badge says who, and the window is where it is
  // undone. It says "has the sound", the window's own wording (lane MU1,
  // 0.99.120): a plugin holding the receiver's sound is not a mute - the MUTE
  // lamp and key are the user's - and the badge is the same for a plugin that
  // is playing its own sound as for one waiting with nothing to play.
  // LANE MU2: a data decoder (ADS-B, AIS) has no sound to play, so for it the badge says the sound is off while it decodes - silence is how things are
  // there, not a plugin to stop. A plugin with sound of its own (DAB, DRM) keeps "has the sound"; one of each is two sentences.
  const mb = $('mutedBy');
  const names = (a) => a.length < 2 ? a.join('') : a.slice(0, -1).join(', ') + ' and ' + a[a.length - 1];
  const dataOnly = Array.isArray(s.audioMutedDataOnly) ? s.audioMutedDataOnly : [];
  const ownSound = Array.isArray(s.audioMutedOwnSound) ? s.audioMutedOwnSound : [];
  let holdText = '';
  if (s.audioMutedBy) {
    if (dataOnly.length === 0) {
      holdText = s.audioMutedBy + ' has the sound';
    } else {
      holdText = (ownSound.length ? names(ownSound) + ' has the sound. ' : '') +
                 'Sound is off while ' + names(dataOnly) + ' is decoding; it has no sound to play.';
    }
  }
  mb.textContent = holdText;
  mb.classList.toggle('hidden', !s.audioMutedBy);

  // THE MASTER LAMPS. Four states worth reading across a room, driven from the
  // status the page already has rather than from anything new: is it running,
  // is anything decoding, is the audio muted, and has something failed. A lamp
  // is dark glass until its condition is true - the same rule as the bench,
  // where an unlit lamp means nothing is wrong rather than nothing is known.
  const lamp = (id, on, cls) => {
    const el = $(id);
    if (!el) return;
    el.classList.toggle('on', !!on && !cls);
    el.classList.toggle('warn', !!on && cls === 'warn');
    el.classList.toggle('bad', !!on && cls === 'bad');
  };
  lamp('lampRun', s.running);
  lamp('lampDec', (s.plugins || []).length > 0);
  lamp('lampMute', !!s.muted, 'warn');   // the user's own mute only (a plugin's hold is the badge above)
  // The button shows the USER'S mute, read back from the status every poll: a mute set at the desk shows here too.
  $('mute').classList.toggle('on', !!s.muted);
  $('mute').setAttribute('aria-pressed', s.muted ? 'true' : 'false');
  $('mute').textContent = s.muted ? 'Unmute' : 'Mute';
  lamp('lampFail', !!(s.recordError || s.sourceError), 'bad');

  // THE METER. 0 to 10 MS/s across 270 degrees, which covers every rate the
  // device combo offers with the top of the scale left as headroom - a needle
  // pinned at full scale tells you nothing about what it is pinned at.
  const dial = document.querySelector('#meters .dial');
  if (dial) {
    const msps = (s.sampleRateHz || 0) / 1e6;
    const frac = Math.max(0, Math.min(1, msps / 10));
    dial.style.setProperty('--sweep', (-135 + frac * 270).toFixed(1) + 'deg');
    const sr = $('srMeter');
    if (sr) sr.textContent = msps ? msps.toFixed(3) + ' MS/s' : '-';
  }

  // Recorder. The buttons carry their own state, so one control both starts
  // and stops — the same shape the desktop's Record/Stop pair has.
  $('recIq').textContent = s.iqRecording ? 'Stop IQ' : 'Record IQ';
  $('recIq').classList.toggle('on', s.iqRecording);
  $('recAudio').textContent = s.audioRecording ? 'Stop audio' : 'Record audio';
  $('recAudio').classList.toggle('on', s.audioRecording);
  const parts = [];
  if (s.iqRecording) parts.push('IQ ' + fmtBytes(s.iqBytes));
  if (s.audioRecording) parts.push('audio ' + fmtBytes(s.audioBytes));
  if (s.recordNotice) parts.push(s.recordNotice);
  if (!parts.length && s.recordDir) parts.push('into ' + s.recordDir);
  $('recInfo').textContent = parts.join('  |  ');
  $('recError').textContent = s.recordError || '';

  // Bookmarks, rebuilt only when the list changes so a click is never
  // intercepted by a row being replaced underneath it.
  // The COUNT is part of the key on purpose. Without it, an empty list keys to
  // the empty string — which is exactly what the delete handler resets the
  // cached key to, so the rebuild was skipped and the deleted row stayed on
  // screen even though the server had removed it.
  const bmKey = s.bookmarks.length + '#' +
                s.bookmarks.map(b => b.name + '@' + b.freqHz).join('|');
  if (bmKey !== lastBmKey) {
    lastBmKey = bmKey;
    const box = $('bookmarks');
    box.innerHTML = '';
    s.bookmarks.forEach((b, i) => {
      const row = document.createElement('div');
      row.className = 'bm';
      const f = document.createElement('span');
      f.className = 'f';
      f.textContent = (b.freqHz / 1e6).toFixed(4) + ' MHz ' + b.mode;
      const n = document.createElement('span');
      n.className = 'n';
      n.textContent = b.name;
      const go = document.createElement('button');
      go.textContent = 'Tune';
      go.addEventListener('click', () => control({ bookmarkTune: i }));
      const del = document.createElement('button');
      del.className = 'del';
      del.textContent = 'Delete';
      del.addEventListener('click', () => { lastBmKey = ''; control({ bookmarkRemove: i }); });
      row.appendChild(f); row.appendChild(n); row.appendChild(go); row.appendChild(del);
      box.appendChild(row);
    });
  }

  // Scanner.
  syncControl($('scanFrom'), (s.scanStartHz / 1e6).toFixed(3));
  syncControl($('scanTo'), (s.scanStopHz / 1e6).toFixed(3));
  syncControl($('scanStep'), (s.scanStepHz / 1e3).toFixed(0));
  $('scanToggle').textContent = s.scannerActive ? 'Stop scan' : 'Start scan';
  $('scanToggle').classList.toggle('on', s.scannerActive);
  $('scanState').textContent = s.scannerActive ? s.scannerState : '';
  $('scanSkip').hidden = !s.scannerActive;

  // Decoder output.
  const decKey = s.decoded.length + '#' + (s.decoded.length ? s.decoded[s.decoded.length-1].text : '');
  if (decKey !== lastDecodedKey) {
    lastDecodedKey = decKey;
    const has = s.decoded.length > 0;
    $('decodedWrap').classList.toggle('hidden', !has);
    if (has) {
      const el = $('decoded');
      const atBottom = el.scrollHeight - el.scrollTop - el.clientHeight < 24;
      el.textContent = s.decoded.map(d => '[' + d.plugin + '] ' + d.text).join('\n');
      // Follow the tail only if the reader was already at it — yanking the
      // view while someone is reading back is the classic log-panel bug.
      if (atBottom) el.scrollTop = el.scrollHeight;
    }
  }
}

function reflect(s) {
  $('playstop').textContent = s.running ? 'Stop' : 'Start';
  syncControl($('centre'), (s.centerHz / 1e6).toFixed(6));
  // THE READOUT'S FACE, from the desk (GitHub issue #1). Written as a data
  // attribute and left to CSS, so nothing here has to know what a style
  // looks like. An unrecognised name - an older desk that does not send the
  // field at all included - falls back to the readout this page has always
  // had, exactly as the desk falls back to its Nixie plate.
  const tunerStyle = (s.tunerDisplayStyle === 'neon' || s.tunerDisplayStyle === 'plain')
      ? s.tunerDisplayStyle : 'nixie';
  if ($('freqDigits').dataset.style !== tunerStyle) {
    $('freqDigits').dataset.style = tunerStyle;
  }
  renderFreqDigits(s.centerHz);
  syncControl($('vfo'), Math.round(s.vfoOffsetHz / 1000));
  $('vfoVal').textContent = (s.vfoOffsetHz / 1000).toFixed(0) + ' kHz';
  let bwIdx = 0, best = Infinity;
  BWS.forEach((b, i) => {
    const d = Math.abs(b - s.bandwidthHz);
    if (d < best) { best = d; bwIdx = i; }
  });
  syncControl($('bw'), bwIdx);
  $('bwVal').textContent = (s.bandwidthHz / 1000).toFixed(1) + ' kHz';
  syncControl($('sq'), Math.round(s.squelchDb));
  $('sqVal').textContent = s.squelchDb.toFixed(0) + ' dB';
  syncControl($('vol'), s.volume);
  $('volVal').textContent = Math.round(s.volume * 100) + '%';
  // syncControl writes the input's value DIRECTLY, without an 'input' event -
  // deliberately, so a server refresh cannot echo back as a fresh command. The
  // knob is painted from that same value and would otherwise keep pointing
  // wherever it was last dragged while the radio was somewhere else, which is
  // a lying instrument. Found by setting the input and watching the pointer
  // stay put.
  if (typeof knobPaint === 'function') knobPaint();

  // Display range drives the client-side colour mapping directly.
  viewDbMin = s.dbMin; viewDbMax = s.dbMax;
  syncControl($('dbMin'), Math.round(s.dbMin));
  syncControl($('dbMax'), Math.round(s.dbMax));
  $('dbMinVal').textContent = s.dbMin.toFixed(0);
  $('dbMaxVal').textContent = s.dbMax.toFixed(0);
  lastVfoHz = s.vfoOffsetHz;

  // De-emphasis and stereo are only meaningful in the FM modes; shown greyed
  // elsewhere so the setting stays discoverable without implying it does
  // anything to SSB — the same choice the desktop panel makes.
  const fm = (s.mode === 'NFM' || s.mode === 'WFM');
  $('deemph').disabled = !fm;
  $('stereo').disabled = !fm;
  syncControl($('deemph'), String(s.deemphasisIndex));
  if (document.activeElement !== $('stereo')) $('stereo').checked = s.stereoEnabled;

  if (document.activeElement !== $('nr')) $('nr').checked = s.nrEnabled;
  syncControl($('nrStrength'), s.nrStrength);
  $('nrVal').textContent = Math.round(s.nrStrength * 100) + '%';
  if (document.activeElement !== $('notch')) $('notch').checked = s.notchEnabled;
  syncControl($('notchFreq'), Math.round(s.notchFreqHz));
  $('notchVal').textContent = s.notchFreqHz.toFixed(0) + ' Hz';
  if (document.activeElement !== $('autoNotch')) $('autoNotch').checked = s.autoNotch;
  $('anState').textContent =
    s.autoNotch && s.autoNotchEngaged ? '(on ' + s.autoNotchFreqHz.toFixed(0) + ' Hz)' : '';

  reflectSource(s);
  reflectExtras(s);
  reflectTransmit(s);
  reflectTracks(s);
  reflectPlugins(s);
  reflectImages(s);
  reflectCatalogue(s);
  reflectSplitters();

  // RDS, shown only when there is something to show.
  const showRds = s.mode === 'WFM' && (s.rdsSynced || s.pilotLocked);
  $('rds').classList.toggle('hidden', !showRds);
  if (showRds) {
    const bits = [];
    bits.push('<div><span class="dim">Pilot</span> ' + (s.pilotLocked ? 'locked' : '-') + '</div>');
    bits.push('<div><span class="dim">Stereo</span> ' + (s.stereoActive ? 'yes' : 'no') + '</div>');
    bits.push('<div><span class="dim">PS</span> ' + esc(s.rdsPsValid ? s.rdsPs : '-') + '</div>');
    bits.push('<div><span class="dim">PI</span> ' +
      (s.rdsPiValid ? '0x' + s.rdsPi.toString(16).toUpperCase() : '-') + '</div>');
    // The raw programme-type CODE, not a name: the code-to-name table differs
    // between RDS and RBDS and the receiver deliberately does not pick one.
    bits.push('<div><span class="dim">PTY</span> ' + s.rdsPty + '</div>');
    bits.push('<div><span class="dim">Groups</span> ' + s.rdsGroups +
      ' <span class="dim">err</span> ' + s.rdsErrors + '</div>');
    if (s.rdsRadioText) {
      bits.push('<div class="rt"><span class="dim">RT</span> ' + esc(s.rdsRadioText) + '</div>');
    }
    $('rds').innerHTML = bits.join('');
  }
  if (s.mode !== currentMode) {
    currentMode = s.mode;
    Array.from($('modes').children).forEach((b) => {
      b.classList.toggle('on', b.dataset.mode === s.mode);
    });
  }
}

)JS";

// --- THE TRANSMIT KEY (0.95.1) ----------------------------------------------
//
// A PTT, HELD - not a switch, and the difference is the whole of why this is
// allowed to exist. The server's key expires by itself after
// core::Transmitter::kRemotePttHoldMs, so what keeps a radio keyed is this
// page CONTINUING to say so every PTT_REPEAT_MS. A tab that is closed, hidden,
// backgrounded, frozen by a phone or simply disconnected stops extending the
// hold, and the transmitter opens the key without needing to be told.
//
// WHY THE RELEASES ARE BOUND TO THE WINDOW AND NOT TO THE BUTTON. A pointerup
// delivered after the pointer has left the key never reaches the key, so
// "I dragged my thumb off the button" would be the one gesture in this page
// that leaves a transmitter keyed. Every listener that can mean "this browser
// has stopped being a hand on a key" releases: the pointer coming up anywhere,
// the gesture being cancelled, the window losing focus, and the tab being
// hidden.
//
// AND THE SESSION GOING (0.99.35). stopPolling() (kAppJs3) calls pttRelease():
// every caller of it is the page losing its session or signing out - a 401
// from any request, the sign-in form coming up, LOG OUT - and reflectTransmit()
// below, the one automatic release, runs only from the status poller that
// stopPolling() has just stopped. Before this a key held when the session went
// (a web password changed at the desk revokes every session) kept its
// keep-alive POSTing transmitPtt:true twice a second into a page showing its
// sign-in form, until the pointer happened to come up. The server refused
// every one, so no RF resulted - but a page must not keep asserting a key it
// can no longer close. pttRelease() is a no-op when nothing is held, and its
// own release POST answering 401 re-enters stopPolling() harmlessly.
// tests/test_web_server.cpp testLosingTheSessionMidHoldLetsGoOfTheKey.
constexpr char kAppJs2p[] = R"JS(
const PTT_REPEAT_MS = 500;
let pttDown = false, pttTimer = null;

function pttSend(on) { control({ transmitPtt: on }); }

function pttPress(e) {
  const b = $('ptt');
  if (!b || b.disabled || pttDown) return;
  // Without this the browser claims a long press as a scroll or a text
  // selection and the gesture never becomes a key at all.
  if (e && e.cancelable) e.preventDefault();
  pttDown = true;
  b.classList.add('on');
  pttSend(true);
  pttTimer = setInterval(() => { pttSend(true); }, PTT_REPEAT_MS);
}

function pttRelease() {
  if (!pttDown) return;
  pttDown = false;
  if (pttTimer !== null) { clearInterval(pttTimer); pttTimer = null; }
  const b = $('ptt');
  if (b) b.classList.remove('on');
  // Sent even if it fails: the hold expires on its own, so a release that
  // cannot be delivered costs two seconds rather than a transmission.
  pttSend(false);
}

function pttSetup() {
  const b = $('ptt');
  if (!b) return;
  b.addEventListener('pointerdown', pttPress);
  b.addEventListener('touchstart', pttPress, { passive: false });
  // A long press on a phone raises the context menu over the key, which eats
  // the pointerup that would have released it.
  b.addEventListener('contextmenu', (e) => e.preventDefault());
  window.addEventListener('pointerup', pttRelease);
  window.addEventListener('pointercancel', pttRelease);
  window.addEventListener('touchend', pttRelease);
  window.addEventListener('touchcancel', pttRelease);
  window.addEventListener('blur', pttRelease);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) pttRelease();
  });
}

function reflectTransmit(s) {
  const b = $('ptt');
  if (!b) return;
  const avail = !!s.transmitAvailable;
  b.disabled = !avail;
  // A key that can no longer be closed must not be left holding itself down.
  // The transmitter going away while somebody is leaning on the key is
  // exactly the moment this page has to let go.
  if (!avail && pttDown) pttRelease();
  b.classList.toggle('on', pttDown || !!s.transmitting);
  const hold = s.transmitRemoteHold || 0;
  $('pttState').textContent =
    !avail ? 'not available - no transmitter open, or remote transmit not allowed at the desk'
           : (s.transmitting
                ? (hold > 0 ? 'ON AIR - held for another ' + hold + ' ms' : 'ON AIR')
                : 'ready');
}
)JS";

constexpr char kAppJs3[] = R"JS(
// --- Audio ------------------------------------------------------------------
// Raw 16-bit PCM arrives as an endless chunked response; Web Audio plays it.
// Scheduling is explicit rather than handing the stream to an <audio> element,
// because an <audio> element buffers for smoothness and would put the sound
// seconds behind the spectrum next to it.
let audioCtx = null, audioAbort = null, nextPlayTime = 0, pcmTail = null;

// How far ahead of the clock to keep the queue. Under this and any jitter
// becomes a dropout; much over it and the audio lags the waterfall visibly.
const AUDIO_LEAD = 0.25;

function stopListening() {
  if (audioAbort) { audioAbort.abort(); audioAbort = null; }
  if (audioCtx) { audioCtx.close(); audioCtx = null; }
  pcmTail = null;
  $('listen').textContent = 'Listen';
}

function playChunk(bytes) {
  // A chunk can split a sample across two reads; carry the odd byte over.
  let data = bytes;
  if (pcmTail && pcmTail.length) {
    data = new Uint8Array(pcmTail.length + bytes.length);
    data.set(pcmTail, 0);
    data.set(bytes, pcmTail.length);
  }
  const usable = data.length - (data.length % 2);
  pcmTail = usable < data.length ? data.slice(usable) : null;
  if (!usable) return;

  const view = new DataView(data.buffer, data.byteOffset, usable);
  const frames = usable / 2;
  const buf = audioCtx.createBuffer(1, frames, 48000);
  const ch = buf.getChannelData(0);
  for (let i = 0; i < frames; i++) ch[i] = view.getInt16(i * 2, true) / 32767;

  const src = audioCtx.createBufferSource();
  src.buffer = buf;
  src.connect(audioCtx.destination);
  const now = audioCtx.currentTime;
  // If we have fallen behind (a stall, a backgrounded tab), restart the
  // schedule at now + lead rather than piling up buffers that are already late.
  if (nextPlayTime < now + 0.02) nextPlayTime = now + AUDIO_LEAD;
  src.start(nextPlayTime);
  nextPlayTime += buf.duration;
}

async function startListening() {
  // An AudioContext may only be created from a user gesture, which is why
  // this is a button and not something the page does on load.
  audioCtx = new (window.AudioContext || window.webkitAudioContext)();
  await audioCtx.resume();
  nextPlayTime = 0;
  pcmTail = null;
  audioAbort = new AbortController();
  $('listen').textContent = 'Stop audio';
  try {
    const r = await fetch('/api/audio', {
      credentials: 'same-origin',
      signal: audioAbort.signal,
    });
    if (!r.ok) {
      let msg = 'Audio unavailable.';
      try { const j = await r.json(); if (j && j.error) msg = j.error; } catch (_) {}
      $('ctlError').textContent = msg;
      stopListening();
      return;
    }
    const reader = r.body.getReader();
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      if (audioCtx) playChunk(value);
    }
  } catch (e) {
    if (e.name !== 'AbortError') $('ctlError').textContent = 'Audio stream ended.';
  }
  stopListening();
}

$('listen').addEventListener('click', () => {
  if (audioCtx) stopListening(); else startListening();
});

$('mute').addEventListener('click', () => {
  control({ muted: $('mute').getAttribute('aria-pressed') !== 'true' });
});
$('playstop').addEventListener('click', () => {
  control({ running: $('playstop').textContent === 'Start' });
});
$('tune').addEventListener('click', () => {
  const mhz = parseFloat($('centre').value);
  if (isFinite(mhz)) control({ centerHz: Math.round(mhz * 1e6) });
});
$('centre').addEventListener('keydown', (e) => {
  if (e.key === 'Enter') { e.preventDefault(); $('tune').click(); }
});
$('vfo').addEventListener('change', () => {
  control({ vfoOffsetHz: parseFloat($('vfo').value) * 1000 });
});
$('vfo').addEventListener('input', () => {
  $('vfoVal').textContent = $('vfo').value + ' kHz';
});
$('bw').addEventListener('change', () => {
  control({ bandwidthHz: BWS[parseInt($('bw').value, 10)] });
});
$('sq').addEventListener('change', () => {
  control({ squelchDb: parseFloat($('sq').value) });
});
$('sq').addEventListener('input', () => {
  $('sqVal').textContent = $('sq').value + ' dB';
});
$('vol').addEventListener('change', () => {
  control({ volume: parseFloat($('vol').value) });
});
$('vol').addEventListener('input', () => {
  $('volVal').textContent = Math.round($('vol').value * 100) + '%';
});
$('dbMin').addEventListener('change', () => {
  control({ dbMin: parseFloat($('dbMin').value) });
});
$('dbMin').addEventListener('input', () => { $('dbMinVal').textContent = $('dbMin').value; });
$('dbMax').addEventListener('change', () => {
  control({ dbMax: parseFloat($('dbMax').value) });
});
$('dbMax').addEventListener('input', () => { $('dbMaxVal').textContent = $('dbMax').value; });
$('deemph').addEventListener('change', () => {
  control({ deemphasisIndex: parseInt($('deemph').value, 10) });
});
$('stereo').addEventListener('change', () => control({ stereoEnabled: $('stereo').checked }));
$('nr').addEventListener('change', () => control({ nrEnabled: $('nr').checked }));
$('nrStrength').addEventListener('change', () => {
  control({ nrStrength: parseFloat($('nrStrength').value) });
});
$('nrStrength').addEventListener('input', () => {
  $('nrVal').textContent = Math.round($('nrStrength').value * 100) + '%';
});
$('notch').addEventListener('change', () => control({ notchEnabled: $('notch').checked }));
$('notchFreq').addEventListener('change', () => {
  control({ notchFreqHz: parseFloat($('notchFreq').value) });
});
$('notchFreq').addEventListener('input', () => {
  $('notchVal').textContent = $('notchFreq').value + ' Hz';
});
$('autoNotch').addEventListener('change', () => control({ autoNotch: $('autoNotch').checked }));
$('scan').addEventListener('click', () => control({ scanDevices: true }));
$('srcSel').addEventListener('change', () => {
  const v = $('srcSel').value;
  if (v === '' ) control({ sourceKind: 'siggen' });
  else if (v !== '__file__') {
    const cut = v.indexOf('|');
    control({ sourceKind: v.slice(0, cut), soapyArgs: v.slice(cut + 1) });
  }
});
$('antenna').addEventListener('change', () => control({ antenna: $('antenna').value }));
$('srate').addEventListener('change', () => {
  control({ sampleRateHz: parseFloat($('srate').value) });
});
$('agc').addEventListener('change', () => control({ agc: $('agc').checked }));
$('pluginFetch').addEventListener('click', () => {
  // The ONLY thing that contacts the catalogue origin, and it still happens
  // only because somebody pressed this.
  lastCatKey = '';
  control({ pluginFetch: true });
});
$('recIq').addEventListener('click', () => {
  control({ recordIq: $('recIq').textContent === 'Record IQ' });
});
$('recAudio').addEventListener('click', () => {
  control({ recordAudio: $('recAudio').textContent === 'Record audio' });
});
$('bmAdd').addEventListener('click', () => {
  const name = $('bmName').value.trim();
  if (!name) { $('ctlError').textContent = 'Give the bookmark a name first.'; return; }
  lastBmKey = '';
  control({ bookmarkAdd: name }).then(() => { $('bmName').value = ''; });
});
$('bmName').addEventListener('keydown', (e) => {
  if (e.key === 'Enter') { e.preventDefault(); $('bmAdd').click(); }
});
$('scanToggle').addEventListener('click', () => {
  const on = $('scanToggle').textContent === 'Start scan';
  const patch = { scannerActive: on };
  if (on) {
    const a = parseFloat($('scanFrom').value), b = parseFloat($('scanTo').value);
    const st = parseFloat($('scanStep').value);
    if (isFinite(a)) patch.scanStartHz = Math.round(a * 1e6);
    if (isFinite(b)) patch.scanStopHz = Math.round(b * 1e6);
    if (isFinite(st)) patch.scanStepHz = Math.round(st * 1e3);
  }
  control(patch);
});
$('scanSkip').addEventListener('click', () => control({ scannerSkip: true }));

)JS";

// (the client script continues: kAppJs3 outgrew MSVC's single-literal limit with the live-update code)
constexpr char kAppJs3b[] = R"JS(
async function pollStatus() {
  const s = await getJson('/api/status');
  if (!s) return;
  showStatus(s);
}

// What a status object does to the page - from a poll's answer or from a pushed event, the same thing.
function showStatus(s) {
  buildModes();
  reflect(s);
  $('status').innerHTML = [
    cell('Centre', fmtHz(s.centerHz)),
    cell('VFO offset', fmtHz(s.vfoOffsetHz)),
    cell('Mode', s.mode || '-'),
    cell('Bandwidth', fmtHz(s.bandwidthHz)),
    cell('Sample rate', fmtHz(s.sampleRateHz)),
    cell('Signal', s.signalDb.toFixed(1) + ' dB'),
    cell('Source', s.sourceName || '-'),
    cell('State', s.faulted ? 'FAULT' : (s.running ? 'running' : 'stopped')),
  ].join('');
}

// The wire quantises dB over a FIXED range so the encoding never has to change;
// the user's dbMin/dbMax is a DISPLAY preference. Mapping wire -> dB -> the
// user's range happens here, on the client, so moving the sliders re-colours
// what is already on screen instead of waiting for the server to re-encode.
let viewDbMin = -110, viewDbMax = 0;
let lastSpanHz = 0, lastVfoHz = 0;

// The canvases are SIZED BY CSS (they fill the centre panel), so their pixel
// buffers have to be matched to their rendered size. Without this the browser
// stretches the 300x150 default across the panel and the trace looks soft and
// the waterfall smears. Re-run on resize, and account for device pixel ratio
// so it stays sharp on a phone or a scaled display.
function fitCanvas(c) {
  const r = c.getBoundingClientRect();
  const dpr = Math.min(window.devicePixelRatio || 1, 2);
  const w = Math.max(1, Math.round(r.width * dpr));
  const h = Math.max(1, Math.round(r.height * dpr));
  if (c.width !== w || c.height !== h) { c.width = w; c.height = h; return true; }
  return false;
}
function fitCanvases() {
  fitCanvas($('spectrum'));
  // Resizing clears the waterfall's history; there is nothing to preserve it
  // from, since the pixels ARE the history.
  fitCanvas($('waterfall'));
}
window.addEventListener('resize', fitCanvases);

function binToUnit(q, wireMin, wireMax) {
  const db = wireMin + (q / 255) * (wireMax - wireMin);
  const span = (viewDbMax - viewDbMin) || 1;
  const t = (db - viewDbMin) / span;
  return t < 0 ? 0 : (t > 1 ? 1 : t);
}

// PHOSPHOR, the same tube the desktop's waterfall and spectrum are drawn on
// (src/gui/waterfall_view.cpp) - quiet phosphor at the floor, through green
// and yellow-green, to a warm cream at the top. These five are that ramp
// resampled at t = 0, 1/4, 1/2, 3/4, 1, because colormap() below spaces its
// stops EVENLY and the desktop's table does not; resampling matches the ramp
// without touching the interpolation.
//
// THE PROPERTY THIS TABLE EXISTS FOR IS UNCHANGED, and it is not a matter of
// taste: a waterfall is a MEASUREMENT, so a stronger signal must never render
// darker than a weaker one. The anchors' perceived brightness (BT.601 luma)
// strictly increases - 14.7 -> 58.1 -> 109.8 -> 169.1 -> 230.2 - so linear
// interpolation between them is monotone, exactly as the blue-to-red table
// this replaced was (4.6 -> 41.7 -> 105.1 -> 141.9 -> 145.2). The floor is
// lifted off true black so a signal a few dB above the noise stays visible.
const WF_STOPS = [[6,20,10],[14,84,40],[50,150,60],[150,200,60],[240,235,180]];
function colormap(t) {
  const s = t * (WF_STOPS.length - 1);
  const i = Math.min(WF_STOPS.length - 2, Math.floor(s));
  const f = s - i, a = WF_STOPS[i], b = WF_STOPS[i + 1];
  return [a[0] + (b[0] - a[0]) * f, a[1] + (b[1] - a[1]) * f, a[2] + (b[2] - a[2]) * f];
}

function drawSpectrum(bins, wireMin, wireMax) {
  const c = $('spectrum'), ctx = c.getContext('2d');
  const w = c.width, h = c.height, n = bins.length;
  ctx.clearRect(0, 0, w, h);

  // The VFO band, drawn first so the trace sits on top of it — the same
  // reading the desktop window gives: this is the slice being demodulated.
  if (lastSpanHz > 0) {
    const x = ((lastVfoHz / lastSpanHz) + 0.5) * w;
    ctx.fillStyle = 'rgba(255,255,255,0.11)';
    ctx.fillRect(x - 1, 0, 3, h);
    ctx.strokeStyle = 'rgba(240,168,64,0.78)';
    ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, h); ctx.stroke();
  }

  ctx.strokeStyle = '#8fd9a0';
  ctx.lineWidth = 1;
  ctx.beginPath();
  for (let i = 0; i < n; i++) {
    const x = (i / (n - 1)) * w;
    const y = h - binToUnit(bins[i], wireMin, wireMax) * h;
    if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
  }
  ctx.stroke();
}

function drawWaterfall(bins, wireMin, wireMax) {
  const c = $('waterfall'), ctx = c.getContext('2d');
  const w = c.width;
  ctx.drawImage(c, 0, 1);            // scroll everything down one row
  const row = ctx.createImageData(w, 1);
  for (let x = 0; x < w; x++) {
    const t = binToUnit(bins[Math.floor((x * bins.length) / w)], wireMin, wireMax);
    const rgb = colormap(t);
    row.data[x * 4] = rgb[0];
    row.data[x * 4 + 1] = rgb[1];
    row.data[x * 4 + 2] = rgb[2];
    row.data[x * 4 + 3] = 255;
  }
  ctx.putImageData(row, 0, 0);
}

let specBusy = false;
async function pollSpectrum() {
  // Never overlapped: on a slow link a 66 ms cadence must fall behind
  // gracefully (fewer rows), not stack requests until the pool is starved.
  if (specBusy) return;
  specBusy = true;
  try { await pollSpectrumOnce(); } finally { specBusy = false; }
}
async function pollSpectrumOnce() {
  const s = await getJson('/api/spectrum?since=' + seq);
  if (!s || !s.bins) return;
  seq = s.seq;
  if (s.spanHz) lastSpanHz = s.spanHz;
  const raw = atob(s.bins);
  const bins = new Uint8Array(raw.length);
  for (let i = 0; i < raw.length; i++) bins[i] = raw.charCodeAt(i);
  fitCanvases();
  drawSpectrum(bins, s.dbMin, s.dbMax);
  drawWaterfall(bins, s.dbMin, s.dbMax);
}

// Click the spectrum to move the VFO there — the desktop's click-to-tune. The
// x position maps to an offset from the CENTRE, which is exactly what
// vfoOffsetHz means, so no absolute-frequency arithmetic is needed.
$('spectrum').addEventListener('click', (e) => {
  if (!lastSpanHz) return;
  const r = e.currentTarget.getBoundingClientRect();
  const f = (e.clientX - r.left) / r.width;
  control({ vfoOffsetHz: Math.round((f - 0.5) * lastSpanHz) });
});

// TWO CADENCES. Status at 4 Hz is plenty for readouts and lists - but the
// waterfall grows ONE ROW per spectrum poll, so its row rate IS the poll
// rate. At 4 Hz the picture a little way down the panel is half a minute
// old while the desktop's is seconds old (user-reported as "30 s behind");
// ~15 Hz reads as live. Each response is ~2 KB on a kept-alive connection,
// so the faster cadence costs ~30 KB/s and no extra connections.
let specTimer = null;
// LIVE UPDATES (GET /api/events, server-sent events). While the stream is up the status arrives by push and the status poll slows to
// KEEPALIVE_MS: that poll is the session's heartbeat (the server counts nothing else as one), not the page's source of readouts. 500 ms and
// not slower because the engine judges the remote transmit key's keep-alive from it with a 2 s window (docs/api-0.3-additions.md 8.16): a page
// polling every 2 s would lose a held key at its first late poll. When
// the stream drops - an old browser, a proxy that buffers it, the server at its listener cap (503), a sign-out - the poll goes back to
// 250 ms at once and the stream is tried again after EVENTS_RETRY_MS. Nothing else on the page knows which of the two is feeding it.
const STATUS_POLL_MS = 250, KEEPALIVE_MS = 500, EVENTS_RETRY_MS = 10000;
let es = null, esRetry = null;
function setStatusRate(ms) {
  if (timer) clearInterval(timer);
  timer = setInterval(() => { pollStatus(); }, ms);
}
function stopEvents() {
  if (esRetry) { clearTimeout(esRetry); esRetry = null; }
  if (es) { es.close(); es = null; }
}
function startEvents() {
  esRetry = null;
  if (es || !timer || !window.EventSource) return;
  const src = new EventSource('/api/events');
  es = src;
  src.addEventListener('status', (e) => {
    if (es !== src) return;
    let s = null;
    try { s = JSON.parse(e.data); } catch (_) { return; }
    setLinkUp(true);
    if (!src.live) { src.live = true; setStatusRate(KEEPALIVE_MS); }
    showStatus(s);
  });
  src.onerror = () => {
    if (es !== src) return;
    src.close();
    es = null;
    if (timer) { setStatusRate(STATUS_POLL_MS); esRetry = setTimeout(startEvents, EVENTS_RETRY_MS); }
  };
}
function startPolling() {
  if (timer) return;
  setStatusRate(STATUS_POLL_MS);
  specTimer = setInterval(() => { pollSpectrum(); }, 66);
  pollStatus(); pollSpectrum();
  startEvents();
}
// Lets go of the transmit key too: every caller is the session going, and
// reflectTransmit's release runs only from the poller stopped here (kAppJs2p).
function stopPolling() {
  stopEvents();
  if (timer) { clearInterval(timer); timer = null; }
  if (specTimer) { clearInterval(specTimer); specTimer = null; }
  pttRelease();
}

async function refreshSession() {
  const s = await getJson('/api/session');
  if (!s) return;
  $('remote').classList.toggle('hidden', !s.reachableOffMachine);
  $('readonly').textContent = s.readOnly ? 'This page is read-only because no web password is set. Set a password in the program\'s web settings to control the receiver from here.' : '';
  $('readonly').classList.toggle('hidden', !s.readOnly);
  const needsLogin = s.authRequired && !s.authenticated;
  $('login').classList.toggle('hidden', !needsLogin);
  $('app').classList.toggle('hidden', needsLogin);
  $('logout').classList.toggle('hidden', !s.authRequired || !s.authenticated);
  roomApply(s);
  if (needsLogin) stopPolling(); else startPolling();
}

$('loginForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  showError('');
  const r = await fetch('/api/login', {
    method: 'POST',
    credentials: 'same-origin',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ username: $('user').value, password: $('pass').value }),
  });
  if (r.ok) { $('pass').value = ''; await refreshSession(); return; }
  let msg = 'Sign-in failed.';
  try { const j = await r.json(); if (j && j.error) msg = j.error; } catch (_) {}
  showError(msg);
});

$('logout').addEventListener('click', async () => {
  await fetch('/api/logout', { method: 'POST', credentials: 'same-origin' });
  stopPolling();
  await refreshSession();
});

// The knob is a face over the volume input, so it is wired once here beside
// everything else the page attaches at load. The transmit key's listeners go
// on at the same moment - several of them are on the window rather than on the
// button (see kAppJs2p), and a key whose releases were attached later than its
// press would be a key that could be held down before it could be let go.
knobSetup();
pttSetup();
refreshSession();
)JS";

constexpr char kAppJs4[] = R"JS(
// ---- THE ROOM (feat/web-secure): roles, the owner's note, the chat and the owner's moderation. Everything here that came from a person
// (a name, a chat line, a note) is put on the page as text, or - for the chat and the note, which the server has already escaped - as the
// server's escaped html.
let roomTimer = null, roomChatSeq = 0, roomRole = 'owner', roomMayTune = true;
function roomApply(s) {
  roomRole = s.role || 'owner';
  document.body.classList.toggle('listener', roomRole === 'listener');
  if (roomRole !== 'listener') document.body.classList.remove('notune');
  const badge = $('roleBadge');
  const show = !!s.authenticated && (roomRole === 'listener' || !!s.listenersEnabled);
  badge.textContent = roomRole === 'listener' ? 'listener: ' + (s.name || '') : 'owner';
  badge.classList.toggle('hidden', !show);
  $('loginHint').classList.toggle('hidden', !s.listenersEnabled);
  const wantRoom = !!s.authenticated && !!s.listenersEnabled;
  $('room').classList.toggle('hidden', !wantRoom);
  if (wantRoom && !roomTimer) { roomPoll(); roomTimer = setInterval(roomPoll, 2000); }
  if (!wantRoom && roomTimer) { clearInterval(roomTimer); roomTimer = null; roomChatSeq = 0; $('chatLog').textContent = ''; }
}
async function roomPoll() {
  const r = await getJson('/api/room');
  if (!r) return;
  roomMayTune = !!r.mayTune;
  document.body.classList.toggle('notune', !roomMayTune);
  $('roomCount').textContent = r.listeners + ' of ' + r.maxListeners;
  const note = $('roomNote');
  note.innerHTML = r.note || '';          // (escaped by the server)
  note.classList.toggle('hidden', !r.note);
  $('chatBox').classList.toggle('hidden', !r.chatEnabled);
  if (r.chatEnabled) {
    const c = await getJson('/api/chat?since=' + roomChatSeq);
    if (c && c.lines) {
      const log = $('chatLog');
      for (const l of c.lines) {
        const row = document.createElement('div');
        const who = document.createElement('b');
        who.textContent = l.name;
        const txt = document.createElement('span');
        txt.innerHTML = l.html;           // (escaped by the server)
        row.appendChild(who); row.appendChild(txt);
        log.appendChild(row);
        roomChatSeq = Math.max(roomChatSeq, l.seq);
      }
      while (log.childNodes.length > 80) log.removeChild(log.firstChild);
      if (c.lines.length) log.scrollTop = log.scrollHeight;
    }
  }
  $('adminBox').classList.toggle('hidden', roomRole !== 'owner');
  if (roomRole === 'owner') renderAdmin(await getJson('/api/admin/state'));
}
function adminButton(label, op, body) {
  const b = document.createElement('button');
  b.type = 'button';
  b.textContent = label;
  b.addEventListener('click', () => adminPost(Object.assign({ op }, body)));
  return b;
}
function renderAdmin(a) {
  if (!a) return;
  const t = $('listenerList');
  t.textContent = '';
  for (const l of a.listeners) {
    const tr = document.createElement('tr');
    const cells = [l.name, l.address, Math.round(l.signedInSeconds / 60) + ' min'];
    for (const c of cells) { const td = document.createElement('td'); td.textContent = c; tr.appendChild(td); }
    const act = document.createElement('td');
    act.appendChild(adminButton('Kick', 'kick', { name: l.name }));
    act.appendChild(adminButton('Ban', 'ban', { name: l.name }));
    tr.appendChild(act);
    t.appendChild(tr);
  }
  const bans = $('banList');
  bans.textContent = '';
  const add = (label, op, body) => {
    const span = document.createElement('span');
    span.textContent = label + ' ';
    span.appendChild(adminButton('Allow', op, body));
    span.appendChild(document.createTextNode(' '));
    bans.appendChild(span);
  };
  for (const n of a.bannedNames) add('banned name ' + n, 'unban', { name: n });
  for (const ad of a.bannedAddresses) add('banned address ' + ad, 'unbanAddress', { address: ad });
}
async function adminPost(body) {
  $('adminError').textContent = '';
  const r = await fetch('/api/admin', { method: 'POST', credentials: 'same-origin', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
  if (!r.ok) {
    let msg = 'That did not work.';
    try { const j = await r.json(); if (j && j.error) msg = j.error; } catch (_) {}
    $('adminError').textContent = msg;
  }
  roomPoll();
}
$('noteForm').addEventListener('submit', (e) => { e.preventDefault(); adminPost({ op: 'note', text: $('noteText').value }); });
$('noteClear').addEventListener('click', () => { $('noteText').value = ''; adminPost({ op: 'note', text: '' }); });
$('chatForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  $('chatError').textContent = '';
  const text = $('chatText').value;
  if (!text.trim()) return;
  const r = await fetch('/api/chat', { method: 'POST', credentials: 'same-origin', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ text }) });
  if (r.ok) { $('chatText').value = ''; roomPoll(); return; }
  let msg = 'Not sent.';
  try { const j = await r.json(); if (j && j.error) msg = j.error; } catch (_) {}
  $('chatError').textContent = msg;
});
)JS";

// The joined client script. Built once on first use — the pieces are compile
// -time constants, so there is nothing to invalidate.
const std::string& appJs() {
    static const std::string joined =
        std::string(kAppJs1) + kAppJs2 + kAppJs2t + kAppJs2x + kAppJs2b + kAppJs2c + kAppJs2d +
        kAppJs2e + kAppJs2p + kAppJs3 + kAppJs3b + kAppJs4;
    return joined;
}

}  // namespace

std::vector<std::string> localInterfaceAddresses() {
    std::vector<std::string> out;
    char host[256] = {0};
    if (::gethostname(host, sizeof(host) - 1) != 0) {
        return out;
    }
    ::addrinfo hints{};
    hints.ai_family = AF_INET;  // IPv4 only: this is a hint for a phone browser
    hints.ai_socktype = SOCK_STREAM;
    ::addrinfo* result = nullptr;
    if (::getaddrinfo(host, nullptr, &hints, &result) != 0 || result == nullptr) {
        return out;
    }
    for (const ::addrinfo* a = result; a != nullptr; a = a->ai_next) {
        if (a->ai_family != AF_INET || a->ai_addr == nullptr) {
            continue;
        }
        char text[INET_ADDRSTRLEN] = {0};
        const auto* sin = reinterpret_cast<const ::sockaddr_in*>(a->ai_addr);
        if (::inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text)) == nullptr) {
            continue;
        }
        const std::string addr(text);
        if (addr.rfind("127.", 0) == 0) {
            continue;  // loopback is never the answer to "reach me from my phone"
        }
        if (std::find(out.begin(), out.end(), addr) == out.end()) {
            out.push_back(addr);
        }
    }
    ::freeaddrinfo(result);
    return out;
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

// THE /api/status BODY, as bytes. Split out of the route (engine stage 2) so
// the one renderer is also what the golden test renders: the status is
// assembled from the published receiver snapshot elsewhere, and this turns
// it into JSON exactly as the route always did. `havePicture` answers the
// route's own question about the served image set (hasPicture below).
std::string statusJson(const RadioStatus& s,
                       const std::function<bool(std::size_t)>& havePicture) {
    nlohmann::json j;
    j["running"] = s.running;
    j["faulted"] = s.faulted;
    j["faultMessage"] = s.faultMessage;
    j["centerHz"] = s.centerHz;
    j["sampleRateHz"] = s.sampleRateHz;
    j["vfoOffsetHz"] = s.vfoOffsetHz;
    j["bandwidthHz"] = s.bandwidthHz;
    j["mode"] = s.mode;
    j["sourceName"] = s.sourceName;
    j["signalDb"] = s.signalDb;
    j["stereoActive"] = s.stereoActive;
    // The transmitter, as three separate facts: whether it is on the air,
    // whether the remote key may be closed at all, and how much of the
    // current hold is left. The page needs all three - a disabled key
    // with "no transmitter" beside it and a lit key with a hold counting
    // down are different readings, and one boolean cannot give both.
    j["transmitting"] = s.transmitting;
    j["transmitAvailable"] = s.transmitAvailable;
    j["transmitRemoteHold"] = s.transmitRemoteHoldMs;
    j["squelchDb"] = s.squelchDb;
    j["volume"] = s.volume;
    j["muted"] = s.muted;
    j["dbMin"] = s.dbMin;
    j["dbMax"] = s.dbMax;
    j["tunerDisplayStyle"] = s.tunerDisplayStyle;
    j["deemphasisIndex"] = s.deemphasisIndex;
    j["nrEnabled"] = s.nrEnabled;
    j["nrStrength"] = s.nrStrength;
    j["notchEnabled"] = s.notchEnabled;
    j["notchFreqHz"] = s.notchFreqHz;
    j["notchQ"] = s.notchQ;
    j["autoNotch"] = s.autoNotch;
    j["autoNotchEngaged"] = s.autoNotchEngaged;
    j["autoNotchFreqHz"] = s.autoNotchFreqHz;
    j["stereoEnabled"] = s.stereoEnabled;
    j["pilotLocked"] = s.pilotLocked;
    j["rdsSynced"] = s.rdsSynced;
    j["rdsPiValid"] = s.rdsPiValid;
    j["rdsPi"] = s.rdsPi;
    j["rdsPsValid"] = s.rdsPsValid;
    j["rdsPs"] = s.rdsPs;
    j["rdsRadioText"] = s.rdsRadioText;
    j["rdsPty"] = s.rdsPty;
    j["rdsTp"] = s.rdsTp;
    j["rdsTa"] = s.rdsTa;
    j["rdsGroups"] = s.rdsGroups;
    j["rdsErrors"] = s.rdsErrors;
    j["sourceKind"] = s.sourceKind;
    j["soapyArgs"] = s.soapyArgs;
    j["antenna"] = s.antenna;
    j["antennas"] = s.antennas;
    j["agcSupported"] = s.agcSupported;
    j["agc"] = s.agc;
    j["sourceBusy"] = s.sourceBusy;
    j["sourceError"] = s.sourceError;
    {
        nlohmann::json devices = nlohmann::json::array();
        for (const RadioStatus::SoapyDevice& d : s.devices) {
            devices.push_back({{"label", d.label}, {"args", d.args}, {"kind", d.kind}});
        }
        j["devices"] = std::move(devices);
        nlohmann::json gains = nlohmann::json::array();
        for (const RadioStatus::GainStage& g : s.gains) {
            gains.push_back({{"name", g.name}, {"db", g.db}, {"unit", g.unit}});
        }
        j["gains"] = std::move(gains);

        nlohmann::json marks = nlohmann::json::array();
        for (const RadioStatus::Bookmark& b : s.bookmarks) {
            marks.push_back({{"name", b.name},
                             {"freqHz", b.freqHz},
                             {"mode", b.mode},
                             {"bandwidthHz", b.bandwidthHz}});
        }
        j["bookmarks"] = std::move(marks);

        nlohmann::json lines = nlohmann::json::array();
        for (const RadioStatus::DecodedLine& d : s.decoded) {
            lines.push_back({{"plugin", d.plugin}, {"text", d.text}});
        }
        j["decoded"] = std::move(lines);

        // NaN is not representable in JSON, and nlohmann writes it as
        // null. That is exactly the wanted meaning here — "not reported" —
        // but it must be DELIBERATE rather than incidental, so it is done
        // explicitly: a number would claim an altitude, course or speed the
        // decoder never heard.
        const auto orNull = [](double v) {
            return std::isfinite(v) ? nlohmann::json(v) : nlohmann::json(nullptr);
        };
        nlohmann::json tracks = nlohmann::json::array();
        for (const RadioStatus::Track& t : s.tracks) {
            tracks.push_back({{"id", t.id},
                              {"label", t.label},
                              {"plugin", t.plugin},
                              {"latDeg", t.latDeg},
                              {"lonDeg", t.lonDeg},
                              {"altM", orNull(t.altM)},
                              {"courseDeg", orNull(t.courseDeg)},
                              {"speedMps", orNull(t.speedMps)},
                              {"ageMs", t.ageMs},
                              {"kind", t.kind},
                              {"flags", t.flags},
                              {"infoState", t.infoState},
                              {"reg", t.registration},
                              {"acType", t.acType},
                              {"acOperator", t.acOperator},
                              {"acCountry", t.acCountry}});
        }
        j["tracks"] = std::move(tracks);
        j["rxPositionSet"] = s.rxPositionSet;
        j["rxLatDeg"] = s.rxPositionSet ? nlohmann::json(s.rxLatDeg) : nlohmann::json(nullptr);
        j["rxLonDeg"] = s.rxPositionSet ? nlohmann::json(s.rxLonDeg) : nlohmann::json(nullptr);

        // What the browser's map needs to fetch and CREDIT the imagery —
        // the attribution requirement travels with the tiles or the tiles
        // do not travel.
        j["basemap"] = {{"active", s.basemap.active},
                        {"attribution", s.basemap.attribution},
                        {"minZoom", s.basemap.minZoom},
                        {"maxZoom", s.basemap.maxZoom},
                        {"tileSize", s.basemap.tileSize}};

        nlohmann::json plugins = nlohmann::json::array();
        for (const RadioStatus::Plugin& p : s.plugins) {
            plugins.push_back({{"name", p.name},
                               {"version", p.version},
                               {"licence", p.licence},
                               {"fileName", p.fileName},
                               {"loaded", p.loaded},
                               {"stopped", p.stopped},
                               {"error", p.error},
                               {"idleReason", p.idleReason},
                               {"canRequestTune", p.canRequestTune},
                               {"tuneAllowed", p.tuneAllowed},
                               {"presets", [&p]() {
                                    nlohmann::json a = nlohmann::json::array();
                                    for (const auto& ps : p.presets) {
                                        a.push_back({{"label", ps.label},
                                                     {"frequencyHz", ps.frequencyHz},
                                                     {"bandwidthHz", ps.bandwidthHz},
                                                     {"sampleRateHz", ps.sampleRateHz}});
                                    }
                                    return a;
                                }()}});
        }
        j["plugins"] = std::move(plugins);

        nlohmann::json cat = nlohmann::json::array();
        for (const RadioStatus::CatalogEntry& e : s.catalogue) {
            cat.push_back({{"id", e.id},
                           {"name", e.name},
                           {"version", e.version},
                           {"licence", e.licence},
                           {"summary", e.summary},
                           {"legalNotice", e.legalNotice},
                           {"installed", e.installed},
                           {"blockedReason", e.blockedReason}});
        }
        j["catalogue"] = std::move(cat);
    }
    j["catalogueStatus"] = s.catalogueStatus;
    j["catalogueError"] = s.catalogueError;
    j["catalogueBusy"] = s.catalogueBusy;
    j["installReport"] = s.installReport;
    j["installError"] = s.installError;
    {

        nlohmann::json images = nlohmann::json::array();
        for (std::size_t i = 0; i < s.images.size(); ++i) {
            const RadioStatus::Image& im = s.images[i];
            // hasPicture, and NOT width/height, is what says whether there
            // is anything at /api/image/<i>. Every image-decoder instance
            // is published as a slot the moment it is fitted, so the list
            // routinely carries slots with no bitmap behind them at all;
            // the page used to hang an <img> on one of those and get a
            // broken icon. This asks the served set directly, which also
            // covers the frame in which a new slot has been announced in
            // the status before its picture has been encoded.
            images.push_back({{"plugin", im.plugin},
                              {"width", im.width},
                              {"height", im.height},
                              {"complete", im.complete},
                              {"revision", im.revision},
                              {"hasPicture", havePicture(i)}});
        }
        j["images"] = std::move(images);
    }
    j["iqRecording"] = s.iqRecording;
    j["audioMutedBy"] = s.audioMutedBy;
    j["audioMutedOwnSound"] = s.audioMutedOwnSound;   // (lane MU2: additive; the names of audioMutedBy that have sound of their own)
    j["audioMutedDataOnly"] = s.audioMutedDataOnly;   // (...and those that are data decoders)
    j["audioUnderruns"] = s.audioUnderruns;
    j["audioPrimingCallbacks"] = s.audioPrimingCallbacks;
    j["audioRingMs"] = s.audioRingMs;
    j["audioRingCapacityMs"] = s.audioRingCapacityMs;
    j["audioLeadMs"] = s.audioLeadMs;
    // Always published, empty and zero included: a page that reads the
    // field only when it is present would have to treat "absent" as "the
    // receiver's own audio", and absent is also what an older build sends.
    j["audioSource"] = s.audioSource;
    j["audioPluginGaps"] = s.audioPluginGaps;
    j["audioPluginGapFrames"] = s.audioPluginGapFrames;
    j["audioRecording"] = s.audioRecording;
    j["iqBytes"] = s.iqBytes;
    j["audioBytes"] = s.audioBytes;
    j["recordDir"] = s.recordDir;
    j["recordError"] = s.recordError;
    j["recordNotice"] = s.recordNotice;
    j["scannerActive"] = s.scannerActive;
    j["scannerState"] = s.scannerState;
    j["scanStartHz"] = s.scanStartHz;
    j["scanStopHz"] = s.scanStopHz;
    j["scanStepHz"] = s.scanStepHz;
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

class WebServer::Impl {
public:
    Impl() : clock_([]() { return static_cast<std::int64_t>(std::time(nullptr)); }) {
        // R1: the names a Host header may carry besides literals and "localhost": this computer's own name.
        // (the same names the program interface accepts: net/web_guard.hpp guardHostNames)
        guard_.machineNames = guardMachineNames(sock::computerName());
    }

    ~Impl() { stop(); }

    bool setStatusProvider(StatusProvider fn) {
        if (running()) {
            return false;
        }
        status_ = std::move(fn);
        return true;
    }

    bool setSessionOpener(WebSessionOpener fn) {
        if (running()) {
            return false;
        }
        sessionOpener_ = std::move(fn);
        return true;
    }

    bool setClock(Clock fn) {
        if (running() || !fn) {
            return false;
        }
        clock_ = std::move(fn);
        return true;
    }

    // Fired once per request served, from the post-routing handler
    // (installRoutes) - the one point every request passes through whatever
    // route it hit. Called on whichever worker thread httplib served the
    // request on; the callback the engine's ServerHost supplies is one relaxed
    // counter increment (fact.web.served), safe from any thread. Set only while
    // not running, the same rule every other provider here follows.
    bool setUsageCallback(std::function<void()> fn) {
        if (running()) { return false; }
        usageCallback_ = std::move(fn);
        return true;
    }

    bool start(const WebServerConfig& cfg, std::string& error);
    void stop();

    bool running() const { return running_.load(std::memory_order_acquire); }

    int boundPort() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return boundPort_;
    }

    BindDecision decision() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return decision_;
    }

    std::size_t sessionCount() const { return room_.ownerSessions() + room_.listenerCount(now()); }
    void revokeAllSessions() { room_.revokeAll(); }
    WebRoom& room() { return room_; }
    std::size_t listenerCount() const { return room_.listenerCount(now()); }
    bool setTlsLimits(const TlsTimeouts& t, std::size_t total, std::size_t perAddress) {
        if (running()) { return false; }
        tlsTimeouts_ = t;
        tlsMaxTotal_ = total;
        tlsMaxPerAddress_ = perAddress;
        return true;
    }
    WebServer::TlsInfo tlsInfo() const {
        WebServer::TlsInfo i;
        if (!running() || !tls_) { return i; }
        i.active = true;
        i.port = tls_->boundPort();
        i.privatePort = privatePort_;
        i.fingerprintSha256 = tls_->fingerprintSha256();
        i.thumbprintSha1 = tls_->thumbprintSha1();
        i.names = tls_->certificateNames();
        i.notAfter = tls_->certificateNotAfter();
        i.selfSigned = tls_->selfSigned();
        i.keyExportable = tls_->keyExportable();
        i.stats = tls_->stats();
        return i;
    }

    void setImages(std::vector<WebImage> imgs) {
        std::lock_guard<std::mutex> lock(imageMutex_);
        images_ = std::move(imgs);
    }
    bool imageAt(std::size_t i, std::vector<std::uint8_t>& out) const {
        std::lock_guard<std::mutex> lock(imageMutex_);
        if (i >= images_.size() || images_[i].bmp.empty()) {
            return false;
        }
        out = images_[i].bmp;
        return true;
    }
    // Whether /api/image/<i> would answer with a picture rather than a 404.
    // The status carries this per slot so the page can tell a decoder that has
    // produced pixels from one that has not; deriving it from the SAME vector
    // the handler serves from is what stops the two ever disagreeing.
    bool haveImage(std::size_t i) const {
        std::lock_guard<std::mutex> lock(imageMutex_);
        return i < images_.size() && !images_[i].bmp.empty();
    }

    // The public listing (net/receiver_listing.hpp): the document is built once, when the listing is set, and served as it is; a disabled
    // listing is an empty document and the route answers 404.
    void setOpenControlForTests(bool on) { openControlForTests_.store(on); }
    void setWorkerBaseForTests(std::size_t base) { workerBaseForTests_ = base; }
    std::vector<std::string> bookmarkViewersForTests() const { return wireC_.viewerKeys(); }
    bool wireCSetCors(const std::vector<std::string>& origins, std::string& error) {   // wire-c
        if (!wireC_.setCors(origins, error)) { return false; }
        std::lock_guard<std::mutex> lock(mutex_);
        guardSetOrigins(guard_, origins);   // R1: the owner's list is also the list of other origins and host names the guard lets through
        return true;
    }
    void wireCSetMetrics(bool on) { wireC_.setMetricsEnabled(on); }   // wire-c
    void wireCPublishMetrics(const metrics::EngineSnapshot& s) {   // wire-c: the connected-browsers figure is the server's own
        metrics::EngineSnapshot x = s;
        x.connectedClients = static_cast<int>(sessionCount());
        wireC_.publishMetrics(x);
    }
    bool setReceiverListing(const ReceiverListing& listing, std::string& error) {
        error = validateListing(listing);
        if (!error.empty()) { return false; }
        std::string doc = listingJson(listing);
        std::lock_guard<std::mutex> lock(listingMutex_);
        listingDoc_ = std::move(doc);
        return true;
    }
    std::string listingDocument() const {
        std::lock_guard<std::mutex> lock(listingMutex_);
        return listingDoc_;
    }

    // --- Basemap tiles (see web_server.hpp for the shape of the whole thing) --

    std::vector<WebServer::TileRequest> takePendingTileRequests() {
        std::lock_guard<std::mutex> lock(tileMutex_);
        std::vector<WebServer::TileRequest> out(pendingTiles_.begin(), pendingTiles_.end());
        pendingTiles_.clear();
        pendingTileKeys_.clear();
        return out;
    }

    void setTile(std::uint32_t z, std::uint32_t x, std::uint32_t y,
                 std::vector<std::uint8_t> bmp) {
        std::lock_guard<std::mutex> lock(tileMutex_);
        TileEntry& e = tiles_[tileKey(z, x, y)];
        e.bmp = std::move(bmp);
        e.lastUsed = ++tileTick_;
        if (tiles_.size() <= WebServer::kMaxStoredTiles) {
            return;
        }
        // Evict the least recently served. One over the cap means one out, so
        // this is a min-scan, not a sort.
        auto oldest = tiles_.begin();
        for (auto it = tiles_.begin(); it != tiles_.end(); ++it) {
            if (it->second.lastUsed < oldest->second.lastUsed) {
                oldest = it;
            }
        }
        tiles_.erase(oldest);
    }

    void clearTiles() {
        std::lock_guard<std::mutex> lock(tileMutex_);
        tiles_.clear();
        pendingTiles_.clear();
        pendingTileKeys_.clear();
    }

    std::size_t audioListeners() const {
        return static_cast<std::size_t>(listeners_.load(std::memory_order_relaxed));
    }

    std::size_t eventListeners() const {
        return static_cast<std::size_t>(eventListeners_.load(std::memory_order_relaxed));
    }

private:
    void installRoutes(httplib::Server& svr);

    // True when this request carries a live session, or when the binding does
    // not require authentication at all.
    bool authorised(const httplib::Request& req) const;

    // WHO is asking: the owner, a listener, or nobody. `touch` is whether the request counts as the person being active (a listener's idle
    // clock); a stream re-checking its own session passes false. When nobody has to sign in (loopback, no password, no listeners) the answer
    // is the owner, as the page has always worked.
    Identity identify(const httplib::Request& req, bool touch) const;
    Identity identifyToken(const std::string& token, bool authRequired, bool touch) const;
    bool mayChange() const;   // R1: false while the server has no password (read-only)

    // THE TRUE CLIENT ADDRESS: with HTTPS on, the terminator's record of who connected (req.remote_addr is then always the loopback relay);
    // otherwise the socket's own peer. Never read from a header.
    std::string clientAddress(const httplib::Request& req) const;

    // How many audio or live-update streams may be open: the fixed floor, or room for every listener and the owner when listeners are on.
    std::size_t streamCap() const;

    // Writes a 401 with a JSON body. One place, so no handler can invent a
    // different shape the client does not understand.
    static void deny(httplib::Response& res, const std::string& message,
                     int status = 401);

    std::int64_t now() const { return clock_(); }

    StatusProvider status_;
    WebSessionOpener sessionOpener_;
    // THE ENGINE SESSION, shared by every browser. Opened by start() once the bind has succeeded and BEFORE the listener thread exists, closed
    // by stop() after that thread (and with it every handler) has ended: a handler therefore never sees it change, and needs no lock to use
    // it. Null when no opener was set, or while the server is stopped.
    std::unique_ptr<WebSession> session_;
    Clock clock_;
    std::function<void()> usageCallback_;

    mutable std::mutex mutex_;
    WebServerConfig cfg_;
    BindDecision decision_;
    int boundPort_ = -1;
    PasswordRecord record_;
    bool hasRecord_ = false;
    PasswordRecord listenerRecord_;
    bool hasListenerRecord_ = false;

    mutable WebRoom room_;
    mutable LoginThrottle throttle_;           // the OWNER's door: failures and successes of owner sign-ins only
    mutable LoginThrottle listenerThrottle_;   // the LISTENER door: kept apart so a listener's success can never clear the owner's count (R3)
    mutable LoginThrottle nameThrottle_{kMaxNameRefusals};   // listener sign-ins with the right password and a refused name (R2-08)

    // HTTPS: the terminator in front of the plain server (null when off), the plain server's private loopback port, and the limits a test sets.
    std::unique_ptr<TlsTerminator> tls_;
    int privatePort_ = -1;
    TlsTimeouts tlsTimeouts_;
    std::size_t tlsMaxTotal_ = 64;
    std::size_t tlsMaxPerAddress_ = 16;
    std::size_t workerBaseForTests_ = 0;

    // Decoded pictures, already BMP-encoded by the application.
    mutable std::mutex imageMutex_;
    std::vector<WebImage> images_;

    // The public receiver listing's document ("" = off).
    mutable std::mutex listingMutex_;
    std::string listingDoc_;

    // R1: what the Host and Origin check lets through (guarded by mutex_)
    HostOriginPolicy guard_;

    // wire-c begin: wiring lane C's web features (net/web_wire_c.hpp): the cross-origin allow-list, and what later rows add
    WebWireC wireC_;
    // wire-c end

    // Basemap tiles published by the application, and the requests waiting for
    // it. An entry with an empty bmp means the plugin said MISSING — a real
    // answer, kept so the browser can be told to stop asking.
    struct TileEntry {
        std::vector<std::uint8_t> bmp;
        std::uint64_t lastUsed = 0;
    };
    static std::uint64_t tileKey(std::uint32_t z, std::uint32_t x, std::uint32_t y) {
        return (static_cast<std::uint64_t>(z) << 58) |
               (static_cast<std::uint64_t>(y) << 29) | static_cast<std::uint64_t>(x);
    }
    // What the tile route found, mapped onto what HTTP can say.
    enum class TileLookup { Served, Missing, Pending };
    TileLookup lookupTile(std::uint32_t z, std::uint32_t x, std::uint32_t y,
                          std::vector<std::uint8_t>& out) {
        std::lock_guard<std::mutex> lock(tileMutex_);
        auto it = tiles_.find(tileKey(z, x, y));
        if (it != tiles_.end()) {
            it->second.lastUsed = ++tileTick_;
            if (it->second.bmp.empty()) {
                return TileLookup::Missing;
            }
            out = it->second.bmp;
            return TileLookup::Served;
        }
        // Not held: record the want, deduplicated, bounded. A full queue drops
        // the recording, not the response — the browser retries anyway.
        const std::uint64_t k = tileKey(z, x, y);
        if (pendingTileKeys_.insert(k).second) {
            if (pendingTiles_.size() < WebServer::kMaxQueuedTileRequests) {
                pendingTiles_.push_back({z, x, y});
            } else {
                pendingTileKeys_.erase(k);
            }
        }
        return TileLookup::Pending;
    }

    mutable std::mutex tileMutex_;
    std::unordered_map<std::uint64_t, TileEntry> tiles_;
    std::uint64_t tileTick_ = 0;
    std::deque<WebServer::TileRequest> pendingTiles_;
    std::set<std::uint64_t> pendingTileKeys_;

    // How many browsers are streaming audio right now (the cap's count). The audio itself is the engine's: read through the session.
    std::atomic<int> listeners_{0};
    // The live-update streams (GET /api/events): how many are open, and what wakes them when the server stops (a stream sleeps on the
    // condition variable between looks, never in a bare sleep, so stop() does not wait out a tick; stop() takes the mutex before it
    // notifies, so a stream that has just tested running_ cannot miss the wake-up).
    std::atomic<int> eventListeners_{0};
    std::mutex eventMutex_;
    std::condition_variable eventCv_;

    // Highest spectrum sequence this process has served. Zero at start-up,
    // which is exactly why a cursor left over from a previous run reads as
    // impossible and gets reset — see the spectrum handler.
    mutable std::atomic<std::uint64_t> maxSeenSeq_{0};

    std::unique_ptr<httplib::Server> svr_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> openControlForTests_{false};   // R1: see WebServer::allowOpenControlForTests

    // THE IDLE TICK (stage 5d): while the server runs, the engine session's results are collected every kSessionIdleTick even if no browser
    // asks for anything, so a session is never left holding results nobody reads (the table answers BUSY past 256 outstanding commands, and
    // reads results to release a safer command's slot). Every request that touches the session collects as well - this is the floor under
    // that. Started by start() with the session, joined by stop() BEFORE the session is closed.
    static constexpr std::chrono::milliseconds kSessionIdleTick{200};
    void idleLoop();
    std::thread idleThread_;
    std::mutex idleMutex_;
    std::condition_variable idleCv_;
    bool idleStop_ = false;  // under idleMutex_
};

void WebServer::Impl::idleLoop() {
    // THE HEARTBEAT (core/thread_beats.hpp, 6.27): a tick every kSessionIdleTick; a pollResults() that never returns is named.
    cascade::core::beats::Registration beat(cascade::core::beats::kThreadWebIdle);
    std::unique_lock<std::mutex> lk(idleMutex_);
    while (!idleStop_) {
        beat.beat("idle");
        idleCv_.wait_for(lk, kSessionIdleTick, [this] { return idleStop_; });
        if (idleStop_) { break; }
        lk.unlock();
        beat.beat("poll-results");
        session_->pollResults();  // (session_ is set before this thread exists and reset after it is joined)
        lk.lock();
    }
}

void WebServer::Impl::deny(httplib::Response& res, const std::string& message,
                           int status) {
    nlohmann::json j;
    j["error"] = message;
    res.status = status;
    res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
}

bool WebServer::Impl::mayChange() const {
    if (openControlForTests_.load()) { return true; }
    std::lock_guard<std::mutex> lock(mutex_);
    return decision_.authRequired;
}

bool WebServer::Impl::authorised(const httplib::Request& req) const {
    BindDecision d;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        d = decision_;
    }
    if (!d.authRequired) {
        return true;
    }
    const std::string token = cookieValue(req.get_header_value("Cookie"), kCookieName);
    Identity who;
    return room_.identify(token, now(), true, who);
}

Identity WebServer::Impl::identifyToken(const std::string& token, bool authRequired, bool touch) const {
    Identity who;
    if (!authRequired) {
        who.role = Role::Owner;
        return who;
    }
    room_.identify(token, now(), touch, who);
    return who;
}

Identity WebServer::Impl::identify(const httplib::Request& req, bool touch) const {
    bool authRequired = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        authRequired = decision_.authRequired;
    }
    return identifyToken(cookieValue(req.get_header_value("Cookie"), kCookieName), authRequired, touch);
}

std::string WebServer::Impl::clientAddress(const httplib::Request& req) const {
    if (tls_) {
        const std::string real = tls_->peerOf(req.remote_port);
        if (!real.empty()) { return real; }
    }
    return req.remote_addr;
}

std::size_t WebServer::Impl::streamCap() const {
    const RoomConfig rc = room_.config();
    return rc.listenersEnabled ? std::max(WebServer::kMaxAudioListeners, rc.maxListeners + 2) : WebServer::kMaxAudioListeners;
}

void WebServer::Impl::installRoutes(httplib::Server& svr) {
    // Headers applied to every response. nosniff because several routes serve
    // caller-influenced JSON, and no-store because nothing here is worth a
    // cache entry and a cached /api/status is a stale readout.
    // wire-c begin: an allowed cross-origin PREFLIGHT is answered before routing (204 + the model's headers); nothing else is stopped here
    svr.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
        GuardedServer::headComplete();   // R4: the head of this request is complete: the connection is no longer counted as pending
        // R1: the Host and Origin of EVERY request are checked before any route runs (DNS rebinding and cross-site posts).
        {
            GuardRequest g;
            g.method = req.method;
            g.fetchSite = req.get_header_value("Sec-Fetch-Site");
            g.apiRequest = req.path.rfind("/api/", 0) == 0;
            for (auto r = req.headers.equal_range("Host"); r.first != r.second; ++r.first) { g.hostValues.push_back(r.first->second); }
            for (auto r = req.headers.equal_range("Origin"); r.first != r.second; ++r.first) { g.originValues.push_back(r.first->second); }
            GuardVerdict v;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                v = checkHostOrigin(guard_, g);
            }
            if (v == GuardVerdict::ForeignHost) {
                deny(res, "this address is not one this page is served on", 421);
                return httplib::Server::HandlerResponse::Handled;
            }
            if (v == GuardVerdict::ForeignOrigin) {
                deny(res, "requests from another web site are refused", 403);
                return httplib::Server::HandlerResponse::Handled;
            }
        }
        return wireC_.preRouting(req, res) ? httplib::Server::HandlerResponse::Handled : httplib::Server::HandlerResponse::Unhandled;
    });
    // wire-c end
    // wire-c begin: wiring lane C's routes (net/web_wire_c.hpp): MY BOOKMARKS, and what later rows add. They use the server's own sign-in rule, its session token and its one refusal shape.
    {
        WebWireCHooks hooks;
        hooks.signedIn = [this](const httplib::Request& req) { return authorised(req); };
        hooks.isOwner = [this](const httplib::Request& req) { return identify(req, false).role == Role::Owner; };
        hooks.viewerToken = [](const httplib::Request& req) { return cookieValue(req.get_header_value("Cookie"), kCookieName); };
        hooks.keyStillValid = [this](const std::string& key) { return room_.holdsKey(key, now()); };
        hooks.mayChange = [this]() { return mayChange(); };
        hooks.deny = [](httplib::Response& res, const std::string& message, int status) { deny(res, message, status); };
        wireC_.installRoutes(svr, std::move(hooks));
    }
    // wire-c end
    svr.set_post_routing_handler(
        [this](const httplib::Request& req, httplib::Response& res) {
            wireC_.addHeaders(req, res);   // wire-c: the cross-origin headers, when an allow-list is set
            res.set_header("X-Content-Type-Options", "nosniff");
            res.set_header("Cache-Control", "no-store");
            res.set_header("Referrer-Policy", "no-referrer");
            res.set_header("X-Frame-Options", "DENY");
            // TESTER USAGE: "browser access" was used - every request that
            // reaches ANY route runs the post-routing handler, which is what
            // makes this the one hook covering the whole surface rather than
            // one route among many. GATED ON A REAL ANSWER, though: httplib
            // leaves res.status at its default 404 for a path nothing
            // matched, and this route also answers 401 for a wrong or
            // missing login - neither is a browser being USED, both are
            // scanners and failed logins, and counting them would say
            // "browser" was exercised by a tester who never opened the page.
            // The public listing's crawler (GET /status.json) is not a browser being used either.
            if (usageCallback_ && res.status != 404 && res.status != 401 && req.path != "/status.json") { usageCallback_(); }
        });

    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        // The strict policy the three-route split above buys: no inline script,
        // no inline style, no external origins of any kind, and no framing.
        res.set_header("Content-Security-Policy",
                       "default-src 'none'; script-src 'self'; style-src 'self'; "
                       "connect-src 'self'; img-src 'self' data:; font-src 'self'; "
                       "form-action 'none'; frame-ancestors 'none'; base-uri 'none'");
        res.set_content(kIndexHtml, "text/html; charset=utf-8");
    });

    // The public receiver listing: no sign-in (a directory's crawler has no cookie), no state read, nothing but the user's own typed fields.
    // Off (the default) it is a 404, indistinguishable from a path that was never served.
    svr.Get("/status.json", [this](const httplib::Request&, httplib::Response& res) {
        const std::string doc = listingDocument();
        if (doc.empty()) {
            res.status = 404;
            return;
        }
        res.set_content(doc, "application/json");
    });

    svr.Get("/app.css", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(appCss(), "text/css; charset=utf-8");
    });

    // THE THREE FACES THE BENCH IS LETTERED IN, served to the browser.
    //
    // These are the same bytes the desktop draws with - already in the binary
    // for ImGui, so serving them costs nothing but a route. Until now the
    // remote interface asked for system-ui and got whatever the visitor's
    // machine happened to have, which is how a page carrying the palette
    // exactly still did not look like the product.
    //
    // Both families are SIL Open Font License with a Reserved Font Name:
    // redistribution is granted, modification while keeping the name is not,
    // and these are handed on byte for byte. immutable, because a face never
    // changes without its bytes changing, and re-fetching three files on every
    // page load over someone's home uplink is a waste of their bandwidth.
    const auto serveFont = [](const unsigned char* data, std::size_t len,
                              httplib::Response& res) {
        res.set_header("Cache-Control", "public, max-age=31536000, immutable");
        res.set_content(reinterpret_cast<const char*>(data), len, "font/ttf");
    };
    svr.Get("/font/ui.ttf", [serveFont](const httplib::Request&, httplib::Response& res) {
        serveFont(cascade::core::fonts::uiTtf(), cascade::core::fonts::uiTtfLen(), res);
    });
    svr.Get("/font/legend.ttf", [serveFont](const httplib::Request&, httplib::Response& res) {
        serveFont(cascade::core::fonts::legendTtf(), cascade::core::fonts::legendTtfLen(), res);
    });
    svr.Get("/font/reading.ttf", [serveFont](const httplib::Request&, httplib::Response& res) {
        serveFont(cascade::core::fonts::readingTtf(), cascade::core::fonts::readingTtfLen(), res);
    });

    svr.Get("/app.js", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(appJs(), "text/javascript; charset=utf-8");
    });

    // What the client needs before it can decide whether to show a login form.
    // Unauthenticated by necessity, and it deliberately reveals nothing beyond
    // whether a credential is needed and whether this one is held - and, once held, which role it is.
    svr.Get("/api/session", [this](const httplib::Request& req, httplib::Response& res) {
        BindDecision d;
        WebServerConfig cfg;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            d = decision_;
            cfg = cfg_;
        }
        const Identity who = identify(req, true);
        nlohmann::json j;
        j["authRequired"] = d.authRequired;
        j["readOnly"] = !d.authRequired;   // R1: with no password the page can look and listen but not change anything
        j["authenticated"] = who.role != Role::None;
        j["reachableOffMachine"] = d.reachableOffMachine;
        j["role"] = who.role == Role::Owner ? "owner" : (who.role == Role::Listener ? "listener" : "none");
        j["listenersEnabled"] = cfg.listenersEnabled;
        j["secure"] = tls_ != nullptr;
        if (who.role == Role::Listener) { j["name"] = who.name; }
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

    // SIGN IN. One door for two roles. The owner's account name signs in the owner with the owner's password, exactly as before. With
    // listeners switched on, ANY OTHER NAME is a listener's chosen handle and the password is the shared listener password. Either way one
    // password derivation is paid whichever of name and password is wrong (so the two cannot be told apart by time), and a wrong answer is
    // the one message "wrong user name or password".
    svr.Post("/api/login", [this](const httplib::Request& req, httplib::Response& res) {
        // Requiring JSON is a CSRF defence as much as a parsing convenience: a
        // cross-origin HTML form can only send urlencoded, plain-text or
        // multipart bodies, so a request that reaches here with this
        // content-type came from script bound by the same-origin policy.
        if (req.get_header_value("Content-Type").rfind("application/json", 0) != 0) {
            deny(res, "expected a JSON body", 415);
            return;
        }

        const std::string client = clientAddress(req);
        const std::int64_t t = now();

        std::string user;
        std::string password;
        try {
            const nlohmann::json j = nlohmann::json::parse(req.body);
            user = j.value("username", std::string());
            password = j.value("password", std::string());
        } catch (const std::exception&) {
            deny(res, "malformed request", 400);
            return;
        }

        PasswordRecord record;
        PasswordRecord listenerRecord;
        std::string expectedUser;
        bool listenersOn = false;
        bool secure = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!hasRecord_) {
                deny(res, "no password is set on this receiver", 409);
                return;
            }
            record = record_;
            expectedUser = cfg_.username;
            listenersOn = cfg_.listenersEnabled && hasListenerRecord_;
            listenerRecord = listenerRecord_;
            secure = tls_ != nullptr;
        }

        std::string verifyError;
        const bool listenerAttempt = listenersOn && user != expectedUser;
        // THE TWO DOORS HAVE TWO COUNTERS (R3). The door is known only now, so the limit is looked at here, before any password work. A
        // listener's success clears the LISTENER counter only: the owner's failures from the same address stay, so a holder of the shared
        // listener password cannot keep resetting the owner-password limit between guesses.
        LoginThrottle& door = listenerAttempt ? listenerThrottle_ : throttle_;
        const LoginAttempt attempt(door, client, t);   // R2-03: counted while it is being checked, not only once it has failed
        if (!attempt.admitted()) {
            res.set_header("Retry-After", std::to_string(door.retryAfterSeconds(client, t)));
            deny(res, "too many failed sign-in attempts; try again later", 429);
            return;
        }
        if (listenerAttempt) {
            // R2-08: a refused NAME is not a wrong password, so it counted nowhere, and each try still cost a password check, for ever. It has a count of
            // its own, wider than the password's, so that a person trying a few taken names is not locked out.
            if (!nameThrottle_.allow(client, t)) {
                res.set_header("Retry-After", std::to_string(nameThrottle_.retryAfterSeconds(client, t)));
                deny(res, "too many failed sign-in attempts; try again later", 429);
                return;
            }
            // A BANNED ADDRESS never gets as far as a password: the ban is on the address the connection really came from. (It applies to
            // listener sign-ins only: a ban can never lock the owner out of their own receiver; the throttle covers the owner's door.)
            if (room_.isBannedAddress(client)) {
                room_.audit(AuditKind::RefusedJoin, std::string(), t);
                deny(res, "this address is not allowed to join", 403);
                return;
            }
            if (!verifyPassword(password, listenerRecord, verifyError)) {
                listenerThrottle_.recordFailure(client, t);
                deny(res, "wrong user name or password", 401);
                return;
            }
            std::string token;
            std::string issueError;
            const JoinResult jr = room_.joinListener(t, user, client, expectedUser, token, issueError);
            if (jr == JoinResult::BadName || jr == JoinResult::ReservedName || jr == JoinResult::NameTaken || jr == JoinResult::BannedName ||
                jr == JoinResult::BannedAddress) {
                nameThrottle_.recordFailure(client, t);
            }
            switch (jr) {
                case JoinResult::Ok:
                    break;
                case JoinResult::BadName:
                    deny(res, "choose a name of 1 to 24 letters, digits, spaces, dots, dashes or underscores", 400);
                    return;
                case JoinResult::ReservedName:
                    deny(res, "that name is not available", 400);
                    return;
                case JoinResult::NameTaken:
                    deny(res, "someone is already listening under that name", 409);
                    return;
                case JoinResult::BannedAddress:
                case JoinResult::BannedName:
                    deny(res, "you are not allowed to join", 403);
                    return;
                case JoinResult::Full:
                    res.set_header("Retry-After", "30");
                    deny(res, "the listener limit has been reached; try again later", 503);
                    return;
                case JoinResult::Disabled:
                    deny(res, "wrong user name or password", 401);
                    return;
                case JoinResult::Error:
                    deny(res, "could not create a session (" + issueError + ")", 500);
                    return;
            }
            listenerThrottle_.recordSuccess(client);
            nameThrottle_.recordSuccess(client);
            res.set_header("Set-Cookie", std::string(kCookieName) + "=" + token + cookieAttributes(secure));
            nlohmann::json j;
            j["ok"] = true;
            j["role"] = "listener";
            res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            return;
        }

        // verifyLogin, not `user == expectedUser && verifyPassword(...)`: that
        // spelling short-circuits, and answering a wrong user name without
        // paying the derivation makes the two cases tell themselves apart by
        // TIMING, which is exactly what the one shared message below exists to
        // prevent.
        const bool ok = verifyLogin(user, password, expectedUser, record, verifyError);
        if (!ok) {
            throttle_.recordFailure(client, t);
            // One message for a wrong user AND a wrong password: telling them
            // apart confirms which account names exist.
            deny(res, "wrong user name or password", 401);
            return;
        }

        std::string token;
        std::string issueError;
        if (!room_.issueOwner(t, token, issueError)) {
            deny(res, "could not create a session (" + issueError + ")", 500);
            return;
        }
        throttle_.recordSuccess(client);
        res.set_header("Set-Cookie", std::string(kCookieName) + "=" + token +
                                         cookieAttributes(secure));
        nlohmann::json j;
        j["ok"] = true;
        j["role"] = "owner";
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

    svr.Post("/api/logout", [this](const httplib::Request& req, httplib::Response& res) {
        const std::string token = cookieValue(req.get_header_value("Cookie"), kCookieName);
        room_.revoke(token, now());
        wireC_.forgetViewer(token);   // wire-c: what this sign-in kept (my bookmarks) goes with it
        // Expire the cookie regardless, so a token this server has never heard
        // of does not linger in the browser.
        res.set_header("Set-Cookie", std::string(kCookieName) + "=" +
                                         cookieAttributes(tls_ != nullptr) +
                                         "; Max-Age=0");
        nlohmann::json j;
        j["ok"] = true;
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

    svr.Get("/api/status", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authorised(req)) {
            deny(res, "sign in first");
            return;
        }
        const Identity who = identify(req, true);
        // ONLY THE OWNER'S PAGE IS THE KEEP-ALIVE. The engine judges the remote transmit key by this heartbeat, and a listener polling its
        // own status must never stand in for an owner's page that has frozen with the key down.
        if (session_ && who.role == Role::Owner) {
            // The page is alive: its keep-alive, and only this - the session's own heartbeat. (The results of what the page posted are
            // collected here too: the status poll is the one request a page keeps making.)
            session_->heartbeat();
            session_->pollResults();
        }
        RadioStatus s;
        if (status_) {
            s = status_();
        }
        if (who.role == Role::Listener) { redactForListener(s); }
        res.set_content(statusJson(s, [this](std::size_t i) { return haveImage(i); }),
                        "application/json");
    });

    // LIVE UPDATES: the status the page polls for, pushed as server-sent events (text/event-stream) when it changes.
    //
    // PLAIN HTTP, NO NEW LIBRARY: a chunked content provider that never ends, exactly as the audio stream is. THE SAME RULES AS EVERY
    // OTHER ROUTE: the cookie gate (authorised(): no cookie, no stream) and the bind policy that decided who may reach this port at all;
    // a stream is also re-checked against the session store on every look, so a sign-out, an expiry or a revoke ends it within a tick.
    //
    // NOT A HEARTBEAT. The web session's keep-alive is the authorised /api/status poll and nothing else (web_session.hpp), and a stream
    // held open by a frozen tab must not stand in for a page that is alive, so this route never calls session_->heartbeat(). The page
    // keeps a slow status poll for that while the stream is up (kAppJs3).
    //
    // NO BUSY LOOP: a look every kEventTick on a condition variable that stop() also signals; it sends only when the JSON differs from
    // what this listener last got, plus a comment line when kEventHeartbeat passes in silence (it keeps proxies from closing an idle
    // stream and finds a vanished peer: the write fails). At most kMaxEventListeners at once; the next is answered 503.
    svr.Get("/api/events", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authorised(req)) {
            deny(res, "sign in first");
            return;
        }
        const Identity firstWho = identify(req, true);
        const int before = eventListeners_.fetch_add(1, std::memory_order_acq_rel);
        if (before >= static_cast<int>(streamCap())) {
            eventListeners_.fetch_sub(1, std::memory_order_acq_rel);
            deny(res, "too many live-update listeners", 503);
            return;
        }
        struct Stream {
            std::string token;
            std::string last;
            bool first = true;
            bool listener = false;
            std::chrono::steady_clock::time_point lastSend{};
        };
        auto st = std::make_shared<Stream>();
        st->token = cookieValue(req.get_header_value("Cookie"), kCookieName);
        st->listener = firstWho.role == Role::Listener;
        res.set_header("X-Accel-Buffering", "no");
        res.set_chunked_content_provider(
            "text/event-stream",
            [this, st](std::size_t /*offset*/, httplib::DataSink& sink) {
                if (!st->first) {
                    std::unique_lock<std::mutex> lk(eventMutex_);
                    eventCv_.wait_for(lk, WebServer::kEventTick, [this] { return !running_.load(std::memory_order_acquire); });
                }
                if (!running_.load(std::memory_order_acquire)) { return false; }  // server stopping: end the stream
                BindDecision d;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    d = decision_;
                }
                // signed out, expired, kicked or banned: the stream ends. (touch = false: a stream is not the person being active.)
                if (d.authRequired && identifyToken(st->token, true, false).role == Role::None) { return false; }
                RadioStatus s;
                if (status_) { s = status_(); }
                if (st->listener) { redactForListener(s); }
                std::string json = statusJson(s, [this](std::size_t i) { return haveImage(i); });
                const auto t = std::chrono::steady_clock::now();
                std::string out;
                if (st->first) { out += "retry: 3000\n\n"; }
                if (json != st->last) {
                    out += "event: status\ndata: " + json + "\n\n";  // (statusJson's dump has no line break: one data line)
                    st->last = std::move(json);
                } else if (t - st->lastSend >= WebServer::kEventHeartbeat) {
                    out += ": keep-alive\n\n";
                }
                st->first = false;
                if (out.empty()) { return true; }
                st->lastSend = t;
                return sink.write(out.data(), out.size());
            },
            [this](bool) { eventListeners_.fetch_sub(1, std::memory_order_acq_rel); });
    });

    // Live audio as an endless chunked response of 16-bit little-endian PCM.
    //
    // WHY RAW PCM AND NOT A CODEC. Every codec worth streaming is either
    // patent-encumbered (AAC) or a new vendored dependency with its own
    // licence to clear, and the standing posture on this project is to stay
    // well clear of that line. Raw 48 kHz mono at 16 bits is 96 kB/s, which is
    // nothing on a LAN — the case this feature is actually for — and the
    // browser needs no decoder at all, only Web Audio.
    svr.Get("/api/audio", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authorised(req)) {
            deny(res, "sign in first");
            return;
        }
        // The audio is the ENGINE'S (stage 5e): read through the server's session, one cursor per listener. A server with no session has
        // none to give - the same answer a control request gets.
        if (!session_) {
            deny(res, "the receiver is not available to this server", 503);
            return;
        }
        // Claim a slot BEFORE committing to the stream; each listener parks an
        // HTTP worker thread for as long as it listens.
        const int before = listeners_.fetch_add(1, std::memory_order_acq_rel);
        if (before >= static_cast<int>(streamCap())) {
            listeners_.fetch_sub(1, std::memory_order_acq_rel);
            deny(res, "too many listeners", 503);
            return;
        }

        // Start at LIVE, not at the oldest buffered sample: a listener joining
        // a radio wants what is being received now, not two seconds of history
        // it then stays behind by for ever. A cursor of 0 is how the table's
        // read_audio is asked to join live: the first read copies nothing and
        // sets the cursor to the stream's present.
        auto cursor = std::make_shared<std::uint64_t>(0);
        struct AudioGuard {
            std::string token;
            bool authRequired = false;
            std::chrono::steady_clock::time_point checked = std::chrono::steady_clock::now();
        };
        auto guard = std::make_shared<AudioGuard>();
        guard->token = cookieValue(req.get_header_value("Cookie"), kCookieName);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            guard->authRequired = decision_.authRequired;
        }

        res.set_chunked_content_provider(
            "audio/L16;rate=48000;channels=1",
            [this, cursor, guard](std::size_t /*offset*/, httplib::DataSink& sink) {
                if (!running_.load(std::memory_order_acquire)) {
                    return false;  // server stopping: end the stream cleanly
                }
                // A KICK, A BAN, A SIGN-OUT OR A LIMIT ends the audio too, within a quarter of a second (touch = false: listening is not
                // the person being active, so an abandoned tab's audio does not keep its session alive past the idle limit).
                const auto nowSteady = std::chrono::steady_clock::now();
                if (guard->authRequired && nowSteady - guard->checked >= std::chrono::milliseconds(250)) {
                    guard->checked = nowSteady;
                    if (identifyToken(guard->token, true, false).role == Role::None) { return false; }
                }
                // 100 ms per read. Small enough to keep latency low, large
                // enough that the per-chunk overhead is irrelevant.
                constexpr std::size_t kChunkSamples = 4800;
                float samples[kChunkSamples];
                std::uint64_t dropped = 0;
                // (session_ is set before the listener exists and reset after every handler has ended - the same guarantee the control
                // route relies on.)
                const int read = session_->readAudio(cursor.get(), samples, kChunkSamples, &dropped);
                if (read < 0) {
                    return false;  // the engine will not serve audio: end the stream
                }
                const std::size_t got = static_cast<std::size_t>(read);
                if (got == 0) {
                    // Nothing new yet. Sleeping here is correct rather than
                    // lazy: this is the listener's OWN worker thread, and
                    // spinning would burn a core per listener to no purpose.
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    return true;
                }
                std::vector<std::uint8_t> pcm(2 * got);
                floatToPcm16le(samples, got, pcm.data());
                return sink.write(reinterpret_cast<const char*>(pcm.data()), pcm.size());
            },
            [this](bool) { listeners_.fetch_sub(1, std::memory_order_acq_rel); });
    });

    // One decoded picture as a 24-bit BMP. Separate from the status poll
    // because a picture is hundreds of kilobytes; the browser refetches only
    // when the revision in the status changes.
    svr.Get(R"(/api/image/(\d+))", [this](const httplib::Request& req,
                                          httplib::Response& res) {
        if (!authorised(req)) {
            deny(res, "sign in first");
            return;
        }
        std::size_t index = 0;
        try {
            index = static_cast<std::size_t>(std::stoul(req.matches[1].str()));
        } catch (const std::exception&) {
            deny(res, "bad image index", 400);
            return;
        }
        std::vector<std::uint8_t> bmp;
        if (!imageAt(index, bmp)) {
            deny(res, "no such image", 404);
            return;
        }
        res.set_content(reinterpret_cast<const char*>(bmp.data()), bmp.size(),
                        "image/bmp");
    });

    // One basemap tile as a 24-bit BMP. Three honest answers: 200 with the
    // tile, 202 "not here yet — ask again" (which is also what RECORDS the
    // want; see the header), and 404 for a tile the plugin said will never
    // exist, so the browser can stop asking.
    svr.Get(R"(/api/tile/(\d+)/(\d+)/(\d+))",
            [this](const httplib::Request& req, httplib::Response& res) {
        if (!authorised(req)) {
            deny(res, "sign in first");
            return;
        }
        std::uint32_t z = 0, x = 0, y = 0;
        try {
            z = static_cast<std::uint32_t>(std::stoul(req.matches[1].str()));
            x = static_cast<std::uint32_t>(std::stoul(req.matches[2].str()));
            y = static_cast<std::uint32_t>(std::stoul(req.matches[3].str()));
        } catch (const std::exception&) {
            deny(res, "bad tile address", 400);
            return;
        }
        // The XYZ grid is 2^z tiles each way, and the key packs z into 6 bits
        // with x and y into 29 each — z above 22 is beyond every real tile
        // server anyway and would not fit either constraint.
        if (z > 22u || x >= (1u << z) || y >= (1u << z)) {
            deny(res, "bad tile address", 400);
            return;
        }
        std::vector<std::uint8_t> bmp;
        switch (lookupTile(z, x, y, bmp)) {
            case TileLookup::Served:
                res.set_content(reinterpret_cast<const char*>(bmp.data()), bmp.size(),
                                "image/bmp");
                return;
            case TileLookup::Missing:
                deny(res, "no such tile", 404);
                return;
            case TileLookup::Pending: {
                nlohmann::json j;
                j["pending"] = true;
                res.status = 202;
                res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
                return;
            }
        }
    });

    svr.Post("/api/control", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authorised(req)) {
            deny(res, "sign in first");
            return;
        }
        // R1: a server with NO password is read-only. Anything this route does (tune, start, stop, record, install or remove a plugin,
        // bookmarks, the transmit key) is refused until the owner sets a password, so a page that reaches the server by any trick cannot move it.
        if (!mayChange()) {
            deny(res, kReadOnlyText, 403);
            return;
        }
        // Same CSRF reasoning as /api/login, and it matters more here: this is
        // the endpoint that moves the radio.
        if (req.get_header_value("Content-Type").rfind("application/json", 0) != 0) {
            deny(res, "expected a JSON body", 415);
            return;
        }
        // A LISTENER MAY LOOK AND LISTEN. Every operation is refused for one unless the server switch lets listeners tune, and then
        // only the tuning fields (frequency, mode, bandwidth) are let through; nothing else is ever opened to a listener (the transmit
        // key included: it is not a tuning field, and the heartbeat that keeps a key alive is the owner's page alone).
        const Identity who = identify(req, true);
        if (who.role == Role::Listener && !room_.config().listenersMayTune) {
            room_.audit(AuditKind::RefusedOp, who.name, now());
            deny(res, "listeners can look and listen but cannot control the receiver", 403);
            return;
        }
        ControlRequest cr;
        std::string error;
        if (!parseControlRequest(req.body, cr, error)) {
            deny(res, error, 400);
            return;
        }
        if (who.role == Role::Listener && !listenerMayTune(cr)) {
            room_.audit(AuditKind::RefusedOp, who.name, now());
            deny(res, "listeners may only tune: frequency, mode and bandwidth", 403);
            return;
        }
        // THE KEY IS THE ONE REQUEST THAT IS NOT SIMPLY QUEUED. Everything
        // else here is "ask the application to do this when it next looks",
        // which is right for a control that moves a receiver and wrong for
        // one that puts RF out of a connector: a queued key request would sit
        // there being true while the operator opened a transmitter, and would
        // then be applied to a radio that appeared after it was asked for.
        // So a key is refused against the status the application is
        // publishing RIGHT NOW, and the refusal is a sentence rather than a
        // silence.
        //
        // This is a gate, not the decision. The application checks again
        // before it applies anything (its own snapshot can be a frame newer
        // than this one), and core::Transmitter refuses a key with no radio
        // behind it whatever either of them thinks.
        if (cr.transmitPtt.value_or(false)) {
            RadioStatus s;
            if (status_) {
                s = status_();
            }
            if (!s.transmitAvailable) {
                // Since engine stage 4 (API 0.2) transmitAvailable is the
                // local operator's consent: a transmitter open AND "Allow
                // remote transmit" ticked on the Transmit page at the desk.
                deny(res,
                     "the key cannot be closed from here: there is no transmitter open, or remote "
                     "transmit is not allowed at the desk",
                     409);
                return;
            }
        }
        // THE HAND-OVER: translated here, on this HTTP thread, into the commands a desktop widget would send, and submitted to the engine's
        // session in one batch (net/web_session.hpp). A server with no session to give (no opener, or a stopped one) cannot carry a
        // control, and says so: 503, never a 202 for a request nobody holds.
        if (!session_) {
            deny(res, "the receiver is not available to this server", 503);
            return;
        }
        // TRANSMIT (lane E20B): while anything of transmit is open, a change from a page that is not the transmit operator's own consented session - a listener's
        // always - is turned down with the reason (a key release in it is still handed on).
        std::string heldFor;
        const ControlHandOver handed = handOverControl(*session_, cr, nullptr, who.role == Role::Listener, &heldFor);
        if (handed == ControlHandOver::Refused) {
            room_.audit(AuditKind::RefusedOp, who.name, now());
            deny(res, heldFor, 409);
            return;
        }
        if (handed != ControlHandOver::Handed) {
            deny(res, "the receiver's state could not be read just now; try again", 503);
            return;
        }
        // 202, not 200: this has been accepted, not carried out. The radio is
        // moved by the engine in its next pass, and the browser sees the
        // result through /api/status like every other observer — which is also
        // what keeps the page honest if a clamp changes the value it asked for.
        res.status = 202;
        nlohmann::json j;
        j["accepted"] = true;
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

    // THE ROOM: who is here, the owner's note, the optional chat, and the owner's moderation. Everything a person typed is escaped before it
    // leaves net/web_users.cpp, none of it reaches a file, a log or a report, and a refused operation is audited without its content.
    svr.Get("/api/room", [this](const httplib::Request& req, httplib::Response& res) {
        const Identity who = identify(req, true);
        if (who.role == Role::None) {
            deny(res, "sign in first");
            return;
        }
        const RoomConfig rc = room_.config();
        const OwnerNote note = room_.note();
        nlohmann::json j;
        j["role"] = who.role == Role::Owner ? "owner" : "listener";
        if (who.role == Role::Listener) { j["name"] = who.name; }
        j["listenersEnabled"] = rc.listenersEnabled;
        j["listeners"] = rc.listenersEnabled ? room_.listenerCount(now()) : 0;
        j["maxListeners"] = rc.listenersEnabled ? rc.maxListeners : 0;
        j["mayTune"] = who.role == Role::Owner || (rc.listenersEnabled && rc.listenersMayTune);
        j["chatEnabled"] = rc.listenersEnabled && rc.chatEnabled;
        j["chatSeq"] = room_.chatSeq();
        j["noteSeq"] = note.seq;
        j["note"] = note.html;   // (escaped)
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

    svr.Get("/api/chat", [this](const httplib::Request& req, httplib::Response& res) {
        const Identity who = identify(req, true);
        if (who.role == Role::None) {
            deny(res, "sign in first");
            return;
        }
        const RoomConfig rc = room_.config();
        std::uint64_t since = 0;
        if (req.has_param("since")) {
            try { since = std::stoull(req.get_param_value("since")); } catch (const std::exception&) { since = 0; }
        }
        nlohmann::json j;
        j["enabled"] = rc.listenersEnabled && rc.chatEnabled;
        j["seq"] = room_.chatSeq();
        nlohmann::json lines = nlohmann::json::array();
        if (rc.listenersEnabled && rc.chatEnabled) {
            for (const ChatLine& l : room_.chatSince(since)) {
                nlohmann::json o;
                o["seq"] = l.seq;
                o["t"] = l.t;
                o["name"] = l.name;
                o["owner"] = l.owner;
                o["html"] = l.html;   // escaped: the page may put it in as it is
                lines.push_back(std::move(o));
            }
        }
        j["lines"] = std::move(lines);
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

    svr.Post("/api/chat", [this](const httplib::Request& req, httplib::Response& res) {
        const Identity who = identify(req, true);
        if (who.role == Role::None) {
            deny(res, "sign in first");
            return;
        }
        // R2-12: a page with no password is read-only, and that covers the room's chat and controls too.
        if (!mayChange()) {
            deny(res, kReadOnlyText, 403);
            return;
        }
        if (req.get_header_value("Content-Type").rfind("application/json", 0) != 0) {
            deny(res, "expected a JSON body", 415);
            return;
        }
        std::string text;
        try {
            const nlohmann::json j = nlohmann::json::parse(req.body);
            text = j.value("text", std::string());
        } catch (const std::exception&) {
            deny(res, "malformed request", 400);
            return;
        }
        switch (room_.postChat(who, text, now())) {
            case ChatResult::Ok: {
                nlohmann::json j;
                j["ok"] = true;
                res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
                return;
            }
            case ChatResult::Disabled: deny(res, "chat is off", 403); return;
            case ChatResult::Empty: deny(res, "nothing to send", 400); return;
            case ChatResult::TooLong: deny(res, "that message is too long (200 bytes at most)", 413); return;
            case ChatResult::BadText: deny(res, "that message is not valid text", 400); return;
            case ChatResult::RateLimited:
                res.set_header("Retry-After", std::to_string(kChatWindowSeconds));
                deny(res, "slow down: a few messages every ten seconds", 429);
                return;
        }
    });

    // THE OWNER'S VIEW: the live listeners (with the addresses they came from: this is the one place an address is shown, to the owner, live),
    // the bans and the audit trail.
    svr.Get("/api/admin/state", [this](const httplib::Request& req, httplib::Response& res) {
        const Identity who = identify(req, true);
        if (who.role == Role::None) {
            deny(res, "sign in first");
            return;
        }
        if (who.role != Role::Owner) {
            room_.audit(AuditKind::RefusedOp, who.name, now());
            deny(res, "only the owner can do that", 403);
            return;
        }
        std::uint64_t since = 0;
        if (req.has_param("since")) {
            try { since = std::stoull(req.get_param_value("since")); } catch (const std::exception&) { since = 0; }
        }
        nlohmann::json j;
        nlohmann::json ls = nlohmann::json::array();
        for (const ListenerInfo& l : room_.listeners(now())) {
            nlohmann::json o;
            o["name"] = l.name;
            o["address"] = l.address;
            o["signedInSeconds"] = l.signedInSeconds;
            o["idleSeconds"] = l.idleSeconds;
            ls.push_back(std::move(o));
        }
        j["listeners"] = std::move(ls);
        j["bannedNames"] = room_.bannedNames();
        j["bannedAddresses"] = room_.bannedAddresses();
        nlohmann::json au = nlohmann::json::array();
        for (const AuditEvent& e : room_.auditSince(since)) {
            nlohmann::json o;
            o["seq"] = e.seq;
            o["t"] = e.t;
            o["kind"] = auditWord(e.kind);
            o["name"] = e.name;
            au.push_back(std::move(o));
        }
        j["audit"] = std::move(au);
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

    svr.Post("/api/admin", [this](const httplib::Request& req, httplib::Response& res) {
        const Identity who = identify(req, true);
        if (who.role == Role::None) {
            deny(res, "sign in first");
            return;
        }
        if (who.role != Role::Owner) {
            room_.audit(AuditKind::RefusedOp, who.name, now());
            deny(res, "only the owner can do that", 403);
            return;
        }
        // R2-12: a page with no password is read-only, and that covers the room's chat and controls too.
        if (!mayChange()) {
            deny(res, kReadOnlyText, 403);
            return;
        }
        if (req.get_header_value("Content-Type").rfind("application/json", 0) != 0) {
            deny(res, "expected a JSON body", 415);
            return;
        }
        std::string op, name, address, text;
        try {
            const nlohmann::json j = nlohmann::json::parse(req.body);
            op = j.value("op", std::string());
            name = j.value("name", std::string());
            address = j.value("address", std::string());
            text = j.value("text", std::string());
        } catch (const std::exception&) {
            deny(res, "malformed request", 400);
            return;
        }
        const std::int64_t t = now();
        ModResult m;
        bool ok = true;
        if (op == "kick") {
            m = room_.kick(name, t);
            ok = m.ok;
        } else if (op == "ban") {
            // Bans the NAME and, when that listener is on, the ADDRESS it came from.
            std::string addr;
            for (const ListenerInfo& l : room_.listeners(t)) {
                if (foldCase(l.name) == foldCase(name)) { addr = l.address; }
            }
            m = room_.banName(name, t);
            ok = m.ok;
            if (ok && !addr.empty()) { m.ended += room_.banAddress(addr, t).ended; }
        } else if (op == "banAddress") {
            m = room_.banAddress(address, t);
            ok = m.ok;
        } else if (op == "unban") {
            ok = room_.unbanName(name, t);
        } else if (op == "unbanAddress") {
            ok = room_.unbanAddress(address, t);
        } else if (op == "note") {
            const ChatResult r = room_.setNote(text, t);
            if (r == ChatResult::TooLong) { deny(res, "that note is too long (200 bytes at most)", 413); return; }
            if (r != ChatResult::Ok) { deny(res, r == ChatResult::Disabled ? "listeners are off" : "that note is not valid text", 400); return; }
        } else {
            deny(res, "unknown operation", 400);
            return;
        }
        if (!ok) {
            deny(res, "could not do that (no such entry, a bad name, or the list is full)", 400);
            return;
        }
        nlohmann::json j;
        j["ok"] = true;
        j["ended"] = m.ended;
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

    svr.Get("/api/spectrum", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authorised(req)) {
            deny(res, "sign in first");
            return;
        }
        SpectrumSnapshot snap;
        if (req.has_param("since")) {
            try {
                snap.seq = std::stoull(req.get_param_value("since"));
            } catch (const std::exception&) {
                snap.seq = 0;  // an unparseable cursor means "send me anything"
            }
        }
        // A CURSOR FROM THE FUTURE CAN ONLY BE A CURSOR FROM A PREVIOUS RUN.
        // Frame sequence numbers restart at zero when the application does, so
        // a browser left open across a restart - an upgrade, a crash, or the
        // user simply closing and reopening the receiver - would otherwise go
        // on asking for a frame newer than any that will ever be produced. The
        // status poll keeps working, so the page looks alive while the
        // spectrum and waterfall stay frozen for ever, and only a manual
        // reload fixes it. Treating an impossible cursor as "start again" is
        // what makes every already-open page recover by itself.
        if (snap.seq > maxSeenSeq_.load(std::memory_order_relaxed)) {
            snap.seq = 0;
        }
        // THE ENGINE'S FRAME (stage 5e): the table's read_spectrum through the server's session, whatever the window is doing. No session,
        // no frame - the same "nothing new" a stopped receiver gives.
        const bool fresh = session_ ? session_->readSpectrum(snap) : false;
        if (fresh) {
            // A BROWSER WAS SERVED A SPECTRUM FRAME: the stage a session that is used only
            // through the web reaches instead of "audio" (core/health_events.hpp, Milestone).
            // Counted once a session by the ledger; the process remembers, so the common
            // path past the first frame is one atomic load.
            if (!cascade::core::health::reached(cascade::core::health::Milestone::WebSpectrum)) {
                cascade::core::health::noteReached(cascade::core::health::Milestone::WebSpectrum);
            }
            // Highest sequence this PROCESS has served, which is what makes
            // the test above mean "impossible" rather than merely "large".
            std::uint64_t seen = maxSeenSeq_.load(std::memory_order_relaxed);
            while (snap.seq > seen &&
                   !maxSeenSeq_.compare_exchange_weak(seen, snap.seq,
                                                      std::memory_order_relaxed)) {
            }
        }
        nlohmann::json j;
        j["seq"] = snap.seq;
        j["fresh"] = fresh;
        j["dbMin"] = kSpectrumDbMin;
        j["dbMax"] = kSpectrumDbMax;
        if (fresh) {
            j["centerHz"] = snap.centerHz;
            j["spanHz"] = snap.spanHz;
            const std::vector<std::uint8_t> q = quantiseSpectrum(snap.dbBins);
            j["bins"] = base64Encode(q);
        }
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });

}

bool WebServer::Impl::start(const WebServerConfig& cfg, std::string& error) {
    stop();
    error.clear();

    const BindDecision d = evaluateBind(cfg);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cfg_ = cfg;
        decision_ = d;
        guard_.openPage = !d.authRequired;   // R2-04, R2-05
        boundPort_ = -1;
        hasRecord_ = false;
        record_ = PasswordRecord{};
        if (!cfg.passwordRecord.empty()) {
            std::string parseError;
            hasRecord_ = PasswordRecord::parse(cfg.passwordRecord, record_, parseError);
        }
        hasListenerRecord_ = false;
        listenerRecord_ = PasswordRecord{};
        if (cfg.listenersEnabled && !cfg.listenerPasswordRecord.empty()) {
            std::string parseError;
            hasListenerRecord_ = PasswordRecord::parse(cfg.listenerPasswordRecord, listenerRecord_, parseError);
        }
    }
    if (!d.allowed()) {
        error = d.reason;
        return false;
    }

    // Sessions do not survive a restart: the binding, and possibly the
    // password, may have just changed, and anyone holding a token should have
    // to prove themselves against the new configuration.
    {
        RoomConfig rc;
        rc.listenersEnabled = cfg.listenersEnabled;
        rc.maxListeners = static_cast<std::size_t>(std::max(cfg.maxListeners, 1));
        rc.idleSeconds = cfg.listenerIdleSeconds;
        rc.sessionSeconds = cfg.listenerSessionSeconds;
        rc.listenersMayTune = cfg.listenersMayTune;
        rc.chatEnabled = cfg.chatEnabled;
        room_.configure(rc);   // (empties the room: sessions, bans, chat, note and audit never survive a restart)
    }
    throttle_.clear();
    listenerThrottle_.clear();
    nameThrottle_.clear();

    // HTTPS: the certificate is made or found BEFORE anything is bound, so a certificate that cannot be had fails the start cleanly.
    std::unique_ptr<TlsTerminator> tls;
    if (cfg.tlsEnabled) {
        tls = std::make_unique<TlsTerminator>();
        TlsOptions to;
        to.thumbprint = cfg.tlsCertThumbprint;
        to.certFile = cfg.tlsCertFile;
        to.keyName = cfg.tlsKeyName;
        tls->setTimeouts(tlsTimeouts_);
        tls->setMaxConnections(tlsMaxTotal_, tlsMaxPerAddress_);
        if (!tls->prepare(to, error)) {
            error = "HTTPS: " + error;
            return false;
        }
    }

    // R4 (security review 2): a plain httplib::Server with a total time for reading one request and a per-address cap on connections that have shown no request head (net/web_conn_guard.hpp).
    svr_ = std::make_unique<GuardedServer>();
    {
        // R2-02 (security review of 24 November): THE WORKERS ARE SIZED FOR WHAT CAN HOLD ONE, and are all started at once. An audio stream and a live-update
        // stream each park a worker for as long as they are open, and a connection that has said nothing parks one until the library gives up on it (5 s); one
        // address may have maxPendingPerAddress of those. The rest of the figure is left for the page's own requests. The library's pool adds a thread only when
        // it sees none idle at the moment a connection arrives, which a burst of connections gets past, so nothing here is left to be added later.
        const std::size_t base = workerBaseForTests_ != 0 ? workerBaseForTests_ : std::max<std::size_t>(8, std::thread::hardware_concurrency());
        const std::size_t workers = base + 2 * streamCap() + ConnLimits{}.maxPendingPerAddress;
        svr_->new_task_queue = [workers]() { return new httplib::ThreadPool(workers, workers); };
    }
    // WITHOUT THIS, A THROWING HANDLER IS AN EMPTY 500 AND NOTHING ELSE —
    // no message, no route, nothing in any log. That is the difference
    // between a two-minute diagnosis and an afternoon: a serialisation
    // failure in the status handler takes the whole browser UI down, and
    // the only visible symptom is that the page stops updating. The message
    // goes to the application's console; the browser is told which request
    // failed and no more (R2-11: an exception's text can name a folder or a
    // file of this computer, and the browser need not be on it).
    svr_->set_exception_handler([](const httplib::Request& req,
                                   httplib::Response& res,
                                   std::exception_ptr ep) {
        std::string what = "unknown exception";
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
        }
        std::fprintf(stderr, "cascade: web handler threw on %s %s: %s\n",
                     req.method.c_str(), req.path.c_str(), what.c_str());
        std::fflush(stderr);
        // THE SERVER SURVIVED A HANDLER THAT THREW (the answer below is the 500):
        // a recovery the usage record counts, once a session - `recovered.webroute`.
        // On a web worker thread, never a signal thread; the word is all of it (the
        // route and the message above stay on this console).
        cascade::core::health::noteRecovered(cascade::core::health::Recovered::WebRoute);
        nlohmann::json j;
        j["error"] = "this request failed inside FoxSDR";
        j["path"] = req.path;
        res.status = 500;
        res.set_content(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
    });
    svr_->set_payload_max_length(kMaxPayloadBytes);
    // Without these a single stalled peer holds a worker thread indefinitely.
    svr_->set_read_timeout(kClientIoTimeout);
    svr_->set_write_timeout(kClientIoTimeout);
    installRoutes(*svr_);

    // With HTTPS the plain server is bound to THIS MACHINE ONLY, on a port the system picks: nothing off the machine can reach it, so plain
    // HTTP is never offered to the network while HTTPS is on. The public port belongs to the terminator, started last.
    int port = -1;
    if (tls) {
        port = svr_->bind_to_any_port("127.0.0.1");
        if (port < 0) {
            error = "could not bind the private loopback port the HTTPS terminator relays to";
            svr_.reset();
            return false;
        }
        privatePort_ = port;
    } else {
        port = svr_->bind_to_port(d.effectiveAddress.c_str(), cfg.port) ? cfg.port : -1;
    }
    if (port < 0) {
        error = "could not bind " + d.effectiveAddress + ":" + std::to_string(cfg.port) +
                " — another program is probably already using that port";
        svr_.reset();
        return false;
    }

    // THE ENGINE SESSION, opened now that the bind has succeeded and before a single handler can run: opened by the thread that starts the
    // server, closed by the one that stops it (stop() below, after the listener thread has joined). A server that cannot be given one is
    // refused like a port it cannot bind - nothing has been listening yet, so nothing is torn down but the listener.
    if (sessionOpener_) {
        session_ = sessionOpener_("web");
        if (!session_) {
            error = "the engine has no session to give the web page (its session limits are reached)";
            // The bound socket is released by stop() (a Server that was bound and never listened still owns its descriptor, and destroying
            // it does not close it - a leaked bind would hold the port for the life of the process).
            svr_->stop();
            svr_.reset();
            return false;
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        boundPort_ = port;
    }
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this]() {
        // THE LISTENER: httplib's accept loop runs inside listen_after_bind() for the server's whole life - a declared wait
        // ("accept"), registered so the inventory is complete and the report's `beats` section shows the server is up. The
        // handlers run on httplib's own pool threads, which this product does not own and cannot beat for.
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadWebListen);
        beat.wait(cascade::core::beats::kWaitAccept);
        svr_->listen_after_bind();
    });
    if (session_) {
        {
            std::lock_guard<std::mutex> lk(idleMutex_);
            idleStop_ = false;
        }
        idleThread_ = std::thread([this]() { idleLoop(); });
    }
    svr_->wait_until_ready();
    if (tls) {
        tls_ = std::move(tls);
        std::string tlsError;
        if (!tls_->start(d.effectiveAddress, cfg.port, privatePort_, tlsError)) {
            error = tlsError;
            stop();
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        boundPort_ = tls_->boundPort();
    }
    return true;
}

void WebServer::Impl::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        // Not running. A half-constructed server from a failed start still
        // needs releasing, which the reset below does.
        svr_.reset();
        return;
    }
    // Wake the live-update streams: they sleep on this, and end at once when they see running_ is false.
    { std::lock_guard<std::mutex> lk(eventMutex_); }
    eventCv_.notify_all();
    // THE TERMINATOR FIRST: closing the public connections ends the relays and with them the plain server's workers that were parked on
    // them, so the plain server's own stop below finds nothing left to wait for.
    if (tls_) { tls_->stop(); }
    if (svr_) {
        svr_->stop();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    {
        std::lock_guard<std::mutex> lk(idleMutex_);
        idleStop_ = true;
    }
    idleCv_.notify_all();
    if (idleThread_.joinable()) {
        idleThread_.join();
    }
    svr_.reset();
    tls_.reset();
    privatePort_ = -1;
    room_.clear();
    // THE ENGINE SESSION CLOSES HERE, with the last thread of the server gone (so no handler is using it) and the cookie sessions revoked.
    // THIS IS WHAT RELEASES THE TRANSMIT KEY when the server goes away while a browser still holds it: the table opens the key a closed
    // session held at the start of its next pass. It replaces the release this stop used
    // to queue for the application to find, and the pull's "is the server running" check. It is closed only on a server that was running,
    // so the stop() at the top of start() cannot put a phantom close in front of a client's first request - there is no session yet then.
    session_.reset();
    std::lock_guard<std::mutex> lock(mutex_);
    boundPort_ = -1;
}

// ---------------------------------------------------------------------------
// WebServer — thin forwarding shell, so httplib stays in this file alone
// ---------------------------------------------------------------------------

WebServer::WebServer() : impl_(std::make_unique<Impl>()) {}
WebServer::~WebServer() = default;

bool WebServer::setStatusProvider(StatusProvider fn) {
    return impl_->setStatusProvider(std::move(fn));
}
bool WebServer::setSessionOpener(WebSessionOpener fn) {
    return impl_->setSessionOpener(std::move(fn));
}

bool WebServer::setUsageCallback(std::function<void()> fn) {
    return impl_->setUsageCallback(std::move(fn));
}
bool WebServer::setClock(Clock fn) { return impl_->setClock(std::move(fn)); }
bool WebServer::start(const WebServerConfig& cfg, std::string& error) {
    return impl_->start(cfg, error);
}
void WebServer::stop() { impl_->stop(); }
void WebServer::allowOpenControlForTests(bool on) { impl_->setOpenControlForTests(on); }
void WebServer::setWorkerBaseForTests(std::size_t base) { impl_->setWorkerBaseForTests(base); }
std::vector<std::string> WebServer::bookmarkViewersForTests() const { return impl_->bookmarkViewersForTests(); }
bool WebServer::running() const { return impl_->running(); }
int WebServer::boundPort() const { return impl_->boundPort(); }
BindDecision WebServer::decision() const { return impl_->decision(); }
std::size_t WebServer::sessionCount() const { return impl_->sessionCount(); }
void WebServer::revokeAllSessions() { impl_->revokeAllSessions(); }
std::size_t WebServer::audioListeners() const { return impl_->audioListeners(); }
WebRoom& WebServer::room() { return impl_->room(); }
std::size_t WebServer::listenerCount() const { return impl_->listenerCount(); }
WebServer::TlsInfo WebServer::tlsInfo() const { return impl_->tlsInfo(); }
bool WebServer::setTlsLimits(const TlsTimeouts& t, std::size_t total, std::size_t perAddress) {
    return impl_->setTlsLimits(t, total, perAddress);
}
std::size_t WebServer::eventListeners() const { return impl_->eventListeners(); }
void WebServer::setImages(std::vector<WebImage> images) {
    impl_->setImages(std::move(images));
}
bool WebServer::setReceiverListing(const ReceiverListing& listing, std::string& error) {
    return impl_->setReceiverListing(listing, error);
}
bool WebServer::setCors(const std::vector<std::string>& origins, std::string& error) { return impl_->wireCSetCors(origins, error); }   // wire-c
void WebServer::setMetricsEnabled(bool on) { impl_->wireCSetMetrics(on); }   // wire-c
void WebServer::publishMetrics(const cascade::net::metrics::EngineSnapshot& snapshot) { impl_->wireCPublishMetrics(snapshot); }   // wire-c
std::vector<WebServer::TileRequest> WebServer::takePendingTileRequests() {
    return impl_->takePendingTileRequests();
}
void WebServer::setTile(std::uint32_t z, std::uint32_t x, std::uint32_t y,
                        std::vector<std::uint8_t> bmp) {
    impl_->setTile(z, x, y, std::move(bmp));
}
void WebServer::clearTiles() { impl_->clearTiles(); }

}  // namespace cascade::net
