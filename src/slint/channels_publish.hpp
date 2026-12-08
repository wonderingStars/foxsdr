// channels_publish.hpp - THE HOST OF THE "Channels" CONTROL (ui/channels.slint; the rules are core/channel_ui.hpp). It reads the engine's fact.channel.<radio>.*
// and the selected radio's tuned frequency, publishes the ChannelModel global, and turns a press, a turn of the wheel, a typed channel, a search row, the
// frequency box and a click on a band's name into the engine's CHANNEL op. It keeps no channel state of its own: the SYSTEM section, this control and every
// radio's pane read the same engine facts, so they cannot disagree. Receive only.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <slint.h>

#include "foxsdr_api.h"
#include "main.h"

namespace foxsdr::slintchannels {

// A search box row.
struct SearchRow {
    std::string title;
    std::string detail;
    std::function<void()> run;
    bool numbered = false;   // the row names one channel, not just a plan (the search box orders by it)
};

class ChannelsPublisher {
public:
    struct Env {
        MainWindow* ui = nullptr;
        const FoxEngineApi* api = nullptr;
        FoxSession* session = nullptr;
        // One command; `radio` is the radio's number (1-based) it is aimed at, 0 = the selected radio.
        std::function<void(const FoxCommand&, std::uint32_t radio)> submit;
        std::function<int()> selectedRadio;                 // 1-based
        std::function<double(int radio)> tunedHz;           // that radio's tuned frequency, 0 = not known
        std::function<void(const std::string&)> note;       // the sentence under the counter
        // The window's menu, filled with these rows and opened at a point; the second opens a row's own panel.
        std::function<void(std::vector<MenuEntry>, float x, float y)> openMenu;
        std::function<void(std::vector<MenuEntry>, int parentId, float x, float y)> openSubmenu;
        std::function<void()> openHelp;
    };

    // The menu ids this publisher owns.
    static constexpr int kMenuFirst = 900;
    static constexpr int kMenuLast = 939;
    static bool ownsMenuId(int id) { return id >= kMenuFirst && id <= kMenuLast; }

    explicit ChannelsPublisher(Env env);
    ~ChannelsPublisher();
    ChannelsPublisher(const ChannelsPublisher&) = delete;
    ChannelsPublisher& operator=(const ChannelsPublisher&) = delete;

    void wire();                       // registers the ChannelModel callbacks (once, after the window is created)
    void tick(long tickNo);            // republishes the control when the radio, its plan, its channel or its tuning moved

    void menuActivated(int id);
    void submenuRequested(int id, float x, float y);

    std::vector<SearchRow> searchRows(const std::string& query);
    // The frequency box: true when the text was a channel (tuned, or refused with a sentence under the counter).
    bool typedInFrequencyBox(const std::string& text);
    // A click on a band's name on the band plan strip; `radio` 0 = the selected radio.
    void bandClicked(int radio, const std::string& name, double loHz, double hiHz);

    // `state channels.<what>` for the drive scripts: mode, text, offer, note, away, tooltip
    std::string readState(const std::string& what, std::string& out) const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace foxsdr::slintchannels
