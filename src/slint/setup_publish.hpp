// setup_publish.hpp - THE PLUGIN SETUP WALKTHROUGH in the window (docs/setup-walkthrough.md): fills the SetupGuide global (ui/setup_guide.slint) from the pure
// rules (setup_logic) and answers its act(id, text). It reads the fitted modules and their settings from the plugin kit's lists, runs the checks of
// core/plugin_setup on a worker thread (a PATH folder on a dead network share must not stop the window), saves a chosen place through the SAME settings
// edit a typed box uses, and opens a page or a folder only when its key is pressed. It never downloads, copies, loads or runs anything.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "core/plugin_setup.hpp"
#include "kit_logic.hpp"
#include "lanek_logic.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "main.h"

namespace foxsdr::slintsetup {

class SetupPublisher {
public:
    struct Env {
        MainWindow* ui = nullptr;
        std::function<const foxsdr::slintkit::KitLists&()> lists;
        // the settings form's own edit (PluginKit::editSetting)
        std::function<void(const std::string& file, const foxsdr::slintkit::SettingSpec& field, const std::string& value)> editSetting;
        std::function<bool(const std::string& url)> openUrl;
        std::function<bool(const std::string& folder)> openFolder;
        // the system's file dialog; `programs` offers programs first. false = cancelled. Empty = no dialog (tests set the seam below).
        std::function<bool(bool programs, const std::string& startFrom, std::string& chosen)> pickFile;
        cascade::core::setup::Env machine;
        bool checksInline = false;    // run each check at once on the calling thread (tests and bounded drive runs)
    };

    explicit SetupPublisher(Env env);
    ~SetupPublisher();
    SetupPublisher(const SetupPublisher&) = delete;
    SetupPublisher& operator=(const SetupPublisher&) = delete;

    void wire();                                  // registers SetupGuide.act (once)
    void tick();                                  // takes finished checks, follows the settings, publishes what moved

    // The fitted modules that have a guide: (module file, the plugin's name).
    std::vector<std::pair<std::string, std::string>> modules() const;
    bool hasGuide(const std::string& moduleFile) const;
    // Opens the walkthrough for a fitted module; false when it has no guide or is not fitted.
    bool open(const std::string& moduleFile);
    void close();
    bool isOpen() const;
    void act(const std::string& id, const std::string& text);

    // a drive script's or a test's stand-in for the file dialog ("" = cancelled)
    void setFilePickSeam(const std::string& path);
    // `state setup.<what>` for the drive scripts: open, plugin, need, step, state.<i>, result, sentence, choice, opened
    std::string readState(const std::string& what, std::string& out) const;
    const std::vector<foxsdr::slintlanek::Row>& rowsNow() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace foxsdr::slintsetup
