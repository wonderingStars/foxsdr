# A saved patch survives a plugin update, and a running patch survives another page being opened (lane E38, 0.99.118)

The owner's own patch, 1 Dec 2026, FoxSDR 0.99.117, a real radio: the POCSAG decoder component of his saved patch stopped working after he updated the plugin in the store, and
merely showing another page stopped the running patch. Both are fixed in the program. (Lane P21 reproduced the first in `REPORT-P21.md`, row 10.)

## Fault 1: a decoder component is tied to the plugin's file name

**Cause.** `Node::plugin` of a Decoder node is the module key, which is the module's FILE NAME, and the store's file name carries the version
(`pocsag-decoder-1.2.0-abi3-win-x64.dll`). An update removes the old file, so the saved patch named a file that was gone: START opened the radio, `findDecoder` found nothing,
the plan said `PluginMissing`, no decoder started and no log line said so.

**What a person sees now.**
- A decoder component also holds the plugin's catalogue id and its name (`Node::pluginId`, `Node::pluginName`). The file name is kept as a hint.
- Loading a patch whose component names a file that is gone: if a fitted plugin has the same id, the component uses it, the patch runs, and the log says so in one line:
  `patch: decoder node N follows its plugin: <old file> is not fitted any more, <new file> is the same plugin (<id>)`.
- A patch saved by 0.99.117 (no id on file) is read by its file name: `<id>-<digit>...` names the plugin when exactly one fitted plugin's id fits; longest id wins; a tie is not guessed.
- Nothing of that plugin fitted: the radio and the rest of the patch run as before; the component's own face (rust) and its inspector say
  `This decoder needs the plugin "<name>", which is not fitted.`; the inspector has a key `Get it in the plugin store` that opens the store searched for it (the same route as Quick Start's GET).
  The log says it once: `patch: decoder node N needs the plugin "<name>" ... which is not fitted - the rest of the patch runs`.
- A plugin UPDATED while a patch using it RUNS: the rescan already destroys every decoder instance (the old module is unmapped, `detachAndUnloadPlugins`), so "stays on the old one" is
  not possible. Before this lane the decoder simply stayed gone. Now the node moves to the new module on the next pass, the patch stays running, and the radio's decoders start again
  in the new file, with the line above.

**Where the id comes from** (the same source of truth as lane E22's settings that follow the id): the install record (`PluginRepo` manifest, `InstalledPlugin::id` and `::source`),
`pluginIdentityKey(source, id)`; the settling is `core/patch_plugin_follow.hpp` `followDecoderPlugins`, run by `Engine::followPatchPlugins` every pass that runs the patch step, before the
plan is compiled. The key wins when it is loaded (a person who chose another plugin changed the file name; the id then follows).

**File format.** One extra line per decoder that has an id, after everything else: `pid <node id> <id token> <name token>` (tokens are `encodePluginKey`'s). A patch with no ids is written
byte for byte as before. **0.99.117 reading a new file:** it skips a line it does not know (patch_io `parse`), so it keeps every part, wire and the file name and loses nothing it used to
have; proved by running the 0.99.117 `patch_io.hpp` over a new file (`tests/roll_back` in the lane report).

## Fault 2: leaving the PATCH page stops the patch

**Why it stopped** (`Engine::pumpPatch`, `src/engine/engine_patch_radios.cpp`): the whole patch step (catalogue, transport, radios, plan, DSP sets) ran only while the window's patch view was
showing (`patchPageOpen_`); the edge from showing to not showing was the "close rule": stop every patch radio, finalise files, hand the receiver its radio back
("a patch still playing from a window you have closed is a receiver whose controls you cannot find"). Nothing else needed it: the receiver is on the signal generator while the patch holds
its radio (`patchMainKeep_`), and that stays true.

**What is built (keeping it running).** A window that shows a running patch wherever the person is says so in `FOXAPP_OP_SET_PATCH_PAGE_OPEN` (`ival[1] = 1`). For such a window the engine runs
the patch step while the patch runs, page shown or not; the close rule applies only when the patch is not running. A window that sends nothing in `ival[1]` (the classic window, a remote client)
gets exactly the old rule.
- The patch stops when the person presses STOP on the page, when the status bar's **Stop patch** key is pressed, or at quit (the engine's shutdown already stops every patch radio).
- Wherever the person is, a running patch is one chip at the left of the status bar, `PATCH RUNNING` with its radios' names, which opens the patch page; the bar's **Stop patch** key stops it.
- The receiver choosing a radio the running patch holds is REFUSED (the ledger's rule, unchanged) and the person is ASKED in the window's one sheet, in one sentence with two keys:
  `The running patch is using <radio>. Stop the patch to use it here?` - `Stop the patch` / `Keep it running`. Never silently.
- LISTEN (the airband monitor) needs the receiver's radio too: with a patch running it does not start, and says why on its own note line (`The patch is running and has the radio ...`).
  (It used to close the patch view, which stopped the patch.)

**Never two owners of one radio; never a transmit path.** Nothing here opens, keys or retunes a radio: the patch step is the same code that already ran with the page shown; the ledger and the
loan (`receiverSourceForPatch`) are unchanged. See the transmit decisions file: no transmit path is touched.

## How it is proved (see `REPORT-E38.md` for the real log lines)

| rule | RED first | test |
|---|---|---|
| a 0.99.117 patch + an update + START runs the decoder in the new file | decoder not started, node still names the old file | `tests/test_engine_api_patch_follow.cpp` F1 |
| a node holding its id; no plugin fitted; an update while running | the same / a decoder of another plugin | F2, F3, F4 |
| the settling rule, the `pid` line | - | `tests/test_patch_plugin_follow.cpp` |
| the note, the key, the face | - | `src/slint/tests/test_slint_host_patch.cpp`, drive `patch-needs-plugin` |
| leaving the view keeps the patch; STOP; quit; the old rule for a window that does not say | the patch stopped, the radio reopened | `tests/test_engine_api_patch_keeps_running.cpp` K1-K4, K7 |
| the receiver's choice of the patch's radio is refused as "the running patch"; LISTEN says why | kind 2, the patch stopped | K5, K6; `tests/test_radio_refusal_popup.cpp` |
| the real window: START, another page, chip, Stop patch | - | drive `patch-keeps-running` |

New tr() keys: see the commit messages (13).
