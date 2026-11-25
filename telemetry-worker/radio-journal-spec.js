// The field tables of the radio journal's kinds (docs/radio-reports-contract.md, section 3): the ONE definition that the
// Worker's validator (radio-reports.js) reads and that the site's Go validator reads too, as the JSON copy
// test-fixtures/radio-journal-spec.json (written from this file by make-radio-fixtures.mjs, and compared with it by a test).
// Both sides interpret this table, so a limit cannot differ between them: the table is the contract's field tables.
//
// A field is { name, type, req?, ... }:
//   enum  { values | list }          a string that is one of the values (`list` names an entry of `lists`)
//   int   { lo, hi }                 a JSON integer in [lo, hi]
//   num   { lo, hi }                 a finite JSON number in [lo, hi]
//   bool                             true or false
//   str   { lo, hi, re? }            a string of lo..hi characters (UTF-16 units) that matches `re` when it is given
//   text  { lo, hi }                 free text of lo..hi characters; the text rules of section 5 apply to it
//   arr   { item, max }              an array of at most `max` items, each checked as `item` (an object with type and limits)
//
// A field with `fact: true` is a key added by design 55 (contract 1.4, rule A): when its value fails its rule the validator REMOVES the
// key, ACCEPTS the message and names the key in `factsRemoved` of the stored form; it never refuses the message. A field without `fact`
// keeps every refusal it ever had. Further members of a `fact` field:
//   words  [..]                      a `str` that must also be one of these words (a word outside the list removes the fact)
//   requires { name, values }        the fact is kept only when the fact `name` of the same body is kept and is one of `values`
//   steps  [..]                      a `str` of `step:ms` pairs (openTrace) in which every step must also be one of these words
//
// NO FACT HOLDS FREE TEXT (contract 1.4 rule 1): every `fact` is a number, a boolean, a word of a list, an array of words of a list, an
// id with a fixed pattern (`usbId`) or `openTrace` (steps from the `step` list). No `text` member is a `fact`, and the text rules of the
// contract (section 5) are applied to no fact: a name, a path or a port number cannot be written into any of them.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

export const LISTS = {
  drivers: ['rtlsdr', 'hackrf', 'airspy', 'airspyhf', 'sdrplay', 'mirisdr', 'rx888', 'pluto', 'aor', 'hydrasdr', 'rtltcp', 'soapy', 'soundcard', 'other'],
  reasonClasses: ['busy', 'driver', 'bind', 'absent', 'timeout', 'vendor', 'rate', 'control', 'other', 'transfer', 'tuner'],
  triggers: ['startup-restore', 'user-pick', 'saved-retry', 'patch-radio', 'auto-reopen', 'other'],
  channels: ['store', 'installer', 'appimage', 'tarball', 'android', ''],
  updateChannels: ['stable', 'beta', ''],
  // A band NAME, never a frequency: the coarse names the owner's rule allows ("VHF air band").
  bands: ['lf', 'mf', 'hf', 'vhf-low', 'fm-broadcast', 'air-band', 'vhf-high', 'uhf', 'l-band', 'shf', 'other'],
  audioApis: ['mme', 'dsound', 'wasapi', 'wdmks', 'asio', 'alsa', 'jack', 'oss', 'coreaudio', 'none', 'other'],
  audioClasses: ['speakers', 'headphones', 'usb', 'bluetooth', 'hdmi', 'virtual', 'other', 'none'],
  windows: ['new', 'legacy', ''],
};

