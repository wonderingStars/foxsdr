# Radio reports: the contract (schema 2)

Status: DRAFT 7 (brief 99, 2026-11-25: merged with v0.99.115; OWNER, "off sends nothing": with Usage reporting OFF nothing is sent, so no design-55 fact, no failure report and no FoxSDR-made serial is sent either, the made numbers are deleted when Usage reporting is switched off as the install id is, and only versions 0.99.109 to 0.99.114 send the anonymous failure report, which the Worker keeps accepting), DRAFT 6 (brief 59, 2026-11-24, the answer to the SECOND Fable review: NO KEY THAT DESIGN 55 ADDS HOLDS FREE TEXT, section 1.4 rule 10; `heldNotes` is withdrawn and `heldRefusals` (words of the `refused` list) replaces it; every step of `openTrace` is a word of the `step` list; `tuner` has a list; the numbers of radio settings are sent also on a refusal and a frequency never is (2.1); the SITE keeps the Worker's `factsRemoved` (rule 9); rule 9 names its two exceptions), DRAFT 5 (brief 57, 2026-11-24, the answer to the Fable review of lane W: RULE A, section 1.4 rule 9, a bad value of a key design 55 added REMOVES that key and never costs the message; `factsRemoved`; `openTrace` has a shape; `heldNotes` is checked for a device id; `requestedSps` only with `coerced`; five `boundDriver` words; the size sentence; where `droppedLocal` is sent; `usbId` is the application's duty on every USB radio), DRAFT 4 (lane W of design 55, 2026-11-24: the facts that settle a fault and the FoxSDR-made serial, sections 1.4, 1.5, 2.1, 3.1 to 3.8, 3.12, 3.13, 5, 9, 10 and 12; ADDITIVE again, so the schema number stays 2 and every message the earlier drafts allowed is still valid; nothing in it is deployed or sent yet), DRAFT 3 (must-fix lane E, 2026-11-17: the 17 issues the application lanes found are settled, section 14; every change is ADDITIVE, so the schema number stays 2 and every message the earlier drafts allowed is still valid), DRAFT 2 written 2026-11-16 on `feat/radio-reports`. Schema 1 (draft 1) was never deployed, so schema 2 replaces it: a
message of schema 1 is refused (`bad-schema`). Nothing in this file is deployed. The app, the Worker (`telemetry-worker/worker.js`,
`radio-reports.js`, `radio-journal-spec.js`) and the site (`foxsdr-site`, `radiofail.go`, `radiojournal.go`) are all held to THIS file
and to the fixture files in `telemetry-worker/test-fixtures/radio-reports/`, which each side's tests load. If a rule here and a
fixture disagree, the fixture is wrong; if a side and a fixture disagree, the side is wrong. The field tables of the journal kinds
(section 3) are ALSO a data file, `telemetry-worker/radio-journal-spec.js` (JSON copy `test-fixtures/radio-journal-spec.json`),
which the Worker and the site both read: a limit cannot differ between them, and a test fails when this document does not name a
field of the file.

Owner rules this implements (HANDOVER-FABLE-2026-11-16.md, OWNER-ANSWERS-2026-11-16.md): D4 ("I want to know every fail of every
radio, not an accumulation", sent whether or not the Diagnostics switch is on), D5 (the site shows RADIOS: one row per physical radio,
the serial stored and the key of the row, everything that happened to it, the FoxSDR versions it ran under; always on, kept forever;
C2 nothing lost to a crash; C8 a daily bound must never drop silently), decision 12 (the Usage reporting switch turns the journal off;
radio failure reports were "still sent always" in 0.99.109 to 0.99.114 - REVERSED by the owner on 2026-11-24, see "Decision 12, reversed" below), decision 13 (journals kept forever go to the NAS first), L7 (one-time users are seen
during their first session).

## 1. The messages and the shared envelope

Every message is `POST`ed as `application/json` to the usage endpoint the app already knows (`telemetryEndpoint()`,
`https://telemetry.foxsdr.com/`), one message per request. The Worker tells them from a usage record and from a beat by the `kind`
field. A usage record has no `kind`; a beat has `beat: 1`; neither changes shape (the beat gains one optional field, section 3.10).

Kinds: `radio_fail` (section 2), the journal kinds `radio_found`, `radio_open`, `radio_settings`, `radio_stream`, `radio_recovery`,
`radio_close`, `session_env`, `session_end` and `session_fault` (section 3), `first_session` (section 7), `radio_beat` (section 3.10, which the Worker builds from a
beat and the site accepts) and `install_outcome` (section 13, sent by the installer, never by the program). `radio_batch` is RESERVED for a batched envelope (section 3.9) and refused as `reserved-kind`, which is
different from `unknown-kind` so that an app one release ahead is told apart from a hostile one.

The ENVELOPE (every kind except `radio_beat`):

| Field | Type | Limit | Required | Meaning |
|---|---|---|---|---|
| `schema` | integer | exactly `2` | yes | contract version |
| `kind` | string | one of the kinds above | yes | which message |
| `installId` | string | `^[0-9a-f]{32}$` | yes, except the anonymous `radio_fail` that versions 0.99.109 to 0.99.114 send with Usage reporting off (1.2; 0.99.115 and later send none) | the install id the usage report uses (`newInstallId()`). NOT called `id`: see section 11, "the old Worker" |
| `sessionId` | string | `^[0-9a-f]{16}$` | with `installId` | random per process start; not derived from anything |
| `seq` | integer | 0 to 1,000,000 | with `installId` | per session, counts every message of this family the process made, in order, starting at 0; a gap says a message was dropped or lost |
| `messageId` | string | `^[0-9a-f]{16}$` | only without `installId` (1.2), and then required | random per message |
| `t` | integer | 0 to 2,592,000 | yes | whole seconds since the session started when the event happened (never a clock time) |
| `age` | integer | 0 to 2,592,000 | no (default 0) | whole seconds the message waited in the on-disk queue before THIS send attempt; the site reads the event's time as its arrival minus `age`, so a queue flushed at the next start does not look like new activity. Recomputed at every attempt |
| `radioKey` | string | see 1.1 | yes for the radio kinds, `""` or absent for `session_env` and `first_session` | the physical radio the message is about |
| `body` | object | per kind | yes | the kind's own fields |
| `synthetic` | integer | exactly `1` | no | the TEST MARKER (1.3): present only on a message from a test, a CI run or the owner's own run |

### 1.1 The radio key

`radioKey = <modelSlug> ":" <serialKey>`

* `modelSlug`: the body's `model`, lower-cased, every run of characters outside `a-z0-9` replaced by one `-`, leading and
  trailing `-` removed, cut to 40 characters.
* `serialKey`: the body's `serial` upper-cased, or `-` when the serial is empty.

Example: model `uhd b200`, serial `EDR04ZDB2` gives `uhd-b200:EDR04ZDB2`. A radio whose serial the app cannot read gives
`rtl-sdr:-` (from 0.99.115 a local USB radio that has none is given a FoxSDR-made serial instead, and then gives `rtl-sdr:FX-7K3M9Q2WXH4D`: section 1.5). The sender computes it; the Worker and the site COMPUTE IT AGAIN from `model` and `serial` and refuse a message whose
`radioKey` differs (`key-mismatch`). The key is how one physical radio seen from two installs becomes one radio on the site; it is
deliberately not derived from the driver word, because the same dongle can be opened by two drivers. A radio with no readable serial
is keyed `<model>:-`, so the site shows one row per model for those, and says on the row that its serial is unknown; two such dongles
of one model, on one or on two installs, are therefore ONE row (the site cannot tell them apart and says so; the SITE never invents a serial). That is what a radio keeps that the application cannot give a number to (a network radio, an address-opened Pluto, a sound card, a file) and what every application before 0.99.115 sends; the application's own made serial (1.5) is the one the application, never the site, decides.

### 1.3 The test marker `synthetic`

The usage record and the beat already carry `synthetic: 1` from a test, a CI run or one of the owner's own machines (the application sets it from the
environment variables `FOXSDR_SYNTHETIC`, `CI` and `GITHUB_ACTIONS`); the radio-report family carries it as an optional member of the ENVELOPE, with the
same meaning and the same value. The Worker DROPS such a message after checking it (a malformed one is still refused, so an application bug is seen): the
answer is `204`, and nothing is forwarded to the site, written to any dataset or counted, so a test or CI install is never in a figure about people. A
`synthetic` that is present and is not exactly the number `1` is `bad-field`. The site, when a message reaches it directly, does the same (answers 204,
stores nothing). The marker is never stored, so it never appears in the canonical form. Fixtures: the `drop-` files (section 9).

### 1.2 A radio failure from an install with Usage reporting OFF

**Decision 12, reversed (owner, 2026-11-24: "off sends nothing"). From 0.99.115 an install with Usage reporting OFF sends NO radio failure
report, in any form: none is built, counted, queued, written or sent, and switching Usage reporting off deletes every failure report
already queued, as it deletes the journal. This section and sections 2, 2.3, 8 and 10 describe the ANONYMOUS FORM that versions 0.99.109 to
0.99.114 sent. The server (Worker and site) keeps accepting that form, because those versions are still installed and send it, and its
fixtures stay; no version from 0.99.115 on produces it (the reporter refuses to build one, and a queued failure whose file carries no install id, or an install id that is
not the current one, is consumed unsent: after Usage reporting is switched OFF and ON again the first failure that can be reported is one that happened after the ON). Switching
Usage reporting off also forgets what the daily bound (2.3, point 3) was holding back, the per-radio attempt numbers and the dropped counts. Usage reporting ON behaves as before:
the failure report carries the install id.**

