// FoxSDR anonymous usage endpoint (Cloudflare Worker + Analytics Engine).
//
// Receives one report per application launch, describing the session that
// just ended. See PRIVACY.md for the payload; the short version is that it
// carries no personal data, and this Worker is written so that it cannot
// start doing so by accident.
//
// WHAT THIS DELIBERATELY DOES NOT DO:
//
//   - It never reads or writes request.headers.get('cf-connecting-ip'),
//     request.cf.country, or anything else derived from the connection. The
//     IP necessarily reaches the edge because that is how TCP works; nothing
//     here records it, and Analytics Engine rows contain no field that could.
//   - It writes no logs. A console.log of the request would put the IP into
//     the tail buffer, which is the usual way "we don't store IPs" turns out
//     not to be true.
//   - It stores nothing per user beyond the counters below, keyed by an
//     install id the user's machine generated at random and can delete.
//
// COUNTING USERS: index1 is the install id, and unique installs are read with
//   SELECT count(DISTINCT index1) FROM foxsdr_usage
// NOT with uniq(), which is approximate and reads low on small samples.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

import {
  MAX_FIRST_SESSION_BODY, MAX_JOURNAL_BODY, MAX_RADIO_FAIL_BODY, validateBeat, validateRadioMessage,
} from './radio-reports.js';

const MAX_BODY = 4096;          // a report is a few hundred bytes
const ID_RE = /^[0-9a-f]{32}$/; // exactly what newInstallId() produces

// Bounded, so a hostile client cannot write unbounded strings into the
// dataset. Everything is a coarse label; none of it is free text from a user.
function clamp(v, max) {
  return typeof v === 'string' ? v.slice(0, max) : '';
}
// The SDR model as it is stored (blob4): every token that could name a unit, a
// machine or a network - one holding = : / \ or @, or four dot-separated
// numbers - is dropped, and a model with nothing left is "other". The client
// does the same from 0.99.88 (core::scrubModel); this is for the copies already
// installed, whose native-radio fallback sent a row's args as its model: the
// 30 days to 2026-10-24 stored "serial=170204A600", "rtltcp=garage.lan:1234"
// and "uri=ip:192.168.1.9" among others.
function scrubModel(v) {
  if (typeof v !== 'string') return '';
  const kept = [];
  let dropped = false;
  for (const t of v.split(/[\s,;]+/)) {
    if (t === '') continue;
    if (/[=:/\\@]/.test(t) || /^\d+\.\d+\.\d+\.\d+$/.test(t)) { dropped = true; continue; }
    kept.push(t);
  }
  if (kept.length === 0) return dropped ? 'other' : '';
  return kept.join(' ');
}
// THE UPDATE CHANNEL (field-early-warning): the Updates section's setting, `stable` or `beta`,
// and nothing else. Anything that is not exactly one of the two words - another spelling, a
// number, an array, a longer string - is "not reported" ('') and the rest of the record is still
// written. Kept apart from `ch` (blob8), which is where the copy came from (store, installer...).
function updateChannel(v) {
  return v === 'stable' || v === 'beta' ? v : '';
}

function windowWord(v) {
  return v === 'new' || v === 'legacy' ? v : '';
}

// THE EXIT PHASE (0.99.119): the sentinel's own phase words (core/sentinel.cpp sentinelPhaseLabel, core/telemetry.cpp exitPhaseWord), each alone or
// with `.signal` for a session a signal ended (Linux). A closed list: anything else is "not reported" ('') and the rest of the record is written.
const EXIT_PHASES = ['starting', 'building-app', 'creating-window', 'first-frame', 'running', 'shutdown-saving', 'shutdown-receiver',
  'shutdown-plugins', 'shutdown-marker', 'shutdown-window', 'finished'];
const EXIT_PHASE_WORDS = new Set([...EXIT_PHASES, ...EXIT_PHASES.map((w) => `${w}.signal`)]);

function exitPhaseWord(v) {
  return typeof v === 'string' && EXIT_PHASE_WORDS.has(v) ? v : '';
}

// THE PLUGIN MENUS (0.99.119): which plugin menus the new window is using, `simple` or `expert` and nothing else; anything else is "not reported" ('').
function pluginMenusWord(v) {
  return v === 'simple' || v === 'expert' ? v : '';
}

function num(v, max) {
  const n = Number(v);
  return Number.isFinite(n) && n >= 0 ? Math.min(Math.floor(n), max) : 0;
}

