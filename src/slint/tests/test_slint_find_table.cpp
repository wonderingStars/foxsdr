// The table Ctrl+K and the Help search both read (../find_table.cpp): every surveyed word finds its feature, the order, the languages, the decoders, and the guard that a new section or a new
// heading in a section cannot be added without words for it.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "find_table.hpp"

#include "core/i18n.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace foxsdr::slintfind;

namespace {

#include "find_survey_words.inc"

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::stringstream in(s);
    std::string part;
    while (std::getline(in, part, sep)) { if (!part.empty()) { out.push_back(part); } }
    return out;
}

// The place of the first hit that is the feature `id`, or -1.
int rankOf(const std::string& query, const std::string& id) {
    const auto hits = searchFeatures(query);
    for (std::size_t i = 0; i < hits.size(); ++i) {
        if (id == features()[static_cast<std::size_t>(hits[i].feature)].id) { return static_cast<int>(i); }
    }
    return -1;
}

bool anyHit(const std::string& query) { return !searchFeatures(query).empty(); }

void everySurveyedWordFindsItsFeature() {
    int tries = 0, missed = 0;
    CHECK(std::size(kSurveyed) == 174);
    for (const Surveyed& s : kSurveyed) {
        CHECK(featureIndex(s.id) >= 0);
        for (const std::string& w : split(s.words, '|')) {
            ++tries;
            if (rankOf(w, s.id) < 0) { ++missed; std::fprintf(stderr, "no row: \"%s\" does not find %s\n", w.c_str(), s.id); }
        }
    }
    std::fprintf(stderr, "surveyed words: %d tried, %d missed\n", tries, missed);
    CHECK(tries > 400);
    CHECK(missed == 0);
}

void theWordsTheBriefNamed() {
    for (const char* w : {"CB", "PMR446", "mute", "volume", "transmit", "PTT", "TX", "marker", "theme", "font size", "memory", "GPS", "Hermes", "VU", "mouse wheel"}) {
        if (!anyHit(w)) { std::fprintf(stderr, "nothing for \"%s\"\n", w); }
        CHECK(anyHit(w));
    }
    // upper and lower case, and a hyphen or a space left out, are the same word
    CHECK(rankOf("MUTE", "mute") == 0);
    CHECK(matchTier("adsb", "ADS-B") == 0);
    CHECK(matchTier("Ads-b", "ads-b") == 0);
}

// 0.99.121 (MS1): the view key at the top left of the title bar is found by the words a person who cannot find the settings would type.
void theViewKeyWords() {
    for (const char* w : {"easy mode", "easy", "beginner", "normal", "advanced", "old look", "change mode"}) {
        const int r = rankOf(w, "viewkey");
        if (r < 0) { std::fprintf(stderr, "\"%s\" does not find the view key (viewkey)\n", w); }
        CHECK(r >= 0);
    }
}

void ordering() {
    // an exact word comes before a word that only begins so
    CHECK(rankOf("mute", "mute") == 0);
    CHECK(matchTier("scan", "scan") == 0);
    CHECK(matchTier("sca", "scan") == 1);
    CHECK(matchTier("edit", "Audio edit") == 2);
    CHECK(matchTier("dit", "Audio edit") == 3);
    CHECK(matchTier("di", "Audio edit") == -1);      // two letters in the middle of a word are not a match
    CHECK(matchTier("zzzzqqq", "Audio edit") == -1);
    // a feature whose own name was typed whole comes before one that only lists those words
    CHECK(rankOf("tune step", "tunestep") == 0);
    CHECK(rankOf("tune step", "steplock") > 0);
    // every answer is in order: better match first, then a whole name, then something done to the receiver before a setting, then the table's order
    int mixed = 0;
    for (const char* q : {"s", "a", "re", "signal", "audio", "frequency", "record", "scan", "map", "save", "font", "colour"}) {
        const auto hits = searchFeatures(q);
        bool op = false, set = false;
        for (std::size_t i = 0; i < hits.size(); ++i) {
            const Feature& f = features()[static_cast<std::size_t>(hits[i].feature)];
            (f.operating ? op : set) = true;
            if (i == 0) { continue; }
            const Feature& g = features()[static_cast<std::size_t>(hits[i - 1].feature)];
            const auto unnamed = [q](const Feature& x, int tier) { return tier == 0 && matchTier(q, x.name) == 0 ? 0 : 1; };
            const auto before = std::make_tuple(hits[i - 1].tier, unnamed(g, hits[i - 1].tier), g.operating ? 0 : 1, hits[i - 1].feature);
            const auto after = std::make_tuple(hits[i].tier, unnamed(f, hits[i].tier), f.operating ? 0 : 1, hits[i].feature);
            CHECK(before < after);
        }
        if (op && set) { ++mixed; }
    }
    CHECK(mixed >= 3);   // the order between operating and setting was really exercised
}

