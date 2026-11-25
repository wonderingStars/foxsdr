// Tests for the radio-report family (docs/radio-reports-contract.md): radio_fail and first_session.
//
//   node --test telemetry-worker/radio-reports.test.mjs      (ctest: telemetry_worker)
//
// The cases are the SHARED fixture files in test-fixtures/radio-reports/, which the site's tests and the app lane's tests load
// too. No wrangler, no account, no network: the Worker's fetch() is called with fake datasets and a fake global fetch standing
// in for the site.
//
// The break-it checks copy worker.js and radio-reports.js into a temporary folder, remove one behaviour from the copy, and
// assert that the same checks that pass on the real files FAIL on the copy.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath, pathToFileURL } from 'node:url';

import worker from './worker.js';
import * as rr from './radio-reports.js';

const here = fileURLToPath(new URL('.', import.meta.url));
const FIX = join(here, 'test-fixtures', 'radio-reports');

function loadFixtures() {
  return readdirSync(FIX).filter((n) => n.endsWith('.json')).sort()
    .map((n) => ({ file: n, ...JSON.parse(readFileSync(join(FIX, n), 'utf8')) }));
}
// The request text of a fixture, with its optional `expand` applied.
function requestText(fx) {
  const req = JSON.parse(JSON.stringify(fx.request));
  if (fx.expand) {
    const parts = fx.expand.path.split('.');
    let o = req;
    for (const p of parts.slice(0, -1)) { o = o[p]; }
    o[parts[parts.length - 1]] = 'a'.repeat(fx.expand.length);
  }
  return JSON.stringify(req);
}

// A world for one POST: the datasets, a stand-in for the site, and the answer the Worker gave.
async function send(mod, text, { site = { status: 204 }, relayToken, siteUrl = 'https://site.example.test/api/radiofail', noFirstSession = false } = {}) {
  const w = { usage: [], beats: [], first: [], counts: [], forwarded: [] };
  const env = {
    USAGE: { writeDataPoint: (p) => w.usage.push(p) },
    HEARTBEAT: { writeDataPoint: (p) => w.beats.push(p) },
    RADIOFAIL: { writeDataPoint: (p) => w.counts.push(p) },
  };
  if (!noFirstSession) { env.FIRSTSESSION = { writeDataPoint: (p) => w.first.push(p) }; }
  if (siteUrl) { env.SITE_INTAKE_URL = siteUrl; }
  if (relayToken) { env.RELAY_TOKEN = relayToken; }
  const realFetch = globalThis.fetch;
  globalThis.fetch = async (url, init) => {
    w.forwarded.push({ url, init });
    if (site === 'throw') { throw new Error('network down'); }
    return new Response(site.body || null, { status: site.status, headers: site.headers || {} });
  };
  let res;
  try {
    res = await (mod || worker).fetch(new Request('https://telemetry.example.test/', { method: 'POST', body: text }), env);
  } finally {
    globalThis.fetch = realFetch;
  }
  return { status: res.status, text: await res.text(), headers: res.headers, ...w };
}

// Checks every fixture against a Worker module; returns the list of failures (empty when all hold).
async function fixtureFailures(mod) {
  const bad = [];
  for (const fx of loadFixtures()) {
    const r = await send(mod, requestText(fx));
    const where = fx.file;
    if (r.status !== fx.status) { bad.push(`${where}: status ${r.status}, want ${fx.status}`); continue; }
    if (fx.expect === 'drop') {
      // checked, answered 204 and then dropped (a test, CI or owner run: `synthetic: 1`): nothing written, nothing forwarded
      if (r.usage.length || r.first.length || r.counts.length || r.forwarded.length || r.beats.length) {
        bad.push(`${where}: a synthetic message wrote or forwarded something`);
      }
      continue;
    }
    if (fx.expect === 'refuse') {
      if (r.text !== `refused: ${fx.code}`) { bad.push(`${where}: body "${r.text}", want refused: ${fx.code}`); }
      if (r.usage.length || r.first.length || r.counts.length || r.forwarded.length || r.beats.length) {
        bad.push(`${where}: a refused message wrote or forwarded something`);
      }
      continue;
    }
    if (r.usage.length) { bad.push(`${where}: an accepted radio-report message wrote a usage row`); }
    if (fx.request.beat === 1) {
      // the extended beat: the legacy beat row as ever, and the site is sent only the canonical radio_beat
      if (r.beats.length !== 1 || JSON.stringify(r.beats[0].blobs) !== JSON.stringify([fx.request.v])) { bad.push(`${where}: the beat row changed`); }
      if (r.forwarded.length !== 1) { bad.push(`${where}: forwarded ${r.forwarded.length} times`); continue; }
      try { assert.deepEqual(JSON.parse(r.forwarded[0].init.body), fx.canonical); } catch (e) { bad.push(`${where}: forwarded form differs from the canonical form`); }
    } else if (fx.request.kind !== 'first_session') {
      if (r.forwarded.length !== 1) { bad.push(`${where}: forwarded ${r.forwarded.length} times`); continue; }
      let sent;
      try { sent = JSON.parse(r.forwarded[0].init.body); } catch (e) { sent = null; }
      try { assert.deepEqual(sent, fx.canonical || fx.request); } catch (e) { bad.push(`${where}: forwarded form differs from the canonical form`); }
    } else {
      if (r.first.length !== 1) { bad.push(`${where}: ${r.first.length} first-session rows`); continue; }
      try { assert.deepEqual(r.first[0], fx.row); } catch (e) { bad.push(`${where}: the row differs from the fixture's`); }
    }
  }
  return bad;
}

// ---- the shared fixtures ------------------------------------------------------------------------------------------------

test('the fixture directory matches its manifest, so the site\'s copy can be checked against it', () => {
  const manifest = readFileSync(join(FIX, 'MANIFEST.sha256'), 'utf8').trim().split(/\r?\n/);
  const names = readdirSync(FIX).filter((n) => n.endsWith('.json')).sort();
  assert.equal(manifest.length, names.length);
  for (const line of manifest) {
    const [sum, name] = line.split('  ');
    // the hash is of the file with CRLF turned into LF, so a Windows checkout (autocrlf) and a Linux one agree
    assert.equal(createHash('sha256').update(readFileSync(join(FIX, name), 'utf8').replace(/\r\n/g, '\n')).digest('hex'), sum, name);
  }
  assert.ok(names.length >= 80, `${names.length} fixtures`);
});

test('every fixture is accepted or refused exactly as it says, with the code it names', async () => {
  assert.deepEqual(await fixtureFailures(worker), []);
});

