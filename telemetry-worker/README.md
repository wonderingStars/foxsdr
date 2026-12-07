# FoxSDR usage endpoint

Receives the anonymous, opt-in usage report described in
[../PRIVACY.md](../PRIVACY.md). One report per launch, describing the session
that just ended.

## Deploy

    npx wrangler deploy

**Deploy the Worker before shipping an application that sends `stalls`, `health`
or the unclean-exit split** (see *Display stalls*, *Failures that are not crashes*
and *Unclean exits by cause* below). The
change is additive - blobs and doubles are appended after the existing columns,
and a record without the field is still accepted exactly as before - so the order
is not a matter of breaking anything. It decides what is *lost*: an application
that reports a count to the old Worker gets a 204 and the old Worker discards the
field, and the application, having been told its record was accepted, forgets the
count. Worker first loses nothing; application first loses the counts of every
session until the Worker is deployed. (`worker.test.mjs` runs this against the
0.99.63 Worker kept byte for byte in `test-fixtures/`: a 204, the field gone, the
row exactly what a record without it writes.)

**A word added to the failure vocabulary is the same case, and is added to
`worker.js` first**: the Worker drops a word it does not know, so a client that
sends one before the Worker has it loses that count (and nothing else - the rest
of the record, and the other counts in the string, are stored). Slow frames and
recoveries (`slow.*`, `recovered.*`) are exactly that case: 0.99.64 shipped the
failure counts and the Worker that goes with them (kept byte for byte in
`test-fixtures/worker-health-counts.js`), and 0.99.65 adds the two new families, so
**this Worker is deployed before 0.99.65 ships** - the 0.99.64 Worker drops every
`slow.*` and `recovered.*` word it is sent. The same is true of **0.99.73**, which
adds one word, `recovered.audiolead` (the audio buffer was made deeper because the
computer fell behind): deploy this Worker before it ships (the release preflight
asks for `-WorkerDeployed`), or the count that says whether the deeper buffer ever
fires is dropped. The Worker as 0.99.67 shipped it, kept in
`test-fixtures/worker-0.99.67.js`, is the one `worker.test.mjs` shows dropping it.
And again for **0.99.100**, which adds `recovered.viewport` (the graphics driver
refused FoxSDR a second OpenGL window part-way through a session, and every page was
kept inside the main window from then on - the "map vanished" reports of 2026-10 from
two Intel UHD machines, which no crash or freeze report could ever carry because the
program keeps running) and eighteen more words for the handled faults a survey of
2026-10-28 found - `readerleak`, `closeleak`, `linkstranded`, `streamrestart`,
`tunerretry`, `latecall`, `scanlimit`, `usbstuck`, `ratesdefault`, `gainrefused`,
`ppmrefused`, `iqfilegone`, `cataloguebad`, `catstop`, `filekept`, `takeheader`,
`sentinelgone`, `displaywatch`: deploy this Worker before 0.99.100 ships. And for
**0.99.107**, which adds the `setup.<kind>.<family>` event: what the first-run radio
check found on the computer (usable, wrong driver, vendor software missing, not
listed, no radio on the bus, not checked), the answer to why a computer that never
opened a radio has none. Deploy this Worker before it ships, or the findings are
dropped (the rest of the record is still taken); `worker.test.mjs` shows the 0.99.67
Worker doing exactly that. `usage.ps1` prints them under "Why there is no working
radio".

The release that carries the per-thread watchdog (docs/engine-stage4.md 6.27) adds one more, `recovered.threadwedge` (a worker thread stopped answering and the watchdog reported it by name): the same rule - deploy this Worker before that release ships, or the count of how often a worker wedges in the field is dropped. (Nothing was deployed by the change that adds the word.)

