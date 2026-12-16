# The FoxSDR plugin host API (host API levels 1 and 2)

This is the guide for plugin authors to what FoxSDR 0.99.31 added to the plugin
contract: a plugin can now read the whole receiver, ask to change it, mark the
spectrum, keep its own settings, talk to the user, offer keys of its own, and
process the audio the user hears. Level 2 (FoxSDR 0.99.74) adds one thing, with
a section of its own: a plugin can hand the host **audio to transmit**
([Transmitting](#transmitting-host-api-level-2)). The contract itself is
[`src/core/plugin_abi.h`](../src/core/plugin_abi.h) - one MIT-licensed C
header, the same file in the plugin repository's `include/`. Where this guide
and the header disagree, the header is right; please report the guide.

The worked example is **Host API tour** (`src/hostapi_example/` in the plugin
repository). It calls every function below from the place and the thread a real
plugin would, and its test drives the real module against a fake host.

## Contents

1. [What changed, and what did not](#what-changed-and-what-did-not)
2. [Getting the table, and asking what it offers](#getting-the-table-and-asking-what-it-offers)
3. [Threads](#threads)
4. [Permission](#permission)
5. [Answers](#answers)
6. [Reading the receiver](#reading-the-receiver)
7. [Changing the receiver](#changing-the-receiver)
8. [The stream clock](#the-stream-clock)
9. [Processing the audio](#processing-the-audio)
10. [Transmitting (host API level 2)](#transmitting-host-api-level-2)
11. [Marks on the spectrum and waterfall](#marks-on-the-spectrum-and-waterfall)
12. [Your own settings](#your-own-settings)
13. [Messages](#messages)
14. [Keys on your plate](#keys-on-your-plate)
15. [The patch page](#the-patch-page)
16. [A minimal plugin](#a-minimal-plugin)
17. [What the host does not offer](#what-the-host-does-not-offer)
18. [When a plugin misbehaves](#when-a-plugin-misbehaves)
19. [Notices (0.99.118)](#notices-0-99-118)
20. [Checklist before you ship](#checklist-before-you-ship)

What FoxSDR 0.99.118 added, in one table: [Added in 0.99.118](#added-in-099118). What 0.99.121 added: [Added in 0.99.121](#added-in-099121) (a climb-rate capability and four instrument faces).

## Added in 0.99.118

Everything here is an addition: ABI 3 and host API level 2 are unchanged, nothing
was moved or retyped, and a plugin built against an older header loads and
behaves as it did.

| Addition | Value | How a plugin knows the host has it | What an older program does |
| --- | --- | --- | --- |
| `CASCADE_ROW_FLAG_SELECTED` (row flag) | `0x00000010` | `get_state` flags carry `CASCADE_STATE_SELECTED_ROWS` | ignores the bit: the row looks as its other flags say |
| `CASCADE_STATE_SELECTED_ROWS` (state flag) | `0x00080000` | - | never sets it |
| `CascadeHostApi::panel_columns_changed(ctx)` | new member, after `report_fault` | `CASCADE_HOST_HAS(host, panel_columns_changed)` | has no such member; keeps the headings `columns()` gave first |
| `CascadeHostApi::set_command_flags(ctx, id, flags)` | new member, after `panel_columns_changed` | `CASCADE_HOST_HAS(host, set_command_flags)` | has no such member; every command is a key on the module page |
| `CASCADE_COMMAND_FLAG_ROW_ONLY` (command flag) | `0x00000001` | as above | - |
| `CASCADE_CAP_NOTICES` (capability bit) | `0x00040000` | `host->knownCapabilities & CASCADE_CAP_NOTICES` - set **only** by a window that shows notices | ignores the bit (ABI 3: unknown bits are ignored), so the plugin loads; the host never shows its notices, and `knownCapabilities` lacks the bit, so the plugin keeps showing its own |
| `CascadeNoticesApi`, `CascadeNoticeSpec`, `CascadeNoticeState`, `CascadeNoticeHost` (types) | new, [Notices](#notices-0-99-118) | - | never read |
| `CASCADE_CAP_ALL_KNOWN` | `0x0003FFFF` became `0x0007FFFF` | - | the older value |

Two things changed in what the host does, with nothing new to call:

- **Saved settings reach a plugin that has already started.** When the host loads
  its configuration, `settings_seq` moves for every plugin whose stored values
  that load changes. The start-up scan attaches plugins before the file is
  loaded, so an older program leaves `settings_seq` where it was and a plugin that
  only re-reads on a move can run on its defaults there. On every version, read
  your settings again whenever the host re-attaches or re-creates you, and
  whenever `settings_seq` moves; never treat a refused read as "unset"
  (only `CASCADE_API_NOT_FOUND` means the key is not there).
- **Settings follow a renamed plugin** ([Your own settings](#your-own-settings)).

## Added in 0.99.121

Two additions, and like every one before it additions only: ABI 3 and host API level 2 are unchanged, no table or struct that exists changed size, and a plugin
built against an older header loads and behaves as it did.

| Addition | Value | How a plugin knows the host has it | What an older program does |
| --- | --- | --- | --- |
| `CASCADE_CAP_TRACK_EXTRA` (capability bit) | `0x00080000` | `host->knownCapabilities & CASCADE_CAP_TRACK_EXTRA` | ignores the bit (ABI 3: unknown bits are ignored), so the plugin loads and its tracks are listed as ever; the extra facts are never asked for |
| `CascadeTrackExtraApi`, `CascadeTrackExtra` (types), `CASCADE_TRACK_EXTRA_*` (constants) | new, [Climb rate and what the autopilot is set to](#climb-rate-and-what-the-autopilot-is-set-to-0-99-121) | - | never read |
| `CASCADE_CAP_ALL_KNOWN` | `0x0007FFFF` became `0x000FFFFF` | - | the older value |

### Four instrument faces (`CASCADE_CAP_INSTRUMENT`)

Four new instrument kinds. ABI 3 and host API level 2 are unchanged: a kind is a
number and a slot map, and a program that does not know a kind draws the plain readout (kind 0) for it, so a plugin
that declares one still loads and still shows its values. The slot maps are the contract and are written beside each
`#define` in `src/core/plugin_abi.h`; in short:

| Kind | Value | What the face is | Slots it reads |
| --- | --- | --- | --- |
| `CASCADE_INSTRUMENT_COUNTER` | 9 | a bench frequency counter, nine digit tubes | `values[0]` Hz, `[1]` fit precision Hz, `[2]` scatter Hz, `[3]` C/N dB, `[4]` level dBFS, `[5]` drift Hz/s, `[6]` stated clock tolerance ppm, `[7]` gate s; `text[0]` why there is no reading; flag LOCK |
| `CASCADE_INSTRUMENT_RADIO` | 10 | a digital radio (DAB / DAB+) around the plugin's slideshow picture | `text[0]` station, `[1]` dynamic label, `[2]` mode, `[3]` block, `[4]` ensemble; `values[0]` kbit/s, `[1]` SNR dB (only while locked), `[2]` 1 while the plugin's own sound plays, `[3]` received level in dBFS measured before any lock (0 = not measured; the signal meter); flag LOCK |
| `CASCADE_INSTRUMENT_MORSE` | 11 | a paper-tape Morse sounder (the host draws the tape from the text) | `text[0]` last text, `[1]` call heard; `values[0]` WPM, `[1]` SNR dB; flag LOCK |
| `CASCADE_INSTRUMENT_STRIP_CHART` | 12 | a strip-chart recorder, up to four pens | `text[0..3]` pen names; `values[0..3]` level dBFS, `[4..7]` SNR dB. The host keeps the trace (bounded, cleared when the plugin stops) |

A slot a plugin has no value for stays zero or empty and is drawn as dashes or not at all, never as a zero. The legacy
window (`cascade.exe`) draws all four with the plain readout.

## What changed, and what did not

FoxSDR 0.99.74 adds three optional `CascadePreset.flags` bits without changing
ABI 3 or the preset structure. `CASCADE_PRESET_KEEP_TUNED_ON_START` (0x2) on a
plugin's first declared preset makes automatic start/window opening apply that
preset's reception settings at the current device-centre-plus-VFO frequency.
It applies even on a listed channel, so stale mode or bandwidth is corrected,
and takes priority over saved user presets for this automatic setup. Explicit
preset presses, including saved user presets, retain their normal frequency
behavior. `CASCADE_PRESET_FLAT_AUDIO` (0x4) sets receiver de-emphasis to Off,
for automatic setup and explicit preset presses. `CASCADE_PRESET_SHOW_TEXT_OUTPUT`
(0x8) opens the shared Decoder output window for a text decoder even when its
own settings panel or another window is also open. Plugins without
`CASCADE_CAP_DECODER` ignore that request. Older hosts ignore these bits;
plugins that omit them retain the existing automatic tuning behavior.

**The plugin ABI is still 3.** Nothing about the descriptor changed, no
existing table changed, and every plugin built before level 1 loads and runs
unchanged - the host's test suite loads all 27 published plugin binaries to
prove it (`tests/test_plugin_abi3_compat.cpp`).

Two things grew, in the two ways ABI 3 was designed to grow:

- **`CascadeHostApi` grew at its end.** The host table a plugin receives through
  `CASCADE_CAP_HOST_CLIENT` used to end at `unix_time_ms`. It now carries
  `apiLevel`, `knownCapabilities`, `hostName`, `hostVersion` and 24 more
  functions after it. Its first member, `structSize`, is its version: a plugin
  may touch a member only if `structSize` covers it.
- **A new capability bit**, `CASCADE_CAP_AUDIO_PROCESSOR` (0x800), for a plugin
  that transforms the demodulated audio in place.

The rule for the future is the same one: **members are only ever appended**,
never reordered, removed or retyped, and a new plugin-side facility is a new
capability bit. A function that turns out wrong stays where it is, documented as
superseded, and its replacement is appended.

### Why not ABI 4

ABI 4 with the host also accepting 3 would have meant two descriptor dialects in
the loader for ever, and a rebuild of every published plugin to get anything
new - the flag day ABI 3 was restructured to end. Nothing here needed it: the
extension is purely additive, and `structSize` already made the table
versionable.

## Getting the table, and asking what it offers

Declare `CASCADE_CAP_HOST_CLIENT` and keep the pointer `attach()` hands you:

```c
static _Atomic(const CascadeHostApi *) g_host;   /* std::atomic in C++ */

static void my_attach(const CascadeHostApi *host) {
    atomic_store(&g_host, host);
}
```

`attach()` runs before any of your capabilities' `create()`, and **may run
again** - after a rescan, a source change, and once more at startup when the
host has loaded its saved configuration. It always passes the same pointer, so
storing it again is harmless; make anything else you do there idempotent.

Before calling any level-1 member, ask whether the host has it:

```c
if (CASCADE_HOST_HAS(host, get_state)) {        /* covered AND non-NULL */
    CascadeReceiverState s = {0};
    s.structSize = sizeof s;
    if (host->get_state(host->ctx, &s) == CASCADE_API_OK) { ... }
}
```

`CASCADE_HOST_COVERS(host, member)` is the size check alone, for data members
such as `apiLevel`. On a host older than level 1, `structSize` ends at
`unix_time_ms` and every level-1 check says no - so a plugin built against this
header still loads there, keeps doing whatever needs only the old functions,
and should say plainly what it cannot do (the Host API tour's panel reads
"level 1 not offered").

`knownCapabilities` is the host's `CASCADE_CAP_ALL_KNOWN`: the capability bits
it will actually use. `apiLevel` names the generation of the table's semantics
(this header: `CASCADE_HOST_API_LEVEL` = 2; level 2 added the transmit capability and
three flags and changed no function). `hostName` and `hostVersion` are for
messages; branch on `CASCADE_HOST_HAS` and `apiLevel`, never on the version text.

## Threads

Every level-1 function may be called from **any thread** - your own worker, the
GUI thread (inside `poll_rows`, `poll_tracks`, `poll_state`), or a real-time
thread inside `process()` - with **one exception**: `settings_get` and
`settings_set` refuse the real-time thread with `CASCADE_API_WRONG_THREAD`,
because they copy up to 4 KB and may allocate.

What makes "any thread" true, and what it costs:

| Function group | Where it runs | What it costs the caller |
|---|---|---|
| `get_state`, `get_gain`, `get_sample_rates`, `get_stream_info` | on your thread | a lock-free read of a snapshot the GUI thread publishes each frame; a read that keeps overlapping a publish answers `BUSY` after a bounded number of retries rather than wait |
| every `set_*` | validated on your thread, **applied on the GUI thread's next frame** | a bounded copy into a fixed queue (256); `BUSY` when full |
| `log`, `set_marker`, `*_command`, `clear_markers` | on your thread | a bounded copy under a host lock that is never held across plugin code or I/O; fixed-size storage, no allocation |
| `settings_get`, `settings_set` | on your thread, never the real-time one | a copy of up to 4 KB under a host lock |

**Nothing is ever called back.** The host never calls your code to tell you
something changed: you ask (`get_state`'s counters, `poll_command`). A callback
would have to run on some host thread, holding some host state, into a module
that might be mid-unload.

**Nothing you call waits for plugin work** - the host's own threads never wait on
yours, and you never wait on theirs beyond a bounded copy.

The existing four functions keep their existing rules, with one amendment. **`request_tune` is a
request the host accepts, no longer a tune it has done** (engine extraction stage 4, the pump move's
step P3): `CASCADE_TUNE_OK` (0) means *accepted* - the grant, the range and "a radio is open" were
checked, and the retune is queued for the host's receiver control, which applies it at its next pass
(within about 16 ms; never inside your call) after checking the grant again. Read `centre_hz()` (or
the level-1 state's `centreHz`/`tuneSeq`) to see it land. One request per plugin is held: a second
call before the first is applied replaces it, so a tracker that corrects once a second is unaffected
and one that calls every frame cannot fill anything. The refusals (`DENIED`, `OUT_OF_RANGE`,
`NO_DEVICE`, `FAILED`) are still answered at once, in the call. It is safe from any thread now, like
`set_frequency`, which it matches. (`apiLevel` does not tell the two behaviours apart; do not rely on
the retune having happened when the call returns.)

**Which thread your GUI capabilities run on.** A track source, panel, instrument, basemap or
track-info instance is created, polled and destroyed on **one thread - the host's interface (GUI)
thread** - and `create`/`destroy` are never called from inside, or beside, one of that instance's own
`poll_*`/`get_*` calls. (They used to come from the host's control thread, like a decoder's; they do
not any more.) `attach` of the host-client capability comes from the same thread, before any
capability's `create` of the same rebuild, and may be repeated with the same pointer. The host never
unmaps your module while any of them is alive: it has the interface thread destroy them all, and
unmaps only after that thread says it has - or, if the interface is not running frames, not at all.
A host with no interface creates and destroys them from its control thread and never polls them.
Decoders: `create`/`destroy` on the control thread, `process` on a real-time thread.

**Which real-time thread (host 0.99.119).** A plugin's I/Q decoder, with the picture decoder and
speaker output that ride on that I/Q input, has a real-time thread of its own, one per plugin and per
radio. It calls `process`, `retune`, `poll_text`, `active` and `pull` there; `poll_image` and `press`
come from the thread that shows the picture, never while the other is inside your plugin. So the rule
is the one it always was: one call at a time into an instance. The host queues a short stretch of the
stream for that thread (about 200 ms; more at narrow rates). A decoder that cannot keep up is not
handed the blocks that do not fit, and when the radio is retuned the blocks still queued are discarded
before `retune`. The rules of the real-time thread hold on it. A plugin that also takes audio, or
transmits, keeps all of these calls on the DSP thread, as before.

**After unload.** A call made through a table the host has shut down - the
plugin was stopped, its module is being unloaded, the application is exiting -
answers `CASCADE_API_DETACHED` and does nothing. Strings you pass are copied
before the call returns, so nothing the host keeps can point into your image.

## Permission

Three grants, all per plugin (keyed on the module's file name), all **off by
default**, all shown on the module's plate in **Fitted modules**:

| Grant | The key the user presses | What it allows |
|---|---|---|
| **tune** | GRANT RECEIVER CONTROL | `request_tune`, `set_frequency`, `set_vfo_offset` |
| **settings** | GRANT RADIO SETTINGS | `set_mode`, `set_bandwidth`, `set_squelch`, `set_sample_rate`, `set_gain`, `set_device_agc`, `set_running`, `set_volume`, `set_muted` |
| **transmit** (level 2) | GRANT TRANSMIT | handing the host audio to transmit (`CASCADE_CAP_TX_AUDIO`) - and only while the operator has also armed the TRANSMIT page; see [Transmitting](#transmitting-host-api-level-2) |

They are separate so that a grant a user already gave a satellite tracker for
Doppler correction keeps meaning only that. The settings key appears only on a
plugin that has asked for one of those functions at least once; the first
request is refused with `DENIED`, and that refusal is what makes the key appear.
Tell the user which key would help - the Host API tour logs a warning naming it.
The transmit key is offered the same way, to a plugin whose `active()` has
returned non-zero at least once.

Reads, markers, settings, messages and keys need no grant: none of them changes
what the receiver does. A **stopped** plugin is refused everything.

The grant is checked twice: when you ask (so you get `DENIED` at once) and again
when the GUI thread applies the request, so a grant revoked - or a plugin
stopped - in between stops the request from acting.

## Answers

Every level-1 function returns an `int32_t`. `CASCADE_API_OK` (0) or a positive
count is success; the rest are:

| Code | Value | Meaning |
|---|---|---|
| `CASCADE_API_DENIED` | -1 | no grant, or the plugin is stopped |
| `CASCADE_API_OUT_OF_RANGE` | -2 | a value outside what the host accepts |
| `CASCADE_API_NO_DEVICE` | -3 | needs an open radio, and there is none |
| `CASCADE_API_FAILED` | -4 | the host could not do it |
| `CASCADE_API_BAD_ARGUMENT` | -5 | NULL, NaN or infinity, a malformed struct, a bad key |
| `CASCADE_API_UNSUPPORTED` | -6 | this host or this radio has no such thing |
| `CASCADE_API_BUSY` | -7 | a bounded queue is full, or a read kept overlapping; try later |
| `CASCADE_API_DETACHED` | -8 | this table has been shut down |
| `CASCADE_API_NOT_FOUND` | -9 | no such settings key, marker or command |
| `CASCADE_API_LIMIT` | -10 | a per-plugin quota is full |
| `CASCADE_API_WRONG_THREAD` | -11 | not allowed on the real-time thread |

The first four equal `CASCADE_TUNE_*`, so code that understands `request_tune`
understands them.

### In/out structs

Every struct starts with `structSize`, **set by you** to `sizeof` as you
compiled it. The host reads or writes only the first `min(its sizeof, yours)`
bytes, and for a struct it fills, writes the number it filled back into
`structSize`. So these structs can grow later without either side reading past
what the other allocated. A `structSize` smaller than the level-1 struct is
`BAD_ARGUMENT`.

## Reading the receiver

```c
CascadeReceiverState s = {0};
s.structSize = sizeof s;
host->get_state(host->ctx, &s);
```

`CascadeReceiverState` carries the centre frequency, the VFO offset, `tunedHz`
(centre plus offset - what is heard), the active source's sample rate, the
bandwidth, the squelch threshold, the volume, `signalDb` (channel power in dB
full scale), `sMeter` (0..1, exactly the S-meter bar the user sees, which maps
`signalDb` over -120..0 dB - the host has no calibrated dBm scale, so there are
no S-units), the demodulator (`CASCADE_DEMOD_*`), how many gain stages there
are, the radio's name, and flags: running, a radio open (rather than the signal
generator), muted, the radio's AGC on and available, squelch open, stereo, and
**this plugin's** tune grant, settings grant and stopped state.

**Change notification is a counter, not a callback.** `seq` moves whenever any
of the above except the two measurements (`signalDb`, `sMeter`) changes, and
four group counters say which: `tuneSeq` (centre, offset), `modeSeq` (mode,
bandwidth, squelch), `deviceSeq` (the radio, its rate and rate list, gains, AGC,
running) and `audioSeq` (volume, mute). Keep the last one you saw and compare.
Counters never go backwards within a session and start above zero, so 0 can mean
"never read".

`get_gain(ctx, index, &info)` describes gain stage `index`: its name (pass it to
`set_gain` verbatim), range, step, unit (`CASCADE_GAIN_UNIT_DB`, or
`_STEPS` for radios whose gain is not in decibels) and the **readback**, not the
last request. `get_sample_rates(ctx, out, cap)` returns how many rates the open
radio offers and copies up to `cap` of them; call it with `cap` 0 to ask the
count. Both answer "none" (`NOT_FOUND`, 0) with no radio open.

### Targets you hear but cannot place yet (0.99.75)

A track source (`CASCADE_CAP_TRACK_SOURCE`) used to be able to publish only
targets that had a position, so an ADS-B decoder had to hide every aircraft whose
position message had not arrived. From FoxSDR 0.99.75 `get_state` reports
`CASCADE_STATE_LISTS_UNPLACED_TRACKS` (0x00008000) in every state it fills, and a
plugin that sees it may publish such an aircraft anyway: set
`CASCADE_TRACK_FLAG_NO_POSITION` (0x00000004) in `CascadeTrack::flags` and leave
`latDeg` and `lonDeg` NaN. Fill in what you do know (`id`, `label`, `altM`,
`ageMs`, `kind`).

The host **lists** such a target, below the placed ones, dimmed, with its altitude
and the words "no position yet", and counts it separately in the list's heading
("12 targets, 3 heard without a position"). It never draws it, never fits the map
to it, never counts it in the coverage map or as "on screen", and gives it no
trail (a `CascadePath` whose id is a no-position target's is dropped). It fades and
is dropped on the same `ageMs` rule as a placed target of its kind; when the
position arrives, publish the track again without the flag. The host treats any
track whose coordinates are not finite as having no position, flag or not, so a
plugin that leaves NaN in without the flag is listed rather than drawn at NaN - but
it must not rely on that: **a host older than 0.99.75 drops such a track**, so
publish them only when the bit is set, and keep working (placed targets only) when
it is not.

### Climb rate and what the autopilot is set to (0.99.121)

A tester asked the map's target list for a column that shows at a glance whether an aircraft is climbing or coming in, and for what the autopilot is set to.
The values are not on `CascadeTrack` (that struct has no size field, so a member cannot be added without moving every later one for every plugin built before),
and they cannot be a new function on `CascadeTrackSourceApi` either: **every host up to 0.99.120 refuses a track-source table whose `structSize` is not exactly
the size it was built with** (`TrackSourceStructSizeMismatch`), so a plugin that appended one would stop loading on all of them. They travel the other additive way
ABI 3 names, a **capability bit with a table of its own**: `CASCADE_CAP_TRACK_EXTRA` (0x00080000). It is a **companion** of the track source, as
`CASCADE_CAP_TRACK_PHOTO` is of the track info: the table has no `create` or `destroy`, and the host calls it on the SAME instance the track source's `create()`
returned. A plugin that declares the bit without `CASCADE_CAP_TRACK_SOURCE` is refused at load. The bit is part of `CASCADE_CAP_ALL_KNOWN` and of the host's
`knownCapabilities`.

```c
static int32_t poll_extras(void *handle, CascadeTrackExtra *out, uint32_t cap) {
    /* `out` holds `cap` entries the host has filled with "not known". Write the ones you have something to say about, from the front. */
    CascadeTrackExtra *x = &out[0];
    snprintf(x->id, CASCADE_TRACK_ID_CHARS, "%s", "4CA2B1");      /* the id poll_tracks gave this aircraft */
    x->verticalRateMps = 7.62;                                    /* metres per second, + climbing, - descending (1,500 ft/min) */
    x->verticalRateAgeMs = 800;                                   /* last heard 0.8 s ago */
    x->selectedAltM = 10668.0;  x->selectedAltAgeMs = 1200;       /* what the autopilot is set to (35,000 ft), in metres */
    x->selectedHeadingDeg = 45.0;  x->selectedHeadingAgeMs = 1200;
    x->flags = CASCADE_TRACK_EXTRA_RATE_BAROMETRIC;               /* or _GEOMETRIC: which altitude the rate is the rate of change of */
    return 1;
}
static const CascadeTrackExtraApi kExtra = { sizeof(CascadeTrackExtraApi), &poll_extras };
/* declare CASCADE_CAP_TRACK_EXTRA beside CASCADE_CAP_TRACK_SOURCE, and put {CASCADE_CAP_TRACK_EXTRA, sizeof kExtra, &kExtra} in the capability table */
```

* **When it is called.** Once per poll, right after `poll_tracks` returned at least one track, from the same (GUI) thread, on the same handle. It is a read of state the
  plugin already holds: cheap, never blocking. A fault in it is counted against the plugin as a fault in `poll_tracks` is.
* **Matched by id.** Each returned entry is matched to the track of the same `id` in the same poll, placed or heard without a position. An entry whose id the source
  did not publish in that poll is ignored; two entries for one id: the first counts; an `id` that is not NUL-terminated is cut at the end of the array. A negative
  return, or a count above `cap`, costs the extras and nothing else (the tracks are listed as ever).
* **"Not known" is NaN, and age "unknown" is `CASCADE_TRACK_EXTRA_AGE_UNKNOWN` (0xFFFFFFFF), never 0,** because 0 is a level aircraft, a due-north heading and sea
  level. The host fills every entry that way before the call, so an entry only needs the members the plugin has.
* **Ages.** Each of the three values carries how many milliseconds ago it was last *heard*, not polled (the track's own `ageMs` says nothing about them: the three come
  from different messages at different rates). The host shows a value only while its age is at most `CASCADE_TRACK_EXTRA_FRESH_MS` (60,000); a figure with no age is
  not shown, since the host cannot tell how old it is.
* **Units and datum.** Vertical rate in metres per second; selected altitude in metres (the altitude a crew dials in is a barometric one, as an ADS-B source's
  `CascadeTrack::altM` is); selected heading in degrees as the aircraft states it, which for an autopilot heading is normally **magnetic** (the host shows the number and
  does not turn it into a true bearing). The host converts for the screen: the map list's Vertical rate column is in feet per minute where the list's altitude is in feet, in metres per second
  where it is in metres, with a plain `+` or `-`.
* **General on purpose.** Any track source may fill it; a member for something only ships have (rate of turn) is added with a new bit when someone needs it, and this struct
  does not grow.
* **A host without it** (every host up to 0.99.120) ignores the bit and never calls the table, and a plugin that does not declare it publishes the same tracks it always
  did; its rows show empty cells in the columns that need the values. The test `tests/test_track_extra.cpp` loads a module built against the frozen 0.99.117 header and one
  that fills the table, through the real loader.

### Panel rows the user can press (0.99.77)

A panel (`CASCADE_CAP_PANEL`) used to be read-only: the host drew the rows and a
click on one went nowhere. The IBOC Radio plugin lists its eight HD programmes in
its panel, and a tester asked for the obvious thing - "if I click on HD2 on the
screen below, it should select that program, instead of having to go into the
plugin settings and change the Programme to 1". From FoxSDR 0.99.77 a table row
(`CASCADE_ROW_CELLS`) can be a **key bound to one of your commands**:

```c
host->add_command(host->ctx, 12, "HD2");              /* once, as for a plate key */
...
row.kind  = CASCADE_ROW_CELLS;
row.flags = CASCADE_ROW_KEY_FLAGS(12) | CASCADE_ROW_FLAG_GOOD;   /* a key for command 12, lit */
...
while (host->poll_command(host->ctx, &id) == 1) { if (id == 12) choose_programme(2); }
```

`CASCADE_ROW_FLAG_KEY` (0x00000008) marks the row and the command id rides in
bits 8..15 of `flags` (`CASCADE_ROW_KEY_ID_MASK` 0x0000FF00, shifted by
`CASCADE_ROW_KEY_ID_SHIFT`); `CASCADE_ROW_KEY_FLAGS(id)` builds the two together and
`CASCADE_ROW_KEY_ID(flags)` reads the id back. The id is in `flags` and not a new
field because `CascadePanelRow` has no `structSize` - the host allocates the array
and you write it - so it cannot grow. That makes the id 1..255; `GOOD`, `WARN` and
`MUTED` still apply to a key.

The host draws the whole row as a key (it lights under the pointer, and the cell
texts stay as you wrote them) and delivers a press exactly as it delivers a press of
a key on your plate: it queues the command id, and you take it with `poll_command`
from wherever you already run regularly - your `poll_rows` is the natural place.
Three things are not keys, and are drawn as the text they always were: a heading or
a separator, a row whose id is 0, and **a row whose id you never registered with
`add_command`** (a key the host would refuse to press). Pressing it never reaches
you, and neither does a press while the plugin is stopped.

**Use it only when you see the bit.** From 0.99.77 `get_state` reports
`CASCADE_STATE_ROW_KEYS` (0x00010000) in every state it fills, with no grant. A
host older than that draws a flagged row as plain text - harmless, but a heading
that says "press one to choose" would be a lie - so show that wording, and
register the commands only the keys need, when the bit is set:

```c
CascadeReceiverState s = {0};
s.structSize = sizeof s;
int keys = host->get_state(host->ctx, &s) == CASCADE_API_OK &&
           (s.flags & CASCADE_STATE_ROW_KEYS) != 0;
```

**The command limit went from 8 to 16 in the same release**
(`CASCADE_MAX_COMMANDS_PER_PLUGIN`), because a chooser for eight programmes needs
eight commands beside the keys a plugin already had. A host before 0.99.77 refuses
the ninth `add_command` with `CASCADE_API_LIMIT`: register the keys you can live
without last, or register the row keys only when `CASCADE_STATE_ROW_KEYS` is set, as
above. An instrument's memory rows (`CASCADE_CAP_INSTRUMENT` with a row feed) follow
the same contract and behave the same way. The web remote does not show panel rows
at all, so a flagged row is not delivered to a browser.

**From 0.99.122 a plugin may have 64 commands**, of which at most 16
(`CASCADE_MAX_PLATE_COMMANDS_PER_PLUGIN`) are keys on the plate; the rest must be
row-only (below), for a list with a row per item. A command is a plate key until
it is marked, so add and mark one at a time while the plate has a place free, and
stop at `CASCADE_API_LIMIT`: an older host gives 16 in all. Taking the row-only
flag away from a command answers `CASCADE_API_LIMIT` when the plate is full.

#### A command that is only for rows (0.99.118)

A command is also drawn as a key on your module's page, so a table of nine
pressable messages used to be nine extra keys there. Mark such a command
row-only:

```c
host->add_command(host->ctx, 12, "Highlight 14:32:05");
if (CASCADE_HOST_HAS(host, set_command_flags))
    host->set_command_flags(host->ctx, 12, CASCADE_COMMAND_FLAG_ROW_ONLY);
```

It is still a command, rows bound to it are
keys, and its press arrives through `poll_command`. A command starts with no
flags; relabelling it with `add_command` keeps them and `remove_command` forgets
them. `set_command_flags` answers `CASCADE_API_NOT_FOUND` for an id you have not
added and `CASCADE_API_UNSUPPORTED`, changing nothing, for a bit the host does
not know. **A host older than 0.99.118 draws every command as a key**, and its
rows work the same.

### A row shown as selected (0.99.118)

`CASCADE_ROW_FLAG_SELECTED` (0x00000010) draws a table row in the table's own
selected look, which has a background of its own; `WARN`, `GOOD` and `MUTED`
colour the text only, so a selected row is never mistaken for a watch hit. It
takes the look over those three, and it does not change whether the row is a key.
The host keeps no selection: you put the flag on the rows you mean, in each
`poll_rows`. It applies to a table row (`CASCADE_ROW_CELLS`) of a panel or of an
instrument's memory. `get_state` reports `CASCADE_STATE_SELECTED_ROWS`
(0x00080000) from the same release: **a host older than 0.99.118 ignores the
flag**, so keep your own way of marking the choice (a character in a cell) while
the bit is clear.

### Column headings that change (0.99.118)

`columns()` is read after `create()`. If your headings change - the user chose
another column order - say so:

```c
if (CASCADE_HOST_HAS(host, panel_columns_changed))
    host->panel_columns_changed(host->ctx);
```

The host calls `columns()` again for your panel and your instrument's memory rows,
on the thread that polls your rows: before the next `poll_rows`, or straight after
it when you made the call from inside `poll_rows`, so the headings and the rows go
together. The number of columns may change too (1 to
`CASCADE_PANEL_MAX_COLUMNS`). Call it when something changed, not on every poll;
it is lock-free and allowed on any thread. A width the user dragged stays with the
column's position. **A host older than 0.99.118 keeps the first headings**, so
when `CASCADE_HOST_HAS` is false, show a changeable heading some other way.

## Changing the receiver

Every `set_*` is a **request**: validated and permission-checked at once,
queued, and applied by the GUI thread at the start of its next frame through the
same code a click on the window, the web API or CAT goes through - so you get
exactly the clamps and readbacks a user would. `CASCADE_API_OK` means accepted
and queued, not done; watch `get_state`'s counters to see it land (normally
within one frame, about 16 ms). Requests from one plugin are applied in the
order they were made.

| Function | Grant | Accepts | Notes |
|---|---|---|---|
| `set_frequency(hz)` | tune | 0 < hz < 1e12 | puts the tuned channel on `hz` the way the frequency readout does: the VFO offset is kept, the radio's centre moves |
| `set_vfo_offset(hz)` | tune | \|hz\| < 1e8 | clamped into the live band |
| `set_mode(mode)` | settings | `CASCADE_DEMOD_NFM`..`_RAW` | moves the bandwidth to that mode's default, as the mode keys do; follow with `set_bandwidth` to choose another |
| `set_bandwidth(hz)` | settings | 100 Hz..10 MHz | clamped to the live channel |
| `set_squelch(db)` | settings | -200..+20 dB | -200 is always open |
| `set_sample_rate(hz)` | settings | 8 kS/s..61.44 MS/s | `NO_DEVICE` without a radio; the radio may round or refuse - read it back |
| `set_gain(name, db)` | settings | within the stage's range, half a step of slack | `UNSUPPORTED` for a name the radio has not got. **Under automatic gain** the write is honoured and, on a radio whose driver leaves automatic mode with a manual gain (the RTL-SDR, rtl_tcp and the Pluto do; an SDRplay, a Soapy radio and an Airspy keep their own switches), automatic gain is switched off **for the session**: the receiver's flag (`FOXAPI_RX_DEVICE_AGC`) and the window's Auto gain switch follow, but the user's remembered Auto gain setting for that radio is not changed - the next start and the next open of the radio come back as the user saved it. The diagnostics log says so (`source: automatic gain switched off for this session by a gain setting from ...`). Read the flag back, or send `set_device_agc(false)` first, if the gain must stay |
| `set_device_agc(on)` | settings | | `UNSUPPORTED` when the radio has no AGC |
| `set_running(on)` | settings | | start or stop the receiver |
| `set_volume(v)` | settings | 0..1 | the user's volume dial |
| `set_muted(on)` | settings | | the user's mute |

NaN and infinity are `BAD_ARGUMENT` everywhere.

## The stream clock

What `process()` cannot see: **when** its samples were, and whether the stream
it has been counting is still the one it started counting.

```c
CascadeStreamInfo si = {0};
si.structSize = sizeof si;
host->get_stream_info(host->ctx, &si);       /* fine inside process() */
```

An **epoch** is one unbroken stream. It advances whenever the host rebuilds the
decoder instances - a sample-rate change, a source change, a rescan, the patch
page taking the radio - which is exactly when a decoder is destroyed and created
again. Within an epoch, `iqFrames` and `audioFrames` count every sample handed to
the receiver's I/Q and audio taps from `epochStartUnixMs`, so sample *n* of the
I/Q tap was captured at about `epochStartUnixMs + 1000 * n / iqRateHz` ("about":
USB buffering puts the true capture time some milliseconds earlier).
`outputRateHz` and `outputFrames` describe the speakers' stream. When the
receiver's own decoders are not running (the patch page has the radio), the
rates read zero and the epoch moves.

This is the **receiver's** clock. An instance the patch page created is fed from
its own radio at the rate its `create()` was told.

`get_stream_info` is lock-free - the host is holding its runner lock while it
calls your `process()`, and this function does not take it.

## Processing the audio

`CASCADE_CAP_AUDIO_PROCESSOR` puts your plugin **in** the audio chain:

```c
typedef struct CascadeAudioProcessorApi {
    uint32_t structSize;          /* sizeof(CascadeAudioProcessorApi) */
    uint32_t flags;               /* reserved, 0 - anything else is refused */
    const char *title;            /* "Voice filter": shown where the host lists it */
    void *(*create)(uint32_t rateHz, uint32_t channels);
    void (*process)(void *handle, float *interleaved, size_t frames);
    void (*destroy)(void *handle);
} CascadeAudioProcessorApi;
```

- **Where**: after the host's own AGC, squelch, notch, auto-notch and noise
  reduction; before a plugin's `AUDIO_OUT` takeover, the patch page's audio, the
  volume, the mute, the recorder, the web stream and the sound device. So a
  processor refines what the user hears, and everything the user can observe of
  the audio is the processed audio. It is **after** the point decoders are fed:
  no processor can reshape what a decoder measures.
- **What**: 32-bit float, interleaved, `channels` per frame, at `rateHz` - 48000
  and 2 today, but honour what `create()` is told. In place, same length; a
  processor with look-ahead carries its own delay line. A rate or channel change
  is a `destroy()` and a fresh `create()`.
- **Several** run in load order (sorted file name), each fed the previous one's
  output.
- **Safety**: any NaN or infinity you return is replaced with silence before the
  next processor or the speakers see it, and counted.
- **Bypass**: a stopped plugin gets no instance.
- **Threads**: `create`/`destroy` on the control thread (the settings store is
  allowed there - the Host API tour reads its limiter threshold in `create()`);
  `process` on the real-time thread under the usual rules: no blocking, no
  allocation, no I/O, no exceptions.

A host older than level 1 ignores the bit. A plugin that also declares a decoder
still loads there; a processor-only plugin is refused there as "built for a
newer version of FoxSDR", which is true.

## Transmitting (host API level 2)

`CASCADE_CAP_TX_AUDIO` (0x4000) lets a plugin - a packet TNC, a Winlink-compatible
link - send audio **through the host's transmitter**. It is the first capability
that can put a signal on the air, so it is built to be the hardest one to use by
accident, and the rule it changes is stated plainly in
[TRANSMITTING.md](TRANSMITTING.md): the transmitter used to be keyed only by a
hand, and is now keyed by *a hand, or a plugin the operator has granted and
armed*.

```c
typedef struct CascadeTxAudioApi {
    uint32_t structSize;   /* sizeof(CascadeTxAudioApi) */
    uint32_t sampleRateHz; /* 48000 - this host takes no other rate */
    uint32_t channels;     /* 1 */
    uint32_t flags;        /* 0 - anything else is refused */
    int32_t (*pull)(void *handle, float *mono, size_t frames);
    int32_t (*active)(void *handle);
} CascadeTxAudioApi;
```

- **No `create`/`destroy`.** Like `CASCADE_CAP_AUDIO_OUT` it rides on your first
  decoder instance (`CASCADE_CAP_DECODER`, then `_IQ_DECODER`, then
  `_IMAGE_DECODER`); `handle` is the one that decoder's `create()` returned. A
  plugin that declares the bit with none of the three is **refused at load** with
  that reason.
- **`active()`** is non-zero while you want the transmitter keyed. It is called
  once per audio block on the real-time thread, whether or not you hold any
  grant - that is how the host learns you have asked, and what makes the GRANT
  TRANSMIT key appear on your plate. Polling costs you nothing and keys nothing.
  Read state you have already decided; do not decide in it.
- **`pull()`** is called **only while the host has keyed the transmitter for
  you**, never before, on the real-time thread, never concurrently with
  `process()`/`active()` on the same handle. It returns the frames written
  (at most `frames`), `0` for "nothing right now" (the host sends silence and keeps
  the key only while `active()` says so), or a negative number for "stopped for
  good" (never called again). Each call asks for the shortfall of a 100 ms lead,
  at most 4800 frames; the audio reaches the air about 100 ms after you return it.
  The usual real-time rules: no blocking, no allocation, no I/O, no exceptions.
- **Keep `active()` non-zero for as long as you want the key.** When it goes to zero
  the host stops asking for audio, plays out what you already returned (at most
  that 100 ms), and opens the key - so the last sample you hand over is on the
  air. Every other reason to unkey is immediate and discards what was queued.

### What has to be true for the host to key

All of these at once, on every frame; any one false and the key opens:

1. **The grant.** The user pressed GRANT TRANSMIT on your plate. Per plugin, saved
   by module file name, off by default. `get_state` reports
   `CASCADE_STATE_TX_GRANTED`.
2. **The operator's arming window.** On the TRANSMIT page the operator presses
   ARM FOR PLUGINS: 5 MIN, 15 MIN or 60 MIN. The window closes itself, is never
   saved, and is refused when no transmit radio is open or no plugin holds a
   grant. `get_state` reports `CASCADE_STATE_TX_ARMED` to plugins that declared
   this capability.
3. **The TRANSMIT page is on screen** and the application's frame loop is running.
4. **Your `active()` is non-zero and recent** (the host will not act on a reading
   more than half a second old - a stopped receiver is not a request).
5. **The radio is open and has not faulted**, and **no hand is on the PTT, the
   LATCH or the web remote's key** - a hand always has precedence.
6. **No fault since the window was armed.**

And it **unkeys** on: your `active()` going to zero (after the tail above), a
negative `pull()`, the window closing or running out, the page closing, the radio
closing or faulting, the application's frame loop stalling, the grant being taken
back, or **60 seconds of continuous key** - the transmitter's own latch cap, not
a second constant. When the cap fires the window closes with it, so a plugin that
holds `active()` high for ever is cut once and stays cut until the operator arms
again. While you are keyed `get_state` reports `CASCADE_STATE_TRANSMITTING`; the
flags are published once a frame, so you see a change within about 16 ms.

### What you do not choose

**Frequency, power and mode.** The transmitter is on the TRANSMIT page's
frequency (or the receiver's dial), at its power, in its mode - or, with the
page's **DATA (flat)** tick on (the default), **NFM with the pre-emphasis off**,
whatever mode the page shows: a data modem's tones have to reach the far receiver
flat. The host replaces a NaN or an infinity with silence and clamps your samples
to +/-1 before the modulator sees them. If you need a different frequency or
mode, tell the user in your own words and let them set it.

### Checklist for a transmitting plugin

- Check `CASCADE_HOST_HAS(host, get_state)` and read `CASCADE_STATE_TX_GRANTED`
  and `_TX_ARMED`; say plainly what the user must do (grant, arm) when they are
  clear, instead of sitting there asking.
- Keep running: a plugin the user has not opened (AUTO) is dormant and is never
  asked, so give the plugin a window, or ask the user to tick **Keep running**.
- Hand the host exactly the audio you want sent and no more; pad your own tail
  if the far end needs one.
- Expect the host to cut you at any moment (the window, the page, a fault, the
  cap) and be ready for `pull()` simply not being called again until the next
  key.

A host older than level 2 ignores the bit and never calls either function; test
`knownCapabilities & CASCADE_CAP_TX_AUDIO`.

## Marks on the spectrum and waterfall

```c
CascadeMarker m = {0};
m.structSize = sizeof m;
m.id = 1;                           /* yours; setting an id again replaces it */
m.kind = CASCADE_MARKER_POINT;      /* or CASCADE_MARKER_SPAN with widthHz */
m.freqHz = 145.500e6;
m.colourRgba = 0x40C0FFFF;          /* 0 = the host's own plugin colour */
snprintf(m.label, sizeof m.label, "calling");
host->set_marker(host->ctx, &m);
```

Up to 64 per plugin (`LIMIT` past that). `CASCADE_MARKER_FLAG_DASHED`;
`CASCADE_MARKER_FLAG_SPECTRUM_ONLY` keeps one off the waterfall. The host draws
them under its own tuning furniture and never lets them take a click, floors the
alpha so a mark cannot be invisible, clips a span to the view, and removes every
mark of a plugin that is stopped or unloaded. `remove_marker(id)` and
`clear_markers()` do what they say.

## Your own settings

```c
char buf[64];
int32_t n = host->settings_get(host->ctx, "station", buf, sizeof buf);
if (n >= 0 && n < (int32_t)sizeof buf) { /* buf holds it, NUL-terminated */ }
host->settings_set(host->ctx, "station", "IO93");
host->settings_set(host->ctx, "station", NULL);   /* delete */
```

- Stored in the application's config file, keyed on your plugin's **name** (the
  descriptor's), so they survive an update, which changes the file name.
- Keys: 1..63 bytes of `[A-Za-z0-9._-]`. Values: UTF-8, under 4096 bytes. 64
  keys per plugin. A plugin sees only its own keys.
- `settings_get` returns the value's full length and copies what fits, always
  NUL-terminated and never cut inside a character, so a return `>= cap` means it
  was cut. Pass a NULL buffer and `cap` 0 to measure.
- **Not on the real-time thread** (`WRONG_THREAD`).
- Written to disk by the host's own config save, within a few seconds. The
  application's last save happens **before** plugins are destroyed at exit, so
  store a setting when it changes, not from `destroy()`.
- The host loads the saved values before it re-attaches plugins at startup, so a
  plugin that reads its settings in `attach()` finds them - on the attach after
  the configuration has loaded (see "may run again", above). The **first** attach
  and `create()`, during the start-up scan, are before the load and find nothing.
  From 0.99.118 the load moves `settings_seq` for each plugin whose values it
  changes, so `settings_seq` can be above its first value although the user has
  edited nothing.
- **Renaming your plugin (0.99.118).** The store is still keyed on the name. The
  host also records, for each catalogue id, the names it has filed settings under.
  When a plugin installed from the catalogue (or a plugin site) is loaded under a
  new name, its settings are **copied** to that name, once, if the new name has
  none; the old entry is kept, so an older FoxSDR or your older build still finds
  it. Nothing is copied when another id has also used the old name. A module
  copied into the folder by hand has no id and keeps the name-only behaviour.
  **A host older than 0.99.118 copies nothing**: renamed there, your plugin starts
  from its defaults. A rename published in the same release as 0.99.118 has no
  record to go by, and is covered only when the program lists it (today:
  `ble-advertising`, "Bluetooth LE Advertising").

### Fields the host draws

`CASCADE_CAP_SETTINGS_UI` (0x1000) lets you describe a small form - up to 16
`CascadeSettingSpec` entries - instead of asking the user to edit anything by
hand. The host draws one field per entry wherever your controls appear, writes
each accepted edit into the store above, and advances `settings_seq`, so you
know to read the keys again with `settings_get`. The kinds:

| Kind | The host draws | Stored as |
| --- | --- | --- |
| `CASCADE_SETTING_TEXT` | a text box, up to `maxLength` UTF-8 bytes | the text |
| `CASCADE_SETTING_NUMBER` | a number box | decimal text |
| `CASCADE_SETTING_BOOL` | a checkbox | `"1"` or `""` |
| `CASCADE_SETTING_PATH` (0.99.74) | a text box and a **BROWSE FILES** key | the path as UTF-8 text, at most `maxLength` bytes |

A `PATH` field is for a file the user has to point you at - the program you
drive, say. The key opens the system's file dialog (Windows' own; on Linux
`zenity`, else `kdialog`, and with neither installed the host draws the box
alone). A chosen path goes down the same route as a typed one, and a cancel
changes nothing. The host never opens or checks the file, and does not require
it to exist: that is yours to do when you read the value back. A `placeholder`
ending in `.exe` makes the dialog offer programs first. **A host older than
0.99.74 does not know kind 3 and skips the field** (an unknown kind is skipped,
never refused), so a plugin that uses it must still behave when the value was
never set.

## Messages

```c
host->log(host->ctx, CASCADE_LOG_WARN, "No position fix yet - set the receiver's position.");
```

`INFO` is a line in the Decoder output window, labelled with your plugin's name.
`WARN` and `ERROR` are that too, and the newest one is also shown on your plate
in Fitted modules (`ERROR` as an alarm). `DEBUG` is accepted and dropped. Text is
cut at 511 bytes on a character boundary; a newline starts a new line. The queue
holds 256 messages between frames (`BUSY` past that).

**Messages are shown, not collected**: the host does not write them into its
diagnostic log or into any report it can send.

## Keys on your plate

```c
host->add_command(host->ctx, 1, "Scan now");   /* or relabel id 1 */
...
uint32_t id;
while (host->poll_command(host->ctx, &id) == 1) { run_command(id); }
```

Up to 16 keys (8 before FoxSDR 0.99.77, which refuses the ninth with `LIMIT`),
drawn on your plate in Fitted modules in the order you added them, two to a line,
labelled in your own words (the host does not translate them). A command can also
be bound to a row of your panel, so the user presses the row instead of a key on
your plate ([Panel rows the user can press](#panel-rows-the-user-can-press-09977)),
and from 0.99.118 a command can be
[only for rows](#a-command-that-is-only-for-rows-099118), with no key here.
A press is queued
(16 deep; the oldest is dropped past that) until you take it with
`poll_command`, which you should call from wherever your plugin already runs
regularly - a `poll_rows`, a `poll_state`, a `process()`. `remove_command(id)`
withdraws a key and any presses of it still waiting. A stopped or unloaded
plugin's keys disappear.

## The patch page

Every decoder you declare appears in the patch page's parts bin as it always
has, and runs there with the same table: the level-1 functions work from inside
a patch instance's `process()` too (it runs on a real-time thread, so the
settings store refuses it there as well). Two things differ on the patch page:
`get_stream_info` describes the receiver's chain, not your patch instance's
stream, and the receiver's own processors are not in the patch page's audio.
The host test suite runs a level-1 plugin's decoder on the patch page and
requires every call it makes from there to be answered.

## A minimal plugin

A complete plugin that meters the audio, reads the receiver from its panel, and
offers one key that tunes up 25 kHz. It degrades on an older host.

```cpp
#include <atomic>
#include <cmath>
#include <cstdio>
#include "plugin_abi.h"

namespace {
std::atomic<const CascadeHostApi*> g_host{nullptr};
std::atomic<float> g_db{-200.0f};

void attach(const CascadeHostApi* h) {
    g_host.store(h);
    if (CASCADE_HOST_HAS(h, add_command)) { h->add_command(h->ctx, 1, "Up 25 kHz"); }
}

void* create(uint32_t) { static int t; return &t; }
void process(void*, const float* x, size_t n) {           // real-time thread
    double s = 0; for (size_t i = 0; i < n; ++i) s += double(x[i]) * x[i];
    if (n) g_db.store(float(10.0 * std::log10(s / double(n) + 1e-20)));
}
int32_t pollText(void*, char*, size_t) { return 0; }
void destroy(void*) {}

void* panelCreate() { static int t; return &t; }
uint32_t columns(void*, char h[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    std::snprintf(h[0], CASCADE_PANEL_CELL_CHARS, "Tuned");
    std::snprintf(h[1], CASCADE_PANEL_CELL_CHARS, "Level");
    return 2;
}
int32_t rows(void*, CascadePanelRow* out, uint32_t cap) {  // GUI thread, every frame
    const CascadeHostApi* h = g_host.load();
    if (cap == 0) return 0;
    out[0] = CascadePanelRow{};
    std::snprintf(out[0].cells[1], CASCADE_PANEL_CELL_CHARS, "%.1f dB", g_db.load());
    if (!CASCADE_HOST_HAS(h, get_state)) {
        std::snprintf(out[0].cells[0], CASCADE_PANEL_CELL_CHARS, "needs FoxSDR 0.99.31");
        return 1;
    }
    CascadeReceiverState s{};
    s.structSize = sizeof s;
    if (h->get_state(h->ctx, &s) != CASCADE_API_OK) return 1;
    uint32_t id;
    while (h->poll_command(h->ctx, &id) == 1) {
        if (id == 1 && h->set_frequency(h->ctx, s.tunedHz + 25e3) == CASCADE_API_DENIED) {
            h->log(h->ctx, CASCADE_LOG_WARN, "Grant RECEIVER CONTROL to use Up 25 kHz.");
        }
    }
    std::snprintf(out[0].cells[0], CASCADE_PANEL_CELL_CHARS, "%.6f MHz", s.tunedHz / 1e6);
    return 1;
}

const CascadeHostClientApi kHost = {sizeof(CascadeHostClientApi), &attach};
const CascadeDecoderApi kDec = {sizeof(CascadeDecoderApi), 0, &create, &process, &pollText, &destroy};
const CascadePanelApi kPanel = {sizeof(CascadePanelApi), "Tiny", &panelCreate, &columns, &rows, &destroy};
const CascadeCapabilityEntry kCaps[] = {
    {CASCADE_CAP_HOST_CLIENT, sizeof kHost, &kHost},
    {CASCADE_CAP_DECODER, sizeof kDec, &kDec},
    {CASCADE_CAP_PANEL, sizeof kPanel, &kPanel},
};
const CascadePluginDesc kDesc = {sizeof(CascadePluginDesc), CASCADE_PLUGIN_ABI_VERSION,
    "Tiny", "1.0.0", "You", "MIT",
    CASCADE_CAP_HOST_CLIENT | CASCADE_CAP_DECODER | CASCADE_CAP_PANEL, 3, kCaps};
}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t v) {
    return v == CASCADE_PLUGIN_ABI_VERSION ? &kDesc : nullptr;
}
```

(Wrap every entry point in `try { ... } catch (...) { ... }` in a real plugin -
no exception may cross the boundary. The Host API tour shows the full shape.)

## What the host does not offer

Deliberately: no file access, no network access, no device enumeration or
opening, no drawing surface. A plugin that needs a file or a socket uses its
own; routing them through the host would only launder them. A plugin that needs
a picture uses the image, panel, instrument and map capabilities the header
already has.

## When a plugin misbehaves

The host does not trust a plugin's code to be right, and a plugin that is wrong does not take the application down with it
(docs/engine-stage4.md 6.28). What that means for an author:

- **Every call the host makes into your tables, except the signal path, is guarded.** `create`, `destroy`, `poll_text`, `poll_image`,
  `poll_tracks`, `poll_paths`, `poll_state`, `columns`, `poll_rows`, `get_tile`, `get_info`, `attach`, `press`, the preset table's `count`
  and `get`, and your module's load and unload. A fault inside your code (an access violation, a bad instruction, a divide by zero) or a C++
  exception that crosses the boundary is absorbed: **your plugin is switched off for the rest of the session**, its instances are put down
  without calling `destroy()` (they are leaked on purpose), your module stays mapped, and the person sees "switched off" on your row with a
  RE-ENABLE key. Nothing of yours is called again until they press it. (On Linux and macOS a fault in your code is a signal, which cannot be
  resumed from: the call is made unguarded there and a fault ends the process - the crash-loop rule below is what limits the damage.)
- **`process()`, the audio-out and transmit-audio `pull()`/`active()` and `retune()` are NOT guarded.** They run once per block on the signal
  path; a fault there ends the process with a report that names your plugin. (On an I/Q decoder's own thread, since 0.99.119, a C++
  exception from them switches the plugin off instead; and a `process()` that does not come back within a few seconds of the decoder being
  stopped switches it off, its thread left behind.)
- **A call that takes too long is named.** Each guarded call has a budget (the table is `kEntries` in `src/core/plugin_fault.hpp`, with the
  argument for each: thirty seconds for `create` and `destroy`, ten for `attach` and `poll_image`, five for the other polls, twenty for a
  tile or a lookup, sixty for the load).
  Past its budget a call is counted; past **four** budgets it is treated as never returning: a freeze report names your plugin and the
  entry point, and the plugin is switched off. Do your waiting on your own thread, never inside a poll.
- **A plugin that dies at start-up is left out of the next start.** The host records which plugin was in play and in which phase; a run that does
  not end in order makes the plugin that was inside `create()`, the load or the unload - or the only one that had just been created - a suspect.
  The next start begins without it (and says so); the one after gives it a second chance; a second suspicion disables it until the person
  re-enables it. `--safe-plugins` (or Shift held at launch) starts with no plugin at all.
- **A file that is not a plugin for this machine is refused before any of its code runs**: a truncated download, another processor's build, an
  executable, a library with no `cascade_plugin_query`, a file name that declares another plugin ABI (`-abi<N>-`), and a plugin-site file
  whose bytes are not the ones that were installed. The Fitted modules window shows the verdict.
- Crash and freeze reports name the plugin involved: an official plugin by its id, any other by a one-way hash (`site-` and eight hex digits)
  and its declared version - and, when a guarded call was in flight, which entry point.
- **A pointer you hand back is read under the same guard.** An image's or a tile's `pixels`, a path's `points`, the strings of a track-info
  answer are read by the host *after* your call has returned. If reading them faults - a wild pointer, a buffer shorter than the width, height
  and stride say, a string with no terminator before the page ends - that is your fault, in the entry point that gave the pointer: the plugin is
  switched off exactly as if the call had faulted. (A `NULL` where the header says never, or dimensions outside the header's bounds, are
  refused without a read and counted below.)
- **The host counts the rules you break, and says so once in the log.** Per plugin id and version: a `settings_get` / `settings_set` on the
  real-time thread (answered `CASCADE_API_WRONG_THREAD`), a write refused because a bounded store or queue was full (`LIMIT`, `BUSY`: 64 settings,
  64 marks, 16 commands, the 256-entry log and control rings), a malformed call (`BAD_ARGUMENT`), an answer that is more than the call allows (a
  poll that says it wrote more than it was given room for, a panel with more than eight columns), and **a host call made through a table the host
  has shut down by a thread of yours that was not inside one of your own calls** - which is a thread that outlived `destroy()`. Nothing is
  switched off for these: the host's answer is the ABI's refusal. But the module of a plugin that does the last one is **never unmapped** for
  the rest of the session (unmapping it would end the process under the thread), and the log line is
  `plugin: <id> broke a rule of the plugin API (<kind>)`.

## Decode events (appended after host API level 2)

A plugin can **publish** a structured event and **read** the events other plugins published. Three calls, appended at the end of `CascadeHostApi` (check
`CASCADE_HOST_HAS(host, post_event)`; `apiLevel` is unchanged - the struct size is the version, as for the schedule hints). Any thread, no grant.

```c
CascadeEvent e = {0};
e.structSize = sizeof(e);
e.frequencyHz = 148.0125e6;                       /* 0 = none; 0 .. 6 GHz */
snprintf(e.kind, sizeof(e.kind), "message");       /* [a-z0-9._-], 1 to 23 bytes */
snprintf(e.text, sizeof(e.text), "%s", line);      /* UTF-8, up to 191 bytes */
host->post_event(host->ctx, &e);                   /* the host fills plugin, seq, unixMs, flags */

uint64_t seen = 0;
CascadeEvent out[64];
for (int i = 0; i < 64; ++i) out[i].structSize = sizeof(CascadeEvent);
int n = host->read_events(host->ctx, seen, out, 64);   /* oldest first; n events with seq > seen */
if (n > 0) seen = out[n - 1].seq;
```

* **One ring, in memory only.** The newest `CASCADE_EVENT_RING` (1,024) events of every plugin; the host never writes them to disk. Sequence numbers start at 1 and are never
  reused, so "everything after the last I saw" is exact, and a reader that fell more than 1,024 behind sees the gap in the first `seq` it gets. `events_seq` is the newest number
  assigned (0 = none yet): poll it cheaply and call `read_events` only when it moved.
* **The host posts too.** Every decoder line the host drains (the text that fills the decoder panel) is also an event of kind `"text"` (`CASCADE_EVENT_KIND_TEXT`), posted under the
  plugin's name with the tuned frequency. A plugin that reads events therefore sees what the panel shows - and an alert or logbook plugin needs no private channel to the decoders.
* **What a post is refused for:** a NULL or short struct, a kind that is empty, has a character outside `[a-z0-9._-]` or is not terminated, a non-finite frequency (`BAD_ARGUMENT`),
  a frequency below 0 or above 6 GHz (`OUT_OF_RANGE`), a plugin that is not live (`DETACHED`). Control characters in the text become spaces; a text cut at 191 bytes keeps whole
  characters. The host assigns `plugin`, `seq`, `unixMs` and `flags` whatever the struct held.
* **Private plugins' events are their own.** An event of a plugin that sets `CASCADE_FLAG_PRIVATE_DATA` carries `CASCADE_EVENT_FLAG_PRIVATE` and is delivered only to that plugin
  (and to the host's own windows): another plugin's `read_events` skips it. Sequence numbers still count it, so a reader sees a gap, not a loss. This is what lets an alert or logbook
  plugin exist without receiving identifiers a private plugin keeps to itself.
* **Posting is bounded, not metered.** A plugin that posts without limit only costs the others the events it displaced from the ring; there is no per-plugin quota yet.
* **Not in this change:** the rest of the planned "level 3" list (azimuth and elevation, the symbol rate, several pictures per decoder) and any consumer inside the host (the alert
  rules and the decode database read the same ring through `PluginApiCore::hostEvents`).

## Recorder (appended after host API level 2)

A plugin can ask the host to start and stop an **audio take** of the radio it runs on, under a label it names - one take per talkgroup, per channel. Two calls,
appended at the end of `CascadeHostApi` (check `CASCADE_HOST_HAS(host, recorder_start)`; `apiLevel` is unchanged - the struct size is the version).

```c
if (CASCADE_HOST_HAS(host, recorder_start)) {
    int32_t r = host->recorder_start(host->ctx, "tg-1234");   /* 1 to 32 bytes of [A-Za-z0-9._-] */
    /* CASCADE_API_OK = accepted and queued, NOT "the file is open" */
}
...
host->recorder_stop(host->ctx);                                /* ends the take THIS plugin started */
```

* **A request, like `set_mode`.** It needs the **SETTINGS grant** the user gives the plugin (`CASCADE_API_DENIED` without it; the host offers the grant key to a plugin
  that has asked), it is queued (eight at most per host: `CASCADE_API_BUSY` when full) and applied by the host's next pass.
* **What the host does with it.** It starts the radio's own audio take, exactly as the user's Record key does, and the file goes to the recordings folder with the
  label first (`tg-1234_foxsdr_audio_<date>_<time>.wav`); with a recording file-name template in force the label is the template's `{bookmark}`.
* **What it never does.** It never takes over a take the user started (a start while the radio is recording is refused and logged, and the plugin is not told), and a
  plugin can stop only the take it started. A plugin that is stopped, unloaded or loses its grant has its take ended by the host. One take per radio.
* **Refusals.** `BAD_ARGUMENT` (NULL, an empty label, a character outside `[A-Za-z0-9._-]`), `OUT_OF_RANGE` (a label over 32 bytes), `DETACHED` (the plugin is not live).
  Nothing is recorded that the user could not record themselves, and nothing here keys a transmitter.

## Private data (`CASCADE_FLAG_PRIVATE_DATA`)

A plugin that handles identifiers of people or devices - a Remote ID serial, a trunked radio's subscriber id, a meter number, a Bluetooth address, a
callsign - sets one more bit in `capabilities`, beside the capabilities it really has:

```c
desc.capabilities = CASCADE_CAP_DECODER | CASCADE_CAP_PANEL | CASCADE_FLAG_PRIVATE_DATA;
```

It is a **flag, not a capability**: bit 31, no table, no entry in `capabilityTables`, outside `CASCADE_CAP_ALL_KNOWN`, and a plugin that declares only the
flag provides the host nothing and is refused like one that declares only bits the host does not know. A host that predates the flag ignores it, as
it ignores every bit it does not know (ABI 3's rule), so setting it never stops a plugin loading anywhere.

What a host that knows it does with the plugin's output:

| Sink | Private plugin's data |
|---|---|
| the host's own windows (decoder panel, map, rows, instruments) | shown, as always (memory only) |
| the web page ("decoded" lines, "tracks", the pictures served at `/api/image`) | **left out**: the lines and targets are not in the status; a picture's slot is listed with no bitmap (width 0, not complete) |
| a REMOTE engine-API session (`FOXAPI_LIST_DECODER_LINES`) | the line arrives numbered and named with its **text blank** |
| the diagnostics a person copies (the newest decoded lines) | **left out** |
| the diagnostic log and every report the host uploads | nothing of a plugin's text is ever written there: `poll_text` and `log` are memory only, whether or not the flag is set |

The flag changes none of the plugin's own duties, which the host cannot enforce: **never print an identifier to stderr or stdout** (the host captures a
process's stderr into its log, from which reports are made), and **never put an identifier, salt or decoded value into a setting** (`settings_set` writes
every value to the configuration file, with dated backup copies). A plugin that does either is not made private by this flag.

Settings of the PASSWORD kind travel the same configuration file as any other setting: whether they are protected at rest there is not decided
(owner decision pending) and this flag does not change it.

## Notices (0.99.118)

A plugin that needs the user to read something, and accept it, before a feature turns on (the pager plugins before they show positions) **declares the notice**
(`CASCADE_CAP_NOTICES`, 0x00040000) and lets the host show it. The host shows every notice that is waiting **when the plugin is installed or updated from the
plugin store** - one sheet for the whole press, one section per plugin - and afterwards lists all of a plugin's notices, with where each stands, under a
**Notices** heading on the plugin's page, where a notice can still be accepted or withdrawn. The search box finds them by the word "notice" and by their titles.

**The plugin stays the keeper of its own consent.** The host stores nothing about a notice: `get_state` asks your record where it stands, and `answer` hands you
the user's answer to record as you do today (POCSAG keeps a fingerprint of the words, the date and the FoxSDR version in its own settings, and asks again when
the words change). Nothing is accepted for the user: the host calls `answer(ACCEPT)` only when the user has ticked **that** notice's own box, and "Not now" calls
nothing. Nothing about a notice - its id, its words, its state, your fingerprint - leaves the computer: the sheet and the heading are the program's own windows
on this PC, a remote session (the web page, a control program) cannot see or answer one, and no report, log line or web page carries one.

```c
typedef struct CascadeNoticeSpec {            /* one per notice; static storage, valid while the module is loaded */
    uint32_t    structSize;                   /* sizeof(CascadeNoticeSpec) */
    char        id[CASCADE_NOTICE_ID_CHARS];  /* stable across versions; 1..31 bytes of [A-Za-z0-9._-]; unique in the plugin */
    const char *title;                        /* one line, under 128 bytes */
    const char *body;                         /* plain text, '\n' between paragraphs, under 8192 bytes */
    const char *tickLabel;                    /* the words beside the tick box ("I understand and accept this."), one line, under 256 bytes */
} CascadeNoticeSpec;

typedef struct CascadeNoticesApi {
    uint32_t structSize;                      /* sizeof(CascadeNoticesApi) */
    uint32_t count;                           /* 1..CASCADE_MAX_NOTICES (8) */
    const CascadeNoticeSpec *notices;
    int32_t (*get_state)(const CascadeNoticeHost *host, const char *id, CascadeNoticeState *out);  /* UNANSWERED | ACCEPTED | DECLINED, and the day */
    int32_t (*answer)(const CascadeNoticeHost *host, const char *id, uint32_t answer);              /* CASCADE_NOTICE_ANSWER_ACCEPT | _WITHDRAW */
} CascadeNoticesApi;
```

| Rule | Why |
| --- | --- |
| `get_state` and `answer` are **module-level**: no `create()`, no `attach()`, no instance. The plugin may be asleep or stopped. | The notice has to be shown at install time, before the user has answered anything - and nothing of the plugin's radio or network code may start for that. |
| They are handed a `CascadeNoticeHost`: your own settings (`settings_get`, `settings_set`, as the host table's), `unix_time_ms` and `hostVersion`. Nothing else, and not valid after the call returns. | The same reason: there is no receiver, no marker and no command to reach. |
| They run on the thread that polls your panel, **not** the decoding thread. If the decoding thread reads your consent, make that read safe yourself. | As for every table that is not the signal path. |
| `get_state` returns `CASCADE_API_OK`, or says "cannot tell". **Never report an acceptance you could not read.** A refused read is not an answer. | The host then offers no tick for that notice until you can say. |
| `answer` records the answer and returns `CASCADE_API_OK`, or a negative code and records nothing. An answer you cannot keep is not taken. | The host then shows the notice as it was and says so. |
| A settings value written through the `CascadeNoticeHost` advances `settings_seq`, as an edit through the host's own form does. | A running instance finds out the way it finds out about every other host-side edit: it re-reads when `settings_seq` moves. |
| Changed words are a new question: report `UNANSWERED` again. The host shows it again at the next install or update. | The fingerprint is yours; the host never compares text. |

**Does this host show notices?** In `attach()`, test `CASCADE_HOST_COVERS(host, knownCapabilities) && (host->knownCapabilities & CASCADE_CAP_NOTICES)`. The bit is
set only by a window that really shows notices; a FoxSDR older than 0.99.118, a headless engine and the Legacy (classic) window leave it clear, and there
**your plugin must go on showing its notice inside its own page**, exactly as it does today. (A host that does not know the capability ignores it, so declaring it
costs nothing there.) A plugin built against an older header declares nothing, and gets only its catalogue **legal notice** shown at install and update - the one
the catalogue carries for it - which the Notices heading lists first.

A malformed table - no entries, more than 8, a null list or a null function - refuses the module with its reason; an entry of another size, with a bad or repeated
id, or with a title, tick or body that is empty, too long, several lines (title, tick) or not UTF-8, is skipped.

The step-by-step move of a plugin's notice to this call, with the pager plugins' `page_positions.h` as the example, is in
[plugin-notices-howto.md](plugin-notices-howto.md).

## Checklist before you ship

- Every level-1 call is behind `CASCADE_HOST_HAS`, and the plugin says what it
  cannot do on an older host rather than going quiet.
- No `settings_*` call on the real-time thread; no allocation, blocking or I/O
  in `process()`.
- A refused request tells the user which grant would help.
- A plugin that transmits reads `CASCADE_STATE_TX_GRANTED` / `_TX_ARMED` and tells
  the user what is missing; it never assumes it will be keyed (see
  [Transmitting](#transmitting-host-api-level-2)).
- Settings are stored when they change, not in `destroy()`.
- The table pointer is kept in an atomic (attach and the real-time thread both
  read it) and `attach()` is idempotent.
- Test against a fake host with a full table, an old-size table
  (`structSize = offsetof(CascadeHostApi, apiLevel)`) and no table - the Host
  API tour's test is a template.