test('the refusal fixtures cover every refusal code of the contract, and the valid ones both kinds', () => {
  const fx = loadFixtures();
  const used = new Set(fx.filter((f) => f.expect === 'refuse').map((f) => f.code));
  const contract = readFileSync(join(here, '..', 'docs', 'radio-reports-contract.md'), 'utf8');
  const listed = contract.slice(contract.search(/## \d+\. Refusal codes/)).match(/`([a-z-]+)`/g).map((s) => s.slice(1, -1));
  for (const code of ['too-large', 'unknown-kind', 'reserved-kind', 'bad-schema', 'forbidden-field', 'bad-install-id',
    'missing-field', 'bad-field', 'key-mismatch', 'path-in-text', 'address-in-text', 'serial-in-text', 'frequency-in-text',
    'not-first-session']) {
    assert.ok(listed.includes(code), `${code} is in the contract`);
    assert.ok(used.has(code), `${code} has a refusal fixture`);
  }
  assert.ok(fx.some((f) => f.expect === 'accept' && f.request.kind === 'radio_fail'));
  assert.ok(fx.some((f) => f.expect === 'accept' && f.request.kind === 'first_session'));
});

test('the contract names the same drivers and reason classes as the failure vocabulary', () => {
  const text = readFileSync(join(here, 'worker.js'), 'utf8');
  const begin = text.indexOf('// BEGIN HEALTH VOCABULARY');
  const end = text.indexOf('// END HEALTH VOCABULARY');
  const vocab = JSON.parse(text.slice(text.indexOf('[', begin), text.lastIndexOf(']', end) + 1));
  const rf = vocab.find((e) => e.name === 'radio_fail');
  assert.deepEqual(rr.DRIVERS, rf.qualifiers[0]);
  // Must-fix lane E (contract issues 15 and 16): a failure REPORT has two classes the usage record's health tokens do not
  // (`transfer`, `tuner`: the application files them as `control` there, so its closed token vocabulary does not change).
  // The vocabulary's nine are the report's first nine, in the same order, and the two extras come after them.
  assert.deepEqual(rr.REASON_CLASSES.slice(0, rf.qualifiers[1].length), rf.qualifiers[1]);
  assert.deepEqual(rr.REASON_CLASSES.slice(rf.qualifiers[1].length), ['transfer', 'tuner']);
});

// ---- one usage row is one launch ----------------------------------------------------------------------------------------

function firstSessionText(over = {}) {
  const fx = loadFixtures().find((f) => f.file === 'valid-first-session-on-failure.json');
  const req = JSON.parse(JSON.stringify(fx.request));
  Object.assign(req.body, over);
  return JSON.stringify(req);
}
// The invariant, as a function so the break-it can run it on a broken copy: after any number of first-session
// records, the usage dataset (and the heartbeat dataset) hold nothing, and ONE ordinary usage record adds ONE row.
async function launchCountHolds(mod) {
  const w = { usage: [], beats: [], first: [] };
  const env = {
    USAGE: { writeDataPoint: (p) => w.usage.push(p) },
    HEARTBEAT: { writeDataPoint: (p) => w.beats.push(p) },
    FIRSTSESSION: { writeDataPoint: (p) => w.first.push(p) },
  };
  const post = (text) => mod.fetch(new Request('https://t.example.test/', { method: 'POST', body: text }), env);
  for (const trigger of ['after-minute', 'on-failure', 'on-failure']) {
    const res = await post(firstSessionText({ trigger }));
    if (res.status !== 204) { return false; }
  }
  if (w.usage.length !== 0 || w.beats.length !== 0 || w.first.length !== 3) { return false; }
  const usage = { id: 'a'.repeat(32), v: '0.99.109', os: 'Windows 10.0.22631', arch: 'x64', launches: 1, sessionSec: 70 };
  await post(JSON.stringify(usage));
  return w.usage.length === 1 && w.first.length === 3;
}

test('first-session records never add a launch: three of them leave the usage dataset empty, one usage record adds one row', async () => {
  assert.equal(await launchCountHolds(worker), true);
});

test('a first-session row has the usage columns in the same places, plus trigger, session id, sequence and time', async () => {
  const r = await send(worker, firstSessionText());
  const u = (await send(worker, JSON.stringify({
    id: 'a1b2c3d4e5f60718293a4b5c6d7e8f90', v: '0.99.109', os: 'Windows 10.0.22631', arch: 'x64', launches: 1, crashes: 0,
    sessionSec: 61, sdr: 'Airspy HF+', modes: { WFM: 40 }, panels: ['map'], plugins: ['ADS-B 1.0.0'], ch: 'installer',
    first: '2026-11-16', fv: '0.99.109', uch: 'stable', stalls: 0, health: 'radio_fail.airspyhf.other=1,radio_open.rtlsdr=1',
    exits_died: 0, exits_killed: 0, exits_ended: 0, exits_unknown: 0,
  }))).usage[0];
  assert.deepEqual(r.first[0].indexes, u.indexes);
  assert.deepEqual(r.first[0].blobs.slice(0, 15), u.blobs);
  assert.deepEqual(r.first[0].doubles.slice(0, 16), u.doubles);
  assert.equal(r.first[0].blobs.length, 17);
  assert.equal(r.first[0].doubles.length, 18);
});

test('the Worker that predates the contract (0.99.95) answers every valid message 400 "bad id" and writes nothing', async () => {
  const old = await import(pathToFileURL(join(FIX, '..', 'worker-0.99.95.js')).href);
  let n = 0;
  for (const fx of loadFixtures().filter((f) => f.expect === 'accept' && f.request.beat !== 1)) {
    const r = await send(old.default, requestText(fx));
    assert.equal(r.status, 400, fx.file);
    assert.equal(r.text, 'bad id', fx.file);
    assert.equal(r.usage.length + r.beats.length, 0, `${fx.file} counted as a launch or a beat on the old Worker`);
    n += 1;
  }
  assert.ok(n >= 25);
});

// ---- the radio_fail path ------------------------------------------------------------------------------------------------

const failText = () => requestText(loadFixtures().find((f) => f.file === 'valid-radio-fail-full.json'));

test('a radio failure is forwarded once, as JSON, with only a content type (and the relay secret when one is set)', async () => {
  const plain = await send(worker, failText());
  assert.equal(plain.status, 204);
  assert.equal(plain.forwarded.length, 1);
  assert.equal(plain.forwarded[0].url, 'https://site.example.test/api/radiofail');
  assert.deepEqual(plain.forwarded[0].init.headers, { 'content-type': 'application/json' });
  assert.equal(plain.forwarded[0].init.method, 'POST');
  const keyed = await send(worker, failText(), { relayToken: 'relay-secret-for-test' });
  assert.deepEqual(keyed.forwarded[0].init.headers, { 'content-type': 'application/json', 'x-foxsdr-relay': 'relay-secret-for-test' });
});

test('the counter row of a radio failure holds the driver, class, version and result - never the serial, model or text', async () => {
  const ok = await send(worker, failText());
  assert.deepEqual(ok.counts, [{
    indexes: ['a1b2c3d4e5f60718293a4b5c6d7e8f90'], blobs: ['airspyhf', 'other', '0.99.109', 'ok'], doubles: [1],
  }]);
  const flat = JSON.stringify(ok.counts);
  for (const secret of ['HF0001A2', 'Airspy', 'stopped answering', 'soapy:']) { assert.ok(!flat.includes(secret), secret); }
  const down = await send(worker, failText(), { site: { status: 500 } });
  assert.equal(down.counts[0].blobs[3], 'fail');
});

test('the site\'s answers map to what the app does next: 429 keeps its delay, 5xx and a dead network are 502, a site refusal is final', async () => {
  const limited = await send(worker, failText(), { site: { status: 429, headers: { 'retry-after': '120' } } });
  assert.equal(limited.status, 429);
  assert.equal(limited.headers.get('retry-after'), '120');
  const absurd = await send(worker, failText(), { site: { status: 429, headers: { 'retry-after': '99999999' } } });
  assert.equal(absurd.headers.get('retry-after'), '86400');
  assert.equal((await send(worker, failText(), { site: { status: 503 } })).status, 502);
  assert.equal((await send(worker, failText(), { site: 'throw' })).status, 502);
  const disagree = await send(worker, failText(), { site: { status: 400 } });
  assert.equal(disagree.status, 400);
  assert.equal(disagree.text, 'refused: site-refused');
});

test('with no site configured, or no first-session dataset, the Worker says 503 and does not pretend to have taken the message', async () => {
  assert.equal((await send(worker, failText(), { siteUrl: '' })).status, 503);
  assert.equal((await send(worker, firstSessionText(), { noFirstSession: true })).status, 503);
});

test('the Diagnostics switch does not exist at the Worker: the same failure is taken with diagOn true and false', async () => {
  for (const diagOn of [true, false]) {
    const req = JSON.parse(failText());
    req.body.diagOn = diagOn;
    assert.equal((await send(worker, JSON.stringify(req))).status, 204, `diagOn ${diagOn}`);
  }
  const source = readFileSync(join(here, 'worker.js'), 'utf8') + readFileSync(join(here, 'radio-reports.js'), 'utf8');
  assert.ok(!/request\.headers|cf-connecting-ip|request\.cf|x-forwarded-for/i.test(source.replace(/\/\/[^\n]*/g, '')), 'no connection-derived data is read');
});

test('a usage record and a beat are unchanged: no kind, same limits (4,096 bytes), same answers', async () => {
  const usage = { id: 'a'.repeat(32), v: '0.99.109', os: 'w', arch: 'x64', launches: 1, sessionSec: 5 };
  assert.equal((await send(worker, JSON.stringify(usage))).usage.length, 1);
  assert.equal((await send(worker, JSON.stringify({ id: 'a'.repeat(32), v: '1', beat: 1 }))).beats.length, 1);
  const big = { ...usage, pad: 'x'.repeat(5000) };
  assert.equal((await send(worker, JSON.stringify(big))).status, 413);
  assert.equal((await send(worker, 'x'.repeat(20000))).status, 413);
  assert.equal((await send(worker, '{not json')).status, 400);
});

// ---- the text rules, beyond the fixtures --------------------------------------------------------------------------------

test('the text rules refuse what they should and let the scrub\'s own output through', () => {
  const refused = [
    ['C:\\Program Files\\FoxSDR', 'path-in-text'], ['d:/x', 'path-in-text'], ['open /Users/bob/x', 'path-in-text'],
    ['\\\\Server\\share\\x', 'path-in-text'], ['at 8.8.8.8 port', 'address-in-text'], ['host 10.1.2.3', 'address-in-text'],
    ['serial: ABC123', 'serial-in-text'], ['S/N 99887766', 'serial-in-text'], ['SN=12345', 'serial-in-text'],
    ['airspyhf_sn:ABCDEF', 'serial-in-text'], ['serial number 0001', 'serial-in-text'],
    ['tuned 7074 kHz', 'frequency-in-text'], ['at 1.2GHz', 'frequency-in-text'], ['100 hz', 'frequency-in-text'],
  ];
  for (const [text, code] of refused) { assert.equal(rr.textCode(text, ''), code, text); }
  const fine = [
    'tcp://<host>:1234 refused', '<path>', 'serial <stripped>',
    'serial port COM# is busy', 'version 1.99.58.0', 'firmware 1.2.3.4', 'Windows 10.0.22631', 'FoxSDR_1.99.58.0_x64',
    '127.0.0.1 and 0.0.0.0', 'centre # MHz', 'a sample rate of 2.4 MS/s', 'R820T tuner, 28 dB', 'error 31', 'snapshot taken',
    'serialized state', 'the transaction number is 7',
  ];
  for (const text of fine) { assert.equal(rr.textCode(text, ''), '', text); }
  assert.equal(rr.textCode('the unit AB12-CD34 failed', 'ab12-cd34'), 'serial-in-text', 'the radio\'s own serial, any case');
  assert.equal(rr.textCode('abc failed', 'abc'), '', 'a serial shorter than four characters is not searched for');
});

test('the text rules give the verdicts of the shared parity table (the Go port on the site is held to the same file)', () => {
  const table = JSON.parse(readFileSync(join(FIX, '..', 'radio-text-rules.json'), 'utf8'));
  assert.ok(table.cases.length >= 500);
  for (const c of table.cases) { assert.equal(rr.textCode(c.text, c.serial), c.code, JSON.stringify(c.text)); }
  assert.ok(table.cases.some((c) => c.code === 'path-in-text') && table.cases.some((c) => c.code === 'address-in-text')
    && table.cases.some((c) => c.code === 'serial-in-text') && table.cases.some((c) => c.code === 'frequency-in-text'));
});

test('the radio key is the slug of the model and the upper-cased serial, a dash when there is none', () => {
  assert.equal(rr.radioKey('uhd b200', 'edr04zdb2'), 'uhd-b200:EDR04ZDB2');
  assert.equal(rr.radioKey('RTL-SDR', ''), 'rtl-sdr:-');
  assert.equal(rr.radioKey('Airspy HF+', 'HF0001A2'), 'airspy-hf:HF0001A2');
  assert.equal(rr.modelSlug('x'.repeat(50)).length, 40);
});

// ---- fuzz: the validator is total ---------------------------------------------------------------------------------------

test('fuzz: 4,000 random mutations of the valid fixtures never throw and always give a verdict', () => {
  let seed = 20261116;
  const rnd = () => { seed = (seed * 1664525 + 1013904223) >>> 0; return seed / 4294967296; };
  const pick = (a) => { const v = a[Math.floor(rnd() * a.length)]; return v !== null && typeof v === 'object' ? structuredClone(v) : v; };
  const junk = [null, undefined, -1, 0, 1.5, 1e300, '', 'x', 'a'.repeat(500), [], {}, [1, 2], { a: 1 }, true, false, '<stripped>', 'C:\\x', '10.0.0.1'];
  const valid = loadFixtures().filter((f) => f.expect === 'accept').map((f) => f.request);
  const walk = (o, out = []) => {
    if (o !== null && typeof o === 'object') { for (const k of Object.keys(o)) { out.push([o, k]); walk(o[k], out); } }
    return out;
  };
  let verdicts = 0;
  for (let i = 0; i < 4000; i += 1) {
    const m = JSON.parse(JSON.stringify(pick(valid)));
    for (let j = 0, n = 1 + Math.floor(rnd() * 3); j < n; j += 1) {
      const slots = walk(m);
      const [o, k] = pick(slots);
      const r = rnd();
      if (r < 0.2) { delete o[k]; } else if (r < 0.3) { o[`k${i}`] = pick(junk); } else { o[k] = pick(junk); }
    }
    const v = rr.validateRadioMessage(m, { scrubModel: (s) => s });
    assert.equal(typeof v.ok, 'boolean');
    if (v.ok) { assert.ok(v.canonical && typeof v.canonical === 'object'); } else { assert.match(v.code, /^[a-z-]+$/); }
    verdicts += 1;
  }
  assert.equal(verdicts, 4000);
  for (const bad of [null, 5, 'x', [], [1]]) { assert.equal(rr.validateRadioMessage(bad, { scrubModel: (s) => s }).ok, false); }
});

// ---- break-it: remove one behaviour from a copy, and the same checks fail ------------------------------------------------

async function brokenCopy(edit) {
  const dir = mkdtempSync(join(tmpdir(), 'rr-break-'));
  try {
    let w = readFileSync(join(here, 'worker.js'), 'utf8');
    let r = readFileSync(join(here, 'radio-reports.js'), 'utf8');
    let s = readFileSync(join(here, 'radio-journal-spec.js'), 'utf8');
    ({ w, r, s = s } = edit(w, r, s));
    writeFileSync(join(dir, 'worker.js'), w);
    writeFileSync(join(dir, 'radio-reports.js'), r);
    writeFileSync(join(dir, 'radio-journal-spec.js'), s);
    return (await import(pathToFileURL(join(dir, 'worker.js')).href)).default;
  } finally {
    // the module is loaded; the files can go
    rmSync(dir, { recursive: true, force: true });
  }
}
const mustChange = (text, from, to) => {
  assert.ok(text.includes(from), `the break-it's target text is in the source: ${from}`);
  return text.replace(from, to);
};

test('BREAK-IT: if a first-session record is written to the usage dataset, the launch-count proof goes red', async () => {
  const broken = await brokenCopy((w, r) => ({ w: mustChange(w, 'env.FIRSTSESSION.writeDataPoint(', 'env.USAGE.writeDataPoint('), r }));
  assert.equal(await launchCountHolds(broken), false);
  assert.ok((await fixtureFailures(broken)).length > 0);
});

test('BREAK-IT: if the forbidden-field check is removed, the frequency fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, "if (hasForbiddenKey(msg)) { return refuse('forbidden-field'); }", '') }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('refuse-frequency-field.json')), bad.join('\n'));
});

test('BREAK-IT: if the serial rule is removed, the unscrubbed-serial fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, "if (serialInText(s, ownSerial)) { return 'serial-in-text'; }", '') }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('refuse-serial-in-reason.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('refuse-serial-key-in-reason.json')), bad.join('\n'));
});