const D = { name: 'driver', type: 'enum', list: 'drivers', req: true };
const MODEL = { name: 'model', type: 'model', req: true };            // 1..32, unchanged by the Worker's scrubModel
const SERIAL = { name: 'serial', type: 'serial', req: true };         // '' or ^[A-Za-z0-9._-]{1,40}$
const VERSION_RE = '^[A-Za-z0-9._+ -]{1,48}$';
// A WORD (design 55, section 0): a new fact is a new KEY whose value is a lower-case word of this shape, never a new member of an
// enum list (an unknown enum word refuses the whole message). Where the contract lists the words of a key, the Worker also checks the
// word against that list (`words`): a word outside it removes that fact (rule A) and costs nothing else.
const WORD_RE = '^[a-z0-9-]{1,24}$';
const word = (name, words) => ({ name, type: 'str', lo: 1, hi: 24, re: WORD_RE, ...(words ? { words } : {}), fact: true });
const fact = (f) => ({ ...f, fact: true });
const USB_ID = { name: 'usbId', type: 'str', lo: 9, hi: 9, re: '^[0-9a-f]{4}:[0-9a-f]{4}$' };   // radio_found: an existing field, refuses as ever
const USB_ID_FACT = fact(USB_ID);                                                              // radio_fail: a fact
const DROPPED_LOCAL = fact({ name: 'droppedLocal', type: 'int', lo: 0, hi: 1000000 });
// `step:ms` pairs and nothing else (contract 2.1): a shape, so it is not free text and the text rules do not apply to it.
const OPEN_TRACE_RE = '^[a-z0-9-]{1,24}:[0-9]{1,7}( [a-z0-9-]{1,24}:[0-9]{1,7})*$';
// Every step of the trace must be a word of the `step` list (the same list the `step` key uses): an unknown step removes the fact.
const OPEN_TRACE = (steps) => fact({ name: 'openTrace', type: 'str', lo: 1, hi: 240, re: OPEN_TRACE_RE, steps });
// The words the application sends today (contract 2.1 to 3.8). A word outside its list removes that fact only.
const W = {
  // The steps of an open: the key `step` (the step that failed) and every step of `openTrace` come from this ONE list. The last five were added
  // in brief 59 so that the trace of a successful open (radio_open) can name its stages.
  step: ['claim', 'pipe-policy', 'first-request', 'firmware-load', 'api-open', 'api-select', 'tuner-probe',
    'usb-open', 'tuner-init', 'rate-list', 'stream-start', 'first-read'],
  // The RTL-SDR tuner chips FoxSDR's own driver can name (src/source/tuner_r82xx.hpp:71 `enum class Chip { R820T, R828D }`; :89-90 `chipName` and
  // `name()`, whose third name is "R828D (RTL-SDR Blog V4)"; src/source/rtlsdr_source.cpp:1493-1497 detects only those two), lower-cased, plus `unknown`.
  tuner: ['r820t', 'r828d', 'r828d-blog-v4', 'unknown'],
  // the words of the `refused` field of radio_settings: the list `heldRefusals` reuses, word for word
  refused: ['rate', 'bandwidth', 'gain', 'ppm', 'bias', 'antenna', 'direct', 'decimation', 'frequency', 'other'],
  boundDriver: ['winusb', 'vendor', 'tv', 'none', 'other'],
  svcState: ['running', 'stopped', 'not-installed', 'start-pending', 'unknown'],
  svcStart: ['auto', 'manual', 'disabled'],
  heldBy: ['foxsdr-window', 'foxsdr-patch', 'other-program', 'unknown'],
  usbLink: ['usb2', 'usb3', 'unknown'],
  seen: ['new', 'changed', 'gone'],
  rateOutcome: ['coerced', 'refused'],
  askedBy: ['typed', 'wheel', 'preset', 'scanner', 'plugin', 'restore', 'api', 'other'],
  side: ['below', 'above', 'inside'],
  rxState: ['running', 'stopped', 'siggen', 'paused'],
  ended: ['superseded', 'quit', 'cancelled', 'node-changed', 'ledger-refused', 'slot-removed'],
  powerPlan: ['balanced', 'high', 'saver', 'other'],
};
const COMMON = [
  D, MODEL, SERIAL,
  { name: 'v', type: 'str', lo: 1, hi: 48, req: true },
  { name: 'firmware', type: 'str', lo: 0, hi: 48, re: '^(?:[A-Za-z0-9._+ -]{1,48})?$' },
  { name: 'library', type: 'str', lo: 0, hi: 48, re: '^(?:[A-Za-z0-9._+ -]{1,48})?$' },
  { name: 'dropped', type: 'int', lo: 0, hi: 1000000 },
  DROPPED_LOCAL,
];