// DISPLAY STALLS: how many times the client's hang watchdog classified a freeze
// as the display driver's (not the application's) and the server has not yet
// been told. One bare integer; see PRIVACY.md "Display stalls".
//
// Returns the count, or null when the client did not send a USABLE one - and
// null is "not reported", which is not zero. Old clients never send the field,
// and a record whose count is the wrong shape is treated the same way rather
// than rejected (the rest of the record is still good, and a bad optional field
// must not cost a session's length) or coerced to 0 (which would read as "this
// install measured its stalls and had none"). Deliberately STRICT, unlike
// num() above: only a JSON number counts, so "3", true, [], {} and null are all
// "not reported". Fractions are floored and anything above MAX_STALLS is
// clamped to it, so a hostile client cannot write an unbounded number.
const MAX_STALLS = 100000;  // the application's own cap (StallLedger::kMaxCount)
function stallCount(v) {
  if (typeof v !== 'number' || !Number.isFinite(v) || v < 0) { return null; }
  return Math.min(Math.floor(v), MAX_STALLS) || 0;  // || 0 turns -0 into 0
}

// UNCLEAN EXITS BY CAUSE (0.99.69): `crashes` has always counted every session that
// never wrote its clean-exit marker, and that is a fault, a kill from outside, the
// operating system closing the session, or an ending nothing can explain. The
// client now sends four more lifetime counters beside it - exits_died, exits_killed,
// exits_ended, exits_unknown (PRIVACY.md, "How an unclean exit ended") - whose sum is
// the unclean exits counted since 0.99.69.
//
// ABSENT IS NOT ZERO, and this follows the convention `stalls` and `health` set
// above rather than inventing another (-1 in the doubles would have been a second
// way of saying the same thing): a marker BLOB (blob14) that is '1' only when the
// client sent a usable split, and doubles that hold 0 otherwise. A row written by
// an application older than 0.99.69, or by this Worker before it knew the fields,
// has blob14 = '' and four zeros that mean "not measured", never "none ended
// that way" - so a reader asks for blob14 = '1' and treats every other row as
// unmeasured.
//
// Returns [died, killed, ended, unknown], or null when the client did not send a
// usable split. USABLE is all-or-nothing and strict, like stallCount: all four
// present, each a JSON NUMBER that is finite and not negative (a string, true,
// null, an array or an object is not); a fraction is floored and anything above
// MAX_EXITS clamped. A split with only some of the four, or whose four add up to
// more than the `crashes` beside them, was not written by the application (its
// classes are only ever counted with an unclean exit, so they cannot outnumber
// them) and is treated as not reported; the rest of the record is still stored.
const MAX_EXITS = 1e6;  // the bound `crashes` has (double2)
const EXIT_FIELDS = ['exits_died', 'exits_killed', 'exits_ended', 'exits_unknown'];
function exitSplit(body) {
  const out = [];
  for (const name of EXIT_FIELDS) {
    const v = body[name];
    if (typeof v !== 'number' || !Number.isFinite(v) || v < 0) { return null; }
    out.push(Math.min(Math.floor(v), MAX_EXITS) || 0);
  }
  if (out[0] + out[1] + out[2] + out[3] > num(body.crashes, MAX_EXITS)) { return null; }
  return out;
}