test('BREAK-IT: if the path rule is removed, the path fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, "if (pathInText(s)) { return 'path-in-text'; }", '') }));
  assert.ok((await fixtureFailures(broken)).some((b) => b.startsWith('refuse-path-in-reason.json')));
});

test('a message that uses the usage record field `id` instead of `installId` is refused and writes nothing', async () => {
  const req = JSON.parse(failText());
  req.id = req.installId;
  delete req.installId;
  const r = await send(worker, JSON.stringify(req));
  assert.equal(r.status, 400);
  assert.equal(r.text, 'refused: missing-field');
  assert.equal(r.usage.length + r.first.length + r.forwarded.length, 0);
});

// ============================================================================================================================
// SCHEMA 2: the journal kinds, the install with Usage reporting off, the beat's radios, the window word
// ============================================================================================================================

const fixtureOf = (kind) => loadFixtures().find((f) => f.expect === 'accept' && f.request.kind === kind);
const JOURNAL = ['radio_found', 'radio_open', 'radio_settings', 'radio_stream', 'radio_recovery', 'radio_close', 'session_env'];

test('the JSON copy of the journal\'s field tables is the table the Worker reads (the site embeds the copy)', async () => {
  const { SPEC } = await import('./radio-journal-spec.js');
  assert.deepEqual(JSON.parse(readFileSync(join(FIX, '..', 'radio-journal-spec.json'), 'utf8')), JSON.parse(JSON.stringify(SPEC)));
});

test('the contract names every kind and every field of the tables, so the document cannot drift from what the Worker reads', async () => {
  const { KIND_SPECS } = await import('./radio-journal-spec.js');
  const contract = readFileSync(join(here, '..', 'docs', 'radio-reports-contract.md'), 'utf8');
  for (const [kind, spec] of Object.entries(KIND_SPECS)) {
    assert.ok(contract.includes(`\`${kind}\``), `${kind} is in the contract`);
    for (const f of spec.fields) { assert.ok(contract.includes(`\`${f.name}\``), `${kind}.${f.name} is in the contract`); }
  }
});

test('every journal kind is accepted from its valid fixture, forwarded once to the site, and writes no usage row, no first-session row and no failure counter', async () => {
  for (const kind of JOURNAL) {
    const fx = fixtureOf(kind);
    assert.ok(fx, `a valid fixture of ${kind}`);
    const r = await send(worker, requestText(fx));
    assert.equal(r.status, 204, kind);
    assert.equal(r.forwarded.length, 1, kind);
    assert.equal(r.usage.length + r.first.length + r.counts.length + r.beats.length, 0, kind);
    assert.equal(JSON.parse(r.forwarded[0].init.body).kind, kind);
  }
});

test('every journal kind refuses every forbidden field name, at the top and inside the body (and the Worker sends nothing on)', async () => {
  const one = JSON.parse(requestText(fixtureOf('radio_open')));
  one.body.fileName = 'x';
  const through = await send(worker, JSON.stringify(one));
  assert.equal(through.text, 'refused: forbidden-field');
  assert.equal(through.forwarded.length, 0);
  const names = ['freq', 'centreFreq', 'tunedMhz', 'bookmark', 'latitude', 'gps', 'ipAddr', 'hostName', 'userName', 'fileName', 'folder',
    'decodedText', 'callsign', 'password', 'secret', 'lat', 'lon', 'ip', 'user', 'path', 'file', 'token', 'bandHz'];
  for (const kind of JOURNAL) {
    for (const name of names) {
      for (const where of ['top', 'body']) {
        const req = JSON.parse(requestText(fixtureOf(kind)));
        (where === 'top' ? req : req.body)[name] = 'x';
        const v = rr.validateRadioMessage(req, { scrubModel: (m) => m });
        assert.deepEqual([v.ok, v.code], [false, 'forbidden-field'], `${kind} ${where} ${name}`);
      }
    }
  }
});

test('every free-text field of every journal kind refuses a path, an address, its own serial and a hertz number', async () => {
  const { KIND_SPECS } = await import('./radio-journal-spec.js');
  const bad = [['C:\\Users\\bob\\x.wav', 'path-in-text'], ['/home/bob/x', 'path-in-text'], ['seen at 10.20.30.40', 'address-in-text'],
    ['tuned to 7074 kHz', 'frequency-in-text'], ['at 3.7GHz', 'frequency-in-text']];
  let checked = 0;
  for (const [kind, spec] of Object.entries(KIND_SPECS)) {
    for (const f of spec.fields.filter((x) => x.type === 'text' || (x.type === 'arr' && x.item.type === 'text'))) {
      for (const [text, code] of bad) {
        const req = JSON.parse(requestText(fixtureOf(kind)));
        req.body[f.name] = f.type === 'arr' ? [text] : text;
        const r = await send(worker, JSON.stringify(req));
        assert.equal(r.text, `refused: ${code}`, `${kind}.${f.name} ${text}`);
        checked += 1;
      }
    }
    if (spec.radio) {
      const f = spec.fields.find((x) => x.type === 'text');
      if (f) {
        const req = JSON.parse(requestText(fixtureOf(kind)));
        req.body[f.name] = req.body.serial;
        assert.equal((await send(worker, JSON.stringify(req))).text, 'refused: serial-in-text', `${kind}.${f.name} own serial`);
        checked += 1;
      }
    }
  }
  assert.ok(checked >= 40, `${checked} text checks`);
});

test('a journal event over 4,096 bytes is refused as too large, whatever it is padded with', async () => {
  const req = JSON.parse(requestText(fixtureOf('radio_stream')));
  req.pad = 'x'.repeat(4200);
  const r = await send(worker, JSON.stringify(req));
  assert.equal(r.status, 413);
  assert.equal(r.text, 'refused: too-large');
});

test('a radio failure from an install with Usage reporting off carries no install id, no session id and no sequence number, and is counted under "anonymous"', async () => {
  const anon = loadFixtures().find((f) => f.file === 'valid-radio-fail-anonymous.json');
  const r = await send(worker, requestText(anon));
  assert.equal(r.status, 204);
  const sent = JSON.parse(r.forwarded[0].init.body);
  for (const linking of ['installId', 'sessionId', 'seq', 'id']) { assert.ok(!(linking in sent), `${linking} is not forwarded`); }
  assert.equal(sent.messageId, 'f00dfacecafe0123');
  assert.deepEqual(r.counts, [{ indexes: ['anonymous'], blobs: ['rtlsdr', 'busy', '0.99.109', 'ok'], doubles: [1] }]);
  // and no kind but radio_fail may do without an install id
  for (const kind of JOURNAL) {
    const req = JSON.parse(requestText(fixtureOf(kind)));
    delete req.installId;
    assert.equal((await send(worker, JSON.stringify(req))).text, 'refused: missing-field', kind);
  }
});

test('two anonymous failures of one radio share nothing but the radio: the second message differs only in its random id, time and attempt', async () => {
  const a = JSON.parse(requestText(loadFixtures().find((f) => f.file === 'valid-radio-fail-anonymous.json')));
  const b = JSON.parse(JSON.stringify(a));
  b.messageId = 'f00dfacecafe0999';
  b.body.attempt = 2;
  const ra = JSON.parse((await send(worker, JSON.stringify(a))).forwarded[0].init.body);
  const rb = JSON.parse((await send(worker, JSON.stringify(b))).forwarded[0].init.body);
  const common = Object.keys(ra).filter((k) => JSON.stringify(ra[k]) === JSON.stringify(rb[k]));
  assert.deepEqual(common.sort(), ['kind', 'radioKey', 'schema', 't'].sort());
  assert.deepEqual(Object.keys(ra.body).filter((k) => JSON.stringify(ra.body[k]) !== JSON.stringify(rb.body[k])), ['attempt']);
});

test('the running-now beat: unchanged without radios; with radios the beat row is still the id and the version, and the site is sent the keys', async () => {
  const plain = await send(worker, JSON.stringify({ id: 'a'.repeat(32), v: '0.99.109', beat: 1 }));
  assert.equal(plain.status, 204);
  assert.equal(plain.forwarded.length, 0);
  assert.deepEqual(plain.beats, [{ indexes: ['a'.repeat(32)], blobs: ['0.99.109'] }]);
  const named = await send(worker, JSON.stringify({ id: 'a'.repeat(32), v: '0.99.109', beat: 1, radios: ['airspy-hf:HF0001A2'] }));
  assert.equal(named.status, 204);
  assert.deepEqual(named.beats, plain.beats, 'the beat row holds no radio');
  assert.deepEqual(JSON.parse(named.forwarded[0].init.body), { schema: 2, kind: 'radio_beat', installId: 'a'.repeat(32), v: '0.99.109', radios: ['airspy-hf:HF0001A2'] });
  const down = await send(worker, JSON.stringify({ id: 'a'.repeat(32), v: '0.99.109', beat: 1, radios: ['airspy-hf:HF0001A2'] }), { site: 'throw' });
  assert.equal(down.status, 204, 'a site that cannot be reached does not cost the running-now count');
  assert.equal(down.beats.length, 1);
  const noSite = await send(worker, JSON.stringify({ id: 'a'.repeat(32), v: '0.99.109', beat: 1, radios: ['airspy-hf:HF0001A2'] }), { siteUrl: '' });
  assert.equal(noSite.status, 204);
  assert.equal(noSite.forwarded.length, 0);
});

