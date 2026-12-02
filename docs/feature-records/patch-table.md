# The patch's Table part: what the decoders said, one row a message (lane E32, 2026-12-01)

Owner, verbatim: "add a new compants that sorts data from pocgas and other apps in to rowers so the user can read them easy".

**What it is.** A patch part, `NodeKind::Table` (kind 11, appended after the second pass's four), placed from the same row of part keys as Text out and Map in
both windows. One Text input, which takes any number of decoders (Text fans in, `Graph::connect`), no output. The rules are plain code with no window in it:
`core/patch_table.hpp` (rows, sort, FIND, PAUSE, the cap, the POCSAG split), `core/patch_table_feed.hpp` (which lines go to which Table),
`core/patch_table_words.hpp` (every sentence, shared by both windows). Tests: `tests/test_patch_table.cpp`, `tests/test_patch_table_graph.cpp`,
`tests/test_engine_api_patch_table.cpp`, the Table cases of `src/slint/tests/test_slint_host_patch.cpp`.

## What each kind of decoder gives a Table, and why

| Decoder | What the Table shows | Why this and not more |
|---|---|---|
| **POCSAG** (a line `POCSAG <baud> addr=<7 digits> func=<0-3> [watch=<label>] <alpha\|numeric\|tone>[ partial]: <text>`) | **Time, From, Address, Function, Message.** Message is the page's text; a tone-only page says `tone`; a partial page says `partial: <text>`; a watch-list hit keeps its `watch=<label>`. | The line writer is in the plugin (`pocsag_decoder.h`, `Engine::deliver`). One rule (`splitPocsagLine`) follows it exactly; any line that does not fit (the `stats:` lines, a non-digit address) stays whole in Message. Baud and the alpha/numeric word are not columns: the brief's four are. |
| **Any other text decoder** | **Time, From, Message** (the whole line). The Address and Function columns appear only while a row held has something in them. | No field is guessed. |
| **A decoder with a table of its own** (POCSAG 1.2.0+ and FLEX 1.2.0 draw one on their plugin page) | The same as any other text decoder: its text lines. Its own table is NOT read. | A plugin's panel is a **snapshot per plugin module** (`HostPanel::rows`, replaced every poll), not a stream per patch decoder: no message boundary, no time, rows that wrap over several cells, status and "Frame details" rows among them, a ring of at most a handful of pages, and one module-wide history shared by the receiver's copy and every patch copy. Turning that into one row per message means guessing. See the smallest additive change below. |
| The receiver's own copy of a wired plugin | Rows marked `<plugin> (receiver)`, matched by the plugin's name as the Map matches targets (`tracksOf`). | Item 7 of the brief: the Map shows the receiver's targets for the plugin wired into it; the Table shows its lines. |

**The smallest additive change that WOULD let a Table show a decoder's own fields (not made: the brief says stop on that part).** A host-API call in the
plugin ABI, for example `CascadeHostApi::post_record(ctx, const char* const* cells, uint32_t n)` after `set_command_flags`, behind a new `CASCADE_HOST_HAS`
level: the plugin says one finished message as columns, in order, once; the host stamps time and decoder, and keeps the column headings the plugin named
(`panel_columns_changed` already exists for headings). A plugin that does not call it is shown as today. Additive, ignorable by an older host, and it keeps the
private flag working (a private plugin's records would be marked as its lines are).

## Reading it

Newest first; a click on a heading sorts by it and again turns it round (rows with nothing in that column come last either way; ties stay newest first; digits
sort as numbers); FIND keeps the rows whose shown cells hold the text (capitals do not matter); PAUSE holds the rows on screen still while the new ones wait
and are counted, RESUME puts them all in; a click on a row marks it, with the kit table's own selected look (`Theme.table-selected` ground, `Theme.accent-soft`
ink; in the classic window ImGui's selectable); a long message wraps inside its row; the headings stay put while the rows scroll; the part resizes from its
grip like the Map.

**Bounded, and memory only.** At most **5,000 rows** a table, the rows waiting during a pause included: the oldest is dropped and the count shown on the part
(`%zu oldest dropped (it holds 5000)`). Nothing is written to disk, to a setting, or sent. A Table starts empty and takes what is said after it is wired; cutting
a wire does not take rows back (a Text out's rule); removing the part drops its rows. A pause that outlasts 5,000 rows drops the oldest on screen.

**Rows keep arriving while another page is open.** The new window reads the engine's decoder list every tick, shown or not; the classic window routes every
frame. With no Table in the patch the lines are passed over, so a Table added later starts from then.

## Private data

POCSAG (1.4.0) and FLEX (1.2.0) set `CASCADE_FLAG_PRIVATE_DATA`: their text may appear in the host's own windows on this PC, nowhere else.

**A gap in the program was found and closed by this lane, first, in its own commit.** A PATCH decoder's lines were never marked private: the engine marks a line by
its plugin's name, in the loop over the receiver's runners; a patch line carries the *node's* name and was appended with no mark. So with a private decoder wired to
a Text out (v0.99.117 has the same code, read at that tag, not run), its lines reached the web page's "decoded" list, a remote session's DECODER_LINES, and the
copied diagnostics; and its decoder face (PATCH_LIVE kind 4, the newest line) reached a remote session. The mark now comes from the plugin's descriptor when the
patch decoder is built and travels with every line and with the face. **Not examined:** a private *picture* decoder's patch pictures (`read_image`, PATCH_LIVE kind
6's caption).

`tests/test_engine_api_patch_table.cpp` (real engine, a running patch, two real fixture modules, one private): the host's own window reads both; a remote session
reads the private rows with their text blank; the web page, the copied diagnostics and the event feed carry none of it; the face is blank for a remote session; a
Table fed from a remote session holds no row of the private decoder (a blank line is never a row), and one fed from the local session holds them all. Each guard was
removed on its own to see the test go red.

## Does editing a Table interrupt the patch? (`docs/feature-records/patch-live-edit.md` rules)

Measured on the real engine (`editedWhileRunning`): a running patch, the radio open, its DSP set generation counted:

| Edit | The radio |
|---|---|
| add a Table with no wire | kept (same radio, same DSP set) |
| wire a decoder into it; wire a second; cut a wire | kept |
| remove the Text out beside it | kept |
| remove the Table | kept |

The DSP signature (`dspSignature`) reads nothing of a Table, and the engine's only use of one is `decoderIsShown`, which decides whether a decoder's lines go to the
backlog. **None of these edits rebuilds the radio's set.** (A decoder newly wired to a Table starts to be *shown*, which only changes where its lines go.)

## The patch file

A Table is an ordinary **format 6** node line (kind 11); a patch with a Table and nothing needing format 7 is still written as format 6. **What 0.99.117 does with a
patch that holds one** (its own `patch_graph.hpp`/`patch_io.hpp` from the tag, compiled and run on a file this branch wrote): `ok=1 dropped=2 parts=5 wires=4` -
the Table is dropped and counted, and so is its wire; every other part and wire is kept; it logs "the saved patch lost 2 connection(s) on loading", and a save by
that program leaves the Table out of the file for good. (0.99.117 has no workflows: it ignores the `flow` line.) A patch without a Table is written byte for byte as
before.

## Quick Start and blueprints

Not changed: no template or blueprint places a Table. `removeWorkflow` hands a Table that another workflow still uses to that workflow, as it does a Map.

## Shared with other lanes (not copied)

`src/core/patch_graph.hpp`, `patch_io.hpp`, `patch_plan.hpp`, `patch_quickstart.hpp` and `src/slint/{patch_logic,patch_publish}.*`, `ui/patch_page.slint`, `src/gui/app_window.*`
(E8, already in the base). `src/slint/ui/main.slint` and `main.cpp` are not touched. MAPCOLS (`feat/map-list-columns`, not in this base) adds
`src/core/track_list_columns.hpp` and choosing columns for the *map's list*; nothing here uses or changes it, and the Table does not let the user choose or order
its columns (not in this lane). E18 (`fix/no-surprise-retune`) touches `engine.cpp`, `config.cpp`, `main.slint`: this lane's `engine.cpp` lines are in
`pumpDecoderOutput`, `rebuildPatchCatalogue` and `fox_engine_api.cpp`'s `takeDecoderLines` and PATCH_LIVE read.

## New translation keys

`tools/i18n_keys.py` lists them; not translated here. The Table's sentences are all in `core/patch_table_words.hpp`; the parts bin's `Table`, the captions `TABLE`, and
two accessible names in `patch_page.slint` (`{} - text output`, `{} - input`).
