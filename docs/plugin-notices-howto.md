# Moving a plugin's notice to the host's notices call (FoxSDR 0.99.118)

For the plugin lanes. The interface is in [PLUGIN-API.md](PLUGIN-API.md#notices-0-99-118); this is how to move a notice the plugin shows inside its own page.
The example is the pager plugins' positions notice, `src/mapkit/page_positions.h` (plugins repository, branch `plugins/line-118c`). Nothing in that repository was
changed to write this.

## What the plugin does today

The notice is a title, three paragraphs and a tick, drawn as rows in the plugin's panel while `state_ == kPositionsAsking`. Its keys are `kPosCmdSwitch` (201:
Show / Hide / Cancel) and `kPosCmdAccept` (202: the tick). The consent is two settings of the plugin's own: `map.on` ("1" while positions are wanted) and
`map.consent` (`"<fingerprint 16 hex>;<YYYY-MM-DD>;<FoxSDR version>"`). `consentIsForTheseWords` compares the stored fingerprint with
`positionsDisclaimerFingerprint()` - FNV-1a over every word shown - so changed words ask again.

## What moves

1. **Declare the notice** (new, static): one `CascadeNoticeSpec`, id `"positions"`, with the words the plugin already has - `kPosTitle` as `title`; `kPosPara1`,
   `kPosPara2`, `kPosPara3` joined with `"\n"` as `body`; `kPosTick` ("I understand and accept this.") as `tickLabel`. Add `CASCADE_CAP_NOTICES` to the
   descriptor's `capabilities` and an entry for `CascadeNoticesApi` to `capabilityTables`.
   **Keep the words byte for byte**: they are the owner's, and the fingerprint is over them.
2. **`get_state(host, "positions", out)`**: read `map.consent` through `host->settings_get`. `CASCADE_API_NOT_FOUND` is `UNANSWERED`; a negative result is "cannot
   tell" - return it, never `ACCEPTED`. If `consentIsForTheseWords` holds, answer `ACCEPTED` and copy the date out of the stored value (characters 17 to 26); otherwise
   `UNANSWERED`. This is the existing `refresh()` read, with the host's `CascadeNoticeHost` in place of the attached table - and no `attach()` needed.
3. **`answer(host, "positions", ACCEPT)`**: what `press(kPosCmdAccept)` does at its `else` branch - build the value with `consentValue` (the date from
   `host->unix_time_ms`, the version from `host->hostVersion`), `store` `map.consent`, then `map.on = "1"`. Return `CASCADE_API_OK` only if **both** stores took (that is
   the "a tick that cannot be kept is not taken" rule). `answer(..., WITHDRAW)`: delete `map.on` and `map.consent`; the notice is `UNANSWERED` again.
4. **Say whether the host shows it.** In `attach()`: `hostShows_ = CASCADE_HOST_COVERS(h, knownCapabilities) && (h->knownCapabilities & CASCADE_CAP_NOTICES) != 0`.
   - `hostShows_` true: in `topRows`, **do not draw the disclaimer rows or the tick row** for `kPositionsAsking`. The "Show pager and P25 positions" key still
     exists: pressing it while the notice is unanswered now only says, in one heading row, "Accept the notice under Notices on this plugin's page first" (and does
     not open the in-page disclaimer). Once `get_state` says `ACCEPTED`, it turns positions on as it does today.
   - `hostShows_` false (an older FoxSDR, the Legacy window, a headless engine): everything stays as it is - the in-page disclaimer, the tick, the cancel key.
5. **Hear of the answer.** The user's tick arrives through `answer()`, which wrote the settings; `refresh()` already re-reads them (once a second, and when
   `settings_seq` moves). Read `settings_seq` in `maintain()` and force a `refresh(true)` when it moved, so positions switch on at once.

## What does not change

- `onPage`, the marker store and every thread rule: nothing here touches the decoding thread. **`get_state` and `answer` run on the thread that polls the panel.**
  `accepted_` and the stored values are read by the decoding thread through `state_` only; keep it that way.
- The fingerprint, the settings keys and the date format: a user who accepted on 0.99.117 is still `ACCEPTED` after the move.
- A plugin built with this change still loads on 0.99.117 (the capability bit is ignored there) and keeps its in-page notice there.

## Test it

- Against a fake `CascadeNoticeHost` with an empty store: `get_state` is `UNANSWERED`; after `answer(ACCEPT)` it is `ACCEPTED` with today's date; after `WITHDRAW` it
  is `UNANSWERED`; a `settings_get` that returns `CASCADE_API_BUSY` makes `get_state` return that code.
- Change one word of the body: a stored consent becomes `UNANSWERED`.
- Drop `CASCADE_CAP_NOTICES` from the host's `knownCapabilities`: the in-page rows are drawn again.
- `get_state` and `answer` called with no `create()` and no `attach()` do not start a thread or open anything.

The FoxSDR side's fixture, `tests/fixtures/notices_plugin.cpp`, is a small complete example of the three calls and the settings record, with a version that changes
its words and one that does not.
