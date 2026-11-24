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
// A free WORD (design 55, section 0): a new fact is a new KEY whose value is a lower-case word of this shape, never a new member of an
// enum list (an unknown enum word refuses the whole message; a free word is stored as it is). The contract lists the words the
// application sends today; the Worker and the site accept any word of the shape.
const WORD_RE = '^[a-z0-9-]{1,24}$';
const word = (name) => ({ name, type: 'str', lo: 1, hi: 24, re: WORD_RE });
const USB_ID = { name: 'usbId', type: 'str', lo: 9, hi: 9, re: '^[0-9a-f]{4}:[0-9a-f]{4}$' };
const DROPPED_LOCAL = { name: 'droppedLocal', type: 'int', lo: 0, hi: 1000000 };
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
// A radio_fail is sent by an install with Usage reporting OFF too, so every fact here is class R (the radio, its driver and USB link,
// FoxSDR) or class M (the machine, not personal): never a name, a path, an address, another device or a port location.
export const FAIL_FACTS = [
  word('step'),                                                  // the step of the open that failed
  { name: 'winErr', type: 'int', lo: 0, hi: 4294967295 },        // the Windows error number of that step
  { name: 'apiErr', type: 'int', lo: 0, hi: 1000000 },           // the vendor API's own error number (SDRplay)
  { name: 'openTrace', type: 'text', lo: 1, hi: 240 },           // one line of step:ms pairs
  word('tuner'),                                                 // the RTL-SDR tuner chip
  { name: 'onBus', type: 'bool' },                               // the radio is on the USB bus at the moment of the failure
  USB_ID,
  word('boundDriver'),                                           // which kind of driver holds it
  { name: 'problem', type: 'int', lo: 0, hi: 255 },              // Windows' device problem code
  word('svcState'),                                              // the SDRplay service state
  word('svcStart'),                                              // the SDRplay service start type
  { name: 'devCount', type: 'int', lo: 0, hi: 64 },              // devices the driver listed
  word('heldBy'),                                                // the kind of program holding a busy radio
  word('usbLink'),                                               // usb2 / usb3 / unknown
  { name: 'hubDepth', type: 'int', lo: 0, hi: 7 },
  { name: 'ratesMin', type: 'int', lo: 0, hi: 1000000000 },      // the lowest and highest sample rate the driver listed
  { name: 'ratesMax', type: 'int', lo: 0, hi: 1000000000 },
  { name: 'heldNotes', type: 'text', lo: 1, hi: 240 },           // driver notes held during the failed open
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
      word('boundDriver'),   // which kind of driver holds the radio: winusb, vendor, tv, none, other, problem
      word('seen'),          // new, changed, gone: a scan line is written only for a radio that is new or changed since the last scan of the session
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
      { name: 'openTrace', type: 'text', lo: 1, hi: 240 },   // with `ok`: one line of step:ms pairs
      word('tuner'),
      word('usbLink'),
      { name: 'hubDepth', type: 'int', lo: 0, hi: 7 },
      { name: 'devCount', type: 'int', lo: 0, hi: 64 },
      { name: 'ratesMin', type: 'int', lo: 0, hi: 1000000000 },
      { name: 'ratesMax', type: 'int', lo: 0, hi: 1000000000 },
      { name: 'cpuLoadPct', type: 'int', lo: 0, hi: 100 },     // with `ok`: the machine at the moment the radio opened
      { name: 'memFreeMb', type: 'int', lo: 0, hi: 4194304 },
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
      { name: 'requestedSps', type: 'int', lo: 0, hi: 1000000000 },   // the rate asked for when the radio runs at another (sampleRateSps is the rate it runs at)
      word('rateOutcome'),   // coerced or refused
      word('askedBy'),       // who asked for a refused setting: typed, wheel, preset, scanner, plugin, restore, api, other
      word('side'),          // below, above or inside the radio's range (never the number)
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
      { name: 'firstSampleMs', type: 'int', lo: 0, hi: 3600000 },   // ms from open ok to the first sample; absent when none has arrived
      word('rxState'),   // running, stopped, siggen, paused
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
      word('ended'),   // how an open that started ended: superseded, quit, cancelled, node-changed, ledger-refused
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
      word('powerPlan'),     // balanced, high, saver, other
      { name: 'usbSuspend', type: 'bool' },   // USB selective suspend is on
      { name: 'sdrplayDll', type: 'bool' },   // the SDRplay API library is installed
      word('sdrplaySvc'),    // the SDRplay service state (the words of `svcState`)
      { name: 'uhdRuntime', type: 'bool' },   // the UHD runtime is installed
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

export const SPEC = { schema: 2, lists: LISTS, kinds: KIND_SPECS, failFacts: FAIL_FACTS, beat: { maxRadios: BEAT_MAX_RADIOS, keyRe: BEAT_KEY_RE } };