void emptyOneLetterAndMany() {
    CHECK(searchFeatures("").empty());
    CHECK(searchFeatures("   ").empty());
    CHECK(searchPlugins("", {}).empty());
    CHECK(searchFeatures("zzzzqqq").empty());
    const auto one = searchFeatures("a");
    CHECK(!one.empty());
    for (const Hit& h : one) { CHECK(h.tier >= 0 && h.tier <= 2); }   // one letter matches the start of words only
    CHECK(searchFeatures("s").size() >= 40);                          // a word that matches forty rows keeps them all (the palette cuts the list, not the table)
}

void anotherLanguage() {
    const auto englishMute = rankOf("mute", "mute");
    cascade::i18n::setLanguage("de");
    int translated = 0, found = 0;
    for (const Feature& f : features()) {
        const std::string de = nameOf(f);
        if (de != f.name) { ++translated; }
        if (rankOf(de, f.id) >= 0) { ++found; }
    }
    std::fprintf(stderr, "German: %d of %zu names differ, %d found by their German name\n", translated, features().size(), found);
    CHECK(found == static_cast<int>(features().size()));
    CHECK(translated * 10 > static_cast<int>(features().size()) * 8);
    // English words still work with the window in German
    CHECK(rankOf("mute", "mute") == englishMute);
    int missed = 0;
    for (const Surveyed& s : kSurveyed) {
        for (const std::string& w : split(s.words, '|')) { if (rankOf(w, s.id) < 0) { ++missed; } }
    }
    CHECK(missed == 0);
    cascade::i18n::setLanguage("en");
}

void decodersOfTheCatalogue() {
    const auto ids = [](const std::vector<PluginHit>& v) {
        std::set<std::string> s;
        for (const PluginHit& p : v) { s.insert(p.id); }
        return s;
    };
    const std::vector<CatalogueRow> held = {
        {"adsb-decoder", "ADS-B Decoder", false}, {"ais-decoder", "AIS Decoder", true}, {"ft8-decoder", "FT8 Decoder", false}, {"somebody-else", "Meteor Pictures", false},
    };
    for (const char* w : {"ADS-B", "adsb", "aircraft"}) {
        const auto r = searchPlugins(w, held);
        CHECK(ids(r).count("adsb-decoder") == 1);
        for (const PluginHit& p : r) { if (p.id == "adsb-decoder") { CHECK(!p.fitted && p.name == "ADS-B Decoder"); } }
    }
    CHECK(ids(searchPlugins("FT8", held)).count("ft8-decoder") == 1);
    // one already fitted is the plugin itself, not an offer
    const auto ships = searchPlugins("ships", held);
    CHECK(ids(ships).count("ais-decoder") == 1);
    for (const PluginHit& p : ships) { if (p.id == "ais-decoder") { CHECK(p.fitted); } }
    // with a catalogue held, only what it lists is offered; its own names are found too
    CHECK(searchPlugins("pager", held).empty());
    CHECK(ids(searchPlugins("meteor pictures", held)).count("somebody-else") == 1);
    // with no catalogue held the table's own names are offered, none of them as fitted
    for (const char* w : {"FT8", "AIS", "ADS-B", "aircraft", "ships", "pager", "TETRA"}) {
        const auto r = searchPlugins(w, {});
        if (r.empty()) { std::fprintf(stderr, "no decoder for \"%s\"\n", w); }
        CHECK(!r.empty());
        for (const PluginHit& p : r) { CHECK(!p.fitted && !p.name.empty() && !p.id.empty()); }
    }
}

void transmitOnlyOpensItsSection() {
    int n = 0;
    for (const Hit& h : searchFeatures("transmit")) {
        const Feature& f = features()[static_cast<std::size_t>(h.feature)];
        if (f.bank == 0 && f.row == 5) { ++n; CHECK(f.where == Where::Section); CHECK(f.menu == 0); }
    }
    CHECK(n >= 1);
    CHECK(std::any_of(sections().begin(), sections().end(), [](const Section& s) { return s.bank == 0 && s.row == 5; }));
}

void theTableIsWellFormed() {
    std::set<std::string> seen;
    for (const Feature& f : features()) {
        CHECK(f.id && *f.id && seen.insert(f.id).second);
        CHECK(f.name && *f.name && f.words && *f.words && f.fold && f.anchor && f.how);
        if (f.where == Where::Section) { CHECK(f.bank >= 0 && f.bank <= 4 && f.row >= 0); }
        if (f.where == Where::How) { CHECK(*f.how); }
        if (f.where == Where::AppMenu) { CHECK(f.menu > 0); }
        if (f.where == Where::Strip || f.where == Where::Spectrum || f.where == Where::TitleBar || f.where == Where::StatusBar) { CHECK(*f.anchor); }
        CHECK(!whereOf(f).empty());
    }
}

// ---- the guard: the window's own source is read, and a section or a heading with no row fails ----
std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Headings that are not a place of their own: they head a list or a result inside a group that already has a row.
const char* const kNotAPlace[] = {
    "Results", "Radios", "Channel", "Preview",
    "The topics", "Where things are", "Where you are",   // the Help sheet's own headings
    "Audio filter", "Output",                            // the parts of one airband channel's settings, which has its row
    "Automatic ppm",                                     // not drawn in this release (s5_logic.hpp, ppmAutoControlOffered)
};