test('a beat names radios only as keys of the right shape, at most eight, and carries nothing else of a report', async () => {
  const id = 'a'.repeat(32);
  for (const radios of [[], 'airspy-hf:HF0001A2', ['98600000'], ['a b:c'], [5], ['x:y/z'], Array.from({ length: 9 }, (_, i) => `r${i}:S${i}`)]) {
    const r = await send(worker, JSON.stringify({ id, v: '1', beat: 1, radios }));
    assert.equal(r.status, 400, JSON.stringify(radios));
    assert.equal(r.text, 'refused: bad-field');
    assert.equal(r.beats.length + r.forwarded.length, 0, 'a refused beat writes and forwards nothing');
  }
  const r = await send(worker, JSON.stringify({ id, v: '1', beat: 1, radios: ['a:B'], health: 'radio_fail.rtlsdr.busy=1', crashes: 3 }));
  assert.deepEqual(r.beats, [{ indexes: [id], blobs: ['1'] }]);
  assert.equal(r.usage.length, 0);
  assert.deepEqual(JSON.parse(r.forwarded[0].init.body), { schema: 2, kind: 'radio_beat', installId: id, v: '1', radios: ['a:B'] });
});

test('the Worker deployed today (0.99.95) answers a beat that names radios 204 and writes only the id and the version', async () => {
  const old = await import(pathToFileURL(join(FIX, '..', 'worker-0.99.95.js')).href);
  const r = await send(old.default, JSON.stringify({ id: 'a'.repeat(32), v: '0.99.109', beat: 1, radios: ['airspy-hf:HF0001A2'] }));
  assert.equal(r.status, 204);
  assert.deepEqual(r.beats, [{ indexes: ['a'.repeat(32)], blobs: ['0.99.109'] }]);
  assert.equal(r.forwarded.length, 0);
});

test('every kind of the family, sent to the Worker deployed today, is answered 400 "bad id" and writes nothing (so the Worker goes live first)', async () => {
  const old = await import(pathToFileURL(join(FIX, '..', 'worker-0.99.95.js')).href);
  const seen = new Set();
  for (const fx of loadFixtures().filter((f) => f.expect === 'accept' && f.request.beat !== 1)) {
    const r = await send(old.default, requestText(fx));
    assert.equal(r.status, 400, fx.file);
    assert.equal(r.text, 'bad id');
    assert.equal(r.usage.length + r.beats.length, 0);
    seen.add(fx.request.kind);
  }
  assert.deepEqual([...seen].sort(), ['first_session', 'install_outcome', 'radio_close', 'radio_fail', 'radio_found', 'radio_open', 'radio_recovery', 'radio_settings', 'radio_stream', 'session_end', 'session_env', 'session_fault']);
});

test('the window word (site lane 2, view f): `new` or `legacy` becomes blob16 of a usage record; anything else, or nothing, leaves the 15 blobs as they were', async () => {
  const base = { id: 'a'.repeat(32), v: '0.99.109', os: 'w', arch: 'x64', launches: 1, sessionSec: 5 };
  const blobs = async (extra) => (await send(worker, JSON.stringify({ ...base, ...extra }))).usage[0].blobs;
  assert.equal((await blobs({ window: 'new' }))[15], 'new');
  assert.equal((await blobs({ window: 'legacy' }))[15], 'legacy');
  assert.equal((await blobs({})).length, 15);
  for (const w of ['NEW', 'both', '', 5, null, ['new'], { a: 1 }]) { assert.equal((await blobs({ window: w })).length, 15, JSON.stringify(w)); }
  const beat = await send(worker, JSON.stringify({ id: base.id, v: '1', beat: 1, window: 'new' }));
  assert.deepEqual(beat.beats, [{ indexes: [base.id], blobs: ['1'] }]);
  const fs = JSON.parse(requestText(fixtureOf('first_session')));
  fs.body.window = 'new';
  const r = await send(worker, JSON.stringify(fs));
  assert.equal(r.first[0].blobs.length, 17, 'a first-session record never carries the window word: its columns are as the contract says');
});

// ---- must-fix lane E: the test marker, the new kinds ---------------------------------------------------------------------------

test('a message marked `synthetic: 1` is checked, answered 204 and dropped everywhere: no forward, no row, no counter, no beat', async () => {
  const drops = loadFixtures().filter((f) => f.expect === 'drop');
  assert.ok(drops.length >= 5, `${drops.length} drop fixtures`);
  for (const fx of drops) {
    const r = await send(worker, requestText(fx));
    assert.equal(r.status, 204, fx.file);
    assert.equal(r.usage.length + r.beats.length + r.first.length + r.counts.length + r.forwarded.length, 0, fx.file);
    // the same message without the marker is NOT dropped: the marker is the only difference
    const real = JSON.parse(requestText(fx));
    delete real.synthetic;
    const r2 = await send(worker, JSON.stringify(real));
    assert.equal(r2.usage.length + r2.beats.length + r2.first.length + r2.forwarded.length > 0, true, `${fx.file} without the marker`);
  }
});

test('a synthetic message that is malformed is still refused (an application bug is seen), and the marker must be exactly 1', async () => {
  const fx = loadFixtures().find((f) => f.file === 'drop-synthetic-radio-fail.json');
  const bad = JSON.parse(JSON.stringify(fx.request));
  bad.body.reasonClass = 'weird';
  assert.equal((await send(worker, JSON.stringify(bad))).status, 400);
  for (const marker of [0, 2, true, '1', null, [1]]) {
    const m = JSON.parse(JSON.stringify(fx.request));
    m.synthetic = marker;
    const r = await send(worker, JSON.stringify(m));
    assert.equal(r.status, 400, JSON.stringify(marker));
    assert.equal(r.text, 'refused: bad-field', JSON.stringify(marker));
  }
});

test('a usage record or a beat with `synthetic` that is not exactly 1 is NOT dropped (only the marker the application sends counts)', async () => {
  const base = { id: 'a'.repeat(32), v: '0.99.109', os: 'w', arch: 'x64', launches: 1, sessionSec: 5 };
  for (const marker of [0, 2, true, '1', null]) {
    assert.equal((await send(worker, JSON.stringify({ ...base, synthetic: marker }))).usage.length, 1, JSON.stringify(marker));
    assert.equal((await send(worker, JSON.stringify({ id: base.id, v: '1', beat: 1, synthetic: marker }))).beats.length, 1, JSON.stringify(marker));
  }
});

test('the new kinds: session_end and session_fault are accepted from their fixtures, take no radio key, and are forwarded once', async () => {
  for (const name of ['valid-session-end-no-radio', 'valid-session-end-with-dropped', 'valid-session-fault-service', 'valid-session-env-with-dropped']) {
    const fx = loadFixtures().find((f) => f.file === `${name}.json`);
    assert.ok(fx, name);
    const r = await send(worker, requestText(fx));
    assert.equal(r.status, 204, name);
    assert.equal(r.forwarded.length, 1, name);
    assert.equal(JSON.parse(r.forwarded[0].init.body).radioKey, '', name);
  }
});

test('the failure classes the application now sends (transfer, tuner) and the recovery phase degraded are in the lists the validator reads', () => {
  assert.ok(rr.REASON_CLASSES.includes('transfer') && rr.REASON_CLASSES.includes('tuner'));
  assert.ok(rr.JOURNAL_KINDS.includes('session_end') && rr.JOURNAL_KINDS.includes('session_fault'));
});

test('BREAK-IT: if the synthetic marker is not honoured by the radio-report family, the drop fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w: mustChange(w, 'if (v.synthetic) { return new Response(null, { status: 204 }); }', ''), r }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('drop-synthetic-radio-fail.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('drop-synthetic-first-session.json')), bad.join('\n'));
});

test('BREAK-IT: if the usage record and the beat ignore the marker, the drop fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w: mustChange(w, 'if (body.synthetic === 1) {', 'if (false) {'), r }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('drop-synthetic-usage-record.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('drop-synthetic-beat.json')), bad.join('\n'));
});

test('the installer report: a failed install is forwarded as the anonymous form, no install id is ever added, and the Worker writes no dataset row', async () => {
  const fx = loadFixtures().find((f) => f.file === 'valid-install-outcome-failed.json');
  const r = await send(worker, requestText(fx));
  assert.equal(r.status, 204);
  assert.equal(r.forwarded.length, 1);
  assert.deepEqual(JSON.parse(r.forwarded[0].init.body), fx.request);
  assert.equal(r.usage.length + r.beats.length + r.first.length + r.counts.length, 0);
});

test('BREAK-IT: if the installer report may carry an install id, its linking fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, "for (const f of ['installId', 'sessionId', 'seq', 'radioKey', 'age']) {", "for (const f of []) {") }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('refuse-install-outcome-with-install-id.json')), bad.join('\n'));
});

test('BREAK-IT: if session_end is not a known kind (the state before this lane), its fixtures go red as unknown-kind', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, "'install_outcome', ...JOURNAL_KINDS];", "'install_outcome', ...JOURNAL_KINDS.filter((k) => k !== 'session_end')];") }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('valid-session-end-no-radio.json')), bad.join('\n'));
});

test('BREAK-IT: if the anonymous failure may carry a session id, the linking fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, "if (msg.sessionId !== undefined || msg.seq !== undefined) { return refuse('bad-field'); }", '') }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('refuse-anonymous-with-session-id.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('refuse-anonymous-with-seq.json')), bad.join('\n'));
});

test('BREAK-IT: if the text rules are not applied to the journal kinds, the journal text fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, 'for (const text of ctx.texts) {', 'for (const text of []) {') }));
  const bad = await fixtureFailures(broken);
  for (const name of ['refuse-journal-path-in-reason', 'refuse-journal-address-in-gpu', 'refuse-journal-serial-in-recovery-reason', 'refuse-journal-hertz-in-cpu']) {
    assert.ok(bad.some((b) => b.startsWith(`${name}.json`)), `${name}: ${bad.join('\n')}`);
  }
});

test('BREAK-IT: if the beat\'s radio keys are not checked, the beat fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, "if (typeof k !== 'string' || !BEAT_KEY.test(k)) { return refuse('bad-field'); }", '') }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('refuse-beat-with-a-frequency.json')), bad.join('\n'));
});

test('BREAK-IT: if the window word is written without being checked, the window test goes red', async () => {
  const broken = await brokenCopy((w, r) => ({ w: mustChange(w, "return v === 'new' || v === 'legacy' ? v : '';", "return typeof v === 'string' ? v : '';"), r }));
  const base = { id: 'a'.repeat(32), v: '0.99.109', os: 'w', arch: 'x64', launches: 1, sessionSec: 5, window: 'both' };
  const p = (await send(broken, JSON.stringify(base))).usage[0];
  assert.equal(p.blobs.length, 16, 'the broken copy stores a word that is not one of the two');
});

test('BREAK-IT: if the journal kinds are not size-limited, the oversized fixture goes red', async () => {
  const broken = await brokenCopy((w, r) => ({ w: mustChange(w, ": body.kind === 'radio_fail' ? MAX_RADIO_FAIL_BODY : MAX_JOURNAL_BODY;", ': MAX_RADIO_FAIL_BODY;'), r }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('refuse-journal-oversized.json')), bad.join('\n'));
});

