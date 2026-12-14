// find_table.hpp - ONE table of the window's features: the plain name of each, the words people use for it, and the place it lives. Ctrl+K and the in-window Help search both read it, so a word
// that finds a feature in one finds it in the other. Pure: no Slint, no engine, no network. Searching is in memory.
//
// THE PLACE of a feature is a section of a bank (with, optionally, the closed group inside it that has to be opened and the heading or control to bring into view), a key on the strip or the
// spectrum, an entry of the App menu, or nowhere at all (a gesture or a key press: the row says how and opens the Help entry).
//
// ADDING A FEATURE OR A SECTION: add its row here. test_slint_find_table reads the window's own source and fails for a section or a heading that has no row.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>
#include <vector>

namespace foxsdr::slintfind {

enum class Where {
    Section,    // a section of a bank: bank, row, and perhaps fold and anchor
    Strip,      // the receiver strip at the top (always on screen): anchor is the control
    Spectrum,   // the keys of the spectrum and the waterfall: anchor is the control
    TitleBar,   // the title bar
    StatusBar,  // the status bar at the foot
    AppMenu,    // an entry of the App menu that only opens something: menu is its id
    How,        // a gesture, a key press or an entry that would change something: the row says how and opens the Help entry
};

struct Feature {
    const char* id;        // stable, ASCII (the survey's own ids)
    const char* name;      // English; shown through the translation call
    const char* words;     // English search words, comma separated; searched in English and in the language in force
    bool operating;        // something done to the receiver (ranked before a setting)
    Where where;
    int bank;              // Section and How: the section; -1 = none
    int row;
    const char* fold;      // the closed group to open first: "<owner>:<id>" ("" none)
    const char* anchor;    // English text of the heading or control to bring into view ("" = the section's own row); "|" parts a control's two faces
    int menu;              // AppMenu: the App menu's entry id
    const char* how;       // How: the short sentence that says how ("" for the others)
};

const std::vector<Feature>& features();
int featureIndex(const std::string& id);   // -1 when there is none

// Every section of every bank, in the rail's order: what the palette lists and what the table has to cover.
struct Section {
    int bank;
    int row;
    const char* name;   // English
};
const std::vector<Section>& sections();
const char* bankWord(int bank);   // SIGNAL, DECODE, TOOLS, EXTEND, SYSTEM (English; "" outside 0..4)
const char* railName(int bank, int row);   // the words the panel draws on that row (English; "" where there is none). DECODE words some of its rows otherwise than sections() names them

// ---- matching ----
std::string fold(const std::string& utf8);   // lower case for the scripts the catalogues use (Latin, Greek, Cyrillic)

// How well `text` answers `query` (both as typed): 0 the whole of it, 1 it starts so, 2 every word of the query starts a word of it, 3 every word of the query is inside it
// (only for three letters or more, or for a script written without spaces), -1 not at all. An empty query answers -1.
int matchTier(const std::string& query, const std::string& text);

struct Hit {
    int feature;   // index into features()
    int tier;      // matchTier's
};
// The features that answer a query, best first: by tier, then a feature whose own name was typed whole, then an operating feature before a setting, then the table's order. Each feature is matched on its name and its words, in the language
// in force and in English. An empty query answers nothing.
std::vector<Hit> searchFeatures(const std::string& query);

std::string nameOf(const Feature& f);    // translated
std::string whereOf(const Feature& f);   // translated: "SYSTEM > Network radios", or the strip, the title bar, the App menu...

// ---- decoders that are not fitted yet ----
struct Decoder {
    const char* id;      // the catalogue's id
    const char* name;    // the catalogue's name (used only while no catalogue is held)
    const char* words;   // comma separated, English
};
const std::vector<Decoder>& decoders();

struct CatalogueRow {
    std::string id;
    std::string name;
    bool installed = false;
};
struct PluginHit {
    std::string id;
    std::string name;
    bool fitted = false;   // true: the plugin itself; false: "Get: <name>"
    int tier = 0;
};
// The plugins a query asks for: by the decoder words above and by the catalogue's own names. With a catalogue held only what it lists is offered; with none, the decoder table's names (the
// row then opens the store). Nothing is fetched here.
std::vector<PluginHit> searchPlugins(const std::string& query, const std::vector<CatalogueRow>& catalogue);

}  // namespace foxsdr::slintfind