// FAILURES THAT ARE NOT CRASHES (0.99.64): a radio that would not open, no sound
// output, an update or a plugin install that failed - counted, never described.
// The client sends ONE string of `token=count` pairs, e.g.
// "radio_fail.rtlsdr.busy=2,sound_ok.wasapi=1" (PRIVACY.md, "Failures that are not
// crashes"). THIS FILE IS WHAT KEEPS ARBITRARY TEXT OUT OF THE DATASET: a token is
// stored only if it is exactly an event of the vocabulary below followed by one
// word from each of that event's lists, and a hostile client can therefore write
// nothing here but combinations of those words and counts of 1..999.
//
// The vocabulary is held to the application's own (src/core/health_events.cpp)
// and to PRIVACY.md by tests/test_health_events.cpp, in both directions: it is
// STRICT JSON between the two markers so that test can read it. A word added to
// the application is added here FIRST - a word this file does not know is
// dropped, so deploy this Worker before shipping a client that sends one.
// BEGIN HEALTH VOCABULARY
const HEALTH_EVENTS = [
  { "name": "reached", "qualifiers": [["launched", "window", "enumerated", "streaming", "audio", "webspectrum", "working"]] },
  { "name": "scan_none", "qualifiers": [] },
  { "name": "radio_open", "qualifiers": [["rtlsdr", "hackrf", "airspy", "airspyhf", "sdrplay", "mirisdr", "rx888", "pluto", "aor", "hydrasdr", "rtltcp", "soapy", "soundcard", "other"]] },
  { "name": "radio_data", "qualifiers": [["rtlsdr", "hackrf", "airspy", "airspyhf", "sdrplay", "mirisdr", "rx888", "pluto", "aor", "hydrasdr", "rtltcp", "soapy", "soundcard", "other"]] },
  { "name": "radio_fail", "qualifiers": [["rtlsdr", "hackrf", "airspy", "airspyhf", "sdrplay", "mirisdr", "rx888", "pluto", "aor", "hydrasdr", "rtltcp", "soapy", "soundcard", "other"], ["busy", "driver", "bind", "absent", "timeout", "vendor", "rate", "control", "other"]] },
  { "name": "sound_ok", "qualifiers": [["mme", "dsound", "wasapi", "wdmks", "asio", "alsa", "jack", "oss", "coreaudio", "none", "other"]] },
  { "name": "sound_fail", "qualifiers": [["mme", "dsound", "wasapi", "wdmks", "asio", "alsa", "jack", "oss", "coreaudio", "none", "other"], ["nodevice", "busy", "format", "host", "other"]] },
  { "name": "upd_check", "qualifiers": [] },
  { "name": "upd_dl", "qualifiers": [] },
  { "name": "upd_verify", "qualifiers": [] },
  { "name": "upd_run", "qualifiers": [] },
  { "name": "plug_cat", "qualifiers": [] },
  { "name": "plug_inst", "qualifiers": [["net", "hash", "write", "other"]] },
  { "name": "plug_load", "qualifiers": [["abi", "retired", "load"]] },
  { "name": "rec_fail", "qualifiers": [] },
  { "name": "setup", "qualifiers": [["usable", "wrong-driver", "vendor-missing", "not-visible", "no-device", "not-checked"], ["rtlsdr", "airspy", "airspyhf", "hackrf", "sdrplay", "usrp", "lime", "none"]] },
  { "name": "upd_step", "qualifiers": [["shown", "download", "verified", "install", "notnow", "off"]] },
  { "name": "slow", "qualifiers": [["events", "frame-start", "pre-draw", "plugin-panels", "toolbar", "rail", "spectrum", "patch", "status", "dialogs", "polls", "saves", "render", "present", "recorder", "plugins-reload", "startup", "other"], ["250ms", "1s", "5s"]] },
  { "name": "recovered", "qualifiers": [["audio", "reopen", "srcthread", "vendorcall", "ringdrop", "dspexc", "cfgsave", "enumchild", "pluginapi", "webroute", "patchload", "sdrenum", "sdrlost", "audiolead", "viewport", "readerleak", "closeleak", "linkstranded", "streamrestart", "tunerretry", "latecall", "scanlimit", "usbstuck", "ratesdefault", "gainrefused", "ppmrefused", "iqfilegone", "cataloguebad", "catstop", "filekept", "takeheader", "sentinelgone", "displaywatch", "devlatch", "softgl", "pluginfault", "pluginquarantine", "pluginwedge", "pluginoveruse", "threadwedge", "companioncrash", "companionstall", "companionbreak", "companiongaveup", "streamback", "streamfail", "usbreopen", "usbreopenfail", "pluginload"]] }
];
// END HEALTH VOCABULARY

// The application's own bounds (health::kMaxBaseTokens, kMaxRadioFailTokens,
// kMaxSlowTokens, kMaxRecoveredTokens, kMaxCount, kMaxEncodedBytes): a record that
// exceeds them was not written by it. The failure families carry at most
// MAX_HEALTH_BASE_TOKENS distinct tokens; `slow` and `recovered` have caps of their
// own, and over them the WORST are kept (healthParse).
const MAX_HEALTH_CHARS = 832;
const MAX_HEALTH_BASE_TOKENS = 24;
const MAX_HEALTH_RADIO_FAIL_TOKENS = 8;
const MAX_HEALTH_SLOW_TOKENS = 8;
const MAX_HEALTH_RECOVERED_TOKENS = 8;
const MAX_HEALTH_COUNT = 999;