// ---- design 55 (lane W, with the fixes of brief 57): the facts that settle a fault, and the FoxSDR-made serial ----------------------------------
//
// RULE A (contract 1.4): a key design 55 added is a FACT. A bad value removes THAT key, the message is accepted and the removed key names
// go into `factsRemoved`; nothing else about refusals changed. The existing fields keep every refusal they had.

// Every key added by design 55, by the kind that carries it.
const NEW_KEYS = {
  radio_fail: ['step', 'winErr', 'apiErr', 'openTrace', 'tuner', 'onBus', 'usbId', 'boundDriver', 'problem', 'svcState', 'svcStart', 'devCount',
    'heldBy', 'usbLink', 'hubDepth', 'ratesMin', 'ratesMax', 'heldRefusals', 'droppedLocal'],
  radio_found: ['boundDriver', 'seen', 'droppedLocal'],
  radio_open: ['openTrace', 'tuner', 'usbLink', 'hubDepth', 'devCount', 'ratesMin', 'ratesMax', 'cpuLoadPct', 'memFreeMb', 'droppedLocal'],
  radio_settings: ['requestedSps', 'rateOutcome', 'askedBy', 'side', 'droppedLocal'],
  radio_stream: ['firstSampleMs', 'rxState', 'droppedLocal'],
  radio_recovery: ['droppedLocal'],
  radio_close: ['ended', 'droppedLocal'],
  session_env: ['powerPlan', 'usbSuspend', 'sdrplayDll', 'sdrplaySvc', 'uhdRuntime', 'droppedLocal'],
  session_end: ['droppedLocal'],
  session_fault: ['droppedLocal'],
};
const FACT_FIXTURE = {
  radio_fail: 'valid-failfacts-full.json', radio_found: 'valid-radio-found-usable-facts.json', radio_open: 'valid-radio-open-ok-facts.json',
  radio_settings: 'valid-radio-settings-facts.json', radio_stream: 'valid-radio-stream-facts.json', radio_close: 'valid-radio-close-facts.json',
  session_env: 'valid-session-env-facts.json', session_end: 'valid-session-end-facts.json', session_fault: 'valid-session-fault-facts.json',
};
// The contract section that holds each kind's table (a heading regular expression, up to the next heading of the same depth).
const KIND_HEADING = {
  radio_fail: /^## 2\. /m, radio_found: /^### 3\.2 /m, radio_open: /^### 3\.3 /m, radio_settings: /^### 3\.4 /m, radio_stream: /^### 3\.5 /m,
  radio_recovery: /^### 3\.6 /m, radio_close: /^### 3\.7 /m, session_env: /^### 3\.8 /m, session_end: /^### 3\.12 /m, session_fault: /^### 3\.13 /m,
};
function contractSection(contract, heading) {
  const m = heading.exec(contract);
  assert.ok(m, `the contract has the heading ${heading}`);
  const rest = contract.slice(m.index + m[0].length);
  const depth = m[0].indexOf(' ');   // a heading ends at the next heading of its own depth or a shallower one
  const next = rest.search(new RegExp(`^#{1,${depth}} `, 'm'));
  return next < 0 ? rest : rest.slice(0, next);
}
// The row of a table in `section` that starts with `name` in backticks, or undefined.
const contractRow = (section, name) => section.split(/\r?\n/).find((l) => l.startsWith(`| \`${name}\` |`));
const byFile = (name) => loadFixtures().find((f) => f.file === name);
const idModel = { scrubModel: (m) => m };
const clone = (o) => JSON.parse(JSON.stringify(o));
// The field a kind's table (or, for radio_fail, FAIL_FACTS) holds under a name.
async function fieldOf(kind, name) {
  const { KIND_SPECS, FAIL_FACTS } = await import('./radio-journal-spec.js');
  return (kind === 'radio_fail' ? FAIL_FACTS : KIND_SPECS[kind].fields).find((f) => f.name === name);
}
// An accepted message of a kind that carries none of the facts (the base for a mutation).
const baseOf = (kind) => {
  const m = JSON.parse(requestText(kind === 'radio_fail' ? byFile('valid-radio-fail-minimal.json') : fixtureOf(kind)));
  for (const k of NEW_KEYS[kind] || []) { delete m.body[k]; }
  return m;
};