**Rule R (0.99.115, third round of "off sends nothing"): nothing that happened while a data switch was OFF is ever sent, even after that switch is turned ON again. While it is OFF nothing
of its family is collected, counted or written for later sending; turning it ON starts from empty.** For Usage reporting that is one clearing function in the engine (`Engine::usageFamilyClear`)
and the reporter's own (`purgeForOptOut`, run at BOTH edges: it also gives the ON period its own session start, session id and numbering): the session's modes, panels and length, the launch,
crash and exit counters and the first-run date, the stall and health ledgers (disarmed and their files removed at the OFF edge, armed fresh at the ON edge), the scans, failed-open count and
journal slots of the radio reports, the session flags and the log lines a failure report carries (only the lines since the ON), and the Classic window's beta-tester session report and its queue.
`state.json` is written for an install id (`"id"`, version 2); a file of another id, or of 0.99.114 (no id), is not trusted at the next start: what it held back is dropped. For Diagnostics: the
words an issue report waits for are forgotten (not kept for a later ON), the reports on disk that no sweep has settled get a `local-only` sidecar at the OFF edge and at a start with it OFF
(the file stays, it is the person's own copy), the log ring and the event trail a fault report carries start at the ON, and the new window's tick moves the health ledger's gate as the Classic
window's always did.

Decision 12 as it stood in 0.99.109 to 0.99.114: the Usage reporting switch turns the journal off, but radio failure reports are still sent, always. Such an install has
no install id (the id exists only while Usage reporting is on and is deleted when it is turned off). So a `radio_fail` is valid
WITHOUT `installId`, and then, and only then:

* `installId`, `sessionId` and `seq` are all ABSENT (a message that has `sessionId` or `seq` but no `installId` is refused,
  `bad-field`: they would link one install's reports to each other). `messageId` is present (random 16 hex characters, new for
  every message, never reused, not derived from anything).
* The message carries nothing that links two reports of the install to each other except the radio's own model and serial, which
  the owner decided are stored: no id, no session, no sequence, no clock time. `t` and `age` are seconds, `attempt` counts the
  failures of THAT radio in the process (it links two reports of one radio, which the key already does). What remains that could
  identify an install in practice is the combination of FoxSDR version, OS build, architecture and channel; nothing here uses it
  to link reports, the site does not group by it, and section 10 says so to the owner.
* `messageId` is only so that a retry whose answer was lost is stored once; the site keeps the last 100,000 of them.
* The site cannot tie such a report to an install, so "delete by install id" cannot remove it; the site offers deletion by radio key
  (section 8).
* No other kind has an anonymous form: with Usage reporting off the journal, `session_env`, `first_session` and the beat are not
  sent at all.

### 1.4 Rules for every key added by design 55 (and for every key added after it)

Design 55 (2026-11-24) adds the facts that settle a fault (sections 2.1, 3.1 to 3.8, 3.12, 3.13) and the made serial (1.5). The rules they were written under, which bind the Worker, the site and the application alike:

1. **Additive, schema 2.** A new fact is a new KEY. Nothing is renamed, nothing is removed, no new kind, no new `schema` number. An older Worker or site that does not know a key DROPS it from the stored form and still accepts the message (section 4, last paragraph; the site at commit `9bf377f` was read and does exactly that, section 11); that is why the order of section 11 is kept: the Worker and the site learn a key before the application sends it, or the fact is lost until they do.
2. **Words, not new enum words.** An unknown word in an ENUM field (`binding`, `source`, `trigger`, `cause`, `why`, `refused`, `note`, `phase`, `driver`, `reasonClass`, and so on) refuses the WHOLE message (`bad-field`). So no new fact is a new member of an enum list. A new word-valued fact is a string matching `^[a-z0-9-]{1,24}$` (lower-case letters, digits and dashes, 1 to 24 characters) AND, where its row gives a list of words, one of the words of that list. Every word key has a list, `tuner` included (2.1). A word outside its list, upper case, longer than 24 characters, empty or with a space is removed under rule 9: a new word in a later release costs only that one fact until the Worker and the site know it, and a word that is a name (`sdrsharp` in `heldBy`, `bobs-plan` in `powerPlan`) is never stored.
3. **Numbers have ranges, booleans are true or false.** A number outside its range, a fraction, a negative where the range starts at 0, a number sent as text, or `null` is removed under rule 9; the same for a boolean sent as a word or a number. The range is in each table.
4. **Text.** No key of design 55 holds free text (rule 10). `openTrace` is not text either: it has a shape, `^[a-z0-9-]{1,24}:[0-9]{1,7}( [a-z0-9-]{1,24}:[0-9]{1,7})*$` and at most 240 characters, AND every step in it (the part before each colon) must be a word of the `step` list of 2.1, the same list the `step` key uses. A trace with a step outside the list (a program's name, a person's name, a port location, a serial) is removed under rule 9. So it carries no serial, path or program name, and the text rules (section 5) do not apply to it (a radio whose serial is `5000` and a step that took 5000 ms do not collide). The key `heldNotes`, which the earlier drafts allowed, is withdrawn: it was free text, and a block-list can never keep a program name or a person's name out of free text. If a `heldNotes` reaches the Worker it is an unknown key and is dropped like any other.
5. **Only class R and class M facts.** Class R is the radio, its driver, its USB link and FoxSDR itself; class M is the machine in a way that is not personal (power plan, free memory, load). NEVER: a user or computer name, a path, a network address or host name, the name of another program, any other USB device, a frequency, a USB PORT LOCATION string or a device instance id. The last two stay on the PC (1.5).
6. **Key names pass section 4.** A name containing one of the forbidden substrings is refused whole (`forbidden-field`): `usbHz` is, `userId` and `filePath` are not (section 4). The keys of this design were checked against the rule and against the keys that already exist, and none had to be renamed; a key added later is checked the same way.
7. **Nothing that design 55 adds is sent with Usage reporting OFF** (owner, 2026-11-24: "off sends nothing"; section 10). The facts of `radio_fail` and of the journal kinds, `session_env` and `droppedLocal` are all sent only with Usage reporting ON and an install id. The anonymous `radio_fail` (no install id) is the form of versions 0.99.109 to 0.99.114 only; those versions know none of design 55's keys, and no version that sends one sends an anonymous report. The Worker still ACCEPTS the anonymous form (it does not look for a design-55 key in it either way). The privacy text names each of these facts as sent with Usage reporting on.
8. **A size limit and a fixture for every key** (section 9). A `radio_fail` stays within 16,384 bytes, a `first_session` within 8,192, a beat within 1,024, and every journal kind (including `session_env`, `session_end` and `session_fault`) within 4,096.
9. **RULE A: a bad new fact never costs a message.** For EVERY key design 55 adds, on every kind (the `radio_fail` facts of 2.1, the journal kinds' keys of 3.2 to 3.8, 3.12 and 3.13, `droppedLocal` wherever it is): if the value fails its rule (wrong type, out of range, pattern, a word outside the list its row gives, a step of `openTrace` outside the `step` list, an entry of `heldRefusals` outside its list, or a `requires` of the table such as `requestedSps`), the Worker REMOVES that key, ACCEPTS the message, and writes the names of the removed keys, and only the names, into a new array `factsRemoved` of the body it stores and passes on: at most 12 names (the first 12 in the order of the tables), each `^[A-Za-z]{1,24}$`, present only when something was removed, written only by the validator. The WORKER drops a `factsRemoved` that an application sent, like any key the table lacks. The SITE does NOT drop one that arrives from the Worker: it keeps it (an array of at most 12 names, each `^[A-Za-z]{1,24}$` AND the name of a fact of that kind in the table, no name twice; anything else in it is dropped, never a refusal), checks it as names only, and merges into it, in table order and without a name twice, the names of any fact the site removes itself. The list holds the FIRST 12 names (in the order of the tables), so it is not a complete list when more than 12 facts were removed. Nothing else about refusals changes, and rule A has TWO exceptions that it does not remove: a fact whose VALUE is an object (or an array holding one) with a forbidden key name makes the message `forbidden-field` (the forbidden-key walk of section 4 runs on the whole message before any fact is looked at, so `heldRefusals: [{"path": 1}]` is refused, section 4), and a message over its size limit is `too-large` (the size check runs before the message is read, however small the fact is that made it too large: a 4,000-character `openTrace` in a `radio_open` takes the message past 4,096 bytes). Every field that existed before design 55 keeps every refusal it had (`usbId` of `radio_found`, every enum, every required field, the text rules on `reason` and the rest, the forbidden-key rule), and an application that never sends a new key is answered exactly as before. A fact removed is never retried or degraded by the sender: the message was taken. **The site's validator must do exactly the same** (it is built from this text and the fixtures `valid-*-removed-*`: the same keys removed, the same `factsRemoved`, the same order, never a refusal for a fact) and must accept the fixture `valid-failfacts-canonical-with-factsremoved`, whose request is a Worker's stored form (it already carries `factsRemoved`); the Worker answers that fixture 204 and drops the key (its `canonical`), the site keeps it (its `siteCanonical`); the table's `fact`, `words`, `requires` and `steps` members, in `radio-journal-spec.json`, say which keys are facts and what each must satisfy. The order of the checks: required fields and the existing fields first (a fault there is `bad-field` or `missing-field`), then the facts (which cannot refuse), then `key-mismatch`, then the text rules: a message with a bad fact and a key mismatch is `key-mismatch` on the `radio_fail` path and on the journal path alike.
10. **RULE H: no key that design 55 adds holds free text, and none added after it may.** Every such key is one of: a number in a range, a boolean, a word of a list written in this document (`tuner`, `step`, `boundDriver`, `askedBy` ... every word key has its list), an array of at most 8 words of a list (`heldRefusals`), an id with a fixed pattern (`usbId`, `^[0-9a-f]{4}:[0-9a-f]{4}$`), or `openTrace` (`step:ms` pairs whose every step is a word of the `step` list). Not one is a sentence, a name, a path or a port location. So a program's name, a person's name, a computer's name, a file name, a host name or a USB port location cannot be written into any of them whatever the application sends: it is not a word of the list, or not a number, so the fact is removed under rule 9 and the message is taken. This is what lets the privacy text promise that a new fact cannot carry a name. It does not make the OLDER free-text fields (`reason`, `logLines`, the model, the hardware names) safe: the text rules of section 5 refuse only what they can recognise, and section 5 lists what they cannot. In the table (`radio-journal-spec.js`) no field with `fact: true` is of type `text` or `model`; a test pins that.

### 1.5 The FoxSDR-made serial

A radio whose own serial the application cannot use gets a number that FoxSDR makes, so the site can tell two such radios apart and a person can quote the number to have what is held about the radio erased or to be written to. The application's rules (design 55, section 4) are stated here because the Worker and the site depend on them; the Worker does not check them.

* **Form.** `FX-` followed by exactly 12 characters of the alphabet `23456789ABCDEFGHJKLMNPQRSTUVWXYZ` (no `0`, `1`, `I` or `O`), for example `FX-7K3M9Q2WXH4D`. It travels in the existing `serial` field, so it matches `^[A-Za-z0-9._-]{1,40}$` and nothing about the field, the radio key (1.1) or any schema number changes. The Worker and the site treat it like any other serial: no rule of the Worker's source looks at the prefix (a test pins that), and the text rules of section 5 refuse it in free text like any serial of 4 or more characters.
* **Which radios.** A LOCAL USB radio whose serial is empty, all zeros, `00000001` or a `0{7,9}1` placeholder: exactly the serials the site does not trust today. Never a network radio (rtl_tcp, a Pluto by address), a sound card, a file or the signal generator; those keep `serial` empty.
* **Random, made on the PC.** It is made on the computer, from the operating system's cryptographic generator, once, at the first scan that sees the radio. It is NOT derived from the radio, the computer or anything else, and it is not written into the radio. It is kept in a small file beside the `radio-reports` folder (not in `config.json`). A lone radio of its kind that moves to another USB port keeps its number; with two or more identical radios a radio at a new port gets a new number. A radio that later reports a real serial switches to it; the made number is kept locally as a second known key so a message to it still arrives.
* **Where it is used.** Only as the identity of the REPORTS (`serial`, hence the radio key). It is never put into a driver's open arguments and never used as the key of the bias-tee, gain, ppm or saved-radio memories on the PC.
* **Sent only with Usage reporting ON, and deleted when it is switched off.** Owner, 2026-11-24 ("off sends nothing", replacing his earlier "always send"): an install with Usage reporting OFF sends nothing, so it sends no made serial; the made numbers are deleted when Usage reporting is switched off, as the install id is, and a radio that is seen again after the next switch-on is given a new number. No anonymous `radio_fail` carries one (none exists from 0.99.115). The person can read it in the radio's information as "Number made by FoxSDR" and can copy it; quoting it is how what is held about the radio is erased (section 8).
* **The USB port location NEVER leaves the PC.** The made number is keyed on the PC by (driver family, reported serial or none, USB port location); the location is used only there to tell identical radios apart. No message carries it, and `usbId` (the vendor and product id, a model code) is not a location.
* **Fixtures.** `valid-failfacts-identified-fx-serial` (a failure from an install with Usage ON; there is no anonymous one), `valid-failfacts-removed-opentrace-own-serial` (an open record that holds the made serial is not `step:ms` pairs, so it is removed and the failure kept; section 9).

## 2. `radio_fail`: one radio that did not open

ONE message per failed open, every time: the start-up restore, a radio the user picked, the saved-radio retry, a patch page radio,
the automatic reopen after a driver fault, the sound-card input. Sent whether or not the Diagnostics switch is on (owner answer
2026-11-15, "Send them always") AND, in 0.99.109 to 0.99.114, whether or not Usage reporting was on (decision 12, section 1.2); from 0.99.115 ONLY with Usage reporting on. Repeats are NOT folded by the
sender. ONE EXCEPTION, in the app and not in the sender (field fix A3, 2026-11-19; no field and no value changes): a busy-again try in the MIDDLE of the
saved radio's retry series (2, 4, 8 and 16 s after the start-up restore) is not sent. The restore's own failure is sent (`attempt` 1), the series' last
failure is sent (`attempt` 5, the fourth retry, "giving up"), a retry that fails for another reason is sent at once, and `attempt` still counts the tries
not sent (the journal's `radio_open` `start` events show each of them). Apart from that the only thing that ever stops a message is the daily bound (2.3),
and that is counted.

### 2.1 Body fields

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| `driver` | string | one of the 14 driver words (`rtlsdr hackrf airspy airspyhf sdrplay mirisdr rx888 pluto aor hydrasdr rtltcp soapy soundcard other`) | yes | `airspyhf` | `health::driverWord(kind)` |
| `model` | string | 1 to 32 chars, unchanged by `scrubModel` (no token holding `=` `:` `/` `\` `@`, no dotted quad) | yes | `Airspy HF+` | the model as the usage report sends it (`sanitiseDevice` / `nativeFamilyModel`, then `scrubModel`) |
| `serial` | string | `""` or `^[A-Za-z0-9._-]{1,40}$` | yes (may be empty) | `HF0001A2` | the radio's hardware serial, AS ITS OWN FIELD: the owner decided it is stored (D5 correction 2026-11-15). Empty when the driver cannot read one (rtl_tcp, Pluto by address, sound card, a driver that fails before it can). NEVER an address or a device argument string. From 0.99.115 it may be a FoxSDR-made serial, `FX-` and 12 characters (1.5): a local USB radio that has no usable serial of its own gets one, and it is sent here like a real serial, only with Usage reporting on (an install with it off sends nothing) |
| `firmware` | string | `""` or `^[A-Za-z0-9._+ -]{1,48}$` | no | `3.1.0` | radio firmware version where known. The application sends it for the Airspy HF+ only; every other driver's `firmware` and every `library` stay empty today (no accessor, nothing probed): a reader must not expect them |
| `library` | string | same | no | `libairspyhf 1.6.8` | driver or library version where known |
| `reason` | string | 1 to 400 chars, section 5 | yes | `the radio stopped answering while restoring the crystal trim: a control transfer failed (Windows error 31, serial <stripped>)` | the FULL reason sentence the driver gave, put through `scrubUploadLine` first (serials, user names in paths, hosts, quoted names and frequencies removed from the TEXT), and THEN every path (a drive path, a `\\host\share`, anything under `\Users\`, `/Users/` or `/home/`) replaced by `<path>`. A known quirk, accepted (issue 6): `scrubUploadLine` reads the word after `serial` as the serial's value, so "serial port COM3" becomes "serial <stripped> COM3" and the report loses the word `port`; the validators accept both forms (fixture `valid-radio-fail-serial-port-word`): `scrubUploadLine` keeps the rest of a path, the Worker and the site refuse any path (section 5), so a path must not reach them |
| `reasonClass` | string | `busy driver bind absent timeout vendor rate control other transfer tuner` | yes | `other` | `health::radioReportClassWord(kind, reason)`, computed on the unscrubbed text: the nine classes of the usage record's health tokens (`control` is a USB control transfer or a device error the radio refused) plus two the REPORT adds, `transfer` (a USB bulk or isochronous transfer, or a pipe reset, failed while the radio was being opened) and `tuner` (the tuner or demodulator inside an RTL-SDR would not initialise: its PLL did not lock, an I2C repeater or register write failed). The usage record's health vocabulary is closed and does not gain them: there both are counted as `control` |
| `trigger` | string | `startup-restore user-pick saved-retry patch-radio auto-reopen other` | yes | `startup-restore` | which call site |
| `attempt` | integer | 1 to 10,000 | yes | `1` | ordinal of the failed attempts of THIS radio key in THIS session (1 for the first) |
| `openMs` | integer | 0 to 3,600,000 | no | `5230` | how long the open took before it failed |
| `sampleRateSps` | integer | 0 to 1,000,000,000 | no | `768000` | the sample rate asked for, in samples per second. A sample rate, never a tuned or centre frequency |
| `superseded` | boolean | | no | `false` | true when the user had already moved on to another source when the result arrived (the engine returns early for these; the report is still filed) |
| `dropped` | integer | 0 to 1,000,000 | no | `0` | section 3.9: failures of this radio key since the previous SENT report of this key that were not sent because of the daily bound |
| `diagOn` | boolean | | yes | `false` | whether the Diagnostics switch was on. It does not change what is sent; it tells the owner which kind of install this was |
| `logLines` | array of strings | at most 40 lines, each 1 to 240 chars, section 5 | yes (may be empty) | `["12:01:07.331 soapy: airspyhf open failed ..."]` | the radio lines of the log ring, newest last, each put through `scrubUploadLine`. A radio line is one whose first word (after an optional `HH:MM:SS.mmm ` stamp) is `source:` `soapy:` `vendor:` `radio:` `rtltcp:` `aor:` `rx888:` `pluto:` `mirisdr:` `hackrf:` `airspy:` `airspyhf:` `rtlsdr:` `sdrplay:` `hydrasdr:` `usb:` or `patch:`; any other line is refused (`bad-field`). The application's log writes `HH:MM:SS.mmm info <text>` and `... warn <text>`: the sender REMOVES the level word before it sends (`12:01:07.331 soapy: ...`), and a line that still has one is refused (fixture `refuse-ring-line-with-level-word`). A prefix of two words (`radio setup:`, 16 lines in the code) is not a radio line and is left out by the sender (fixture `refuse-ring-line-two-word-prefix`). The prefix list was confirmed against the code's real prefixes (107 `source`, 35 `patch`, 20 `soapy`, 12 `aor`, 6 `radio`, 5 `rx888`, 4 `pluto`, 4 `airspyhf`, 3 `rtltcp`, 2 `mirisdr`) |
| `v` | string | 1 to 48 chars | yes | `0.99.109` | app version |
| `ch` | string | `store installer appimage tarball android` or `""` | no | `installer` | install channel |
| `uch` | string | `stable beta` or `""` | no | `stable` | update channel setting |
| `os` | string | 1 to 40 chars | yes | `Windows 10.0.22631` | OS and build, as the usage report |
| `arch` | string | 1 to 8 chars | yes | `x64` | architecture |

**The facts of design 55** (schema stays 2; rules 1.4). Every one is OPTIONAL: it is sent when the application knows it and left out otherwise (a key is never sent empty or as `null`). **An install with Usage reporting OFF sends none of them, as it sends no report at all** (section 10); they come only with an install id. A word fact is `^[a-z0-9-]{1,24}$` and one of the words listed in its row (every word key has its list). No row is free text (1.4 rule 10). RULE A (1.4 rule 9) governs every row below: a value that fails its rule is removed, never a refusal.

| Field | Type | Limit | Example | Meaning |
|---|---|---|---|---|
| `step` | word | `^[a-z0-9-]{1,24}$` and the list | `first-request` | the step of the open that failed: `claim`, `pipe-policy`, `first-request`, `firmware-load`, `api-open`, `api-select`, `tuner-probe`; and the steps that only a trace of a successful open names: `usb-open`, `tuner-init`, `rate-list`, `stream-start`, `first-read`. THE ONE LIST of steps: the steps of `openTrace` are words of this same list, and a word the application needs and the list lacks is added here (and to the Worker and the site) before it is sent |
| `winErr` | integer | 0 to 4,294,967,295 | `31` | the Windows error number of that step (also inside `reason`, as text); a number, never negative |
| `apiErr` | integer | 0 to 1,000,000 | `11` | the vendor API's own error number (SDRplay) |
| `openTrace` | string | `^[a-z0-9-]{1,24}:[0-9]{1,7}( [a-z0-9-]{1,24}:[0-9]{1,7})*$`, at most 240 chars, AND every step (the part before a colon) a word of the `step` list; not free text, the text rules (section 5) do not apply | `claim:12 pipe-policy:3 first-request:5000` | a one-line open record: `step:ms` pairs, in order, for the steps that ran, and nothing else. A step that is not a word of the `step` list (a program's name, a person's name, a port location) removes the whole key |
| `tuner` | word | `^[a-z0-9-]{1,24}$` and the four words | `r820t` | the tuner chip of an RTL-SDR, as FoxSDR's own driver names it (`src/source/tuner_r82xx.hpp:71` `enum class Chip { R820T, R828D }`, `:89-90` `chipName()` and `name()`, whose third name is "R828D (RTL-SDR Blog V4)"; `src/source/rtlsdr_source.cpp:1493-1497` detects only those two), lower-cased: `r820t`, `r828d`, `r828d-blog-v4`, `unknown`. Any other word is removed |
| `onBus` | boolean | | `true` | the radio is on the USB bus at the moment of the failure |
| `usbId` | string | `^[0-9a-f]{4}:[0-9a-f]{4}$` | `0bda:2838` | the USB vendor and product id: a model code, never a serial or a device path (the same field and meaning as in 3.2) |
| `boundDriver` | word | the five words | `winusb` | which kind of driver holds the radio: `winusb`, `vendor`, `tv`, `none`, `other`. A device with a problem is a `problem` code (next row), not a word |
| `problem` | integer | 0 to 255 | `0` | the Windows device problem code of the radio (0 is none); only this integer key carries it |
| `svcState` | word | the five words | `running` | the state of the SDRplay API service: `running`, `stopped`, `not-installed`, `start-pending`, `unknown` |
| `svcStart` | word | the three words | `auto` | the service's start type: `auto`, `manual`, `disabled` |
| `devCount` | integer | 0 to 64 | `1` | how many devices the driver listed |
| `heldBy` | word | the four words | `other-program` | the KIND of holder of a busy radio, never a program name: `foxsdr-window`, `foxsdr-patch`, `other-program`, `unknown`. A program's name is outside the list and is removed, never stored |
| `usbLink` | word | the three words | `usb3` | the link speed class: `usb2`, `usb3`, `unknown` |
| `hubDepth` | integer | 0 to 7 | `2` | how many hubs lie between the radio and the host controller. The port location string itself is never sent (1.5) |
| `ratesMin` | integer | 0 to 1,000,000,000 | `225001` | the lowest sample rate the driver listed, in samples per second (a rate, never a frequency) |
| `ratesMax` | integer | 0 to 1,000,000,000 | `3200000` | the highest |
| `heldRefusals` | array of words | at most 8 entries, each one of the ten words of the `refused` field of `radio_settings` (3.4): `rate`, `bandwidth`, `gain`, `ppm`, `bias`, `antenna`, `direct`, `decimation`, `frequency`, `other` | `["gain","ppm"]` | the settings the driver REFUSED while the radio that failed to open was opening (the words only: never a value, never a sentence). It replaces `heldNotes` of draft 5, which was free text. A value that is not an array, a ninth entry, or an entry outside the ten words removes the whole key |
| `droppedLocal` | integer | 0 to 1,000,000 | `2` | events lost on the PC before they could be sent (scrub refusals, overflow before the sender was configured); `dropped` (above) says the same for the daily bound and the queue folder. SENT ON EVERY KIND: every radio kind (3.1), the keyless kinds (3.8, 3.12, 3.13) and `radio_fail` (with an install id; none is sent with Usage reporting OFF) |

The Worker checks each present fact against its limit; a fact that fails is REMOVED, the message is taken and the key is named in `factsRemoved` (1.4 rule 9, RULE A); the facts that pass are kept in the stored form, and any other key the Worker does not know (`heldNotes`, which draft 5 allowed, among them) is dropped. The table is `FAIL_FACTS` in `telemetry-worker/radio-journal-spec.js`, also written as `failFacts` in the JSON copy the site embeds. Fixtures: `valid-failfacts-full`, the `valid-failfacts-*fx-serial` ones, `valid-failfacts-removed-*` (a bad fact removed, the failure kept), `valid-failfacts-opentrace-numeric-serial`, `valid-failfacts-degraded-resend`, `valid-failfacts-canonical-with-factsremoved` and the `refuse-failfacts-*` ones, which are only the refusals of fields that existed before (a forbidden key, a bad existing field, a key mismatch) (section 9).

A `radio_fail` message has `radioKey` in the envelope and `body.model` and `body.serial` agree with it (1.1). From 0.99.115 `serial` may be a FoxSDR-made serial (1.5); the Worker treats it like any other.

**What the report may say about a setting.** One rule, the same in 2.4, 3.4 and 10: the numbers of radio SETTINGS that the report already carries (sample rate, gain, ppm, and from 0.99.115 `requestedSps` and the rate limits `ratesMin` and `ratesMax`) are SENT, as shipped applications already send them, and also when the radio refuses one (the fixture `valid-radio-settings-refused` carries `ppm: 40`). A FREQUENCY is never sent in any message: not a tuned or centre frequency, not a band edge, and not the frequency a refused TUNE asked for. A refused tune carries only `askedBy` and `side` (3.4). No frequency exists in any message because of two rules that the Worker and the site apply to every message: the forbidden-key rule (section 4: no key name holds `freq`, `hz`, `tuned`, `centre` ...) and the text rule that refuses a number followed by a frequency unit (section 5, check 4). A frequency written as a bare number without a unit inside the sentence of `reason` or a log line is recognised by neither rule: the application does not write one (its test, lane E4), and the Worker does not claim to catch it.

### 2.2 Response

| Status | Body | Meaning | Sender does |
|---|---|---|---|
| 204 | none | accepted and stored | delete the queued message |
| 400 | `refused: <code>` | this message can never be accepted (section 6) | if the code is `path-in-text`, `address-in-text`, `serial-in-text` or `frequency-in-text`: replace `reason` with `withheld: <code>` and `logLines` with `[]`, LEAVE OUT EVERY design-55 key (every key of the table in 2.1: belt and braces, though a bad fact can no longer cause a refusal, rule 9) and send it ONCE more (the failure itself, driver, model, serial and class, must still reach the owner; the fixtures `valid-radio-fail-withheld` and `valid-failfacts-degraded-resend` are that form). Any other code, or a refusal of the degraded form: delete it, count it locally, never retry. A failure is never lost because of a fact: a bad `openTrace` or any other bad fact no longer refuses the message at all (the key is removed and named in `factsRemoved`) |
| 413 | `refused: too-large` | over the kind's size (16,384 bytes for `radio_fail`, 8,192 for `first_session`, 1,024 for a beat, 4,096 for every journal kind) | as 400 |
| 429 | `retry-after` seconds | the site's per-install, per-radio or total limit | keep, retry after the delay |
| 502, 503 | text | the Worker could not reach the site, or has no site configured | keep, retry with back-off |
| network error | | | keep, retry with back-off |

A journal event refused for a text-rule code is sent once more with the offending text field removed (the body without it), then dropped
and counted; every other refusal drops it and counts it. (A journal event is never refused for a design-55 key, rule 9.)

Back-off: 1 minute, 5 minutes, 1 hour, then every 6 hours; a queued message is dropped (and counted) after 14 days.

### 2.3 Sender rules

1. Queue first, send second (section 3.9 for the queue's shape). The message is written to disk before any network call, so a crash or a
   quit does not lose it; whatever is left is sent at the next start (C2).
2. Not gated by Diagnostics. Gated by an endpoint being configured and, from 0.99.115, by Usage reporting being ON (an install id exists;
   decision 12 reversed, 1.2): with it off nothing is built, queued or sent, and a message queued before the switch went off is deleted
   unsent. (0.99.109 to 0.99.114: not gated by Usage reporting; without an id it was the anonymous form of 1.2.)
3. THE DAILY BOUND. At most 100 `radio_fail` messages are sent per install per UTC day (per application data folder: the sender keeps the
   count itself; nothing on the server needs an id for it). At the bound: (a) the FIRST failure of every distinct (`radioKey`,
   `reasonClass`) of the day is always sent, bound or not; (b) later failures of the same pair are not sent but are counted, and the
   NEWEST one is kept as one pending message for that pair, replaced by each later failure; (c) the pending message is sent when the day
   rolls over, at the next start, or at quit, with `dropped` set to the number of failures of that radio key that were not sent since its
   previous sent report, so the last failure of a loop is always kept and the number lost is always said. Nothing is dropped without
   being counted; the site shows "N reports dropped by the daily bound" per radio and per day from the `dropped` values (C8).
4. The bound does not use `core::crash_upload`'s 24-hour signature dedup, its 5-a-day window, its persisted `UploadPolicyState` or the
   issue report's once-per-word rule. Those stay as they are for every other report.

### 2.4 NEVER in it

A tuned or centre frequency, a bookmark, a band name (a failure has no field for one), a file or recording name, anything decoded, a
position, an IP address or host name, a user or computer name, a path, the contents of the config; also, from design 55, the name of another program (`heldBy` is a kind of holder, never a name), any other USB device, a USB port location string or device instance id (they stay on the PC), and a FREQUENCY of any kind: a refused tune carries `askedBy` and `side` (who asked and on which side of the range) and no frequency exists in any message (the one rule is in 2.1, "What the report may say about a setting": setting numbers such as the sample rate, gain and ppm ARE sent, also on a refusal). The text rules (section 5) and the
forbidden-field rule (section 4) are the enforcement, on the Worker and on the site; the sender's own scrubbing is the first line, not
the only one.

## 3. The journal: what happens to a radio, and to the machine around it

The journal is what makes the site's radio page: every event in the life of every radio in every session. It is ON for every install
from the first launch (owner decision 2026-11-15, "No, always on") and is turned off only by the Usage reporting switch (decision 12).
Every journal message uses the envelope of section 1 (with `installId`: there is no anonymous journal), the radio key (1.1), the text
rules (section 5) and the forbidden-field rule (section 4). The tables below are `radio-journal-spec.js`.

### 3.1 Fields every radio kind carries in its `body`

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| `driver` | string | the 14 driver words (2.1) | yes | `airspyhf` | |
| `model` | string | 1 to 32 chars, unchanged by `scrubModel` | yes | `Airspy HF+` | as 2.1 |
| `serial` | string | `""` or `^[A-Za-z0-9._-]{1,40}$` | yes | `HF0001A2` | as 2.1 |
| `v` | string | 1 to 48 chars | yes | `0.99.109` | FoxSDR version. It is what makes the radio's VERSION HISTORY: the site records the first time each version is seen with each radio and each install |
| `firmware` | string | `""` or `^[A-Za-z0-9._+ -]{1,48}$` | no | `3.1.0` | |
| `library` | string | same | no | `libairspyhf 1.6.8` | |
| `dropped` | integer | 0 to 1,000,000 | no | `0` | events of THIS radio key that were NOT SENT since the previous event of this key that was: held off by the daily bound (3.9), folded into an earlier one (a refusal repeated within five seconds, a vendor fault within ten), or dropped by the queue folder's bounds. "Not sent" is true of all three; "kept off by the daily bound" is not. The keyless kinds (`session_env`, `session_end`, `session_fault`) carry the same count for the lines of THEIRS that the folder's bounds dropped (3.12) |
| `droppedLocal` | integer | 0 to 1,000,000 | no | `0` | design 55: events lost on the PC before they were ever queued (a scrub refusal, an overflow before the sender was configured), counted on the wire the way `dropped` counts the rest. SENT ON EVERY KIND: every radio kind, `radio_fail` (2.1) and the keyless kinds (3.8, 3.12, 3.13). Only with Usage reporting ON, in the journal kinds and on `radio_fail` alike |

Every fact added to a journal kind by design 55 (3.2 to 3.8, 3.12, 3.13) follows 1.4: words from their lists, ranges, optional, and a bad one is removed and named in `factsRemoved`, never a refusal (rule 9). **None of the journal's facts, and no `radio_fail` fact, is sent by an install with Usage reporting OFF**: it sends nothing (3.9, section 10).

Where a kind below says "sent when", it names the app's event point. A kind is sent once per event; nothing is folded except by the
daily bound.

### 3.2 `radio_found`: a radio seen

Sent when a scan (the start-up enumeration, a hot-plug rescan, the first-run radio check) sees a radio, once per radio per scan, so the
site can show a radio that is present but cannot be opened (C3: a known radio with no usable driver, with the model from the USB id and
the serial when the descriptor gives it).

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| (3.1) | | | | | |
| `binding` | string | `usable wrong-driver vendor-missing not-visible no-device not-checked` | yes | `wrong-driver` | the first-run check's own vocabulary (`setup` in the health vocabulary): whether a driver FoxSDR can use is bound to it |
| `source` | string | `scan first-run-check hotplug` | yes | `scan` | what saw it |
| `usbId` | string | `^[0-9a-f]{4}:[0-9a-f]{4}$` | no for the Worker (a bad one is `bad-field`, as ever) | `03eb:800c` | the USB vendor and product id: a model code, never a serial or a device path. From 0.99.115 the APPLICATION sends it for EVERY USB radio and leaves it out for a radio that is not on USB (design 55 2.5, so the site can fold one radio seen through two drivers); the Worker cannot enforce "required", so this is the application's duty and lane E2's test |
| `usbHost` | string | 1 to 64 chars, section 5 | no | `Intel USB 3.1 eXtensible Host Controller` | the product name of the USB host controller the radio sits on |
| `boundDriver` | word | the five words of 2.1 | no | `winusb` | design 55: which kind of driver holds the radio, as in 2.1 (`winusb`, `vendor`, `tv`, `none`, `other`). With `usbId` it lets the site fold one radio seen through two drivers |
| `seen` | word | the three words | no | `new` | design 55: a scan line is written only for a radio that is new or changed since the last scan of the session, and one when it leaves: `new`, `changed`, `gone` (a KEY word, not a `binding`). Absent on a line from an application before 0.99.115, which wrote one per radio per scan |

### 3.3 `radio_open`: an open began, or succeeded

A failed open is a `radio_fail` (section 2), not this. Sent when an open begins (`phase` `start`, written to disk BEFORE the call, so an open
that hangs or crashes the process leaves a start with no result) and when it succeeds (`phase` `ok`).

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| (3.1) | | | | | |
| `phase` | string | `start ok` | yes | `ok` | |
| `trigger` | string | the triggers of 2.1 | yes | `startup-restore` | which call site |
| `attempt` | integer | 1 to 10,000 | yes | `1` | ordinal of the opens of this radio key in this session |
| `openMs` | integer | 0 to 3,600,000 | no | `910` | how long the open took (with `ok`) |
| `sampleRateSps` | integer | 0 to 1,000,000,000 | no | `768000` | the rate asked for |
| `band` | string | a NAME from `lf mf hf vhf-low fm-broadcast air-band vhf-high uhf l-band shf other` | no | `fm-broadcast` | the band the radio was tuned within. NEVER a frequency: a number is refused (`bad-field`). THE EDGES are the application's (`radioreport::bandName()`), and a site that says "FM broadcast" says the same: `lf` below 300 kHz, `mf` to 3 MHz, `hf` to 30 MHz, `vhf-low` to 87.5 MHz, `fm-broadcast` to 108 MHz, `air-band` to 137 MHz, `vhf-high` to 300 MHz, `uhf` to 1 GHz, `l-band` to 2 GHz, `shf` above that; `other` for a frequency that is not positive |
| `openTrace` | string | the shape and the `step` list of 2.1, at most 240 chars | no | `claim:12 firmware-load:340 api-open:90` | design 55, with `ok`: the one-line open record of 2.1 (`step:ms` pairs, every step a word of the `step` list, and nothing else), so a slow open can be read without a failure |
| `tuner` | word | `^[a-z0-9-]{1,24}$` and the four words | `r820t` | the tuner chip of an RTL-SDR, as FoxSDR's own driver names it (`src/source/tuner_r82xx.hpp:71` `enum class Chip { R820T, R828D }`, `:89-90` `chipName()` and `name()`, whose third name is "R828D (RTL-SDR Blog V4)"; `src/source/rtlsdr_source.cpp:1493-1497` detects only those two), lower-cased: `r820t`, `r828d`, `r828d-blog-v4`, `unknown`. Any other word is removed |
| `usbLink` | word | the three words | no | `usb3` | `usb2`, `usb3`, `unknown` |
| `hubDepth` | integer | 0 to 7 | no | `1` | hubs between the radio and the host controller |
| `devCount` | integer | 0 to 64 | no | `1` | devices the driver listed |
| `ratesMin` | integer | 0 to 1,000,000,000 | no | `225001` | the lowest sample rate the driver listed |
| `ratesMax` | integer | 0 to 1,000,000,000 | no | `3200000` | the highest |
| `cpuLoadPct` | integer | 0 to 100 | no | `23` | with `ok`: the processor's load at the moment the radio opened |
| `memFreeMb` | integer | 0 to 4,194,304 | no | `18400` | with `ok`: free memory in megabytes at that moment |

### 3.4 `radio_settings`: the settings applied

Sent after an open applies the radio's settings, and whenever the user or the automatic control changes one, and when the radio REFUSES one
(the G3 control-refused paths: the setting is named in `refused`).

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| (3.1) | | | | | |
| `why` | string | `open user auto restore` | yes | `open` | what applied it |
| `sampleRateSps` | integer | 0 to 1,000,000,000 | no | `768000` | samples per second |
| `bandwidth` | integer | 0 to 1,000,000,000 | no | `600000` | the front-end filter bandwidth in hertz, a width and not a tuned or centre frequency (the key has no unit suffix: the section 4 rule forbids names ending in `hz`) |
| `gainMode` | string | `auto manual agc other` | no | `manual` | |
| `gainDb` | number | -200 to 200 | no | `12.5` | the overall gain |
| `ppm` | number | -2000 to 2000 | no | `-1.5` | the frequency correction |
| `biasTee` | boolean | | no | `false` | |
| `antenna` | string | 1 to 24 chars, section 5 | no | `RX2` | the antenna port name |
| `directSampling` | string | `off i q` | no | `off` | |
| `decimation` | integer | 1 to 65,536 | no | `4` | |
| `band` | string | the names of 3.3 | no | `fm-broadcast` | |
| `refused` | string | `rate bandwidth gain ppm bias antenna direct decimation frequency other` | no | `ppm` | the setting the radio refused. `frequency` is a refused retune (the frequency itself is never sent, only the word) and `other` a control with no word of its own (HDR, notches, dither, the antenna pair swap, the bandwidth of a mode) |
| `refusedClass` | string | `radio range` | no | `radio` | `radio`: the radio refused it; `range`: the value the user typed was out of range and the radio was never asked (it says nothing about the radio) |
| `reason` | string | 1 to 200 chars, section 5 | no | `the radio refused the frequency correction` | why it was refused, scrubbed |
| `requestedSps` | integer | 0 to 1,000,000,000, and only together with a `rateOutcome` (`coerced` or `refused`) | no | `750000` | design 55: the rate asked for when the radio runs at another rate (`coerced`) or refused the rate (`refused`); `sampleRateSps` is then the rate it RUNS at. Both numbers are the radio's settings and are sent (the rule of 2.1). Without a `rateOutcome` (absent, or itself removed) the key is removed under rule 9 |
| `rateOutcome` | word | the two words | no | `coerced` | `coerced` (the radio runs at the nearest rate it has) or `refused`. A coerced rate is no longer written as a refusal |
| `askedBy` | word | the eight words | no | `wheel` | who asked for a refused setting: `typed`, `wheel`, `preset`, `scanner`, `plugin`, `restore`, `api`, `other`. A refused TUNE carries `askedBy` and `side` and no frequency (the rule of 2.1); the number of another setting that was refused (gain, ppm, the sample rate) is sent as the setting's number always was |
| `side` | word | the three words | no | `above` | which side of the radio's range the refused value lay: `below`, `above`, `inside`. A word; no frequency exists in any message |

### 3.5 `radio_stream`: stream health, and what is attached

Sent about once a minute per open radio (and the sender coarsens it, section 3.9), and at once with `note` when the app notices output that
is wrong (C4).

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| (3.1) | | | | | |
| `windowSec` | integer | 1 to 3,600 | yes | `60` | the seconds this event covers |
| `samplesPerSec` | integer | 0 to 1,000,000,000 | yes | `767940` | the sample rate actually achieved over the window; 0 is an opened radio that gave no samples |
| `expectedSps` | integer | 0 to 1,000,000,000 | no | `768000` | the rate asked for |
| `drops` | integer | 0 to 1,000,000,000 | yes | `0` | samples or buffers dropped in the window |
| `ringHighPct` | integer | 0 to 100 | no | `12` | the ring's high-water mark |
| `usbErrors` | integer | 0 to 1,000,000,000 | no | `0` | USB transfer errors in the window |
| `stalls` | integer | 0 to 1,000,000 | no | `0` | stalls in the window |
| `dspLoadPct` | integer | 0 to 1,000 | no | `21` | DSP load of this radio's chain |
| `openSec` | integer | 0 to 2,592,000 | no | `60` | how long the radio has been open this session |
| `modes` | array | at most 8 of `^[A-Za-z0-9+-]{1,12}$` | no | `["WFM","NFM"]` | the demodulator modes used in the window |
| `plugins` | array | at most 16 of `^[a-z0-9._-]{1,48}$` | no | `["adsb-decoder"]` | the plugin ids attached to this radio |
| `pluginFaults` | integer | 0 to 1,000,000 | no | `0` | plugin faults on this radio in the window |
| `note` | string | `""` `sounds-wrong` `audio-silent` `audio-clipping` `nothing-decoded` | no | `sounds-wrong` | set when the user pressed "this sounds wrong" or the app saw silence, clipping, or a decoder with nothing decoded while the signal meter moves |
| `firstSampleMs` | integer | 0 to 3,600,000 | no | `1840` | design 55: milliseconds from the open's success to the first sample; absent when none has arrived yet |
| `rxState` | word | the four words | no | `stopped` | what the receiver was doing in the window: today `running`, `stopped`, `siggen`, `paused`. One window with `stopped` is written when a radio is open but not started, then none until it changes |

### 3.6 `radio_recovery`: a recovery

Sent when the app starts a recovery of a radio (`start`, written before the attempt), when it succeeds (`ok`) and when it gives up
(`gave-up`).

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| (3.1) | | | | | |
| `phase` | string | `start ok gave-up degraded` | yes | `start` | `degraded`: the radio keeps streaming but is deaf or impaired (the RTL-SDR tuner's PLL did not lock), so neither `ok` nor `gave-up` says it. The site shows it amber and does not alert on it as a failure |
| `what` | string | `^[a-z0-9]{3,24}$` | yes | `usbstuck` | the application's own recovered word. The words the application sends today: `reopen`, `usbstuck`, `streamrestart`, `routefallback`, `vendorcall`, `pllunlocked`, `release`, `uninit`, `servicestate`, `moduleunload`, `nonfinite`, `rawiofallback` (the USB bulk stream runs without the RAW_IO pipe policy because the pipe refused it), `altmoved` (the USB transport had to select another alternate setting or interface for the stream pipe; sent once per radio open at most, phase `ok`; since the driver selects the setting itself at open, it means the open-time select failed and the start-time recovery worked), `usbreopen` (RTL-SDR: the radio stopped answering, the application closed it and opened it again by itself; phase `ok` when samples flowed again after it, with the time without samples in `reason`, and `gave-up` when the radio was closed for good, with the failing step and its Windows error in `reason`). The site shows the word as it is and need not know it |
| `attempt` | integer | 1 to 10,000 | yes | `1` | ordinal of this recovery of this radio in the session |
| `reasonClass` | string | the classes of 2.1 | no | `timeout` | |
| `reason` | string | 1 to 400 chars, section 5 | no | `the stream stopped for 5 s` | scrubbed as 2.1 |
| `ms` | integer | 0 to 3,600,000 | no | `15000` | how long the recovery took |

**The ISSUE words are a different list and the site's accepted-word list MUST learn them before the release that sends them.** Since the RTL-SDR re-open change the application files its stream-recovery issue reports (kind `issue`, and the `recovered.<word>` usage tokens) by OUTCOME instead of at the start of a restart: `streamback` (a radio's stream stopped, was restarted, and samples flowed again), `streamfail` (the restarts did not bring samples back and the radio was closed), `usbreopen` (the radio was closed and reopened and samples flowed again) and `usbreopenfail` (the reopen did not bring it back). `streamrestart` stays in the list, and stays readable by an old site, but is now sent only for SoapySDR radios and only at the start of the restart; it no longer means that a native radio's restart worked. The Worker's accepted words (`telemetry-worker/worker.js`, HEALTH VOCABULARY, held to the application by `tests/test_health_events.cpp`) and the site's crash-page issue words must be deployed with all four BEFORE the application that sends them ships. Nothing outside this repository was changed for this.

### 3.7 `radio_close`: a radio closed, and why

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| (3.1) | | | | | |
| `cause` | string | `user switch-radio quit died unplugged fault error other` | yes | `died` | `user`, `switch-radio` and `quit` are clean; the rest are the radio ending, which the site shows red and alerts on |
| `openSec` | integer | 0 to 2,592,000 | yes | `144` | how long the radio was open |
| `reason` | string | 1 to 400 chars, section 5 | no | | scrubbed as 2.1 |
| `ended` | word | the six words | no | `superseded` | design 55: how an open that STARTED ended when it did not end in a `radio_open` `ok` or a `radio_fail`: today `superseded`, `quit`, `cancelled`, `node-changed`, `ledger-refused`, `slot-removed` (an open that was still in flight when its receiver slot was removed; added in brief 59). A KEY word, not a member of `cause` (an unknown `cause` word would refuse the message) |

A `radio_close` may arrive for a radio that never had a `radio_open` in the session: a radio that stopped under the HackRF sweeper (the sweeper is not the receiver and journals no open) sends the close with `openSec` 0. The Worker and the site accept it (fixture `valid-radio-close-without-open`), and the site shows the close as an event of that radio and does not invent an open.

### 3.8 `session_env`: the machine, once a session

Sent once per session, at the start (queued with the first events; a retry is the same message). `radioKey` is `""` or absent.

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| `v` | string | 1 to 48 | yes | `0.99.109` | |
| `os` | string | 1 to 40 | yes | `Windows 10.0.22631` | OS and build |
| `arch` | string | 1 to 8 | yes | `x64` | |
| `ch` | string | the channels of 2.1 | no | `installer` | install channel |
| `uch` | string | `stable beta` or `""` | no | `stable` | update channel |
| `window` | string | `new legacy` or `""` | no | `new` | which window the session used (also on the usage report, 3.11) |
| `launches` | integer | 1 to 1,000,000 | yes | `7` | launches since install |
| `cpu` | string | 1 to 64, section 5 | yes | `Intel Core i7-8700K` | the processor's model name WITHOUT its clock speed: a brand string such as `... @ 3.70GHz` is a hertz number and the text rules refuse it, so the sender strips the `@ ...` part |
| `cpuThreads` | integer | 1 to 1,024 | no | `12` | |
| `ramMb` | integer | 0 to 4,194,304 | no | `32768` | |
| `gpu` | string | 1 to 64, section 5 | no | `NVIDIA GeForce GTX 1060` | the graphics adapter's model name |
| `gpuDriver` | string | `^[A-Za-z0-9._+ -]{1,48}$` | no | `552.44` | its driver version |
| `usbHosts` | array | at most 8 strings, 1 to 64, section 5 | no | `["Intel USB 3.1 eXtensible Host Controller"]` | the USB host controllers' product names |
| `audioApi` | string | `mme dsound wasapi wdmks asio alsa jack oss coreaudio none other` | yes | `wasapi` | the audio API in use |
| `audioClass` | string | `speakers headphones usb bluetooth hdmi virtual other none` | no | `speakers` | the class of the output device; never its name (a person's headphones are named after them) |
| `displayCount` | integer | 0 to 16 | no | `2` | |
| `displayScalePct` | array | at most 8 integers, 25 to 1,000 | no | `[100,150]` | each display's scaling |
| `diagOn` | boolean | | yes | `true` | whether the Diagnostics switch was on |
| `dropped` | integer | 0 to 1,000,000 | no | `0` | the keyless lines (this kind, `session_end`, `session_fault`) the queue folder's bounds dropped since the previous keyless message was sent (3.12) |
| `droppedLocal` | integer | 0 to 1,000,000 | no | `0` | design 55: the keyless lines lost on the PC before they were queued (3.1) |
| `powerPlan` | word | the four words | no | `balanced` | the active Windows power plan, by kind: `balanced`, `high`, `saver`, `other` (never its name) |
| `usbSuspend` | boolean | | no | `true` | USB selective suspend is on |
| `sdrplayDll` | boolean | | no | `true` | the SDRplay API library is installed (the first-run probe) |
| `sdrplaySvc` | word | the five words of `svcState` | no | `running` | the SDRplay API service's state: `running`, `stopped`, `not-installed`, `start-pending`, `unknown` (the words of `svcState`, 2.1) |
| `uhdRuntime` | boolean | | no | `false` | the UHD runtime is installed |

(Design 55: `audioClass` above has been in the contract since DRAFT 2 and the application has never sent it; application lane E4 starts to. None of the keys of this table is sent with Usage reporting OFF: `session_env` is a journal kind.)

### 3.9 Sending: the on-disk queue, the batches, the daily bound

* THE QUEUE (C2). Events are APPENDED to a file on disk as they happen, flushed (to the operating system and to the disk) before any call
  that could crash or hang, and sent from there; whatever was not sent is sent at the next start. It is a folder `radio-reports` BESIDE
  `config.json` (not the crash folder, which is empty when Diagnostics is off). A `radio_fail` is its own file (it may need the degraded
  resend of 2.2); journal events are lines of an append-only segment file per session (`journal-<sessionId>.jsonl`, each line a complete
  message with its `seq`, rotated at 256 KiB) with a cursor file of how many lines have been taken (`.pos`, written after each accepted
  send). The whole folder is bounded at 200 failure files, 4 MiB and 14 days; over a bound the OLDEST journal lines are dropped and counted
  in the next message's `dropped` (nothing is dropped silently).
* BATCHES. A batch is a run of requests, one message per request, in `seq` order, sent: at the start of the session (what the previous
  session left, then this session's `session_env` and first events), about every 5 minutes while the session runs, at once when a
  `radio_fail`, a `radio_close` with a cause other than `user`/`switch-radio`/`quit`, or a `radio_recovery` `gave-up` is written, and at
  quit (a bounded attempt: quit is never delayed by a stuck send). A batch is at most 50 requests and stops at the first 429, 5xx or
  network error (the rest stay queued). A `radio_batch` envelope that would carry many messages in one request is RESERVED, not
  defined: the Worker and the site cope with one message per request at the volumes in the record; the decision is the owner's if the
  request count becomes a cost.
* ORDER AND REPEATS. The site's idempotence is `(installId, sessionId, seq)` (or `messageId`): a message sent twice because an answer
  was lost is stored once. `seq` is taken when a message is ADMITTED to the queue, not when the event happened, so a message held by the daily bound
  and released at the day's end has a later `seq` than events whose `t` is later than its own: a page orders by the event's time (`t`, and the
  message's arrival minus `age`), never by `seq`.
* THE DAILY BOUND (C8). Per install per UTC day: 100 `radio_fail` (2.3) and 3,000 journal events (everything else except `session_env`,
  which is once per session and never bounded). `radio_stream` is made small first: at most one per radio per minute, and after a radio
  has sent 500 of them in a day the window widens to 5 minutes (`windowSec` 300), which loses nothing because each event states the span
  it covers. At the 3,000 bound: the FIRST event of each (`radioKey`, `kind`, phase or cause word) of the day is always sent; later ones of
  the same triple are not sent but counted; the NEWEST is kept as one pending message per triple, replaced by each later event, and sent
  when the day rolls over, at the next start or at quit, with `dropped` set on it to the number of events of that radio key not sent since
  its previous sent event. So the first and the last event of a failure loop are always kept, and the number lost is always said and shown.
* DIAGNOSTICS and USAGE. The journal is not gated by Diagnostics. It is gated by Usage reporting (off: nothing here is sent or queued)
  and by an endpoint being configured.

### 3.10 The running-now beat's extension

Today the beat is `{ "id", "v", "beat": 1 }` every five minutes, by design carrying only the install id and the version, and the Worker
writes `foxsdr_heartbeat` (index = id, blob1 = version). To show a radio as ACTIVE NOW the site needs to know which radios are open now.
The beat gains ONE optional field:

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| `radios` | array | 1 to 8 radio keys, each `^[a-z0-9-]{0,40}:(-|[A-Za-z0-9._-]{1,40})$` | no | `["airspy-hf:HF0001A2"]` | the keys (1.1) of the radios open right now. Omitted, not empty, when none is open |

Why that is the minimum: the site already knows each radio's model, serial and history from the journal; it only lacks "open at this
moment", and a key is the one identifier that matches a beat to a radio. No model text, no serial field, no settings, no session id, no
frequency, no count: the key is made of two things the contract already stores. The Worker validates it (a malformed list refuses the whole
beat: `refused: bad-field`, so an application bug is seen, and nothing is written); it still writes ONLY `foxsdr_heartbeat` (id, version:
no radio key reaches Analytics Engine); and, when a site is configured, it forwards `{ "schema": 2, "kind": "radio_beat", "installId",
"v", "radios" }` (duplicates removed) to the site, best effort and without a retry (the next beat is five minutes away). The site
keeps beats in memory only, never on disk. A beat from an install with Usage reporting off does not exist (no id).

### 3.11 The usage record's `window` word

Site lane 2's view (f) asked that the usage record say which window the session used. The usage record gains one optional field,
`window`: `new` or `legacy`; left out when the app cannot say. The Worker stores it as `blob16` of `foxsdr_usage`, ONLY when it is one of
those two words, and appends nothing otherwise, so a record without it keeps its 15 blobs. A reader asks for `blob16 = 'new'` or `'legacy'`
and treats every other row as "did not say". `first_session` records do not carry it (their columns are section 7's); `session_env` does.

### 3.12 `session_end`: the session ended and no radio was ever opened (L1)

Sent once, at quit, only when no radio opened in the session (the first run of someone whose radio never worked is the case the owner wants to see). No radio key.

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| `v` | string | 1 to 48 | yes | `0.99.109` | |
| `opened` | boolean | | yes | `false` | always `false` today; the word exists so a later kind of end can say true |
| `scans` | integer | 0 to 1,000,000 | yes | `3` | how many radio scans landed |
| `openFailures` | integer | 0 to 1,000,000 | yes | `1` | how many opens failed (each also filed its own `radio_fail`) |
| `listed` | array | at most 8 models, each 1 to 32 chars and unchanged by `scrubModel`, section 5 | no | `["Generic RTL2832U"]` | the models the scan listed, never a serial |
| `sessionSec` | integer | 0 to 2,592,000 | yes | `1800` | how long the session lasted |
| `dropped` | integer | 0 to 1,000,000 | no | `0` | the keyless lines the queue folder's bounds dropped (below) |
| `droppedLocal` | integer | 0 to 1,000,000 | no | `0` | design 55: the keyless lines lost on the PC before they were queued (3.1) |

`dropped` on a keyless kind (this one, `session_env`, `session_fault`): the daily bound counts per radio key, so a keyless line lost to the folder's bounds (200 files, 4 MiB, 14 days) used to be counted only on the machine (issue 4). The sender now counts them under the empty key and says the number on the NEXT keyless message it sends, which is how the site learns that a machine that was offline for days lost lines.

### 3.13 `session_fault`: something the radios depend on failed and no radio is open to carry it (issue 12)

With an SDRplay radio open, a failure of the SDRplay API service is that radio's `radio_recovery`. With none open it used to be said nowhere. No radio key.

| Field | Type | Limit | Required | Example | Meaning |
|---|---|---|---|---|---|
| `v` | string | 1 to 48 | yes | `0.99.109` | |
| `service` | string | `^[a-z0-9]{3,24}$` | yes | `sdrplay` | the application's own word for the service |
| `phase` | string | `start ok gave-up degraded` | yes | `gave-up` | as 3.6 |
| `reasonClass` | string | the classes of 2.1 | no | `driver` | |
| `reason` | string | 1 to 400 chars, section 5 | no | `the SDRplay API service is not running` | scrubbed as 2.1 |
| `dropped` | integer | 0 to 1,000,000 | no | `0` | as 3.12 |
| `droppedLocal` | integer | 0 to 1,000,000 | no | `0` | design 55: as 3.12 |

## 4. Forbidden fields

Every object key in a message, at any depth, is lower-cased and tested against this list; a match REFUSES the message
(`forbidden-field`) whatever the value:

`freq` `hertz` `hz` (as a suffix) `centre` `center` `tuned` `bookmark` `position` `latitude` `longitude` `gps` `ipaddr`
`hostname` `username` `filename` `folder` `decoded` `callsign` `password` `secret`, and the whole keys `lat` `lon` `lng`
`ip` `user` `path` `file` `token`.

(The regular expression, which both sides use verbatim:
`freq|hertz|hz$|centre|center|tuned|bookmark|position|latitude|longitude|gps|ipaddr|hostname|username|filename|folder|decoded|callsign|password|secret|^(lat|lon|lng|ip|user|path|file|token)$`.)

An unknown key that is not forbidden is DROPPED from the stored form and the message is still accepted, so an app one
version ahead loses nothing but the field the Worker has not learned.

Every key of design 55 (1.4) was checked against this rule. A new key must not contain `freq`, `hertz`, `centre`, `center`, `tuned`, `bookmark`, `position`, `latitude`, `longitude`, `gps`, `ipaddr`, `hostname`, `username`, `filename`, `folder`, `decoded`, `callsign`, `password` or `secret`, must not end in `hz`, and must not be exactly `lat`, `lon`, `lng`, `ip`, `user`, `path`, `file` or `token`: `usbHz`, `fileName` and `userName` are refused whole, and so is the exact key `path` (fixtures `refuse-failfacts-forbidden-key`, `refuse-failfacts-path-key`). The rule is narrower than it sounds: `userId` and `filePath` are NOT matched (the whole-key names match only the bare word), so a key named like that would be accepted and stored; the review of a new key is by name, not by relying on this list. No key of design 55 needed a different name. The key the Worker writes, `factsRemoved` (1.4 rule 9), passes the rule too.

## 5. Text rules (the scrub, enforced again on arrival)

Applied to every field a table marks "section 5": `reason`, every `logLines` entry, `model`, `antenna`, `usbHost`, `cpu`, `gpu`, `usbHosts`
entries, and for `first_session` the `sdr` field. No key of design 55 is in this list: none is free text (1.4 rule 10), and `openTrace` is a shape (2.1). A string that fails is a refusal of the whole message, with the code in brackets. The
checks, in this order:

1. (`path-in-text`) a drive path: a letter, `:`, then `\` or `/`, where the letter is not preceded by a letter, digit or
   underscore (so `tcp://` is not one); a network path `\\host\share`; or `\Users\`, `/Users/`, `/home/` followed by anything
   other than `<user>`, case-insensitive, either slash.
2. (`address-in-text`) an IPv4 literal (four dot-separated numbers 0 to 255, not preceded by a letter, digit, underscore or
   dot, not followed by a letter, digit or underscore, nor by a dot and a digit), EXCEPT `127.x.x.x` and `0.0.0.0`, and
   except one that follows the word `version`, `firmware`, `build` or `package` (a four-part version is not an address).
3. (`serial-in-text`) the body's own non-empty `serial`, if 4 or more characters, appearing anywhere, case-insensitive; or
   one of the words `serial`, `serial_number`, `s/n`, `sn`, `_sn` (as a whole word, `_sn` as the end of a word such as
   `airspyhf_sn`), optionally followed by `:` or `=` and spaces, whose following value (up to a space, comma, semicolon,
   closing bracket or quote, after the word `number`, `no`, `no.` or `#` if one follows the key, and without trailing `.` `!` `?` `:`) is
   present and is not exactly `<stripped>`; the values `port`, `ports`, `bus`, `interface`, `cable`, `adapter`, `line`, `lines`, `connection` and
   `communication` are not serial numbers ("serial port COM#"). The reference is `serialInText` in `telemetry-worker/radio-reports.js`, and
   `test-fixtures/radio-text-rules.json` is the parity table every implementation is held to.
4. (`frequency-in-text`) a number with a hertz unit: digits (with `.` or `,`), optional space, then `Hz`, `kHz`, `MHz` or
   `GHz` as a whole word, case-insensitive. The app's scrub turns these into `#`. A processor's clock speed is such a number: `cpu` is sent
   without it.

Lengths: `reason` 400, a log line 240, anything clipped is a refusal, not a silent cut.

## 6. Refusal codes

Stable machine strings, in the order the validator checks: `too-large`, `bad-json`, `unknown-kind`, `reserved-kind`,
`bad-schema`, `forbidden-field`, `bad-install-id`, `missing-field`, `bad-field`, `key-mismatch`, `path-in-text`,
`address-in-text`, `serial-in-text`, `frequency-in-text`, `not-first-session`. The fixtures name the code each refusal
must give; Worker and site return it as `refused: <code>`. The Worker alone adds `site-refused` (the two validators disagree: a bug). Design 55 adds no code: a bad design-55 fact is not a refusal (1.4 rule 9), and the facts are checked before `key-mismatch` on every path, so one message gives one code whichever kind it is.

## 7. `first_session`: the record of a session, sent during the session (L7)

The usage record is sent at the NEXT start, so someone who runs FoxSDR once and leaves is never seen. This message is the
same anonymous record plus the health tokens, sent from inside the first session. (Unchanged from schema 1 except the schema number.)

When: only in the install's FIRST session (`launches` is 1), about 60 seconds after the window is up (`trigger`
`after-minute`), and again at once when a radio fails to open or anything is filed as an issue (`trigger` `on-failure`),
at most once a minute and at most 6 times in the session. Each message carries the health tokens counted SO FAR, so a later
one supersedes an earlier one. An install with Usage reporting off sends none.

It is NOT a usage report and the Worker never writes it where a usage row goes:

* One usage row is one launch, to every reader (`usage.ps1`, the widget, the site's reliability and health pages). A
  `first_session` message is written to its OWN dataset, `foxsdr_firstsession` (binding `FIRSTSESSION`), never to
  `foxsdr_usage`. A test proves it, with a break-it.
* It does not take the health ledger, the stall ledger or the unclean-exit counters: the usage record sent at the next start
  still carries all of them. A reader MUST NOT add the health tokens of a `first_session` row to those of a usage row; they
  describe the same session. Read per (`installId`, `sessionId`) taking the row with the highest `seq`.
* It uses `installId`, never `id`. A Worker that does not know this contract (the one deployed today) answers a body
  without `id` with 400 `bad id` and writes NOTHING, so a first-session record can never become an extra launch on an old
  Worker; the 0.99.95 Worker in `test-fixtures/` is the test of that.

Body fields (the names are the usage record's own): `v` `os` `arch` `launches` `crashes` `sessionSec` `sdr` `modes`
`panels` `plugins` `ch` `first` `fv` `uch` `stalls` `health` `exits_died` `exits_killed` `exits_ended` `exits_unknown`
with exactly the usage record's meaning, limits and "not reported" rules (the Worker uses the same functions), plus:

| Field | Type | Limit | Required | Meaning |
|---|---|---|---|---|
| `trigger` | string | `after-minute` or `on-failure` | yes | why it was sent now |
| `launches` | integer | exactly `1` | yes | the install's first session; anything else is refused (`not-first-session`) |
| `v`, `os`, `arch` | string | as the usage record | yes | |

Maximum body 8,192 bytes. The envelope's `radioKey` is `""` or absent. Response codes as 2.2; the Worker answers 503 when
the dataset binding is missing, so the app retries instead of being told 204 for nothing.

Stored columns (`foxsdr_firstsession`): `index1` = `installId`; `blob1`..`blob15` and `double1`..`double16` exactly as
`foxsdr_usage`, so a reader's SQL works against either; `blob16` = `trigger`, `blob17` = `sessionId`, `double17` = `seq`,
`double18` = `t`. The fixtures pin one row.

## 8. Where each message goes

```
app --(radio_fail, journal kinds, session_env)--> Worker: validate (this file) --forward--> site /api/radiofail: validate again, store
app --(beat with radios)--> Worker: heartbeat row as ever; radio_beat forwarded to the site (memory only, best effort)
app --(first_session)--> Worker: validate (this file) --> Analytics Engine dataset foxsdr_firstsession
```

* The Worker adds nothing about the sender and reads nothing derived from the connection. It forwards the CANONICAL
  message (unknown keys dropped), with `x-foxsdr-relay: <secret>` when the relay secret is set. The site skips only its
  per-address limiter for a request carrying the right secret (every Worker request comes from Cloudflare's addresses); the
  per-install, per-radio and total limits and the whole validation still apply. The site also accepts the same body directly,
  validated the same way, like `/api/crash`.
* The Worker never sees the Diagnostics switch and nothing in it depends on it.
* The Worker writes ONE counter row per `radio_fail` to `foxsdr_radiofail` (`index1` installId, or the word `anonymous` for the form of
  1.2, which a reader counting installs must leave out; blobs `driver`, `reasonClass`, `v`, `forwarded` = `ok` or `fail`; doubles 1): no
  serial, no model, no text, so a count exists even when the site is down, and the site's stored total can be compared against it.
  The journal kinds write no Analytics Engine row.
* The site keeps EVERY accepted body, forever (owner decision). The per-signature caps of the crash store (3 bodies, 100 for a named
  issue) do not apply. It keeps the recent months in its own store and moves older ones, compressed, to an archive directory named by
  one configuration value (decision 13: in production a mount of the NAS); both are read by the pages.
* Erasure. By install id: every message of that install in the store and the archive, and the radios only that install reported. By radio
  key: every message about that radio, from every install and the anonymous ones (the only way to remove an anonymous report).

## 9. Fixture files

`telemetry-worker/test-fixtures/radio-reports/*.json`, one case per file, written by `telemetry-worker/make-radio-fixtures.mjs` (every
accepted case's `canonical` and `row` is written there by hand from this file, never by the validator):

```
{ "name": "...", "about": "...", "expect": "accept" | "refuse",
  "code": "<refusal code>",            // refuse only
  "status": 204 | 400 | 413,
  "request": { ... },                  // the JSON body POSTed to the Worker (a legacy beat for the beat cases)
  "expand": { "path": "body.reason", "length": 20000 },   // optional: grow a string to this many characters first
  "canonical": { ... },                // accept: what is forwarded/stored when it is not the request itself (the beat cases: the radio_beat the site is sent)
  "row": { "indexes": [...], "blobs": [...], "doubles": [...] }   // accept, first_session: the dataset row
}
```

Names starting `valid-` must be accepted, names starting `refuse-` must be refused with exactly `code`, and names starting `drop-` (`"expect": "drop"`) must be CHECKED, answered 204 and then DROPPED: not forwarded, not stored, not counted (1.3). `MANIFEST.sha256`
beside them lists each file's SHA-256 (of the file with CRLF turned into LF, so an autocrlf checkout agrees; a reader of the manifest itself splits it on `\r\n` as well as `\n`, because an autocrlf checkout gives the manifest CRLF too); the site keeps a copy of the
directory (and of `radio-text-rules.json` and `radio-journal-spec.json`) and its test fails when the copy and the manifest differ.


The fixtures of design 55 (written by the same script): `valid-failfacts-full` (a `radio_fail` carrying every new fact), `valid-failfacts-identified-fx-serial`, `valid-failfacts-opentrace-numeric-serial` and `valid-radio-open-opentrace-numeric-serial` (serial `5000` and a 5000 ms step: accepted, the open record kept), `valid-failfacts-degraded-resend` (the degraded form of 2.2); one `valid-*-facts` file for each journal kind that gained keys (`valid-radio-found-usable-facts`, `valid-radio-open-ok-facts`, `valid-radio-settings-facts`, `valid-radio-stream-facts`, `valid-radio-close-facts`, `valid-session-env-facts`, `valid-session-end-facts`, `valid-session-fault-facts`); and the accept-with-removal fixtures of RULE A, `valid-failfacts-removed-*` and `valid-radio-*-removed-*` / `valid-session-env-removed-*`, whose `canonical` is the request without the removed keys and with `factsRemoved` naming them (a bad `usbId`, a negative, text or fractional `winErr`, an upper-case, over-long, spaced or out-of-list word, an `openTrace` that is not `step:ms` pairs, an `openTrace` step that is a program's or a person's name or a port location, a `heldRefusals` that is a string, has nine entries or an entry outside the ten words, a `tuner` outside its four words, `requestedSps` alone or with a removed `rateOutcome`, several bad facts at once). `valid-radio-settings-requestedsps-refused` keeps `requestedSps` with `refused`, and `valid-failfacts-canonical-with-factsremoved` is a Worker's stored form fed back in: the Worker's `canonical` for it has no `factsRemoved`, and its `siteCanonical` (the form the SITE must store) keeps it; LANE S MUST ACCEPT IT. A fixture may carry `siteCanonical` besides `canonical`. The REFUSALS that remain are those of fields that existed before design 55: `refuse-failfacts-forbidden-key`, `refuse-failfacts-path-key`, `refuse-failfacts-bad-fact-and-key-mismatch` and `refuse-radio-open-bad-fact-and-key-mismatch` (`key-mismatch`), `refuse-failfacts-bad-fact-and-bad-field` and `refuse-radio-open-bad-fact-and-bad-field` (`bad-field`), `refuse-radio-found-usbid-shape`. The radio-failure accept fixtures of design 55 are named `valid-failfacts-*`, NOT `valid-radio-fail-*`: the application's test `tests/test_radio_reporter.cpp` builds a message from the inputs of every `valid-radio-fail-*` fixture and cannot yet produce these facts. Both sides keep the same files: the site's copy of the directory and of `radio-journal-spec.json` (which gains `failFacts` and, for each fact, `fact`, `words`, `requires`, `steps`, and `factsRemovedMax`) must be replaced, and its own validator must learn the keys and rule A, in the site lane.

## 10. What an install with Usage reporting OFF still sends

## 10. What an install with Usage reporting OFF sends


**From 0.99.115: NOTHING (owner's decision of 2026-11-24, reversing decision 12). With Usage reporting switched off the journal, the
environment record, the first-session record, the running-now beat, the usage record AND the radio failure report are all NOT sent, and any
failure report queued is deleted when the switch goes off. With the Updates switch and Diagnostics off as well, the program contacts no
server of its own; what a person presses (the plugin store, the bug or feature page, an installer download) is their own act. The beta-tester report and the portal-link exchange of a
tester code that is already set (Classic window; no sender of that kind exists in the new window) post on their own, so they too wait for Usage reporting to be ON.** Versions
0.99.109 to 0.99.114 still send the anonymous radio failure report described next, and the server keeps accepting it.

**Rule R applies to section 10 too: nothing noted while a data switch was OFF is ever sent after it is turned ON again.** Switching Usage reporting off clears the whole usage family (journal, counters, ledgers, scans, session flags, log lines, the Classic window's tester session report and its queue) and the ON edge starts from empty with a new install id and a new session. Switching Diagnostics off forgets the words an issue report waits for, and every crash or freeze report on disk that no sweep has settled (including one written while Diagnostics was OFF) gets a `local-only` sidecar and is never uploaded, even after Diagnostics is switched ON again. Each edge of either switch is saved to `config.json` at once (the engine's keeper does not wait for the 2-second debounce), in both windows (the Classic Diagnostics tick ends in the same engine function). With Usage reporting OFF the Classic window's tester session report is not built or sent and the tester panel says so.

**Two running copies on one profile.** The copy that holds the settings lock is the only one that collects, sends or checks for updates; a copy without it keeps both data families off for its whole run (no identifier, no ledgers, no queue folder, no beat, no failure report, no crash-report sweep, no update check), deletes none of the holder's files, and serves its window a half that says Diagnostics and the update check are off. No copy writes the consent fields (the Usage switch, the identifier and the counters under it, the pending record, the Diagnostics and update-check switches) from memory in an ordinary save: they are written only by a click, as a merge into what is on disk, and by an identifier minted at a first start. The holder looks at the file twice a second and adopts a switch-off made in either copy as the same edge a click makes; before every send the disk is asked and OFF on disk wins over ON in memory. Known limits: a send already past that check when the OFF arrives is not recalled; the Classic tester report follows the engine's Usage fact, so for about a second after another copy's OFF a queued tester report can still go; there is no lock between processes around a write, so two writes in the same few milliseconds can lose one (a switch-off made in the holder can then be undone until the person clicks again; a click made in a copy without the lock is re-checked twice and rewritten); a second copy that crashes in its first moments can write a crash report the holder may upload.

The rest of this section is what those earlier versions sent. One list, because it was what the privacy page said. With Usage reporting switched off the journal, the environment record, the
first-session record, the running-now beat and the usage record were NOT sent. What WAS still sent, always (decision 12), was a radio failure
report, and only when a radio did not open, containing: the driver word, the radio's model and its SERIAL NUMBER, its firmware and library
version where known, the driver's reason for failing with serial numbers, user names, host names, quoted names and frequencies removed and
every file path replaced by `<path>`, a class word for the reason, which call site opened it, how many times this radio has failed in this
run, how long the open took and the sample rate asked for, whether the user had already moved on, how many failures were not sent because of
the daily limit, whether Diagnostics was on, up to 40 radio-related lines of the log (scrubbed the same way), the FoxSDR version, the install
channel and the update channel, the operating system and build, the processor architecture, the seconds since FoxSDR started and a random
number made for that one message. From design 55 (0.99.115) the failure report, now sent ONLY with Usage reporting ON and an install id (the anonymous form below is not sent by 0.99.115 or later), also contains, where the application knows them (2.1): the step of the open that failed, the Windows error number and the SDRplay API error number of that step, a one-line record of the steps and their times in milliseconds, the RTL-SDR tuner chip, whether the radio was on the USB bus at that moment, its USB vendor and product id, which kind of driver holds it and the Windows device problem code, the SDRplay service's state and start type, how many devices the driver listed, the KIND of program holding a busy radio (never its name), the USB link speed class and how many hubs lie between the radio and the host controller, the lowest and highest sample rate the driver listed, which settings the driver refused while the radio that failed to open was opening (`heldRefusals`: words from a fixed list of ten, never a value or a sentence) and how many events were lost on the PC before they could be sent (`droppedLocal`, which every kind carries). If the Worker throws away a fact that fails its rule it says so in the stored report, by the fact's name only (`factsRemoved`), never its value. None of these is the radio's USB port location, another USB device, a program's name, a user or computer name, a path, an address or a frequency; the port location stays on the PC. The serial number in it may then be one FoxSDR MADE for a radio that has no usable serial of its own (1.5), sent like a real serial and only with Usage reporting ON; the made numbers are deleted when Usage reporting is switched off, as the install id is. The anonymous report of 0.99.109 to 0.99.114 described in the list above carries none of these facts and no made serial. The anonymous form (0.99.109 to 0.99.114) contains NO install identifier, session identifier or sequence number, so two such reports cannot be
tied together except by the radio's own model and serial; as with every report the network necessarily shows the sender's address to the
Worker, which does not read, log or store it. Never: a tuned or centre frequency, a bookmark, a file or recording name, anything decoded, a
position, an IP address or host name, a user or computer name, a path. Such a report is kept indefinitely and cannot be erased by install id
(it has none); it is erased by quoting the radio's serial. (A report with an install id, from 0.99.115 on, is erased by that id or by the radio's serial; for a made serial, quote the number the application shows in the radio's information as "Number made by FoxSDR", or any of the numbers it lists.)

The anonymous report in the list above is the form of versions 0.99.109 to 0.99.114 only: they send it and the Worker keeps accepting it. No version from 0.99.115 sends it, so no design-55 fact and no made serial travels in it. What is NOT sent with Usage reporting OFF, by design 55, in one line: every fact the journal kinds and `session_env` gained (`ended`, `requestedSps`, `rateOutcome`, `firstSampleMs`, `rxState`, `seen`, `askedBy`, `side`, `powerPlan`, `usbSuspend`, `sdrplayDll`, `sdrplaySvc`, `uhdRuntime`, `cpuLoadPct`, `memFreeMb`, and the journal's copies of the radio facts), because the journal is off with the switch. The `radio_fail` facts of 2.1 and the made serial are not sent with Usage OFF either: with Usage OFF nothing is sent.

## 11. Deploy order, and what the Worker deployed today answers

NOTHING here is deployed as of 2026-11-17. **0.99.109 SENDS** (owner decision of 2026-11-17: `kRadioReportsLiveSend` is `true` in the app). The order (owner, engine merge 11): **1. the Worker first, deployed for the tester period WITHOUT a site address** (`wrangler deploy`, after `wrangler secret put RELAY_TOKEN`, no
`SITE_INTAKE_URL`): it validates every message and answers `503`, so every copy of the app keeps its messages and tries again on the back-off of 2.2; **2. on release day, the site; 3. then the Worker
again WITH the site address; 4. then ONE real message proved end to end; 5. then the public release.** A build that sends is therefore safe to give to testers before the site exists, and nothing is lost: the kept messages go out
once the Worker has the site behind it. A test, a drive or a CI run never sends
anything off its own computer (`src/core/report_send_guard.hpp`: a destination other than 127.0.0.1, localhost or ::1 is refused unless the run is a real
user's, so `ctest` and the drives cannot reach the Worker). The app tolerates the Worker of today and a site that is not up, from tests over a loopback stand-in
(`tests/test_radio_reports_send_on.cpp`): `400 bad id` is kept and retried with the back-off of 2.2 (one attempt, then 1 minute, 5 minutes, 1 hour, then every
6 hours), never dropped and never retried in a loop; 502 and 503 are the same; a message not delivered in 14 days is dropped and counted; quit is held for at
most the 1.5 seconds the engine gives the last send. **The beat's `radios` field (3.10) is NOT sent by 0.99.109** (`radioreport::kBeatCarriesRadios` is false): the approved privacy text says the beat is the install
identifier and the version and nothing else, and that serial numbers are removed from everything but the radio reports; a beat naming radios by model and serial would
contradict it. The Worker's reader and `HeartbeatSender::setRadios` are kept; sending it needs the owner to approve a sentence first. The Worker deployed today (test-fixtures `worker-0.99.95.js` stands for it; the real one is not read) answers:

| Message | Answer today | Writes |
|---|---|---|
| any message with `kind` and no `id` (every kind here) | `400 bad id` | nothing |
| a beat with `radios` | `204` | the beat row, id and version only: the extra field is ignored |
| a usage record with `window` | `204` | the usage row as ever; the field is ignored |
| a `radio_fail` without `installId` | `400 bad id` | nothing |

The text `bad id` and status 400 are the literal answer of the Worker's own source (`telemetry-worker/worker.js`, `return new Response('bad id', { status: 400 })`, and the kept copy `test-fixtures/worker-0.99.95.js`); `radio-reports.test.mjs` pins that every valid message sent to that copy is answered exactly that (issue 8: the sender's literal was checked against the Worker's source, not against the deployed Worker, which was not read).

So an app released BEFORE the Worker loses every radio report with a visible 400 that the sender keeps and retries on a 5xx but deletes on a
400: the sender must treat `bad id` (the old Worker's literal text, not `refused: ...`) as "the Worker is not ready": keep and retry with
the back-off of 2.2, never delete. Once the new Worker is live and the site is not, the Worker answers 502 and the app keeps and retries.

### 11.1 Does the site refuse or drop a key it does not know? (read at commit `9bf377f`)

DROPS, on both paths (re-read in brief 59 from the git objects of `9bf377f`). FAILURE PATH, `radiofail.go`: `validateRadioFail` takes `m["body"]` (line 462) and reads it by NAMED field into `var b RadioFailBody` (line 475; the struct is at line 305, its last optional field `Dropped` at line 318); a key it has no field for is never read, so it is lost without a refusal. The only refusal by key name on that path is the forbidden-key walk of the whole message, `if radioFailHasForbiddenKey(m)` (line 402), which no key of design 55 and not `factsRemoved` trips. JOURNAL PATH, `radiojournal.go`: the validator walks `spec.Fields` only, for the checks (lines 236 and 243-246, `rjValue`) and for the stored form (`canon`, lines 262-266), so a body key that the embedded table lacks is neither checked nor kept, and it too refuses nothing; its only refusal by key name is the same forbidden-key walk (line 187). Neither path knows `factsRemoved` or any design-55 key: they are lost silently until the site is deployed with the new validator, and an incoming `factsRemoved` from the Worker is lost the same way (which is why rule 9 of 1.4 tells the site to keep it). The order of deploys is therefore a completeness order, not a safety order: the Worker first is safe (nothing refused, nothing wrongly stored), the new site next (the facts and `factsRemoved` start to be stored), and the application only after both (any fact sent earlier is lost without a trace).

## 12. What the app lane builds from this

See `docs/multi-radio-records/radio-reports-2.md`, "APP HAND-OFF" (and `radio-reports-1.md` section 5 for the failure call sites).

Design 55 (0.99.115), in the order of its lanes: W (this document, the Worker, the fixtures), then the site (lane S), then the application lanes. The Worker and the site are deployed before an application that sends a new key ships (section 11); the application ships only with the privacy text the owner has read.

| Lane | Design section | Application sends (keys of this contract) | Usage OFF |
|---|---|---|---|
| E1 "every open tells its whole story" | 1 | a patch Radio part writes start, ok, settings, stream and close like a receiver (trigger `patch-radio`); `radio_close` `ended`; `radio_settings` `requestedSps`, `rateOutcome` (a coerced rate is no longer written as a refusal); `radio_stream` `firstSampleMs`, `rxState`; a sound card that opens is reported like a radio (driver `soundcard`); `droppedLocal` on `session_end` and the next event | none (nothing is sent) |
| E2 "why an open failed" | 2 | `radio_fail`: `step`, `winErr`, `apiErr`, `openTrace`, `tuner`, `onBus`, `usbId`, `boundDriver`, `problem`, `svcState`, `svcStart`, `devCount`, `heldBy`, `usbLink`, `hubDepth`, `ratesMin`, `ratesMax`, `heldRefusals`; `radio_open` ok: `openTrace`, `tuner`, `usbLink`, `hubDepth`, `devCount`, `ratesMin`, `ratesMax`; `radio_found`: `usbId` for EVERY USB radio (and none for a radio that is not on USB) and `boundDriver`; the lane's test proves both. `openTrace` is only `step:ms` pairs of words of the `step` list; `heldRefusals` is only words of the `refused` list; the application's own scrub of the free-text fields (`reason`, the log lines) strips port locations and device ids BEFORE they are sent (the Worker cannot recognise them, section 5). The words of `step`, `tuner`, `boundDriver`, `svcState`, `svcStart`, `heldBy` and `usbLink` are the lists of 2.1: a word outside them is removed by the Worker, so the lane adds a word to the contract (and the Worker and site) BEFORE it sends it. Firmware and library versions on success and on failure (2.1; today only the Airspy HF+ sends `firmware`) | none: with Usage reporting OFF nothing is sent; the facts travel only with Usage ON |
| E3 "FoxSDR-made serial" | 4 | the made serial in `serial` (1.5), on every kind of the radio, with the scan row carrying the port location ON THE PC only; "Number made by FoxSDR" in the radio's information with a copy key | none: with Usage reporting OFF nothing is sent, and the made numbers are deleted when it is switched off |
| E4 "less noise, more of the picture" | 3 | `radio_found` `seen` (a scan line only for a radio that is new or changed, one when it leaves); `radio_settings` `askedBy` and `side` for a refused command; `session_env` `powerPlan`, `usbSuspend`, `audioClass`, `sdrplayDll`, `sdrplaySvc`, `uhdRuntime`; `radio_open` ok `cpuLoadPct`, `memFreeMb` | none (nothing is sent) |

`droppedLocal` goes on every kind (1.4 rule 7). Each lane builds only keys of this document, with the shapes of 1.4, and adds the matching `valid-*` fixtures' inputs to the application's own fixture test when it can produce them (the `valid-failfacts-*` fixtures are the list of what `radio_fail` may carry).

## 13. `install_outcome`: the installer says an install did not finish

Sent by the installer (never by the program), only when `installer/cascade.iss` has `#define ReportInstallOutcome` (it is a commented line: the report is OFF until the release lane removes one semicolon, and the approved privacy wording must say so first). The installer runs before the program has ever run, so it has no install id, no session id and no sequence number; its message is the anonymous form's envelope with only a random message id:

```
POST https://telemetry.foxsdr.com/        Content-Type: application/json
{"schema":2,"kind":"install_outcome","messageId":"<16 lower-case hex>","t":0,
 "body":{"outcome":"failed"|"cancelled"|"blocked","appVersion":"0.99.109","windows":"10.0.22631"}}
```

| Rule | Value |
|---|---|
| envelope | `schema` 2, `messageId` `^[0-9a-f]{16}$` required, `t` exactly `0`; NO `installId`, `sessionId`, `seq`, `radioKey` or `age` (a message with any of them is `bad-field`) |
| `body.outcome` | exactly `failed`, `cancelled` or `blocked` (a successful install is never reported: the first run's usage report is its trace) |
| `body.appVersion` | `^[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,5}$`, the version being installed |
| `body.windows` | `^[0-9]{1,2}\.[0-9]{1,2}\.[0-9]{1,6}$`, major.minor.build |
| any other body key | refused (`bad-field`): this kind does NOT drop unknown keys, because it must carry nothing but these three |
| size | 4,096 bytes |

The Worker validates it, forwards the canonical form to the site (a `synthetic` marker drops it, 1.3), writes nothing to Analytics Engine. The site keeps a COUNT per UTC day and (outcome, appVersion, windows) and the last 100,000 message ids (so a retry whose answer was lost counts once), nothing else, and shows the counts on `/admin/installs`. The site's per-address limit for the anonymous `radio_fail` applies. What cannot be reported at all: an installer Windows blocks before it runs (SmartScreen, an antivirus, a policy, a download that never finished) runs none of the installer's code.

## 14. The 17 issues of the application lanes, and the one answer to each

Written by must-fix lane E (2026-11-17). "App" means the application changed in the same commit.

| # | Issue | Answer |
|---|---|---|
| 1 | ring lines carry a level word the pattern cannot match; two-word prefixes | the contract is right, the app already conforms: the sender removes the level word and leaves two-word prefixes out. Stated in 2.1; two refusal fixtures |
| 2 | no kind for a session that ended with no radio | `session_end` added (3.12, the table, the Worker, the site); fixtures |
| 3 | the test marker | `synthetic: 1` is an optional envelope member and the Worker (and the site) DROP it (1.3); the usage record and the beat the same; app: every kind carries it from a synthetic run |
| 4 | `dropped` cannot be said without a radio key | allowed on `session_env`, `session_end`, `session_fault` (3.12); app: keyless drops are counted and said on the next keyless message |
| 5 | `seq` order is not time order | a page orders by `t` and `age`, never `seq` (3.9); the site's views were read and sort by time |
| 6 | `scrubUploadLine` turns "serial port" into "serial <stripped>" | accepted as harmless, stated (2.1); both forms are valid fixtures |
| 7 | the band edges are the application's | the edges are in 3.3 |
| 8 | `bad id` was read from the contract, not from the Worker | read from the Worker's own source and the kept 0.99.95 copy, pinned by a test (11) |
| 9 | `refused` has no `frequency`, nothing for other controls | `frequency` and `other` added to `refused`; app: sends `refused` for every control |
| 10 | a refusal of the radio versus a typed out-of-range value | `refusedClass` (`radio`, `range`) added (3.4); app: always sends it |
| 11 | `what` words; `pllunlocked` is sent with `gave-up` | the words are listed (3.6); phase `degraded` added and the app sends it for `pllunlocked` |
| 12 | a service state with no radio has nowhere to go | `session_fault` added (3.13); app: sends it when no radio is open |
| 13 | `dropped` also counts folded repeats | the wording is "not sent" (3.1); the site's text says the same |
| 14 | `firmware` for the Airspy HF+ only | stated in 2.1; nothing changes |
| 15 | no class for a USB transfer failure | `transfer` added to the classes (2.1, 3.6); app: stops sending it as `control` |
| 16 | no class for an RTL-SDR tuner or demodulator fault | `tuner` added; app: stops sending it as `control` |
| 17 | a close with no open (the sweeper) | the Worker and the site accept it and show it (3.7); fixture |