The release that carries the plugin containment (docs/engine-stage4.md 6.28) adds four more, `recovered.pluginfault` (the host absorbed a fault inside a plugin's call), `recovered.pluginquarantine` (a plugin was switched off for the session), `recovered.pluginwedge` (a plugin call never returned, or an unload timed out inside one) and `recovered.pluginoveruse` (a plugin call overran its budget; once a session): the same rule - deploy this Worker before that release ships, or those counts are dropped. The words carry no plugin id; which plugin it was is in the crash reports' `blamed-plugin` fields, not here. (Nothing was deployed by the change that adds the words.)

Merging master's 0.99.100 into the engine branch (docs/engine-merge-0.99.100.md) joined those five words (the four above and `recovered.threadwedge`) to master's thirty-three, so the Worker's family is thirty-eight words, in master's order and then the branch's; every one is also an issue report (core/issue_report.hpp). Deploy-before applies to the whole union: the branch's release ships after a Worker that has all thirty-eight (`worker.test.mjs`, the merged-vocabulary test).

**The companion-program words (engine fixes 7)**: `recovered.companioncrash`, `recovered.companionstall`, `recovered.companionbreak` and `recovered.companiongaveup` (a program a plugin runs beside FoxSDR ended, stopped answering, lost its link, or was given up on; plugin_abi.h `report_fault`). The Worker file in this tree lists them, and NOTHING WAS DEPLOYED. The app sends them only while `kCompanionFaultReportsOn` in `src/core/companion_fault.hpp` is true, and it is false: deploy this Worker first, confirm it accepts the four words, then flip that one constant in the release that should send them.

**The update-step words (0.99.118): DEPLOY THIS WORKER BEFORE 0.99.118 SHIPS.** One new event, `upd_step.<step>`, with six words: `shown`,
`download`, `verified`, `install`, `notnow`, `off` (a newer version was offered on screen; Download was pressed; a download matched its checksum;
Install was pressed; "Not now" was pressed; the Updates tick is off). Each is counted once a session, behind Usage reporting and Diagnostics like
every other count. Counts only: no version, file name or time. A Worker that does not know the words drops them and still answers 2xx, so the
application forgets them. `worker.test.mjs` shows the 0.99.95 Worker doing that. The site's `health_vocabulary.json` needs the same entry, or its
admin pages drop the words. (Nothing was deployed by the change that adds the words.)

**The early-warning words are the same case again** (field-early-warning): `recovered.devlatch` (an SDRplay
stream failure latched the source) and `recovered.softgl` (the window is drawn by the software OpenGL
renderer) are new words of the `recovered` family, so **this Worker is deployed before the application that
sends them ships**. The Worker as 0.99.95 shipped it, kept byte for byte in `test-fixtures/worker-0.99.95.js`,
is the one `worker.test.mjs` shows dropping them. The site's `health_vocabulary.json` carries the same two words.

**The stage words are the same case once more** (field-early-warning): `reached.<stage>` - `launched`,
`window`, `enumerated`, `streaming`, `audio`, `webspectrum`, `working` - says how far a session got and
whether it achieved a working radio, and is a new EVENT of the vocabulary (the first one in the written
order), so **this Worker is deployed before the application that sends them ships**: the 0.99.95 Worker,
kept in `test-fixtures/worker-0.99.95.js`, drops every one of them (the record is still taken, and a record
of nothing else is "not reported" there). They add no column: they ride in `blob13` as `reached.launched=1,
reached.window=1,...` and are counted by none of `double6`..`double12`.

## The columns of `foxsdr_usage`

Written in `worker.js`; never renumbered, because a column that changes meaning
corrupts every row written before.

| Column | Holds |
|---|---|
| `index1` | install id (random, made on the user's machine) |
| `blob1` | application version, up to 48 characters |
| `blob2`, `blob3` | operating system and build, architecture |
| `blob4` | SDR model: no serial number and no network address - the client strips them, and since 2026-10-24 the Worker drops any token that could still be one (`scrubModel`), storing `other` when nothing is left |
| `blob5`, `blob6`, `blob7` | most-used demodulator, installed plugins, panels opened |
| `blob8`, `blob9`, `blob10` | install channel, first-run day (UTC), version that created the id |
| `blob11` | `'1'` when this client sent a display-stall count, else `''` |
| `blob12` | `'1'` when this client sent failure counts (`health`), else `''` |
| `blob13` | the counts, `token=count,token=count` from the fixed vocabulary, canonical order: failures, then `slow.<scope>.<tier>`, then `recovered.<what>`; `''` when nothing was counted - meaningful only where `blob12 = '1'` |
| `blob14` | `'1'` when this client sent the unclean-exit split by cause (`exits_died`, `exits_killed`, `exits_ended`, `exits_unknown`), else `''` (0.99.69) |
| `blob15` | the **update channel** setting, `stable` or `beta` (field-early-warning, from 0.99.96); `''` when the client did not send it or sent anything else. Not `blob8`: that is where the copy came from (store, installer...), this is which releases it asked to be offered (`AppConfig::updateChannel`, since 0.99.88). The site splits each version's crash, freeze and health rates by it. **Always ask with `blob15 != ''`; `''` is "not reported", never "stable".** Deploy the Worker before the application that sends `uch`: the old Worker answers 204 and drops it. |
| `double1` | launches since install (lifetime) |
| `double2` | unclean exits since install (lifetime) |
| `double3` | length of the session the record describes, seconds |
| `double4` | seconds in the most-used demodulator |
| `double5` | display stalls this record carries (per row, not a lifetime figure) - meaningful only where `blob11 = '1'` |
| `double6` | radio opens that failed: the sum of every `radio_fail.*` count in `blob13` (per row) - only where `blob12 = '1'` |
| `double7` | radio opens that succeeded: the sum of `radio_open.*` (per row) - only where `blob12 = '1'` |
| `double8` | opened radios whose samples reached the display: the sum of `radio_data.*` (per row) - only where `blob12 = '1'` |
| `double9` | sessions in which the speakers played: the sum of `sound_ok.*` (per row) - only where `blob12 = '1'` |
| `double10` | slow frames: the sum of every `slow.*` count in `blob13` (per row) - **measured only from 0.99.65** (see the rule below) |
| `double11` | slow frames of a second or more: the sum of the `slow.*.1s` and `slow.*.5s` counts (per row) - measured only from 0.99.65 |
| `double12` | recoveries: the sum of every `recovered.*` count in `blob13` (per row) - measured only from 0.99.65 |
| `double13` | unclean exits that were a fault in the application - **died** (lifetime, never reset) - only where `blob14 = '1'` |
| `double14` | unclean exits ended from outside while the application was working normally - **killed** (lifetime) - only where `blob14 = '1'` |
| `double15` | unclean exits that were the operating system closing the session - **ended** (lifetime) - only where `blob14 = '1'` |
| `double16` | unclean exits with no evidence of how they ended - **unknown** (lifetime) - only where `blob14 = '1'` |

`blob16` is the `window` word (`new` or `legacy`) and `blob17` (0.99.119) is `exit_phase`: the phase the PREVIOUS session
had reached when it ended without finishing - `starting`, `building-app`, `creating-window`, `first-frame`, `running`,
`shutdown-saving`, `shutdown-receiver`, `shutdown-plugins`, `shutdown-marker`, `shutdown-window` or `finished`, with
`.signal` after it when a signal ended the process (Linux). Each is written only when there is something to write (`blob16`
is `''` on a row that has `blob17` and no window word). A client sends `exit_phase` only on the record that counts that
unclean ending, and only with Usage and Diagnostics both on: a row without it means *not said*, never *ended cleanly*.
Deploy the Worker before the application that sends it: an older Worker answers 204 and drops it.

`blob18` (0.99.119) is `plugin_menus`: which plugin menus the new window was using, `simple` or `expert`. Written only when the client
said one; `blob16` and `blob17` are then written too (`''` for "did not say"), so the number does not move. To count how many
installs use each, take the newest row of each install that has `blob18 != ''`; a row without it means *not said* (an older
application, or the legacy window), never Expert. The `first_session` record does not carry it. Deploy the Worker before the
application that sends it: an older Worker answers 204 and drops it.

Column budget: Analytics Engine allows 20 blobs and 20 doubles a row. `blob1`..`blob15`
and `double1`..`double16` are used (`blob16`, `blob17` and `blob18` as above): 2 blobs and 4 doubles are free. Slow frames and
recoveries took no blob (they ride in `blob13`) and three doubles; the unclean-exit split
took one blob (its marker) and four doubles. (The 16 KB limit on a row's blobs is
nowhere near: `blob13` is never more than 832 characters.)

### Unclean exits by cause

`double2` has always been the number of sessions that never wrote the clean-exit
marker, and that is four different things: the application failing, a task ended
from outside (Task Manager, `taskkill`, an installer, a closed console window),
the operating system closing the session (a log off, a shutdown), and an ending
nothing can explain (a power cut, Diagnostics off). The record carries the four
classes beside it as `exits_died`, `exits_killed`, `exits_ended` and
`exits_unknown` (PRIVACY.md, *How an unclean exit ended*; the rule that sorts an
exit into a class is `src/core/exit_cause.hpp` in the application). **Every
unclean exit from 0.99.69 on is in exactly one of them, so their sum is the
unclean exits counted since then and `double2` minus the sum is how many came
before the split existed.** They are written to `double13`..`double16`, with
`blob14` as the marker.

**An unwritten split is not zero.** This follows the convention the stall count
and the failure counts set - a marker blob that is `'1'` only when the client sent
the field, and doubles that hold 0 otherwise - and not a second one (`-1` in the
doubles would have been two ways of saying one thing). A row from an application
older than 0.99.69, from a Worker that did not know the fields, or whose split was
not usable has `blob14 = ''` and four zeros that mean *not measured*, never *none
ended that way*. **Always ask about the split with `blob14 = '1'`.**

**Validation.** All or nothing, and strict like `stalls`: the four must all be
present and each a JSON **number** that is finite and not negative (`"1"`, `true`,
`null`, arrays and objects are not usable); a fraction is floored and a value above
1,000,000 (the bound `double2` has) is clamped. A split whose four add up to **more
than `crashes`** was not written by the application - a class is only ever counted
together with an unclean exit - and is treated as not reported. An unusable split is
`blob14 = ''`, the doubles are 0, and the rest of the record is still written. A
heartbeat carrying the fields is still just a heartbeat.

**They are lifetime counters, like `double2`**, so a window's figure is a *difference*
and never a sum: for each install, the highest value among its rows of a version
minus the lowest, summed over the installs (`usage.ps1` and the site's reliability
page do this; the install id is grouped by in the query and never selected). That
counts the exits between an install's first and last report of a version, so the
denominator for a share is the sessions whose end is on record - an install's
sessions of that version, minus one.

**Deploy the Worker before an application that sends the split is released.** The
old Worker answers 204 and drops the four fields, and the application, told its
record was accepted, has nothing to resend. Every row written until the Worker is
deployed has `blob14 = ''` - those sessions are unmeasured, whatever the client sent -
and because the counters are cumulative, the exits that happened in between show up
in the first row written after the deploy, which a per-version difference then
attributes to that row's version and not to the sessions they came from. Worker
first loses nothing. `worker.test.mjs` holds the old behaviour against the 0.99.67
Worker kept byte for byte in `test-fixtures/worker-0.99.67.js`.

### Display stalls

A freeze the hang watchdog classifies as the display driver's rather than the
application's (`kind: stall`) is never uploaded, so how often it happens was
invisible. The record carries one integer, `stalls`: the number the application
has counted and the server has not yet been told. `double5` holds it and
`blob11` says whether it was sent at all.

Both columns, because every row written before this existed, and every row from
an old client, has no value in either, so the count alone cannot tell *reported
zero* from *never reported* - and a reader that counted the latter would print a
confident zero for something nobody measured. (What an unwritten column reads
back as is not documented by Cloudflare, and nothing here relies on it: the
marker is a value that is only ever *written* when the field was sent.) Always
ask about stalls with `blob11 = '1'`.

Validation: only a JSON **number** counts (`"3"`, `true`, `null`, arrays and
objects do not); a negative or non-finite value is not usable; a fraction is
floored; anything above 100000 is clamped to it. An unusable value is treated as
*not reported* (`blob11 = ''`, `double5 = 0`) and the rest of the record is still
written - a bad optional field must not cost a session's length. A heartbeat
carrying a `stalls` field is still just a heartbeat.

Because the application carries a count until a record carrying it is accepted
(HTTP 2xx), `double5` is a per-row *delta*: a window's total is `sum(double5)`,
not a maximum.

### Failures that are not crashes

A radio that would not open, no sound output, an update or a plugin install that
failed: failures where the application did not crash and so nothing reported
them. The record carries one string, `health`, of `token=count` pairs
(`radio_open.rtlsdr=1,radio_fail.rtlsdr.busy=2,sound_ok.wasapi=1`); PRIVACY.md
(*Failures that are not crashes, in full*) lists every word and what it means.

**Encoding, and why one string.** One blob (`blob13`) for all the tokens plus one
marker blob and seven doubles, instead of a column per event: the vocabulary is
288 tokens wide (14 drivers x 8 reasons alone is 112) and a column per token would
not fit in 20, and every new event would be a schema change. As one string it is
still queryable - `startsWith(blob13, 'radio_fail.rtlsdr.busy=') OR
position(',radio_fail.rtlsdr.busy=' IN blob13) > 0` is "sessions with that failure",
and `usage.ps1` reads the counts out of the distinct strings. The four doubles are
the sums that SQL cannot take out of a string (all radio failures, all radio
opens, all radios that delivered samples, all sessions with sound).

**Strict.** The Worker keeps a token only if it is exactly an event of its
vocabulary (`HEALTH_EVENTS` in `worker.js`, between two markers) followed by one
word from each of that event's lists; anything else in the string is dropped and
what is stored is the canonical re-encoding (vocabulary order, repeats merged,
counts 1..999, at most 24 distinct failure tokens of which at most 8 are radio
failures, at most 8 distinct `slow` tokens and at most 8 distinct `recovered` ones).
Over its cap a family keeps the **worst**: `slow` the higher tier first (`5s`, then
`1s`, then `250ms`), then the higher count, then the earlier in the written order
(the scope's place in the frame, then the tier); `recovered` the higher count, then
the earlier in the written order. The application writes the same selection
(`health::selectForRecord`), and `test-fixtures/health-cases.json` is read by
both its test and the Worker's, so the two cannot drift.
The doubles are computed from those validated tokens, never from a number the
client sends beside them. `tests/test_health_events.cpp` holds `HEALTH_EVENTS`
to the application's own table and to PRIVACY.md, and `worker.test.mjs` throws
hostile text at it (a device name, a serial, a path, an injection, a number in
another script).

**Not reported is not zero.** `blob12 = '1'` is written only when the client
sent a usable string - a JSON string; the empty string is a real "nothing
failed". A number, `null`, an array, an object, a string with no legal pair in it,
or one longer than the application ever writes is *not reported*: the record is
still stored (a bad optional field must not cost a session's length), `blob12 = ''`,
`blob13 = ''` and the doubles are 0. Always ask about failures with
`blob12 = '1'`; builds that do not send them are *unmeasured*, not clean.

**`blob12 = '1'` does not say that slow frames and recoveries were measured.** 0.99.64
sent the failure counts and nothing of the two families that 0.99.65 added, so a
0.99.64 row has `blob12 = '1'`, a `blob13` with failures only and **zeros** in
`double10..12` - zeros that mean "never measured", not "none happened". `blob12`
keeps the meaning the website already queries (the client sent failure counts) and
nothing about it changed; the rule that tells the two apart is on the version in
`blob1`. **For anyone writing a reader: slow frames and recoveries are measured from
0.99.65; a row from an earlier build is unmeasured whatever its doubles say.** Compare
versions as versions (0.99.100 is later than 0.99.65; as text it is earlier), and
treat a `blob1` that is not plain `major.minor.patch` - a pre-release such as
`0.99.65-rc1`, a nightly, an empty or odd string - as *not measured*: it cannot be
ordered reliably, and that is the safe side. `usage.ps1` holds the rule in one named
constant, `$FirstVersionThatMeasuresSlowFramesAndRecoveries`.

**A row is a record, not necessarily one session.** Counts ride until a record
carrying them is accepted, so after a failed send a record can carry more than
one session's counts, and every count is per row (like `double5`). Some events are
counted once per session by the application (`scan_none`, `sound_ok.*`,
`sound_fail.*`, `plug_load.*`), so for those a count of 1 means "this session had
it".

**The column map for readers of the dataset** (the website reads it too):

| To get | Ask for |
|---|---|
| sessions that reported failure counts | `blob12 = '1'` |
| sessions with one failure | `blob12 = '1' AND (startsWith(blob13, 'TOKEN=') OR position(',TOKEN=' IN blob13) > 0)` |
| installs with one failure | the same, with `count(DISTINCT index1)` |
| radio open failure rate by version | `sum(double6) / (sum(double6) + sum(double7))` where `blob12 = '1'`, grouped by `blob1` |
| opened radios that never delivered | `sum(double7) - sum(double8)` where `blob12 = '1'` |
| sessions that had sound | `sum(double9)` where `blob12 = '1'` (a session count: `sound_ok` is once a session) |
| builds that do not measure it | every `blob1` seen, minus those with `blob12 = '1'` |
| sessions that measured how far they got | `blob12 = '1' AND startsWith(blob13, 'reached.launched=')` - `reached` is first in the written order, and the count of `reached.launched` is how many sessions the record describes (a failed send makes a record carry more than one) |
| sessions that reached a stage | the same, with the stage's token in `blob13` (`position('reached.working=' IN blob13) > 0`); the count in the string is how many of the record's sessions did |
| builds that do not measure the stages | every `blob1` seen, minus those whose rows have `reached.launched=` - **not measured, never "got nowhere"** (an old build, or Diagnostics off, sends no stage word at all) |
| slow frames by version | `sum(double10)` and `sum(double11)` where `blob12 = '1'`, grouped by `blob1`, **keeping only the versions that measure them (0.99.65 and later)**; per 1,000 records: `1000 * sum(double10) / count()` |
| installs with any slow frame | `count(DISTINCT index1)` where `blob12 = '1' AND double10 > 0` (a 0.99.64 row never qualifies, so this needs no version rule) |
| installs with slow frames in one scope | `blob12 = '1' AND (startsWith(blob13, 'slow.SCOPE.') OR position(',slow.SCOPE.' IN blob13) > 0)`, with `count(DISTINCT index1)` |
| installs that recovered from anything | `count(DISTINCT index1)` where `blob12 = '1' AND double12 > 0` (likewise) |
| installs that recovered at one place | the failure query above with `TOKEN` = `recovered.WORD` |
| builds that do not measure slow frames or recoveries | every `blob1` seen, minus the versions 0.99.65 and later (as versions; a pre-release or odd `blob1` is *not measured*) |

**The rule, in one line: slow frames and recoveries are measured from 0.99.65; a row
from an earlier build is unmeasured whatever its doubles say.** Any average, rate or
"none in this window" over `double10..12` or over `slow.*` / `recovered.*` tokens must
leave 0.99.64 and earlier rows out of its denominator, not count them as zero.

Compatibility, as `worker.test.mjs` measures it:

| Client | Worker | Status | What is stored |
|---|---|---|---|
| 0.99.61 (no `stalls`, no `health`) | new | 204 | the eleven old blobs and five doubles as before; `blob12`, `blob13` empty, `double6..9` = 0 - not reported |
| 0.99.62 (`stalls`) | new | 204 | as above, with the stall count |
| 0.99.64 (`health`: failure counts only) | new | 204 | the row the 0.99.64 Worker wrote, byte for byte, plus `double10..12` = 0 - **which is unmeasured, not zero** (the rule above) |
| 0.99.65 (`health`, with `slow` and `recovered`) | new | 204 | everything, validated; `double10..12` the three sums, measured |
| 0.99.65, malformed `health` | new | 204 | everything except `health`: not reported |
| 0.99.64 | **old** (0.99.63) | 204 | the old columns only; `health` is discarded, and the client, told 2xx, forgets it |
| 0.99.65 | the 0.99.64 Worker (`test-fixtures/worker-health-counts.js`, the one deployed today) | 204 | the failure tokens as before, `slow` and `recovered` tokens dropped, `double6..9` right, no `double10..12`; a record with only the new families is *not reported* there - which is why the new Worker is deployed first |
| 0.99.65, the longest record the client writes (832 characters) | the 0.99.64 Worker | 204 | every failure token read - a record is never longer than that Worker's own limit |
| a bad id, GET, bad JSON, over 4096 bytes | new | 400, 405, 400, 413 | nothing (unchanged) |

## The heartbeat dataset, and the uptime canary

A heartbeat (`{"id": ..., "v": ..., "beat": 1}`) is written to its OWN dataset, `foxsdr_heartbeat`
(`index1` the install id, `blob1` the version), never to `foxsdr_usage`. The website reads it for one
thing: whether ANYTHING has arrived in the last hour (the ingestion-silence alert, `watchers.go`). The
Uptime workflow (`.github/workflows/uptime.yml`) therefore sends one beat every fifteen minutes from the
reserved install id `5afe5afe5afe5afe5afe5afe5afe5afe` with version `0.0.0-canary`, so the dataset is fed
around the clock; the website leaves that id out of every usage statement (`notUsers`), and a reader of
this dataset that counts installs must leave it out too.

## Reading the numbers

Analytics Engine has no dashboard, so a dataset that is never queried is
indistinguishable from one that was never collected. `usage.ps1` runs the
queries below and prints a summary:

    powershell -File usage.ps1            # last 30 days
    powershell -File usage.ps1 -Days 1    # yesterday
    powershell -File usage.ps1 -Raw "SELECT ..."

It needs one thing, once: an API token with the single permission
**Account | Account Analytics | Read** (Cloudflare dashboard -> My Profile ->
API Tokens -> Create Token -> Custom token). Scope it to this account and
nothing else - it needs no zone access, no write anywhere, and it cannot post
to the Worker.

    $env:CLOUDFLARE_API_TOKEN = "<token>"

The account id comes from wrangler's cache automatically; override it with
`CLOUDFLARE_ACCOUNT_ID` if that is not present. Neither value is stored.

An empty result is a real answer - nobody reported in that window - and is
reported as such rather than as an error.

With no token the script stops at once and says so; it never prints a table of
zeroes for data it could not read.

`usage.ps1` ends with **Display stalls, by version**: for each version that
reports a count, how many installs reported one, how many of those reported at
least one stall, and the total number of stalls. Builds that send no count are
listed apart as *not measured* - they are not zero.

After it, **What fails, by version** (0.99.64): for each version that sends the
failure counts, its installs and records and the four headline sums (radio opens
that failed and that succeeded, radios whose samples arrived, sessions with
sound), then every failure event seen - installs (`count(DISTINCT index1)`),
records carrying it and the total count - and, apart, the builds that send no
failure counts, which are *not measured*.

Then **Slow frames, by version** (0.99.65): per version, the installs that
reported, the installs with at least one slow frame, slow frames per 1,000 records
and those of a second or more per 1,000, and the top five scopes (installs, records,
slow frames, of a second or more); and **Recovered from, by version**: per version,
the installs that reported, those with at least one recovery, the sum, and the top
five words (installs, records, count). The same rule: only rows with `blob12 = '1'`
**and a version that measures them** (the constant
`$FirstVersionThatMeasuresSlowFramesAndRecoveries`, 0.99.65, compared as a version),
installs from `count(DISTINCT index1)`; every other version seen - 0.99.64, whose
rows carry zeros it never measured, a pre-release, an odd string, a build with no
`health` at all - is listed apart as *not measured*, never printed as a zero, and
moves no figure of the versions that did measure (every figure is per version).

It then prints **Unclean exits by cause, by version** (0.99.69): for each version
that reports the split (`blob14 = '1'`), the installs, the *ends seen* (their
sessions minus one each, the sessions whose end is on record), and the rise of the
died, killed, ended and unknown counters summed over the installs, with died as a
share of ends seen. Builds that send no split are listed apart as *not measured*.

The Worker and the reader are held by `worker.test.mjs` (`node --test`, needs
Node 22.7 or later; registered with ctest as `telemetry_worker`). It imports the
handler with a fake `env`, and runs `usage.ps1` against a stand-in for the SQL API
on loopback - no wrangler, no account, no network.

## Useful queries

Unique installs in the last 30 days — `count(DISTINCT index1)`, **not**
`uniq()`, which is approximate and reads low on small samples:

    SELECT count(DISTINCT index1) AS installs
    FROM foxsdr_usage
    WHERE timestamp > NOW() - INTERVAL '30' DAY

Version adoption, which answers "do people update, or do I need auto-update":

    SELECT blob1 AS version, count(DISTINCT index1) AS installs
    FROM foxsdr_usage
    WHERE timestamp > NOW() - INTERVAL '30' DAY
    GROUP BY blob1 ORDER BY installs DESC

Platform mix — the number that decides whether a Linux build is worth doing:

    SELECT blob2 AS os, blob3 AS arch, count(DISTINCT index1) AS installs
    FROM foxsdr_usage
    WHERE timestamp > NOW() - INTERVAL '30' DAY
    GROUP BY blob2, blob3 ORDER BY installs DESC

Which radios to prioritise:

    SELECT blob4 AS sdr, count(DISTINCT index1) AS installs
    FROM foxsdr_usage
    WHERE timestamp > NOW() - INTERVAL '30' DAY AND blob4 != ''
    GROUP BY blob4 ORDER BY installs DESC

Crash rate per install:

    SELECT sum(double2) / count(DISTINCT index1) AS crashes_per_install
    FROM foxsdr_usage
    WHERE timestamp > NOW() - INTERVAL '30' DAY

Unclean exits by cause (0.99.69) - one row per install and version, each counter
the rise of a lifetime counter across the window; add the rows up per version (the
install id is grouped by and not selected, and only rows with the marker are
asked about, because every other row is unmeasured):

    SELECT blob1 AS version, count() AS sessions,
           max(double13) - min(double13) AS exitsDied,
           max(double14) - min(double14) AS exitsKilled,
           max(double15) - min(double15) AS exitsEnded,
           max(double16) - min(double16) AS exitsUnknown
    FROM foxsdr_usage
    WHERE timestamp > NOW() - INTERVAL '30' DAY AND blob14 = '1'
    GROUP BY blob1, index1

Display stalls per version - installs that report a count, then of those the
installs with at least one stall and the stalls in total. Two queries, because
`count(DISTINCT ...)` is the only honest install count and the second needs a
`WHERE` the first must not have:

    SELECT blob1 AS version, count(DISTINCT index1) AS installs
    FROM foxsdr_usage
    WHERE timestamp > NOW() - INTERVAL '30' DAY AND blob11 = '1'
    GROUP BY blob1 ORDER BY installs DESC

    SELECT blob1 AS version, count(DISTINCT index1) AS installs, sum(double5) AS stalls
    FROM foxsdr_usage
    WHERE timestamp > NOW() - INTERVAL '30' DAY AND blob11 = '1' AND double5 > 0
    GROUP BY blob1

## The radio-report family (schema 2: `radio_fail`, the journal kinds, `session_env`, `first_session`, the beat's radios)

Specified in [../docs/radio-reports-contract.md](../docs/radio-reports-contract.md); validated by `radio-reports.js`;
held to the shared fixture files in `test-fixtures/radio-reports/` by `radio-reports.test.mjs`. **Nothing is deployed
by the change that adds them. Deploy this Worker before the application that sends them ships**: a Worker that does not
know them answers 400 `bad id` (they carry `installId`, never `id`) and writes nothing, so the report is lost but no
launch is ever counted.

* `radio_fail` is validated and forwarded to `SITE_INTAKE_URL` (`wrangler.toml`), with `x-foxsdr-relay` when the secret
  `RELAY_TOKEN` is set. One counter row goes to `foxsdr_radiofail`: `index1` install id; `blob1` driver, `blob2` reason
  class, `blob3` version, `blob4` `ok` or `fail` (whether the site took it); `double1` 1. No serial, model or text.
* `first_session` is written to `foxsdr_firstsession` with the SAME columns as `foxsdr_usage` (`blob1`..`blob15`,
  `double1`..`double16`) plus `blob16` trigger (`after-minute`, `on-failure` or, from 0.99.119, `at-quit`), `blob17` session id, `double17` sequence number, `double18` seconds into
  the session. It never touches `foxsdr_usage`: one usage row stays one launch. Read it per (install, session id) taking the
  highest sequence number, and never add its health tokens to a usage row's: both describe the same session.
* Schema 2 adds: the six journal kinds (`radio_found`, `radio_open`, `radio_settings`, `radio_stream`, `radio_recovery`,
  `radio_close`) and `session_env`, defined by the field tables in `radio-journal-spec.js` (the site reads the JSON copy of the
  same tables); they are validated, forwarded to the site and written NOWHERE in Analytics Engine. A `radio_fail` may come WITHOUT an
  install id (decision 12: an install with Usage reporting off still reports a failing radio): it carries a random `messageId`
  instead of install, session and sequence, and its counter row is indexed `anonymous`, which a reader counting installs must
  leave out. The beat may carry `radios` (up to eight radio keys): the beat row is unchanged, the keys go to the site only. The usage
  record may carry `window` (`new` or `legacy`), stored as `blob16` only when it is one of those words.
* Nothing in the Worker knows about the Diagnostics switch.
* Regenerate the shared fixtures with `node make-radio-fixtures.mjs` (it also rewrites the manifest and `radio-journal-spec.json`).

## The test marker, the installer's report and the new journal kinds (must-fix lane E, 2026-11-17)

- **`synthetic: 1` is dropped.** A usage record, a beat or any radio-report message that carries `synthetic: 1` (the application sets it from
  `FOXSDR_SYNTHETIC`, `CI` or `GITHUB_ACTIONS`: a test, a CI job or one of the owner's own machines) is checked and answered `204`, and nothing is
  written, forwarded or counted. A radio-report message with another value of `synthetic` is `refused: bad-field`. Contract section 1.3; the
  `drop-` fixtures and `radio-reports.test.mjs`.
- **`install_outcome`** (the installer's report, contract section 13): validated here and forwarded to the site, which counts it by day. It is
  accepted only in its anonymous form (a message id, no install id) and carries exactly three words. The installer's send is switched off in
  `installer/cascade.iss` until the release lane removes one semicolon (and the approved privacy wording covers it).
- **`session_end` and `session_fault`** (no radio key) and the words `transfer`, `tuner`, `frequency`, `other`, `refusedClass`, `degraded` are in
  `radio-journal-spec.js`, which the site embeds a copy of (`test-fixtures/radio-journal-spec.json`).
- **Deploy order (changed at engine merge 11; the application now SENDS radio reports: `kRadioReportsLiveSend` is true)**: this Worker FIRST, after
  `wrangler secret put RELAY_TOKEN`, deployed for the tester period WITHOUT a site address (`SITE_INTAKE_URL` unset): it validates every message and answers 503, so every copy of
  the application keeps its messages and retries (1 min, 5 min, 1 h, then every 6 h, for 14 days). On release day: the site; then this Worker again WITH the
  site address; then one real message proved end to end; then the public release. `kCompanionFaultReportsOn` stays off until its own lane.