// Checks the CONTRACT TEXT it is given against the tables (it throws when a key lacks its row, or a word key's row lacks a word of its list).
// The real test runs it on the real file; the break-it runs it on the file with a row removed and must see it throw.
async function checkContractRows(contract) {
  const common = contractSection(contract, /^### 3\.1 /m);
  for (const [kind, names] of Object.entries(NEW_KEYS)) {
    const section = contractSection(contract, KIND_HEADING[kind]);
    for (const name of names) {
      assert.equal(rr.FORBIDDEN_KEY_RE.test(name.toLowerCase()), false, `${kind}.${name} passes the forbidden-key rule`);
      const f = await fieldOf(kind, name);
      assert.ok(f, `${kind}.${name} is in the table`);
      assert.equal(f.fact, true, `${kind}.${name} is a fact (rule A)`);
      assert.notEqual(f.type, 'enum', `${kind}.${name} is a word or a shape, not an enum`);
      const own = contractRow(section, name);
      // a row of its own in its kind's section; `droppedLocal` of the radio kinds is the common row of 3.1
      assert.ok(own || (name === 'droppedLocal' && JOURNAL.includes(kind) && kind !== 'session_env' && contractRow(common, name)), `${kind}.${name} has a row in the contract`);
      // a word key with a list: the row names every word of the list (ONE direction: the row may also mention other backticked words, as the
      // `boundDriver` row mentions `problem`; the next test pins that `problem` is not offered as a word)
      if (f.words && own) {
        for (const w of f.words) { assert.ok(own.includes(`\`${w}\``), `${kind}.${name}: the row names the word ${w}`); }
      }
    }
  }
  const { FAIL_FACTS } = await import('./radio-journal-spec.js');
  assert.deepEqual(FAIL_FACTS.map((f) => f.name).sort(), NEW_KEYS.radio_fail.slice().sort(), 'FAIL_FACTS is exactly the contract list');
}
const contractText = () => readFileSync(join(here, '..', 'docs', 'radio-reports-contract.md'), 'utf8');

test('design 55: no new key is forbidden, every one is a fact, and the contract has a ROW for each in the section of its kind', async () => {
  await checkContractRows(contractText());
});

test('design 55 (rule 10): no fact is free text, `heldNotes` is gone from the table and from the contract\'s rows, and every word key has its list', async () => {
  const { KIND_SPECS, FAIL_FACTS } = await import('./radio-journal-spec.js');
  const all = [['radio_fail', FAIL_FACTS], ...Object.entries(KIND_SPECS).map(([k, s]) => [k, s.fields])];
  for (const [kind, fields] of all) {
    for (const f of fields.filter((x) => x.fact)) {
      assert.ok(!['text', 'model'].includes(f.type), `${kind}.${f.name} is free text`);
      if (f.type === 'str' && !['openTrace', 'usbId'].includes(f.name)) { assert.ok(Array.isArray(f.words) && f.words.length, `${kind}.${f.name} has a list of words`); }
      if (f.type === 'arr') { assert.ok(f.item.type === 'enum' && f.item.values.length, `${kind}.${f.name} is an array of words of a list`); }
    }
    assert.ok(!fields.some((f) => f.name === 'heldNotes'), `${kind} has no heldNotes`);
  }
  const contract = contractText();
  assert.equal(contractRow(contractSection(contract, KIND_HEADING.radio_fail), 'heldNotes'), undefined, 'the contract has no heldNotes row');
  // heldRefusals reuses the `refused` words of radio_settings exactly
  const refused = (await fieldOf('radio_settings', 'refused')).values;
  assert.deepEqual((await fieldOf('radio_fail', 'heldRefusals')).item.values, refused);
  // the tuner words are the chips FoxSDR's own driver names
  assert.deepEqual((await fieldOf('radio_fail', 'tuner')).words, ['r820t', 'r828d', 'r828d-blog-v4', 'unknown']);
  // rule 10 is written in the contract
  assert.match(contract, /^10\. \*\*RULE H: no key that design 55 adds holds free text/m);
});

test('design 55: the `problem` row is in the contract and is not a boundDriver word', async () => {
  const section = contractSection(contractText(), KIND_HEADING.radio_fail);
  assert.ok(contractRow(section, 'problem'), 'the problem row is there');
  const bound = contractRow(section, 'boundDriver');
  assert.ok(!/`other`,? `problem`/.test(bound) && !/`problem`,? `winusb`/.test(bound), '`problem` is not listed as a boundDriver word');
});

test('BREAK-IT: the contract check reads the contract FILE and goes red when a row is removed from it (`problem`, `heldRefusals`, a word of a list)', async () => {
  const contract = contractText();
  await checkContractRows(contract);   // the real file passes
  const without = (name) => contract.split(/\r?\n/).filter((l) => !l.startsWith(`| \`${name}\` | `)).join('\n');
  for (const name of ['problem', 'heldRefusals', 'tuner', 'winErr']) {
    const cut = without(name);
    assert.ok(cut.length < contract.length, `the row of ${name} was cut`);
    await assert.rejects(checkContractRows(cut), new RegExp(`${name}|row`), `the check goes red without the ${name} row`);
  }
  // a word taken out of a row that lists words: red
  const noWord = contract.replace(/(\| `svcStart` \| word \|[^\n]*?)`disabled`/, '$1disabled');
  assert.notEqual(noWord, contract);
  await assert.rejects(checkContractRows(noWord), /the row names the word disabled/);
});
test('design 55: the fixture of each kind carries every new key of the kind, and the Worker keeps every one of them', async () => {
  for (const [kind, file] of Object.entries(FACT_FIXTURE)) {
    const fx = byFile(file);
    assert.ok(fx, file);
    for (const k of NEW_KEYS[kind]) { assert.ok(fx.request.body[k] !== undefined, `${file} carries ${k}`); }
    const r = await send(worker, requestText(fx));
    assert.equal(r.status, 204, file);
    const sent = JSON.parse(r.forwarded[0].init.body);
    assert.ok(!('factsRemoved' in sent.body), `${file}: nothing removed`);
    for (const k of NEW_KEYS[kind]) { assert.deepEqual(sent.body[k], fx.request.body[k], `${file}: ${k} is forwarded as sent`); }
  }
  // radio_recovery: a recovery carries droppedLocal like every radio kind
  const rec = JSON.parse(requestText(fixtureOf('radio_recovery')));
  rec.body.droppedLocal = 5;
  const rv = rr.validateRadioMessage(rec, idModel);
  assert.deepEqual([rv.ok, rv.canonical.body.droppedLocal], [true, 5]);
});

// The bad values of one fact: a fraction, a negative, text for a number, an upper-case or over-long or spaced word, a word outside its list.
function badValuesOf(f) {
  if (f.type === 'int') { return [-1, 0.5, String(f.lo), f.hi + 1, null, true]; }
  if (f.type === 'bool') { return ['true', 1, 0, null]; }
  if (f.type === 'str') {
    const bad = ['Upper', 'a'.repeat(f.hi + 1), 'two words', '', 7, null, ['x']];
    if (f.words) { bad.push('zzz-not-in-the-list', 'sdrsharp', 'bobs-plan'); }
    if (f.name === 'usbId') { bad.push('0BDA:2838', '0bda-2838', '0bda:283', 'usb\\vid_0bda&pid_2838'); }
    if (f.name === 'openTrace') { bad.push('sdrsharp:1', 'bob-smith:1', 'port-3-hub-2:1', 'hf0001a2:5', 'claim:12 sdrsharp:4312', 'unknown-step:1', 'claim', 'claim:', ':12', 'claim:12,pipe:3', 'claim:12  pipe:3', 'claim:12 ', 'Claim:12', 'claim:-1', 'claim:12345678', 'held by sdrsharp at Port_#0003.Hub_#0002', 'C:\\x\\y:1'); }
    return bad;
  }
  if (f.type === 'arr') { return ['gain', 7, null, {}, [7], ['sdrsharp'], ['Gain'], ['gain', ''], ['rate', 'bandwidth', 'gain', 'ppm', 'bias', 'antenna', 'direct', 'decimation', 'other'], 'held by SDRSharp.exe']; }
  return null;
}

test('design 55 (rule A): every new key with a bad value is REMOVED, the message is ACCEPTED, and the key is named in factsRemoved - never a refusal', async () => {
  let checked = 0;
  for (const [kind, names] of Object.entries(NEW_KEYS)) {
    const base = baseOf(kind);
    for (const name of names) {
      const f = await fieldOf(kind, name);
      const bads = badValuesOf(f) || [];
      if (f.type === 'text') {
        for (const text of ['C:\\Users\\bob\\x.wav', '/home/bob/x', 'at 10.20.30.40', 'locked at 98.6 MHz', 'a'.repeat(f.hi + 1), '', 7, null]) { bads.push(text); }
      }
      for (const value of bads) {
        const req = clone(base);
        req.body[name] = value;
        const v = rr.validateRadioMessage(req, idModel);
        assert.equal(v.ok, true, `${kind}.${name} = ${JSON.stringify(value)} is accepted`);
        assert.ok(!(name in v.canonical.body), `${kind}.${name} is removed`);
        assert.deepEqual(v.canonical.body.factsRemoved, [name], `${kind}.${name} is named`);
        // the value itself is nowhere in the stored form
        if (typeof value === 'string' && value.length > 8) { assert.ok(!JSON.stringify(v.canonical).includes(value), `${kind}.${name}: the value is not stored`); }
        checked += 1;
      }
      if (f.type === 'text') {
        // the radio's own serial, made or real, in the text
        const req = clone(base);
        req.body.serial = 'FX-7K3M9Q2WXH4D';
        req.radioKey = rr.radioKey(req.body.model, req.body.serial);
        req.body[name] = `held ${req.body.serial} for a moment`;
        const v = rr.validateRadioMessage(req, idModel);
        assert.deepEqual([v.ok, v.canonical.body.factsRemoved], [true, [name]], `${kind}.${name} own serial`);
        checked += 1;
      }
    }
  }
  assert.ok(checked >= 250, `${checked} bad-value checks`);
});

test('design 55: an EXISTING field keeps every refusal (a bad usbId on radio_found, a bad enum word, a negative attempt)', () => {
  const found = baseOf('radio_found');
  found.body.usbId = '03EB:800C';
  assert.deepEqual(['ok', 'code'].map((k) => rr.validateRadioMessage(found, idModel)[k]), [false, 'bad-field']);
  const open = baseOf('radio_open');
  open.body.attempt = 0;
  assert.equal(rr.validateRadioMessage(open, idModel).code, 'bad-field');
  const fail = baseOf('radio_fail');
  fail.body.reasonClass = 'sometimes';
  assert.equal(rr.validateRadioMessage(fail, idModel).code, 'bad-field');
  const text = baseOf('radio_fail');
  text.body.reason = 'wrote C:\\Users\\bob\\x';
  assert.equal(rr.validateRadioMessage(text, idModel).code, 'path-in-text');
});

test('design 55: the good extremes of every number are accepted and stored as sent', async () => {
  for (const [kind, names] of Object.entries(NEW_KEYS)) {
    const base = baseOf(kind);
    for (const name of names) {
      const f = await fieldOf(kind, name);
      if (f.type !== 'int') { continue; }
      for (const value of [f.lo, f.hi]) {
        const req = clone(base);
        req.body[name] = value;
        if (name === 'requestedSps') { req.body.rateOutcome = 'coerced'; }   // allowed only with `coerced` (decision D)
        const v = rr.validateRadioMessage(req, idModel);
        assert.equal(v.ok, true, `${kind}.${name} = ${value}`);
        assert.equal(v.canonical.body[name], value);
        assert.ok(!('factsRemoved' in v.canonical.body), `${kind}.${name} = ${value}: nothing removed`);
      }
    }
  }
});

test('design 55: every word key accepts each word of its list and removes any other (`tuner` too)', async () => {
  const { KIND_SPECS, FAIL_FACTS } = await import('./radio-journal-spec.js');
  let n = 0;
  const all = [['radio_fail', FAIL_FACTS], ...Object.entries(KIND_SPECS).map(([k, s]) => [k, s.fields])];
  for (const [kind, fields] of all) {
    for (const f of fields.filter((x) => x.fact && x.type === 'str')) {
      const base = baseOf(kind);
      if (f.name === 'openTrace' || f.name === 'usbId') { continue; }
      assert.ok(f.words, `${kind}.${f.name} has a list (rule 10)`);
      for (const w of f.words) {
        const req = clone(base);
        req.body[f.name] = w;
        const v = rr.validateRadioMessage(req, idModel);
        assert.deepEqual([v.ok, v.canonical.body[f.name]], [true, w], `${kind}.${f.name} = ${w}`);
        n += 1;
      }
      if (f.words) {
        for (const w of ['sdrsharp', 'bobs-plan', 'zzz', 'bobs-desktop', 'r820t2']) {
          const req = clone(base);
          req.body[f.name] = w;
          const v = rr.validateRadioMessage(req, idModel);
          assert.deepEqual([v.ok, v.canonical.body[f.name], v.canonical.body.factsRemoved], [true, undefined, [f.name]], `${kind}.${f.name} = ${w}`);
          n += 1;
        }
      }
    }
  }
  assert.ok(n >= 100, `${n} word checks`);
  // five boundDriver words, and `problem` is not one of them
  const { FAIL_FACTS: ff } = await import('./radio-journal-spec.js');
  assert.deepEqual(ff.find((f) => f.name === 'boundDriver').words, ['winusb', 'vendor', 'tv', 'none', 'other']);
});

test('design 55 (B): openTrace is `step:ms` pairs of at most 240 characters; it is not free text, so a short numeric serial cannot collide with a timing', () => {
  const ok = ['claim:12', 'claim:12 pipe-policy:3 first-request:5000', 'tuner-probe:0', 'first-read:1234567', 'claim:1 '.repeat(29).trim(), 'usb-open:3 tuner-init:40 rate-list:2 stream-start:9'];
  for (const trace of ok) {
    const req = baseOf('radio_fail');
    req.body.openTrace = trace;
    const v = rr.validateRadioMessage(req, idModel);
    assert.deepEqual([v.ok, v.canonical.body.openTrace], [true, trace], trace);
  }
  // serial 5000 against a trace holding 5000: accepted and the trace kept, on both paths
  for (const kind of ['radio_fail', 'radio_open']) {
    const req = baseOf(kind);
    req.body.serial = '5000';
    req.radioKey = rr.radioKey(req.body.model, '5000');
    req.body.openTrace = 'claim:12 first-request:5000';
    if (kind === 'radio_open') { req.body.phase = 'ok'; }
    const v = rr.validateRadioMessage(req, idModel);
    assert.deepEqual([v.ok, v.canonical.body.openTrace, 'factsRemoved' in v.canonical.body], [true, 'claim:12 first-request:5000', false], kind);
  }
});

test('design 55 (B): over the wire, serial 5000 with a 5000 ms step is taken and the open record is forwarded', async () => {
  const fx = byFile('valid-failfacts-opentrace-numeric-serial.json');
  const r = await send(worker, requestText(fx));
  assert.equal(r.status, 204);
  const sent = JSON.parse(r.forwarded[0].init.body);
  assert.deepEqual([sent.body.serial, sent.body.openTrace], ['5000', 'claim:12 first-request:5000']);
});

// The strings the second review put in `heldNotes` and `openTrace` (answer 8): a device instance id, a port location, a path, a program name, a
// personal name and three slugs. None may be STORED under any key that design 55 added or that the Worker once allowed.
const NINE_STRINGS = [
  'PCI\\VEN_8086&DEV_A36D\\3&11583659&0&A0', 'PCIROOT(0)#PCI(1400)#USBROOT(0)#USB(3)', 'Port 3, Hub 2', '%LOCALAPPDATA%\\FoxSDR\\radio.cfg',
  'held by SDRSharp.exe (pid 4312)', 'opened by Bob Smith on BOB-PC', 'sdrsharp:1', 'bob-smith:1', 'port-3-hub-2:1',
];
test('design 55 (rule 10): the nine strings of the second review, as heldNotes, heldRefusals, tuner and openTrace, are never stored', async () => {
  assert.equal(NINE_STRINGS.length, 9);
  let n = 0;
  for (const text of NINE_STRINGS) {
    // 1. `heldNotes` no longer exists: an unknown key, dropped, the message taken, nothing named
    const old = baseOf('radio_fail');
    old.body.heldNotes = text;
    const a = rr.validateRadioMessage(old, idModel);
    assert.deepEqual([a.ok, 'heldNotes' in a.canonical.body, a.canonical.body.factsRemoved], [true, false, undefined], `heldNotes ${text}`);
    // 2. as an entry of heldRefusals, as the tuner and as an open record: removed and named, message taken
    for (const [key, value] of [['heldRefusals', [text]], ['tuner', text], ['openTrace', text], ['openTrace', `claim:12 ${text}`]]) {
      const req = baseOf('radio_fail');
      req.body[key] = value;
      const v = rr.validateRadioMessage(req, idModel);
      assert.equal(v.ok, true, `${key} ${text}`);
      assert.deepEqual([key in v.canonical.body, v.canonical.body.factsRemoved], [false, [key]], `${key} ${text}`);
      n += 1;
    }
    // 3. the string is nowhere in anything the Worker stores or forwards
    for (const kind of ['radio_fail', 'radio_open']) {
      const req = baseOf(kind);
      Object.assign(req.body, { heldNotes: text, tuner: text, openTrace: text, heldRefusals: [text] });
      const stored = JSON.stringify(rr.validateRadioMessage(req, idModel).canonical);
      assert.ok(!stored.includes(text), `${kind}: ${text} is stored`);
    }
  }
  assert.equal(n, 36);
  // over the wire as well: forwarded to the site without any of them
  const full = JSON.parse(requestText(byFile('valid-failfacts-full.json')));
  Object.assign(full.body, { heldNotes: NINE_STRINGS[4], openTrace: NINE_STRINGS[6], tuner: NINE_STRINGS[5], heldRefusals: [NINE_STRINGS[0]] });
  const r = await send(worker, JSON.stringify(full));
  assert.equal(r.status, 204);
  for (const text of NINE_STRINGS) { assert.ok(!r.forwarded[0].init.body.includes(JSON.stringify(text).slice(1, -1)), `forwarded: ${text}`); }
});

test('design 55: every `ended` word is accepted, `slot-removed` among them, and an unlisted one is removed', () => {
  const words = ['superseded', 'quit', 'cancelled', 'node-changed', 'ledger-refused', 'slot-removed'];
  for (const w of words) {
    const req = baseOf('radio_close');
    req.body.ended = w;
    assert.equal(rr.validateRadioMessage(req, idModel).canonical.body.ended, w, w);
  }
  const bad = baseOf('radio_close');
  bad.body.ended = 'slot-gone';
  assert.deepEqual(rr.validateRadioMessage(bad, idModel).canonical.body.factsRemoved, ['ended']);
});

test('design 55 (rule 10): the review\'s own open record, four slugs, is removed; every step of a trace must be a word of the step list', async () => {
  const { KIND_SPECS } = await import('./radio-journal-spec.js');
  const steps = (await fieldOf('radio_fail', 'step')).words;
  assert.deepEqual((await fieldOf('radio_fail', 'openTrace')).steps, steps, 'openTrace and step share ONE list');
  assert.deepEqual(KIND_SPECS.radio_open.fields.find((f) => f.name === 'openTrace').steps, steps);
  for (const kind of ['radio_fail', 'radio_open']) {
    const bad = baseOf(kind);
    bad.body.openTrace = 'sdrsharp:4312 bob-smith:1 port-3-hub-2:1 hf0001a2:5';
    const v = rr.validateRadioMessage(bad, idModel);
    assert.deepEqual([v.ok, 'openTrace' in v.canonical.body, v.canonical.body.factsRemoved], [true, false, ['openTrace']], kind);
    for (const step of steps) {
      const good = baseOf(kind);
      good.body.openTrace = `${step}:7`;
      assert.equal(rr.validateRadioMessage(good, idModel).canonical.body.openTrace, `${step}:7`, step);
    }
  }
});

test('design 55 (rule 9): the two exceptions of rule A stay refusals - a value that is an object with a forbidden key name, and a message over its size', async () => {
  for (const kind of ['radio_fail', 'radio_open']) {
    for (const [key, value] of [['heldNotes', { path: 1 }], ['heldRefusals', [{ path: 1 }]], ['tuner', { file: 'x' }]]) {
      const req = baseOf(kind);
      req.body[key] = value;
      const v = rr.validateRadioMessage(req, idModel);
      assert.deepEqual([v.ok, v.code], [false, 'forbidden-field'], `${kind} ${key}`);
    }
  }
  // a 4,000-character openTrace of well-formed pairs in a radio_open: over 4,096 bytes, too-large at the Worker
  const open = JSON.parse(requestText(fixtureOf('radio_open')));
  open.body.openTrace = `${'claim:1 '.repeat(500)}claim:1`;
  assert.ok(JSON.stringify(open).length > 4096);
  const r = await send(worker, JSON.stringify(open));
  assert.deepEqual([r.status, r.text], [413, 'refused: too-large']);
});

test('design 55 (rule 9): a Worker\'s stored form fed back in is accepted; the Worker drops the factsRemoved it carries, the site\'s fixture keeps it', async () => {
  // 1. a bad fact goes in, comes out named; the stored form goes in AGAIN and is accepted (the gap the review named)
  const first = await send(worker, requestText(byFile('valid-failfacts-removed-winerr-negative.json')));
  assert.equal(first.status, 204);
  const stored = JSON.parse(first.forwarded[0].init.body);
  assert.deepEqual(stored.body.factsRemoved, ['winErr']);
  const again = await send(worker, JSON.stringify(stored));
  assert.equal(again.status, 204, 'the stored form is accepted when fed back');
  const second = JSON.parse(again.forwarded[0].init.body);
  assert.ok(!('factsRemoved' in second.body), 'the Worker drops an incoming factsRemoved');
  assert.ok(!('winErr' in second.body));
  // 2. the same for every journal kind: a stored form with factsRemoved is accepted
  for (const kind of ['radio_open', 'radio_settings', 'session_env']) {
    const req = JSON.parse(requestText(fixtureOf(kind)));
    req.body.factsRemoved = ['hubDepth', 'ppm'];
    assert.equal(rr.validateRadioMessage(req, idModel).ok, true, kind);
  }
  // 3. the shared fixture: the request is a stored form; the Worker's canonical lacks factsRemoved, the site's keeps it
  const fx = byFile('valid-failfacts-canonical-with-factsremoved.json');
  assert.deepEqual(fx.request.body.factsRemoved, ['winErr', 'usbId']);
  assert.deepEqual(fx.siteCanonical, fx.request, 'the site stores what the Worker stored');
  assert.ok(!('factsRemoved' in fx.canonical.body), 'the Worker\'s form has none');
  const r = await send(worker, requestText(fx));
  assert.equal(r.status, 204);
  assert.deepEqual(JSON.parse(r.forwarded[0].init.body), fx.canonical);
});

test('design 55 (D, decision L): requestedSps is kept with rateOutcome `coerced` OR `refused` (setting numbers are sent); alone, or with a removed outcome, it is removed', () => {
  const cases = [
    [{ requestedSps: 750000, rateOutcome: 'coerced' }, { requestedSps: 750000, rateOutcome: 'coerced' }, undefined],
    [{ requestedSps: 9999999, rateOutcome: 'refused' }, { requestedSps: 9999999, rateOutcome: 'refused' }, undefined],
    [{ requestedSps: 'fast', rateOutcome: 'refused' }, { rateOutcome: 'refused' }, ['requestedSps']],
    [{ requestedSps: 9999999 }, {}, ['requestedSps']],
    [{ requestedSps: 750000, rateOutcome: 'Coerced' }, {}, ['requestedSps', 'rateOutcome']],
    [{ requestedSps: -4, rateOutcome: 'coerced' }, { rateOutcome: 'coerced' }, ['requestedSps']],
    [{ rateOutcome: 'refused' }, { rateOutcome: 'refused' }, undefined],
  ];
  for (const [put, kept, removed] of cases) {
    const req = baseOf('radio_settings');
    Object.assign(req.body, put);
    const v = rr.validateRadioMessage(req, idModel);
    assert.equal(v.ok, true, JSON.stringify(put));
    for (const k of ['requestedSps', 'rateOutcome']) { assert.equal(v.canonical.body[k], kept[k], `${JSON.stringify(put)} ${k}`); }
    assert.deepEqual(v.canonical.body.factsRemoved, removed, JSON.stringify(put));
  }
});

test('design 55 (rule A): factsRemoved is the Worker\'s own: names only, at most 12, in table order; an application cannot send one', async () => {
  const { FAIL_FACTS } = await import('./radio-journal-spec.js');
  // every fact bad at once: 19 bad, 12 named, the first 12 of the table, each a plain name
  const req = baseOf('radio_fail');
  for (const f of FAIL_FACTS) { req.body[f.name] = f.type === 'int' ? -1 : (f.type === 'bool' ? 'x' : (f.type === 'text' ? 'BAD VALUE at C:\\x\\y' : 'BAD VALUE')); }
  const v = rr.validateRadioMessage(req, idModel);
  assert.equal(v.ok, true);
  assert.deepEqual(v.canonical.body.factsRemoved, FAIL_FACTS.slice(0, 12).map((f) => f.name));
  for (const name of v.canonical.body.factsRemoved) { assert.match(name, /^[A-Za-z]{1,24}$/); }
  assert.ok(!JSON.stringify(v.canonical).includes('BAD VALUE'), 'no bad value is stored');
  for (const f of FAIL_FACTS) { assert.ok(!(f.name in v.canonical.body), `${f.name} removed`); }
  // an application's own factsRemoved is dropped like any key the table lacks
  for (const kind of ['radio_fail', 'radio_open']) {
    const m = baseOf(kind);
    m.body.factsRemoved = ['winErr', 'a b'];
    const w = rr.validateRadioMessage(m, idModel);
    assert.deepEqual([w.ok, 'factsRemoved' in w.canonical.body], [true, false], kind);
  }
  // none of the table's names collides with the stored key, and the key passes the forbidden-key rule
  assert.equal(rr.FORBIDDEN_KEY_RE.test('factsremoved'), false);
});

test('design 55 (E6): a bad fact together with a key mismatch gives key-mismatch on BOTH paths; a bad existing field gives bad-field on both', () => {
  for (const kind of ['radio_fail', 'radio_open', 'radio_found', 'radio_stream', 'radio_close']) {
    const names = NEW_KEYS[kind];
    const bad = baseOf(kind);
    bad.body[names[names.length - 1]] = -1;
    bad.body.droppedLocal = -1;
    bad.radioKey = 'other-radio:XYZ999';
    assert.equal(rr.validateRadioMessage(bad, idModel).code, 'key-mismatch', `${kind}: bad fact + key mismatch`);
    const field = clone(bad);
    if (kind === 'radio_fail') { field.body.attempt = 0; } else if (kind === 'radio_open') { field.body.attempt = 0; } else if (kind === 'radio_found') { field.body.binding = 'sort-of'; } else if (kind === 'radio_stream') { field.body.windowSec = 0; } else { field.body.cause = 'sometimes'; }
    assert.equal(rr.validateRadioMessage(field, idModel).code, 'bad-field', `${kind}: bad fact + bad existing field + key mismatch`);
  }
});

test('design 55 (decision A, defect 1): the degraded resend carries no design-55 key and is accepted; a failure is never lost to a fact', async () => {
  const { FAIL_FACTS } = await import('./radio-journal-spec.js');
  const full = JSON.parse(requestText(byFile('valid-failfacts-full.json')));
  // 1. a bad open record and a bad list of held refusals no longer cost the failure: accepted at once, both named
  const bad = clone(full);
  bad.body.openTrace = 'held by sdrsharp at Port_#0003.Hub_#0002';
  bad.body.heldRefusals = 'on USB\\VID_0BDA&PID_2838\\0001';
  const first = await send(worker, JSON.stringify(bad));
  assert.equal(first.status, 204);
  const sent = JSON.parse(first.forwarded[0].init.body);
  assert.deepEqual(sent.body.factsRemoved, ['openTrace', 'heldRefusals']);
  assert.equal(sent.body.reason, full.body.reason, 'the failure itself is kept whole');
  // 2. a message the Worker refuses for an EXISTING field (a path in `reason`) is refused whole, as ever
  const refused = clone(full);
  refused.body.reason = 'wrote C:\\Users\\bob\\x.wav';
  const no = await send(worker, JSON.stringify(refused));
  assert.deepEqual([no.status, no.text], [400, 'refused: path-in-text']);
  // 3. the degraded form of the contract (2.2): reason `withheld: <code>`, no log lines, EVERY design-55 key left out: accepted, nothing removed
  const degraded = clone(refused);
  degraded.body.reason = 'withheld: path-in-text';
  degraded.body.logLines = [];
  for (const f of FAIL_FACTS) { delete degraded.body[f.name]; }
  const again = await send(worker, JSON.stringify(degraded));
  assert.equal(again.status, 204);
  const out = JSON.parse(again.forwarded[0].init.body);
  assert.ok(!('factsRemoved' in out.body));
  for (const f of FAIL_FACTS) { assert.ok(!(f.name in out.body), f.name); }
  assert.equal(out.body.serial, full.body.serial);
});

test('design 55: a FoxSDR-made serial (FX- and 12 characters of the made alphabet) is a serial like any other, to the Worker (a PIN: the 323a4136 Worker accepts it too, by design - it has no rule for it)', async () => {
  const alphabet = '23456789ABCDEFGHJKLMNPQRSTUVWXYZ';
  let seed = 55;
  const rnd = () => { seed = (seed * 1664525 + 1013904223) >>> 0; return seed / 4294967296; };
  const anon = JSON.parse(requestText(byFile('valid-failfacts-identified-fx-serial.json')));
  for (let i = 0; i < 200; i += 1) {
    const serial = `FX-${Array.from({ length: 12 }, () => alphabet[Math.floor(rnd() * alphabet.length)]).join('')}`;
    const req = clone(anon);
    req.body.serial = serial;
    req.radioKey = `rtl-sdr:${serial}`;
    const v = rr.validateRadioMessage(req, idModel);
    assert.deepEqual([v.ok, v.anonymous], [true, false], serial);
    assert.equal(v.canonical.body.serial, serial);
    assert.equal(v.canonical.radioKey, `rtl-sdr:${serial}`);
  }
  // the key is still checked against the serial: a made serial does not loosen the key rule
  const wrong = clone(anon);
  wrong.radioKey = 'rtl-sdr:-';
  assert.equal(rr.validateRadioMessage(wrong, idModel).code, 'key-mismatch');
  // and no rule of the Worker's source knows the prefix: it is not special anywhere
  for (const file of ['worker.js', 'radio-reports.js', 'radio-journal-spec.js']) {
    assert.ok(!/FX-|'fx'|"fx"/.test(readFileSync(join(here, file), 'utf8')), `${file} treats the FX- prefix specially`);
  }
});

test('design 55: a failure for a radio with a made serial comes from an install with Usage ON: identified, counted under its install id, the serial and the facts kept', async () => {
  const fx = byFile('valid-failfacts-identified-fx-serial.json');
  assert.ok(fx.request.installId, 'the made serial travels only with an install id (owner, 2026-11-24: off sends nothing)');
  const r = await send(worker, requestText(fx));
  assert.equal(r.status, 204);
  const sent = JSON.parse(r.forwarded[0].init.body);
  assert.equal(sent.installId, fx.request.installId);
  assert.equal(sent.radioKey, 'rtl-sdr:FX-7K3M9Q2WXH4D');
  assert.equal(sent.body.serial, 'FX-7K3M9Q2WXH4D');
  for (const k of ['step', 'winErr']) { assert.deepEqual(sent.body[k], fx.request.body[k], k); }
  // the counter row holds the driver, class, version and result: not the made serial, not a fact
  assert.deepEqual(r.counts.map((c) => c.indexes), [[fx.request.installId]]);
  assert.ok(!JSON.stringify(r.counts).includes('FX-'));
});

test('owner 2026-11-24, "off sends nothing": the anonymous radio_fail fixtures are the form of 0.99.109 to 0.99.114 only: no design-55 fact, no FoxSDR-made serial, and none named for a later install', async () => {
  const { FAIL_FACTS } = await import('./radio-journal-spec.js');
  const names = FAIL_FACTS.map((f) => f.name);
  const anon = loadFixtures().filter((f) => f.request && f.request.kind === 'radio_fail' && f.request.installId === undefined && f.file.startsWith('valid-'));
  assert.ok(anon.length >= 2, 'the old anonymous form stays accepted: its fixtures stay');
  for (const f of anon) {
    for (const n of names) { assert.ok(!(n in f.request.body), `${f.file} carries ${n}: a version that sends it (0.99.115 or later) sends nothing with Usage off`); }
    assert.ok(!/^FX-/.test(f.request.body.serial || ''), `${f.file} carries a made serial`);
    assert.ok(!/fx-serial|0-99-115|design-55/.test(f.file), f.file);
  }
  // and the old form is still accepted by the Worker, as the versions 0.99.109 to 0.99.114 still send it
  const r = await send(worker, requestText(anon[0]));
  assert.equal(r.status, 204);
});

test('owner 2026-11-24, "off sends nothing": the contract, the Worker README and the Worker sources say no version from 0.99.115 sends a failure report, a design-55 fact or a made serial with Usage reporting off', () => {
  const contract = readFileSync(join(here, '..', 'docs', 'radio-reports-contract.md'), 'utf8');
  const readme = readFileSync(join(here, 'README.md'), 'utf8');
  const spec = readFileSync(join(here, 'radio-journal-spec.js'), 'utf8');
  const stale = [
    /whatever the Usage switch says/i, /also sent by an install with Usage reporting OFF/i, /sends every one of them/i,
    /Sent with Usage OFF:/, /Yes, always send/, /does not delete the number/i, /not deleted when Usage reporting is switched off/i,
    /an install with Usage reporting off still reports a failing radio/i, /is sent by an install with Usage reporting OFF too/i,
  ];
  for (const [name, text] of [['contract', contract], ['README', readme], ['radio-journal-spec.js', spec]]) {
    for (const re of stale) { assert.ok(!re.test(text), `${name} still says ${re}`); }
  }
  assert.match(contract, /0\.99\.109 to 0\.99\.114[^.]*send/);
  assert.match(contract, /made (serial|numbers?)[^.]*deleted when Usage reporting is switched off/i);
  assert.match(readme, /0\.99\.109 to 0\.99\.114/);
});

test('design 55: a key the Worker does not know yet is still dropped from the stored form (an app one version ahead)', async () => {
  const req = JSON.parse(requestText(byFile('valid-failfacts-full.json')));
  req.body.somethingNext = 'x';
  const v = rr.validateRadioMessage(req, idModel);
  assert.equal(v.ok, true);
  assert.ok(!('somethingNext' in v.canonical.body));
  assert.equal(v.canonical.body.winErr, 31);
});

test('BREAK-IT (rule A): if a bad fact refuses the message again, the accept-with-removal fixtures AND the rule A tests go red', async () => {
  const broken = await brokenCopy((w, r) => ({
    w,
    r: mustChange(mustChange(r, 'const facts = factPass(FAIL_FACTS, body);', "const facts = factPass(FAIL_FACTS, body);\n  if (facts.removed.length) { return refuse('bad-field'); }"),
      'const facts = factPass(spec.fields, body);', "const facts = factPass(spec.fields, body);\n  if (facts.removed.length) { return refuse('bad-field'); }"),
  }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-winerr-negative.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-heldrefusals-string.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('valid-radio-open-removed-hubdepth-negative.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('valid-session-env-removed-powerplan-outside-list.json')), bad.join('\n'));
  // and the same check on the validator itself: the accept-with-removal contract is what the copy breaks
  const req = JSON.parse(requestText(byFile('valid-failfacts-full.json')));
  req.body.winErr = -1;
  const r = await send(broken, JSON.stringify(req));
  assert.equal(r.status, 400, 'the broken copy refuses the message that the real Worker takes');
});

test('BREAK-IT: if the new facts of a radio_fail are not validated, the removal fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, 'if (factValueOk(f, v)) { kept[f.name] = v; }', 'if (true) { kept[f.name] = v; }') }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-winerr-negative.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-usbid-shape.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-opentrace-path.json')), bad.join('\n'));
});

