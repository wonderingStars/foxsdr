// wire_c_open.hpp - carries out what a plugin ASKED for and the user CONFIRMED: open an https page in the browser, or the plugin's own library folder in the file
// manager (plugin_abi.h request_open_url / request_open_library_folder; wiring lane C). Nothing here is reachable from a plugin: only the engine's confirm op calls it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace cascade::engine::wirec {

// "<base>/plugin-libs/<name made safe>": every character of the plugin's name outside [A-Za-z0-9._-] becomes '_', and a name that is empty or only dots becomes "plugin".
// The folder is a child of `base` by construction (no separator can survive), so a plugin cannot name any other place.
std::filesystem::path libraryFolderFor(const std::filesystem::path& base, const std::string& pluginName);

// Opens `what` (an https address, or a folder that exists) with the system's default handler. Never shows a dialog of its own. false + `why` when it could not.
bool openWithSystem(const std::string& what, bool isFolder, std::string& why);

// THE CALL THAT CARRIES OUT ONE OPEN: the system's own (openWithSystem) or a stand-in. It may block for as long as the system's shell likes.
using OpenCall = std::function<bool(const std::string& what, bool isFolder, std::string& why)>;

// ONE OPEN, MADE OFF THE CONTROL THREAD (0.99.121, field report "freeze: the engine pass was in frame" at wirec::openWithSystem, 0.99.120: the control thread stood 36 s inside
// ShellExecute - the shell waits for SmartScreen, an elevation prompt or a slow shell extension - the window stopped drawing, and the Quit that followed waited for that thread).
// The call is made on a thread of its own; the control thread waits for it at most `wait`.
//   - answered in time: `late` is false and `ok`/`why` are the call's own, exactly as when it was made inline (`pending` is left empty);
//   - not answered in time: `late` is true, `ok` is true (the request was handed to the system), and `pending` holds the run. The worker writes the call's answer into it whenever the
//     call returns; the engine reads it on a later pass (Engine::pumpWireC). The worker holds nothing of the engine - only copies of the call, the address and `pending`.
//   - `pending` already holds a run (the system has not answered the last request): nothing is started; `ok` is false and `why` says so.
//   - no thread could be had: `ok` is false. The call is NEVER made inline instead, which would put the stall back.
struct PendingOpen {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    bool folder = false;
    std::string why;
};
struct OpenResult {
    bool ok = false;
    bool late = false;
    std::string why;
};
OpenResult openBounded(const OpenCall& call, const std::string& what, bool isFolder, std::chrono::milliseconds wait, std::shared_ptr<PendingOpen>& pending);

// What a stand-in opener was asked to open, one "url <address>" or "folder <path>" line each.
struct OpenRecord {
    std::mutex mutex;
    std::string lines;
    std::string read() {
        std::lock_guard<std::mutex> lk(mutex);
        return lines;
    }
};

// THE STAND-IN FOR A BOUNDED RUN AND THE TESTS: opens NOTHING. Appends the line to `file` ("" = no file) and to `keep` (null = none), and answers that it worked.
OpenCall recordingOpener(const std::string& file, std::shared_ptr<OpenRecord> keep = nullptr);

}  // namespace cascade::engine::wirec