// Every legal token, expanded, in written order -> its rank in that order. The
// rank is the sort key, so what is stored is always the canonical text.
const HEALTH_RANK = (() => {
  const rank = new Map();
  for (const ev of HEALTH_EVENTS) {
    let names = [ev.name];
    for (const words of ev.qualifiers) {
      names = names.flatMap((n) => words.map((w) => `${n}.${w}`));
    }
    for (const n of names) { rank.set(n, rank.size); }
  }
  return rank;
})();

// The record's `health` string, strictly parsed. Returns null when the client
// did not send a USABLE one - "not reported", which is not "reported nothing" -
// else { text, counts }: `text` the canonical re-encoding of what was legal in
// it, `counts` token -> n. Only a JSON string counts (a number, null, an array,
// an object or a boolean is not reported); an empty string is a real "nothing
// failed"; a string with no legal pair in it, or longer than the application
// ever writes, is not reported. A string with SOME legal pairs keeps those and
// drops the rest, so a client one vocabulary ahead still reports what this
// Worker understands. Repeats are merged, counts are clamped to 1..999, and no
// more than MAX_HEALTH_BASE_TOKENS distinct failure tokens (MAX_HEALTH_RADIO_FAIL_TOKENS
// of them radio failures) are kept; the first ones met, as the application's own
// ledger does. `slow` and `recovered` tokens are merged first and then cut to their
// own caps, KEEPING THE WORST - for `slow` the higher tier (5s, then 1s, then 250ms),
// then the higher count, then the earlier in the written order; for `recovered` the
// higher count, then the earlier in the written order - the rule the application
// applies to what it writes (health::selectForRecord), held to this by the cases in
// test-fixtures/health-cases.json, which both read.
const HEALTH_SLOW_TIERS = HEALTH_EVENTS.find((e) => e.name === 'slow').qualifiers[1];
function healthSlowTier(token) {
  return HEALTH_SLOW_TIERS.indexOf(token.slice(token.lastIndexOf('.') + 1));
}
function healthParse(v) {
  if (typeof v !== 'string' || v.length > MAX_HEALTH_CHARS) { return null; }
  if (v === '') { return { text: '', counts: new Map() }; }
  const base = new Map();
  const slow = new Map();
  const recovered = new Map();
  let radioFails = 0;
  for (const piece of v.split(',')) {
    const eq = piece.indexOf('=');
    if (eq < 0) { continue; }
    const token = piece.slice(0, eq);
    const digits = piece.slice(eq + 1);
    if (!HEALTH_RANK.has(token) || !/^[0-9]{1,4}$/.test(digits)) { continue; }
    const n = Math.min(Number(digits), MAX_HEALTH_COUNT);
    if (n < 1) { continue; }
    const family = token.startsWith('slow.') ? slow
      : token.startsWith('recovered.') ? recovered : base;
    if (family === base && !base.has(token)) {
      if (base.size >= MAX_HEALTH_BASE_TOKENS) { continue; }
      if (token.startsWith('radio_fail.')) {
        if (radioFails >= MAX_HEALTH_RADIO_FAIL_TOKENS) { continue; }
        radioFails += 1;
      }
    }
    family.set(token, Math.min((family.get(token) || 0) + n, MAX_HEALTH_COUNT));
  }
  const byRank = (a, b) => HEALTH_RANK.get(a) - HEALTH_RANK.get(b);
  let slowKept = [...slow.keys()];
  if (slowKept.length > MAX_HEALTH_SLOW_TOKENS) {
    slowKept.sort((a, b) => (healthSlowTier(b) - healthSlowTier(a))
      || (slow.get(b) - slow.get(a)) || byRank(a, b));
    slowKept = slowKept.slice(0, MAX_HEALTH_SLOW_TOKENS);
  }
  let recoveredKept = [...recovered.keys()];
  if (recoveredKept.length > MAX_HEALTH_RECOVERED_TOKENS) {
    recoveredKept.sort((a, b) => (recovered.get(b) - recovered.get(a)) || byRank(a, b));
    recoveredKept = recoveredKept.slice(0, MAX_HEALTH_RECOVERED_TOKENS);
  }
  const counts = new Map();
  for (const t of [...base.keys(), ...slowKept, ...recoveredKept].sort(byRank)) {
    counts.set(t, base.get(t) || slow.get(t) || recovered.get(t));
  }
  if (counts.size === 0) { return null; }
  const text = [...counts.entries()].map(([t, n]) => `${t}=${n}`).join(',');
  return { text, counts };
}

