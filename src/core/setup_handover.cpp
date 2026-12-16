// setup_handover.cpp - see setup_handover.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_handover.hpp"

#include "core/config.hpp"
#include "core/setup_flow.hpp"
#include "core/window_handover.hpp"

namespace cascade::core::setup {

bool classicSetupDoneIn(const std::filesystem::path& settingsDir) { return setupNeed(settingsDir) == SetupNeed::NotNeeded; }

bool classicSetupDone() {
    const std::string path = ConfigStore::defaultPath();
    if (path.empty()) { return true; }   // no settings file to keep an answer in: nothing to ask for
    return classicSetupDoneIn(std::filesystem::path(path).parent_path());
}

SetupRun classicRunSetup(std::string* sentence) {
    namespace h = cascade::core::handover;
    const std::string miss = h::preflight(h::Window::New);
    if (!miss.empty()) {
        if (sentence != nullptr) { *sentence = miss; }
        return SetupRun::Unavailable;   // checked BEFORE launch(): a failed launch would start THIS program again
    }
    h::Request r;
    r.from = h::Window::Legacy;
    r.target = h::Window::New;
    r.forSetup = true;                  // nobody chose the new window: if the setup cannot be shown there, it sends the person back
    r.configPath.clear();               // the lock is not held yet (this runs before the profile is restored) and the remembered window choice must not change
    const h::Outcome o = h::launch(r);
    if (o.started) { return SetupRun::HandedOver; }
    if (sentence != nullptr) { *sentence = o.sentence; }
    // launch() starts this window's own program again when the other could not be started (marked, with the sentence): then this process must end too.
    return o.returned ? SetupRun::HandedOver : SetupRun::Unavailable;
}

}  // namespace cascade::core::setup
