// store_fixtures.hpp - THE PLUGIN STORE SERVED FROM A FOLDER, for a drive script that installs and updates plugins with no network (0.99.118).
//
// FOR A BOUNDED (SCRIPTED) RUN OF A WINDOW ONLY: the caller passes the folder it was given (FOXSDR_STORE_FIXTURES) only when the run is bounded. From then on
// every transfer of the plugin store - the catalogue and every module - is answered from that folder: "https://fixtures.invalid/<path>" is the file <path>
// under it, and EVERY OTHER ADDRESS FAILS. So a run that serves fixtures cannot reach the public catalogue, or anything else, through the store.
// (".invalid" is a top-level domain no name can be registered under, RFC 6761.) Everything past the transfer - the sha256, the size cap, the parse, the
// temporary file and the rename - is the shipped code.
//
// A SLOW CATALOGUE: FOXSDR_STORE_FIXTURES_SLOW_MS (0 to 10000) makes every index (*.json) wait that long before it answers, so a script can hold the window in
// "the catalogue is being read" instead of hoping to catch it there.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>

namespace cascade::core {

// False, and the store is left as it was, when `folder` is not a directory.
bool serveStoreFixtures(const std::string& folder);
// The names of the module files in the plugin folder, and of any ".part" a transfer left, in order, each followed by ';' ("-" when there are none): what a
// drive script reads to see what was installed.
std::string pluginFolderFiles();

}  // namespace cascade::core