test('BREAK-IT: if the word lists are not checked, the fixtures with a word outside a list go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, ' && (!f.words || f.words.includes(v))', '') }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-word-outside-list.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('valid-session-env-removed-powerplan-outside-list.json')), bad.join('\n'));
});

test('BREAK-IT: if requestedSps is allowed without a rateOutcome, its fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, 'if (f.requires && kept[f.name] !== undefined', 'if (false && f.requires && kept[f.name] !== undefined') }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('valid-radio-settings-removed-requestedsps-alone.json')), bad.join('\n'));
});

test('BREAK-IT (decision I): if the steps of an open record are not checked against the step list, the program-name, person-name and port fixtures go red', async () => {
  const broken = await brokenCopy((w, r) => ({ w, r: mustChange(r, 'if (f.steps && !v.split', 'if (false && f.steps && !v.split') }));
  const bad = await fixtureFailures(broken);
  for (const name of ['program-name', 'person-name', 'port-location', 'serial-step', 'review-string']) {
    assert.ok(bad.some((b) => b.startsWith(`valid-failfacts-removed-opentrace-${name}.json`)), `${name}: ${bad.join('\n')}`);
  }
  // and on the validator itself: the broken copy stores a program's name as a step
  const req = JSON.parse(requestText(byFile('valid-failfacts-full.json')));
  req.body.openTrace = 'sdrsharp:1';
  const r = await send(broken, JSON.stringify(req));
  assert.equal(JSON.parse(r.forwarded[0].init.body).body.openTrace, 'sdrsharp:1', 'the broken copy stores the program name the real Worker removes');
});

test('BREAK-IT (decision J): if heldRefusals is not checked against its list, its fixtures go red', async () => {
  const broken = await brokenCopy((w, r, s) => ({ w, r, s: mustChange(s, "item: { type: 'enum', values: W.refused }", "item: { type: 'str', lo: 1, hi: 24 }") }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-heldrefusals-outside-list.json')), bad.join('\n'));
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-heldrefusals-upper-case.json')), bad.join('\n'));
});

test('BREAK-IT (decision K): if the tuner has no list, the computer-name fixture goes red', async () => {
  const broken = await brokenCopy((w, r, s) => ({ w, r, s: mustChange(s, "word('tuner', W.tuner),", "word('tuner'),") }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-removed-tuner-outside-list.json')), bad.join('\n'));
});

test('BREAK-IT: if one new key (winErr) is not in the table, the fixture that must keep it goes red', async () => {
  const broken = await brokenCopy((w, r, s) => ({ w, r, s: mustChange(s, "fact({ name: 'winErr', type: 'int', lo: 0, hi: 4294967295 })", "fact({ name: 'winErrGone', type: 'int', lo: 0, hi: 4294967295 })") }));
  const bad = await fixtureFailures(broken);
  assert.ok(bad.some((b) => b.startsWith('valid-failfacts-full.json')), bad.join('\n'));
});