void guard(const std::string& srcDir) {
    // every section of the rail has at least one row
    for (const Section& s : sections()) {
        const bool has = std::any_of(features().begin(), features().end(), [&](const Feature& f) { return f.bank == s.bank && f.row == s.row; });
        if (!has) { std::fprintf(stderr, "section with no row: bank %d row %d %s\n", s.bank, s.row, s.name); }
        CHECK(has);
    }
    // the table's section list is the rail's: every name the window gives a section is in it
    const std::string main = slurp(std::filesystem::path(srcDir) / "slint" / "main.cpp");
    const auto from = main.find("sectionsFor");
    CHECK(from != std::string::npos);
    const auto to = main.find("rebuildPalette", from);
    CHECK(to != std::string::npos);
    const std::string rail = main.substr(from, to - from);
    std::set<std::string> listed;
    for (const Section& s : sections()) { listed.insert(s.name); }
    listed.insert("Community");   // drawn hidden
    const std::regex arrays(R"((?:names|kNames|lNames)\s*\[\s*\d*\s*\]\s*=\s*\{([^}]*)\})");
    const std::regex quoted(R"RX("([^"]*)")RX");
    int names = 0;
    for (std::sregex_iterator a(rail.begin(), rail.end(), arrays), end; a != end; ++a) {
        const std::string body = (*a)[1].str();
        for (std::sregex_iterator q(body.begin(), body.end(), quoted); q != end; ++q) {
            const std::string n = (*q)[1].str();
            if (n.empty()) { continue; }   // the row that draws nothing
            ++names;
            if (!listed.count(n)) { std::fprintf(stderr, "section named by the window and not in the table: %s\n", n.c_str()); }
            CHECK(listed.count(n) == 1);
        }
    }
    std::fprintf(stderr, "guard: %d section names read from main.cpp\n", names);
    CHECK(names >= 20);
    // every heading and every closed group a publisher draws in a section is the anchor of a row
    std::set<std::string> anchors;
    for (const Feature& f : features()) { if (*f.anchor) { anchors.insert(f.anchor); } }
    for (const char* n : kNotAPlace) { anchors.insert(n); }
    const std::regex heading(R"RX(rHeading\(\s*(?:tr|FOX_TR_NOOP)\(\s*"([^"]+)")RX");
    const std::regex group(R"RX(\bfold\(\s*\w+\s*,\s*"[a-z]+"\s*,\s*tr\(\s*"([^"]+)")RX");
    int read = 0;
    std::set<std::string> bare;
    for (const auto& e : std::filesystem::directory_iterator(std::filesystem::path(srcDir) / "slint")) {
        const std::string file = e.path().filename().string();
        if (e.path().extension() != ".cpp" || file.rfind("find_", 0) == 0) { continue; }
        const std::string text = slurp(e.path());
        for (const std::regex* r : {&heading, &group}) {
            for (std::sregex_iterator m(text.begin(), text.end(), *r), end; m != end; ++m) {
                ++read;
                if (!anchors.count((*m)[1].str())) { bare.insert(file + ": " + (*m)[1].str()); }
            }
        }
    }
    for (const std::string& b : bare) { std::fprintf(stderr, "heading with no row: %s\n", b.c_str()); }
    std::fprintf(stderr, "guard: %d headings and groups read\n", read);
    CHECK(read >= 30);
    CHECK(bare.empty());
}

void typingCostsNothing() {
    // one keystroke = one search of every row and every decoder. The bound is loose (a loaded build machine); the measured number is printed.
    std::vector<CatalogueRow> catalogue;
    for (int i = 0; i < 80; ++i) { catalogue.push_back({"plugin-" + std::to_string(i), "Plugin number " + std::to_string(i), i % 7 == 0}); }
    const std::vector<std::string> typed = {"s", "sq", "squ", "sque", "squel", "squelc", "squelch", "m", "mu", "mut", "mute", "n", "ne", "net", "netw", "netwo", "networ", "network"};
    const auto t0 = std::chrono::steady_clock::now();
    std::size_t total = 0;
    for (int round = 0; round < 20; ++round) {
        for (const std::string& q : typed) { total += searchFeatures(q).size() + searchPlugins(q, catalogue).size(); }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / (20.0 * static_cast<double>(typed.size()));
    std::fprintf(stderr, "one keystroke over %zu rows and %zu catalogue entries: %.3f ms (%zu hits in all)\n", features().size(), catalogue.size(), ms, total);
    CHECK(ms < 50.0);
}

}  // namespace

int main(int argc, char** argv) {
    cascade::i18n::setLanguage("en");
    theTableIsWellFormed();
    everySurveyedWordFindsItsFeature();
    theWordsTheBriefNamed();
    theViewKeyWords();
    ordering();
    emptyOneLetterAndMany();
    anotherLanguage();
    decodersOfTheCatalogue();
    transmitOnlyOpensItsSection();
    typingCostsNothing();
    CHECK(argc > 1);
    if (argc > 1) { guard(argv[1]); }
    return testSummary("test_slint_find_table");
}