// The facts a `radio_fail` may carry besides its own fields (contract 2.1; design 55 sections 2 and 4). Every one is optional, none is
// a member of an enum list, and the same table is read by the Worker (radio-reports.js) and, as `failFacts` of the JSON copy, by the site.
// A radio_fail carrying these facts comes only from an install with Usage reporting ON (0.99.115 and later send nothing with it OFF; owner, 2026-11-24).
// Every fact here is class R (the radio, its driver and USB link,
// FoxSDR) or class M (the machine, not personal): never a name, a path, an address, another device or a port location.
export const FAIL_FACTS = [
  word('step', W.step),                                          // the step of the open that failed
  fact({ name: 'winErr', type: 'int', lo: 0, hi: 4294967295 }),  // the Windows error number of that step
  fact({ name: 'apiErr', type: 'int', lo: 0, hi: 1000000 }),     // the vendor API's own error number (SDRplay)
  OPEN_TRACE(W.step),                                            // one line of step:ms pairs, every step from the step list
  word('tuner', W.tuner),                                        // the RTL-SDR tuner chip
  fact({ name: 'onBus', type: 'bool' }),                         // the radio is on the USB bus at the moment of the failure
  USB_ID_FACT,
  word('boundDriver', W.boundDriver),                            // which kind of driver holds it
  fact({ name: 'problem', type: 'int', lo: 0, hi: 255 }),        // Windows' device problem code
  word('svcState', W.svcState),                                  // the SDRplay service state
  word('svcStart', W.svcStart),                                  // the SDRplay service start type
  fact({ name: 'devCount', type: 'int', lo: 0, hi: 64 }),        // devices the driver listed
  word('heldBy', W.heldBy),                                      // the kind of program holding a busy radio
  word('usbLink', W.usbLink),                                    // usb2 / usb3 / unknown
  fact({ name: 'hubDepth', type: 'int', lo: 0, hi: 7 }),
  fact({ name: 'ratesMin', type: 'int', lo: 0, hi: 1000000000 }),  // the lowest and highest sample rate the driver listed
  fact({ name: 'ratesMax', type: 'int', lo: 0, hi: 1000000000 }),
  // the settings the driver refused while the radio that failed to open was opening: words of the `refused` list of radio_settings, nothing else
  fact({ name: 'heldRefusals', type: 'arr', max: 8, item: { type: 'enum', values: W.refused } }),
  DROPPED_LOCAL,
];