// The sum of the counts of every token of one event (all its drivers and reasons).
function healthSum(h, event) {
  if (h === null) { return 0; }
  let total = 0;
  for (const [token, n] of h.counts) {
    if (token === event || token.startsWith(`${event}.`)) { total += n; }
  }
  return total;
}

// The slow frames of the tiers from `minTier` up: 0 is every slow frame, 1 the
// frames of a second or more. From the validated tokens only.
function healthSlowFrom(h, minTier) {
  if (h === null) { return 0; }
  let total = 0;
  for (const [token, n] of h.counts) {
    if (token.startsWith('slow.') && healthSlowTier(token) >= minTier) { total += n; }
  }
  return total;
}

// The data point of one usage record: everything the Worker knows how to read out of it, in the
// columns documented in README.md. Shared by the usage record and by the first-session record
// (radio-reports.js, docs/radio-reports-contract.md section 7), which use the SAME columns in
// different datasets, so a change here is a change to both and the tests hold them together.
function usageDataPoint(body, id) {
  // The modes map is flattened to the single most-used mode plus its
  // seconds. Storing the whole map would need a blob per mode, and the
  // question it answers ("which demodulator do people actually use") is
  // answered by the top one.
  let topMode = '', topSec = 0;
  if (body.modes && typeof body.modes === 'object') {
    for (const [k, v] of Object.entries(body.modes)) {
      const s = num(v, 86400 * 30);
      if (s > topSec) { topSec = s; topMode = clamp(k, 8); }
    }
  }
  const plugins = Array.isArray(body.plugins)
    ? body.plugins.slice(0, 20).map((p) => clamp(p, 48)).join(',')
    : '';
  const panels = Array.isArray(body.panels)
    ? body.panels.slice(0, 10).map((p) => clamp(p, 16)).join(',')
    : '';
  const stalls = stallCount(body.stalls);
  const health = healthParse(body.health);
  const exits = exitSplit(body);

  return {
    // index1 is the install id: the ONLY field that distinguishes one
    // installation from another, and it identifies a copy of the software,
    // not a person.
    indexes: [id],
    blobs: [
      // 48, not 16: a nightly version is
      // "0.57.0-nightly.20260819.b97092e" - 31 characters - and at 16 it
      // arrived in the dataset as "0.56.0-nightly.2", which identifies
      // neither the date nor the commit and collapses every nightly into one
      // bucket. Found by reading the first real usage report.
      clamp(body.v, 48),      // blob1  app version
      clamp(body.os, 40),     // blob2  OS and build
      clamp(body.arch, 8),    // blob3  architecture
      clamp(scrubModel(body.sdr), 32), // blob4  SDR model: no serial, no address (scrubModel)
      topMode,                // blob5  most-used demodulator
      plugins,                // blob6  installed plugins
      panels,                 // blob7  panels opened
      // 0.99.47: where the copy came from and when it first reported.
      // Empty from older clients; readers must treat '' as "not reported".
      clamp(body.ch, 12),     // blob8  install channel (store/installer/appimage/tarball/android)
      clamp(body.first, 10),  // blob9  first-run day, UTC, YYYY-MM-DD
      clamp(body.fv, 48),     // blob10 version that created the install id
      // Display stalls: blob11 says whether this client SENT a count at all,
      // and double5 is the count. Both, because a row written before this
      // existed, and a row from an old client, have no value in either column,
      // and a count alone cannot tell "reported zero" from "never reported".
      // (What an unwritten column reads back as is not something this file
      // relies on - Cloudflare's documentation does not say - which is why
      // the marker is a value that is only ever WRITTEN when the field was
      // sent: a reader asks for blob11 = '1' and treats every other row as
      // unmeasured.) Appended AFTER the existing columns: no earlier column
      // changed meaning.
      stalls === null ? '' : '1',  // blob11 '1' = the client reported a stall count
      // 0.99.64: failures that are not crashes. blob12 is the marker, exactly as
      // blob11 is for stalls ('1' only when the client SENT a usable `health`
      // string, '' for an old client and for a malformed field - never
      // "reported nothing"), and blob13 the canonical `token=count` text of
      // what was legal in it ('' when nothing failed). Appended AFTER the
      // existing columns: no earlier column changed meaning.
      health === null ? '' : '1',        // blob12 '1' = the client reported failure counts
      health === null ? '' : health.text,  // blob13 the tokens, vocabulary only
      // 0.99.69: unclean exits by cause. blob14 is the marker, exactly as blob11 and
      // blob12 are for stalls and failure counts: '1' only when the client SENT a
      // usable split (exitSplit), '' for an application older than 0.99.69 and for
      // a malformed one - so double13..double16 are meaningful only where
      // blob14 = '1'. Appended AFTER the existing columns: nothing earlier changed.
      exits === null ? '' : '1',  // blob14 '1' = the client reported unclean exits by cause
      // field-early-warning: the update channel setting, `stable` or `beta`; '' for a client
      // that does not send it (before 0.99.96) and for any other value. It lets the admin page
      // split each version's crash, freeze and health rates by channel. Appended after the
      // existing columns: nothing earlier changed meaning.
      updateChannel(body.uch),    // blob15 update channel (stable/beta), '' = not reported
      // blob16 (site lane 2's view (f), contract section 3.11): which window the session used, `new` or `legacy`. Pushed ONLY
      // when the client said one, so a record without it keeps its 15 blobs and an older reader sees no change; a reader asks
      // for blob16 = 'new' or 'legacy' and treats every other row as "did not say", never as Legacy.
      ...(windowWord(body.window) || exitPhaseWord(body.exit_phase) || pluginMenusWord(body.plugin_menus) ? [windowWord(body.window)] : []),
      // blob17 (0.99.119): the phase the PREVIOUS session had reached when it ended without finishing, from the closed list. Pushed only when the
      // client said one; blob16 is then written too ('' for "no window word"), so that this stays blob17.
      ...(exitPhaseWord(body.exit_phase) || pluginMenusWord(body.plugin_menus) ? [exitPhaseWord(body.exit_phase)] : []),
      // blob18 (0.99.119): the plugin menus in use. Pushed only when the client said one; blob16 and blob17 are then written too ('' for
      // "did not say"), so that this stays blob18. A reader asks for blob18 = 'simple' or 'expert' and treats every other row as "did not say".
      ...(pluginMenusWord(body.plugin_menus) ? [pluginMenusWord(body.plugin_menus)] : []),
    ],
    doubles: [
      num(body.launches, 1e6),    // double1  launches since install
      num(body.crashes, 1e6),     // double2  unclean exits since install (lifetime, never reset)
      num(body.sessionSec, 86400 * 30),  // double3  last session length
      topSec,                     // double4  seconds in the top mode
      // double5  display stalls this record carries: stalls the client has
      // counted and the server has not yet been told (carried until a record
      // is accepted, so a failed send does not lose them). Per ROW, so a
      // window's total is sum(double5) - not a lifetime figure like double2.
      // Meaningful only where blob11 = '1'.
      stalls === null ? 0 : stalls,
      // double6..double9 (0.99.64): the headline sums of the tokens in blob13,
      // computed HERE from the validated tokens - never a number the client
      // sent beside them, so they cannot disagree with the text. Per ROW, like
      // double5. Meaningful only where blob12 = '1'.
      healthSum(health, 'radio_fail'),  // double6  radio opens that failed, all drivers and reasons
      healthSum(health, 'radio_open'),  // double7  radio opens that succeeded
      healthSum(health, 'radio_data'),  // double8  opened radios whose samples arrived
      healthSum(health, 'sound_ok'),    // double9  sessions in which the speakers played
      // double10..double12 (0.99.65, slow frames and recoveries), the same way:
      // sums of the validated tokens in blob13, never numbers the client sent.
      // Per ROW, and MEASURED ONLY FROM 0.99.65: a 0.99.64 client sends `health`
      // (so blob12 = '1') with the failure counts only and never measured either
      // family, so its rows hold 0 here and that 0 means "not measured", not "none
      // happened". This Worker cannot tell the two apart - blob12 and the doubles
      // look the same - so a READER decides by the version in blob1
      // (telemetry-worker/README.md, usage.ps1), and never by these zeros.
      healthSum(health, 'slow'),        // double10 slow frames, 250 ms or more
      healthSlowFrom(health, 1),        // double11 slow frames of a second or more
      healthSum(health, 'recovered'),   // double12 recoveries
      // double13..double16 (0.99.69): unclean exits by cause, LIFETIME counters like
      // double2 (never reset, so a window is read as the difference between an
      // install's first and last row, not as a sum), and meaningful only where
      // blob14 = '1'. Their sum is the unclean exits counted since 0.99.69, so it is
      // never more than double2 (exitSplit refuses a record in which it is).
      exits === null ? 0 : exits[0],    // double13 unclean exits that were a fault (died)
      exits === null ? 0 : exits[1],    // double14 ended from outside (killed)
      exits === null ? 0 : exits[2],    // double15 ended by the operating system (ended)
      exits === null ? 0 : exits[3],    // double16 no evidence (unknown)
    ],
  };
}

