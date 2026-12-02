# Open a plugin from where you are (0.99.118, lane E34)

Owner, 1 Dec 2026, after an hour failing to switch on pager positions in his own program: "this all needs to be made easier, I can't even do it and I made it".

## The rules

1. **One action, "Open"**, wherever a fitted plugin is shown: the head of its store page, its Fitted modules row (once SHOW), the module's own page, a decoder node of a patch and that node's side panel, a Map that is empty, a plugin's own map page. `slintkit::openTargetOf` (kit_logic.hpp) says which page: the table page, else the instrument, else the picture, else the map; the module's own page when there is none, when the module is stopped or refused (Open starts nothing: START is on that page) or when the press came from an empty map. `KitPublisher::openPlugin` is the one place. It never retunes, starts, or accepts a notice.
2. **From the patch the page is a window over the patch**, never a tab. The engine stops a running patch the moment its page is not showing (`Engine::pumpPatch`, the close rule: left alone), so a tab would stop the patch the person is trying to see. The window opens tall (760 x 660) because a plugin's table can be long (a notice, then its tick).
3. **A decoder node's side panel lists Open and the plugin's own keys**: what the page draws as keys (`plateCommands`: a command marked row-only by lane E22's flag is left out). Pressing one is `KitPublisher::pressPlateKey`, the module page's own press. What a key asks or shows appears on the plugin's page: the panel says so.
4. **A Map says why it is empty**, in one line, from one place (`PatchPage::mapReasonOf` and `mapReasonSentence`): nothing wired; a wired decoder has no map output (named); its plugin is not fitted; a map output that has given no position (named, with the lines it has decoded, and Open). With markers the line counts them by the wired decoders' own names. A plugin's own map page says the same (`mapPageWhy`).
5. **The store page of a fitted plugin starts with what a person can do**: its state, Open, Start/Stop; the description follows, whole.

## Adding a fourth reason (lane E33: "its notice is waiting")

In `src/slint/patch_logic.hpp` add `NoticeWaiting` to `MapWhy`; in `PatchPage::mapReasonOf` return it before `NoPositionYet` when the wired plugin has a waiting notice (set `plugin`, `module`, `node`); in `mapReasonSentence` add the sentence, e.g. `"%s has a notice waiting for your answer."`; and in `kit_publish.cpp` `fillMap` do the same for a plugin's own map page. The key that opens the notice replaces `openModuleOf`'s module for that reason: add a `notice` flag to `MapReason` and have `PatchPublisher`'s `on_face_open` call E33's notice opener instead of `openPlugin`.

## What the program does not do

The title of a plugin's table tab ("POCSAG settings") is the plugin's own (`CascadePanelApi::name`). The program shows it verbatim. Not changed. The DECODE drawer ("Turn on and off plugins"), the search box's plugin row (lane E29) and the classic window do not carry the Open key.

## Tests

`test_slint_host_kit`, `test_slint_host_patch` (`openAndTheMapsReasons`), `test_slint_host_extend`, `test_slint_fitted_show`, and the drive scripts `src/slint/tests/drive/open-journey-*.txt` over the stand-in plugins `tests/fixtures/open_journey_plugin.cpp` (header `pluginsdir=journey`).
