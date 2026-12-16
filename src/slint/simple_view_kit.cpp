// simple_view_kit.cpp - THE SIMPLE VIEW'S HALF OF THE KIT PUBLISHER (0.99.121, lane SV1; simple_view_publish.cpp is the other half).
//
// The Simple view draws a plugin's own page, so the page has to exist in the model and be built each tick. `faceOpen` makes sure the plugin's page for the section the face draws is open
// (the same page the Standard view's SHOW key opens, in whichever plugin-menus mode is up) and names it to publishPages, which builds it even though it is not the page in front: the Standard view's
// own front page and view index are never changed. `faceRelease` puts back what the face changed: the map list's sort, the section a plugin page was on, and the pages it opened.
//
// Nothing here starts, stops or tunes anything.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kit_publish.hpp"
#include "simple_view_logic.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "core/plugin_ui_data.hpp"
#include "gui/track_metrics.hpp"

namespace foxsdr::slintkit {

namespace {
constexpr int kSortDistanceIndex = 5;   // gui/track_metrics.hpp trackSortKeyForMenuIndex: the menu's sixth key is Distance
}  // namespace

int KitPublisher::faceIndex(const std::string& file, Section s) {
    const PluginRow* r = rowByFile(kit_.lists().rows, file);
    if (r == nullptr || !r->loaded) { return -1; }
    const bool instrument = s == Section::Instrument;
    const std::string want = instrument ? "instrument:" + r->name + "|" : windowIdFor(*r, s);   // an instrument's id carries its title after the bar
    for (std::size_t i = 0; i < pages_.size(); ++i) {
        const Page& p = pages_[i];
        if (simpleMenus_) {
            if (p.id == pluginPageId(file) && p.section == s) { return static_cast<int>(i); }
        } else if (instrument ? p.id.rfind(want, 0) == 0 : p.id == want) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int KitPublisher::faceOpen(const std::string& file, Section s, bool nearestFirst) {
    const std::vector<PluginRow> rows = rowsWithTitles();
    const PluginRow* r = rowByFile(rows, file);
    if (r == nullptr || !r->loaded) { return -1; }
    const bool had = [&] { for (const Page& p : pages_) { if (p.file == file) { return true; } } return false; }();
    if (s == Section::Output) { faceNewestFirst_ = r->name; }
    if (simpleMenus_) {
        Page* p = pluginPage(file);
        if (p == nullptr) { return -1; }
        if (!had) { faceOpened_.insert(p->id); }
        if (p->section != s) {
            if (faceSection_.find(file) == faceSection_.end()) { faceSection_[file] = p->section; }
            selectSection(*p, s);
            syncOpenSet();
        }
    } else if (s == Section::Output) {
        // its decoded lines and nobody else's (Standard opens this page only for some plugins, and unfiltered when it was open already)
        outputFilter_ = outputLoan_.take(outputFilter_, r->name);
        if (findPage("output") == nullptr) {
            openPage("output", 1, "", "", cascade::i18n::tr("Decoder output"));
            faceOpened_.insert("output");
        }
    } else if (faceIndex(file, s) < 0) {
        const std::size_t before = pages_.size();
        openWindowsFor(*r, s == Section::Output);
        for (std::size_t i = before; i < pages_.size(); ++i) { faceOpened_.insert(pages_[i].id); }
    }
    const int index = faceIndex(file, s);
    if (index < 0) { return -1; }
    facePage_ = pages_[static_cast<std::size_t>(index)].id;
    if (nearestFirst && s == Section::Map) {
        MapSurface& ms = surfaceFor(r->name);
        if (!faceSort_.held) { faceSort_ = {true, r->name, ms.sortKey, ms.sortAscending}; }
        ms.sortKey = kSortDistanceIndex;
        ms.sortAscending = true;
    }
    return index;
}

void KitPublisher::faceFrameMap(const std::string& file, bool haveHome, double latDeg, double lonDeg) {
    const PluginRow* r = rowByFile(kit_.lists().rows, file);
    if (r == nullptr) { return; }
    MapPage* pg = findMapPage(kit_.mapPages(), r->name);
    if (pg == nullptr) { return; }   // the plugin has no map page yet: asked again on the next tick
    if (faceFramed_ == r->name) { (void)keepMapView(faceHeld_, *pg); return; }   // framed already: its view is remembered, and put back after Stop and Start
    std::vector<cascade::core::HostTrack> mine;
    for (const cascade::core::HostTrack& t : kit_.tracks()) { if (t.plugin == r->name) { mine.push_back(t); } }
    const MapSurface& ms = surfaceFor(r->name);
    const double aspect = ms.h > 0 ? static_cast<double>(ms.w) / ms.h : 1.6;
    if (!foxsdr::simpleview::frameFaceView(haveHome, latDeg, lonDeg, mine, aspect, pg->centreLat, pg->centreLon, pg->spanDeg)) { return; }   // nothing to open round yet
    pg->viewFitted = true;
    pg->followedId.clear();
    holdMapView(faceHeld_, *pg);
    faceFramed_ = r->name;
}

void KitPublisher::faceRelease(bool leaving) {
    facePage_.clear();
    faceNewestFirst_.clear();
    outputFilter_ = outputLoan_.giveBack(outputFilter_);   // Standard's decoder output page shows what it showed
    if (leaving) { faceFramed_.clear(); }
    if (faceSort_.held) {
        MapSurface& ms = surfaceFor(faceSort_.plugin);
        ms.sortKey = faceSort_.key;
        ms.sortAscending = faceSort_.ascending;
        faceSort_ = {};
    }
    if (!leaving) { return; }
    // the section a plugin's page was on before the face moved it, put back
    for (const auto& [file, section] : faceSection_) {
        if (Page* p = pluginPage(file); p != nullptr && p->section != section) { selectSection(*p, section); }
    }
    faceSection_.clear();
    // the pages the face opened and the person did not: closed again (a page that was already open stays)
    const std::set<std::string> opened = faceOpened_;
    faceOpened_.clear();
    for (const std::string& id : opened) { closePage(id); }
}

std::string KitPublisher::faceSelectedId(const std::string& file) {
    const PluginRow* r = rowByFile(kit_.lists().rows, file);
    if (r == nullptr) { return {}; }
    const MapPage* pg = findMapPage(kit_.mapPages(), r->name);
    return pg != nullptr ? pg->selectedId : std::string();
}

cascade::core::access::UnitSystem KitPublisher::faceUnits(const std::string& file) {
    const PluginRow* r = rowByFile(kit_.lists().rows, file);
    if (r == nullptr) { return cascade::core::access::UnitSystem::Automatic; }
    return surfaceFor(r->name).j.units;
}

}  // namespace foxsdr::slintkit