// THE RADIO REPORT FAMILY (docs/radio-reports-contract.md): messages with a `kind`. They are validated by
// radio-reports.js against the contract and its shared fixtures, and answered `refused: <code>`.
//
//   radio_fail     -> forwarded to the owner's site (SITE_INTAKE_URL); one counter row in foxsdr_radiofail
//   first_session  -> the usage record's own columns, in foxsdr_firstsession - NEVER foxsdr_usage, because one
//                     usage row is one launch to every reader and a first-session record is not a launch.
//
// Nothing here looks at the Diagnostics switch: the Worker cannot see it, and the contract has the sender
// ignore it for radio_fail. The one setting that matters is the install id, which exists only while usage
// reporting is on; both messages carry it as `installId` (never `id`, so a Worker that predates this
// contract answers 400 `bad id` and writes nothing).
function refused(code, status) {
  return new Response(`refused: ${code}`, { status: status || 400 });
}

function firstSessionDataPoint(m) {
  const point = usageDataPoint({ ...m.body, id: m.installId }, m.installId);
  point.blobs.push(clamp(m.body.trigger, 16), m.sessionId);  // blob16 trigger, blob17 session id
  point.doubles.push(m.seq, m.t);                            // double17 seq, double18 seconds into the session
  return point;
}

async function handleRadioFamily(text, body, env) {
  const bytes = new TextEncoder().encode(text).length;
  const limit = body.kind === 'first_session' ? MAX_FIRST_SESSION_BODY
    : body.kind === 'radio_fail' ? MAX_RADIO_FAIL_BODY : MAX_JOURNAL_BODY;
  if (bytes > limit) { return refused('too-large', 413); }
  const v = validateRadioMessage(body, { scrubModel });
  if (!v.ok) { return refused(v.code, 400); }
  const m = v.canonical;

  // A message from a test, CI or the owner's own run (`synthetic: 1`, contract 1.3) was checked above so that an application bug
  // is still seen, and is then DROPPED: not forwarded, not written to any dataset, not counted. The app is told 204 (it is not
  // to retry a message that was never wrong).
  if (v.synthetic) { return new Response(null, { status: 204 }); }

  if (m.kind === 'first_session') {
    // 503, not 204: an unconfigured Worker must not tell the app its record was taken.
    if (!env.FIRSTSESSION) { return new Response('first-session dataset not configured', { status: 503 }); }
    env.FIRSTSESSION.writeDataPoint(firstSessionDataPoint(m));
    return new Response(null, { status: 204 });
  }

  // Everything else (a radio failure, a journal event, the session record, a beat that names radios) goes to the site and
  // nowhere else: the serial and the text are for the site only. The one counter row below (radio failures only) holds no
  // serial, no model and no text.
  if (!env.SITE_INTAKE_URL) { return new Response('no site intake configured', { status: 503 }); }
  const res = await forwardToSite(m, env);
  const taken = res !== null && res.status >= 200 && res.status < 300;
  if (m.kind === 'radio_fail' && env.RADIOFAIL) {
    env.RADIOFAIL.writeDataPoint({
      // An install with Usage reporting off has no install id: its counter rows share the one index "anonymous", which a
      // reader of this dataset must leave out of a count of installs.
      indexes: [m.installId || 'anonymous'],
      blobs: [m.body.driver, m.body.reasonClass, clamp(m.body.v, 48), taken ? 'ok' : 'fail'],
      doubles: [1],
    });
  }
  if (taken) { return new Response(null, { status: 204 }); }
  if (res !== null && res.status === 429) {
    const wait = Math.min(Math.max(num(res.headers.get('retry-after'), 86400), 60), 86400);
    return new Response('too many reports', { status: 429, headers: { 'retry-after': String(wait) } });
  }
  if (res !== null && (res.status === 400 || res.status === 413)) {
    return refused('site-refused', 400);  // the two validators disagree: a bug, and retrying cannot help
  }
  return new Response('the site could not be reached', { status: 502 });
}

