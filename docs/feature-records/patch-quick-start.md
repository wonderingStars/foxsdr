# The patch panel's Quick Start (QS1, lane E8, 2026-11-30)

Owner, 2026-11-27: "a quick stat menu for the patch panel would be good where it show you all premade templates ... we would go one step better and allow muliple
and allow them to the set them to a specica radio and add muliple workflows".

Plugin-first does not apply here: the patch panel is the host's own.

## What the user sees

- A QUICK START key in the patch band. On an empty patch (radios with nothing wired) the canvas also offers it (OPEN QUICK START / NOT NOW).
- TEMPLATES: a card for every blueprint of a fitted plugin, the airport "listen to the tower" groups, every decoder in the plugin store that is not fitted
  (with GET, which opens the plugin store searched for it, so the store's own GET and legal notice are the only route), and My templates. Search and category keys.
  A fitted card shows its purpose, frequency, the radio it needs and its status. A card for a plugin that is not fitted shows no frequency: the frequency is the
  plugin's own preset, which is not known until it is installed, so none is invented.
- Tick several. Each ticked card has a radio picker: the attached radios, the signal generator, a new radio slot. Radios that cannot take it are greyed, with why.
- PLACE puts every ticked card down below what is already there, or nothing at all with the reason.
- MY WORKFLOWS: rename, RUN / STOP, SAVE TO MY TEMPLATES, REMOVE (asked twice). PRESETS still saves the whole patch, workflows included.

## The workflow model: a named group inside the one graph

`core/patch_graph.hpp` `Workflow` {id, name, on}; `Node::flow` says which workflow a part belongs to. A Radio is never a member, because two workflows may share
one. Why not a graph per workflow: the engine holds ONE graph and rebuilds one radio's DSP set at a time from it (`engine_patch_radios.cpp` patchPublishSets,
`radioSignature`), so a second graph would be an engine redesign. **No engine source file changes**: a stopped workflow is left out by `Graph::effective()`,
which the engine already compiles from (`compilePatchPlan`). The classic window and every engine path read the same graph.

- A stopped workflow's parts are dropped, and so is anything left with only dropped parts feeding it. A view something running still feeds is kept (the
  spectrum of a shared radio does not go blank when the workflow that placed it stops).
- STOP switches the radio off only when nothing else on it wants it. RUN with the patch stopped runs that one on its own, and sends START only after the new
  switches are with the engine.
- On disk: `flow <id> <on> <count> <node ids> <name>` lines after the wires. A patch with no workflow is byte for byte as before. An older build skips the lines
  (it already skips unknown lines), so it keeps every part and wire and loses only the grouping. `patchTemplates` is a new config key in the Interface half.

## Radio rules (core/patch_quickstart.hpp, tests/test_patch_quickstart.cpp)

- Caps: at most `kMaxRadios` (5) Radio parts in a patch (the graph's own rule, unchanged), AND at most 8 radios open in total with the other receivers
  (`kMaxOpenRadios`, the engine's device ledger). Whichever is reached first refuses, in words.
- Ranges come from the drivers' own constants (the test pins the table to their headers). Unknown ranges (every SoapySDR radio) are offered and said to be
  unknown. An RTL-SDR below 24 MHz is offered with a warning (only a Blog V4 or direct sampling hears it). Rates are judged for RTL-SDR and HackRF only.
- Sharing: audio and listen chains need their channels inside 90 % of one capture and at least 25 kHz from its centre. An I/Q decoder wired straight to the
  radio needs the centre on its own frequency, so two of those share only on one frequency and one rate.
- The default is a free radio that can certainly tune it, then a free one with an unknown range, then sharing, then a new radio slot (the signal generator on a
  machine with no radio, as a blueprint places today).
- Templates never key a transmitter: a fragment with a test generator, or a sink outside the receive-side allow list (`generatorMaySink`), is refused whole.

## No plugin is read to build the gallery

`slint/patch_quick.cpp` reads only the C API table's lists and facts, which the engine has already published. `test_slint_host_patch`
(`theGalleryLoadsNoPlugin`) builds the gallery against a stub table that is its only source, checks that opening sends only the native radio scan, and checks that
neither the page logic nor the core header names the plugin host or any library load.

Whether the patch keeps running while it is edited is answered separately, in `patch-live-edit.md`.
