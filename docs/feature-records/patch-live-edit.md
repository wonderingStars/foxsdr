# Does the patch keep running while it is edited? (BRIEF-EX row LIVE, lane E8, 2026-11-30)

**Yes: the patch keeps running while it is edited, and an edit never touches another radio.** But an edit that changes what one radio processes rebuilds that
radio's whole DSP set, which restarts every decoder on it. Measured with the real engine, a running patch on two signal-generator radios, every edit sent as the
page sends it (`tests/test_engine_api_patch_live.cpp`; "kept" = same open radio, still reading, same DSP set; "rebuilt" = same radio still reading, a new set
published; "reopened" = closed and opened again). The other radio was kept on every row.

| Edit | The edited radio |
|---|---|
| move or resize a node; rename a channel | kept |
| squelch on/off or level (pushed live) | kept |
| add a part with nothing wired; add a spectrum | kept |
| demodulator mode; channel frequency; radio centre | rebuilt (the radio stays open) |
| wire or unwire a channel, a speaker; delete a wired part | rebuilt |
| STOP or RUN one workflow on a radio another workflow shares | rebuilt |
| radio sample rate (or device) | reopened |
| radio switch off / on | closed / reopened |
| add or remove another radio with its chain | the others kept |
| STOP the only workflow on a radio | that radio closes |

What "rebuilt" costs (same test, part 2): `buildRadioSet` asks the plugin for a NEW instance of every decoder on that radio, including the ones the edit did not
touch, and the old instances are destroyed when the set is retired. Whatever a decoder was half-way through is lost (a WEFAX or SSTV picture, a partial
message), the channel filters and demodulators start cold, and the audio held in the radio's ring is dropped (`patch_runner.hpp` adoptImpl, resetRing). Speaker
files stay open across a rebuild: the destination is shared, so no new file starts. This matters more with Quick Start, because two workflows can share a radio:
adding or stopping one restarts the other's decoder.

**Not fixed here: it is not a small change.** It moves live plugin handles between sets across the GUI-to-DSP hand-off in `patch_runner.hpp`, where a mistake is a
crash on the audio thread or a `destroy()` on the wrong thread. The design:

1. Split `radioSignature` into one key per decoder: node, source, channel offset and decimation, input and output rates, centre, plugin key, API table pointers, name.
2. Building a new set, a decoder whose key equals one in the set the DSP is running is not created: the new set records a "carry" entry with that key.
3. In `Runner::adoptImpl`, under the lock it already takes, move each carried `unique_ptr<RunningDecoder>` from the old set into the new one and fix its channel
   index. The moved-from slot is null, so retiring the old set destroys nothing that is still running. Nothing is allocated on the DSP thread.
4. A carry is only valid against the set actually running. If the last published set has not been adopted yet (`hasPending_`), build everything fresh (or have the
   GUI thread keep which set each key was last adopted in), so a superseded pending set can never be carried from.
5. Keep the audio ring when the taps that feed it are unchanged.
6. Tests first: flip part 2 of `test_engine_api_patch_live` to expect ONE new instance; add publish-then-publish-before-adopt, a plugin that refuses, and a
   ThreadSanitizer run (`test_patch_runner`).