// Forwards one canonical message to the site (null when the site could not be reached). The Worker adds nothing about the
// sender: a content type, and the relay secret when one is set.
async function forwardToSite(m, env) {
  const headers = { 'content-type': 'application/json' };
  if (env.RELAY_TOKEN) { headers['x-foxsdr-relay'] = env.RELAY_TOKEN; }
  try {
    return await fetch(env.SITE_INTAKE_URL, { method: 'POST', headers, body: JSON.stringify(m), redirect: 'manual' });
  } catch (e) {
    return null;
  }
}

export default {
  async fetch(request, env) {
    if (request.method === 'OPTIONS') {
      return new Response(null, { status: 204 });
    }
    if (request.method !== 'POST') {
      return new Response('POST only', { status: 405 });
    }

    let body;
    let text;
    try {
      text = await request.text();
    } catch (e) {
      return new Response('bad json', { status: 400 });
    }
    // Nothing is ever parsed above the largest body any message may have (the radio-report family's).
    if (text.length > MAX_RADIO_FAIL_BODY) {
      // Said in the family's words as well as the old status, so a radio-report sender reads the same code everywhere.
      return new Response('refused: too-large', { status: 413 });
    }
    try {
      body = JSON.parse(text);
    } catch (e) {
      return new Response(text.length > MAX_BODY ? 'too large' : 'bad json',
        { status: text.length > MAX_BODY ? 413 : 400 });
    }
    // A message with a `kind` belongs to the radio-report family; a usage record and a beat never have one.
    if (body !== null && typeof body === 'object' && !Array.isArray(body) && 'kind' in body) {
      return handleRadioFamily(text, body, env);
    }
    if (text.length > MAX_BODY) {
      return new Response('too large', { status: 413 });
    }

    // A report with no valid install id is refused rather than counted under
    // a made-up one - a bogus id would inflate the unique-install figure,
    // which is the number the whole thing exists to produce.
    const id = clamp(body.id, 32);
    if (!ID_RE.test(id)) {
      return new Response('bad id', { status: 400 });
    }

    // A usage record or a beat from a test, CI or the owner's own run carries `synthetic: 1` (the application sets it from
    // FOXSDR_SYNTHETIC, CI or GITHUB_ACTIONS). It is never a person: it is dropped here, before any dataset is written, so
    // it adds no launch, no install and no beat to any figure. 204, so the sender is not told it was wrong.
    if (body.synthetic === 1) {
      return new Response(null, { status: 204 });
    }

    // A heartbeat: "this install is running right now". Counted in its OWN
    // dataset, never in foxsdr_usage - every reader of the usage dataset
    // treats one row as one launch, and a beat every five minutes would
    // multiply launches, stability and daily actives by ~12 per running
    // hour. Nothing but the id, the version and the marker is accepted: a
    // beat must not be able to grow into a second session report.
    // "Running now" is then read with
    //   SELECT count(DISTINCT index1) FROM foxsdr_heartbeat
    //   WHERE timestamp > NOW() - INTERVAL '10' MINUTE
    if (body.beat === 1) {
      // THE RADIOS EXTENSION (contract section 3.10): a beat may also name the radios open right now, as up to eight radio keys
      // (model slug and serial, nothing else). They are checked here, written NOWHERE in Analytics Engine (the beat row is
      // still the install id and the version) and passed to the site, which is the only place that can say "active now". A
      // beat with a malformed list is refused whole, so an application bug is seen; a beat without one is as it always was.
      let named = null;
      if (body.radios !== undefined) {
        const b = validateBeat({ schema: 2, kind: 'radio_beat', installId: id, v: clamp(body.v, 48), radios: body.radios });
        if (!b.ok) { return refused(b.code, 400); }
        named = b.canonical;
      }
      if (env.HEARTBEAT) {
        env.HEARTBEAT.writeDataPoint({
          indexes: [id],
          blobs: [clamp(body.v, 48)],
        });
      }
      // Best effort: a beat is repeated in five minutes, so a site that cannot be reached costs nothing worth a retry.
      if (named !== null && env.SITE_INTAKE_URL) { await forwardToSite(named, env); }
      return new Response(null, { status: 204 });
    }

    env.USAGE.writeDataPoint(usageDataPoint(body, id));

    // 204: the client neither needs nor is given anything back. No cookie, no
    // identifier issued by the server, nothing to correlate against.
    return new Response(null, { status: 204 });
  },
};