export const KIND_SPECS = {
  // One radio seen by a scan, the first-run radio check or a hot-plug, and what the driver binding looks like.
  radio_found: {
    maxBytes: 4096, radio: true, fields: [...COMMON,
      { name: 'binding', type: 'enum', values: ['usable', 'wrong-driver', 'vendor-missing', 'not-visible', 'no-device', 'not-checked'], req: true },
      { name: 'source', type: 'enum', values: ['scan', 'first-run-check', 'hotplug'], req: true },
      USB_ID,
      { name: 'usbHost', type: 'text', lo: 1, hi: 64 },
      word('boundDriver', W.boundDriver),   // which kind of driver holds the radio: winusb, vendor, tv, none, other
      word('seen', W.seen),                 // new, changed, gone: a scan line is written only for a radio that is new or changed since the last scan of the session
    ],
  },
  // An open that began (phase start) or succeeded (phase ok). A failed open is radio_fail.
  radio_open: {
    maxBytes: 4096, radio: true, fields: [...COMMON,
      { name: 'phase', type: 'enum', values: ['start', 'ok'], req: true },
      { name: 'trigger', type: 'enum', list: 'triggers', req: true },
      { name: 'attempt', type: 'int', lo: 1, hi: 10000, req: true },
      { name: 'openMs', type: 'int', lo: 0, hi: 3600000 },
      { name: 'sampleRateSps', type: 'int', lo: 0, hi: 1000000000 },
      { name: 'band', type: 'enum', list: 'bands' },
      OPEN_TRACE(W.step),   // with `ok`: one line of step:ms pairs
      word('tuner', W.tuner),
      word('usbLink', W.usbLink),
      fact({ name: 'hubDepth', type: 'int', lo: 0, hi: 7 }),
      fact({ name: 'devCount', type: 'int', lo: 0, hi: 64 }),
      fact({ name: 'ratesMin', type: 'int', lo: 0, hi: 1000000000 }),
      fact({ name: 'ratesMax', type: 'int', lo: 0, hi: 1000000000 }),
      fact({ name: 'cpuLoadPct', type: 'int', lo: 0, hi: 100 }),     // with `ok`: the machine at the moment the radio opened
      fact({ name: 'memFreeMb', type: 'int', lo: 0, hi: 4194304 }),
    ],
  },
  // The settings applied to an open radio (or one the radio refused).
  radio_settings: {
    maxBytes: 4096, radio: true, fields: [...COMMON,
      { name: 'why', type: 'enum', values: ['open', 'user', 'auto', 'restore'], req: true },
      { name: 'sampleRateSps', type: 'int', lo: 0, hi: 1000000000 },
      { name: 'bandwidth', type: 'int', lo: 0, hi: 1000000000 },
      { name: 'gainMode', type: 'enum', values: ['auto', 'manual', 'agc', 'other'] },
      { name: 'gainDb', type: 'num', lo: -200, hi: 200 },
      { name: 'ppm', type: 'num', lo: -2000, hi: 2000 },
      { name: 'biasTee', type: 'bool' },
      { name: 'antenna', type: 'text', lo: 1, hi: 24 },
      { name: 'directSampling', type: 'enum', values: ['off', 'i', 'q'] },
      { name: 'decimation', type: 'int', lo: 1, hi: 65536 },
      { name: 'band', type: 'enum', list: 'bands' },
      { name: 'refused', type: 'enum', values: ['rate', 'bandwidth', 'gain', 'ppm', 'bias', 'antenna', 'direct', 'decimation', 'frequency', 'other'] },
      { name: 'refusedClass', type: 'enum', values: ['radio', 'range'] },
      { name: 'reason', type: 'text', lo: 1, hi: 200 },
      // the rate asked for when the radio runs at another or refused it (sampleRateSps is the rate it runs at): kept only with a rateOutcome (`coerced` or `refused`)
      fact({ name: 'requestedSps', type: 'int', lo: 0, hi: 1000000000, requires: { name: 'rateOutcome', values: ['coerced', 'refused'] } }),
      word('rateOutcome', W.rateOutcome),   // coerced or refused
      word('askedBy', W.askedBy),           // who asked for a refused setting
      word('side', W.side),                 // below, above or inside the radio's range (a word: no frequency exists in any message)
    ],
  },
  // Stream health over a window, and what is attached to the radio.
  radio_stream: {
    maxBytes: 4096, radio: true, fields: [...COMMON,
      { name: 'windowSec', type: 'int', lo: 1, hi: 3600, req: true },
      { name: 'samplesPerSec', type: 'int', lo: 0, hi: 1000000000, req: true },
      { name: 'expectedSps', type: 'int', lo: 0, hi: 1000000000 },
      { name: 'drops', type: 'int', lo: 0, hi: 1000000000, req: true },
      { name: 'ringHighPct', type: 'int', lo: 0, hi: 100 },
      { name: 'usbErrors', type: 'int', lo: 0, hi: 1000000000 },
      { name: 'stalls', type: 'int', lo: 0, hi: 1000000 },
      { name: 'dspLoadPct', type: 'int', lo: 0, hi: 1000 },
      { name: 'openSec', type: 'int', lo: 0, hi: 2592000 },
      { name: 'modes', type: 'arr', max: 8, item: { type: 'str', lo: 1, hi: 12, re: '^[A-Za-z0-9+-]{1,12}$' } },
      { name: 'plugins', type: 'arr', max: 16, item: { type: 'str', lo: 1, hi: 48, re: '^[a-z0-9._-]{1,48}$' } },
      { name: 'pluginFaults', type: 'int', lo: 0, hi: 1000000 },
      { name: 'note', type: 'enum', values: ['', 'sounds-wrong', 'audio-silent', 'audio-clipping', 'nothing-decoded'] },
      fact({ name: 'firstSampleMs', type: 'int', lo: 0, hi: 3600000 }),   // ms from open ok to the first sample; absent when none has arrived
      word('rxState', W.rxState),   // running, stopped, siggen, paused
    ],
  },
  // A recovery: a reopen, a restart of the stream, a vendor-call retry... (`what` is the application's own recovered word).
  radio_recovery: {
    maxBytes: 4096, radio: true, fields: [...COMMON,
      { name: 'phase', type: 'enum', values: ['start', 'ok', 'gave-up', 'degraded'], req: true },
      { name: 'what', type: 'str', lo: 3, hi: 24, re: '^[a-z0-9]{3,24}$', req: true },
      { name: 'attempt', type: 'int', lo: 1, hi: 10000, req: true },
      { name: 'reasonClass', type: 'enum', list: 'reasonClasses' },
      { name: 'reason', type: 'text', lo: 1, hi: 400 },
      { name: 'ms', type: 'int', lo: 0, hi: 3600000 },
    ],
  },
  // A radio closed, and why.
  radio_close: {
    maxBytes: 4096, radio: true, fields: [...COMMON,
      { name: 'cause', type: 'enum', values: ['user', 'switch-radio', 'quit', 'died', 'unplugged', 'fault', 'error', 'other'], req: true },
      { name: 'openSec', type: 'int', lo: 0, hi: 2592000, req: true },
      { name: 'reason', type: 'text', lo: 1, hi: 400 },
      word('ended', W.ended),   // how an open that started ended
    ],
  },
  // Once a session: the machine around the radios. No radio key.
  session_env: {
    maxBytes: 4096, radio: false, fields: [
      { name: 'v', type: 'str', lo: 1, hi: 48, req: true },
      { name: 'os', type: 'str', lo: 1, hi: 40, req: true },
      { name: 'arch', type: 'str', lo: 1, hi: 8, req: true },
      { name: 'ch', type: 'enum', list: 'channels' },
      { name: 'uch', type: 'enum', list: 'updateChannels' },
      { name: 'window', type: 'enum', list: 'windows' },
      { name: 'launches', type: 'int', lo: 1, hi: 1000000, req: true },
      { name: 'cpu', type: 'text', lo: 1, hi: 64, req: true },
      { name: 'cpuThreads', type: 'int', lo: 1, hi: 1024 },
      { name: 'ramMb', type: 'int', lo: 0, hi: 4194304 },
      { name: 'gpu', type: 'text', lo: 1, hi: 64 },
      { name: 'gpuDriver', type: 'str', lo: 1, hi: 48, re: VERSION_RE },
      { name: 'usbHosts', type: 'arr', max: 8, item: { type: 'text', lo: 1, hi: 64 } },
      { name: 'audioApi', type: 'enum', list: 'audioApis', req: true },
      { name: 'audioClass', type: 'enum', list: 'audioClasses' },
      { name: 'displayCount', type: 'int', lo: 0, hi: 16 },
      { name: 'displayScalePct', type: 'arr', max: 8, item: { type: 'int', lo: 25, hi: 1000 } },
      { name: 'diagOn', type: 'bool', req: true },
      { name: 'dropped', type: 'int', lo: 0, hi: 1000000 },
      DROPPED_LOCAL,
      word('powerPlan', W.powerPlan),
      fact({ name: 'usbSuspend', type: 'bool' }),   // USB selective suspend is on
      fact({ name: 'sdrplayDll', type: 'bool' }),   // the SDRplay API library is installed
      word('sdrplaySvc', W.svcState),               // the SDRplay service state (the words of `svcState`)
      fact({ name: 'uhdRuntime', type: 'bool' }),   // the UHD runtime is installed
    ],
  },
  // Once a session, at quit, when no radio was ever opened (L1): what the scan listed (models only), how many scans landed, how many opens failed.
  // No radio key.
  session_end: {
    maxBytes: 4096, radio: false, fields: [
      { name: 'v', type: 'str', lo: 1, hi: 48, req: true },
      { name: 'opened', type: 'bool', req: true },
      { name: 'scans', type: 'int', lo: 0, hi: 1000000, req: true },
      { name: 'openFailures', type: 'int', lo: 0, hi: 1000000, req: true },
      { name: 'listed', type: 'arr', max: 8, item: { type: 'model', lo: 1, hi: 32 } },
      { name: 'sessionSec', type: 'int', lo: 0, hi: 2592000, req: true },
      { name: 'dropped', type: 'int', lo: 0, hi: 1000000 },
      DROPPED_LOCAL,
    ],
  },
  // A fault of something the radios depend on that is not one radio (the SDRplay API service not running), with no radio open to carry it.
  // No radio key.
  session_fault: {
    maxBytes: 4096, radio: false, fields: [
      { name: 'v', type: 'str', lo: 1, hi: 48, req: true },
      { name: 'service', type: 'str', lo: 3, hi: 24, re: '^[a-z0-9]{3,24}$', req: true },
      { name: 'phase', type: 'enum', values: ['start', 'ok', 'gave-up', 'degraded'], req: true },
      { name: 'reasonClass', type: 'enum', list: 'reasonClasses' },
      { name: 'reason', type: 'text', lo: 1, hi: 400 },
      { name: 'dropped', type: 'int', lo: 0, hi: 1000000 },
      DROPPED_LOCAL,
    ],
  },
};

// The extended running-now beat (section 3.10): at most eight radio keys.
export const BEAT_MAX_RADIOS = 8;
export const BEAT_KEY_RE = '^[a-z0-9-]{0,40}:(?:-|[A-Za-z0-9._-]{1,40})$';

export const FACTS_REMOVED_MAX = 12;
export const SPEC = { schema: 2, lists: LISTS, kinds: KIND_SPECS, failFacts: FAIL_FACTS, factsRemovedMax: FACTS_REMOVED_MAX, beat: { maxRadios: BEAT_MAX_RADIOS, keyRe: BEAT_KEY_RE } };
