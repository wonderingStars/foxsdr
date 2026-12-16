// patch_quick.cpp - THE PATCH PAGE'S QUICK START (QS1, owner 2026-11-27): the gallery of ready-made templates, the radio picker of each ticked card, PLACE, and
// each workflow's own keys. A part of patch_logic.hpp's PatchPage, in a file of its own. Every rule about radios, sharing, the caps, layout and workflows is
// core/patch_quickstart.hpp's (pinned by tests/test_patch_quickstart.cpp); what is here is where the cards come from and the words the page shows.
//
// THE GALLERY READS ONLY THE TABLE - the lists and facts the engine has already published (PATCH_PARTS, PRESETS, CATALOGUE, PATCH_DEVICES, CONVERTERS and the
// facts beside them). No engine header, no plugin host and no library load appear in this file or in anything it includes, so building the gallery cannot read a
// plugin from disk on the window's thread (test_slint_host_patch pins both halves).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "patch_logic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/i18n.hpp"
#include "core/list_text.hpp"
#include "core/patch_device_label.hpp"
#include "core/plugin_abi.h"
#include "core/utf8_text.hpp"

namespace foxsdr::slintpatch {

using cascade::i18n::tr;
namespace cc = cascade::core;

namespace {

std::string quickFact(TableReader& t, const std::string& key) {
    std::string s;
    if (!t.fact(key, s)) { s.clear(); }
    return s;
}

template <typename F>
void quickItems(TableReader& t, std::uint32_t list, F&& f) {
    const std::int32_t n = std::max<std::int32_t>(0, t.readList(list, 0, nullptr));
    for (std::int32_t i = 0; i < n; ++i) {
        FoxListItem it{};
        it.structSize = sizeof(it);
        if (t.readList(list, static_cast<std::uint32_t>(i), &it) <= i) { break; }
        f(it);
    }
}

std::string lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return out;
}

// The module file a decoder part's key names: a picture part's key without its suffix.
std::string moduleOf(const std::string& key) {
    const std::string suffix = pc::kImageKeySuffix;
    if (key.size() >= suffix.size() && key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return key.substr(0, key.size() - suffix.size());
    }
    return key;
}

// The gallery's categories are the plugin store's, in the store's order and its words; "" is everything the store files nowhere.
const char* const kQuickCategories[] = {"mine", "aircraft", "marine", "satellites-weather", "meters-paging", "broadcast", "maps-tools", ""};

std::string knownCategory(const std::string& word) {
    for (const char* c : kQuickCategories) {
        if (word == c) { return word; }
    }
    return std::string();
}

std::string categoryLabel(const std::string& word) {
    if (word == "mine") { return tr("MY TEMPLATES"); }
    if (word == "aircraft") { return tr("AIRCRAFT"); }
    if (word == "marine") { return tr("MARINE"); }
    if (word == "satellites-weather") { return tr("SATELLITES AND WEATHER"); }
    if (word == "meters-paging") { return tr("METERS AND PAGING"); }
    if (word == "broadcast") { return tr("VOICE AND DATA"); }
    if (word == "maps-tools") { return tr("MAPS AND TOOLS"); }
    return tr("OTHER");
}

std::string megahertz(double hz) {
    std::string out;
    cc::formatUtf8(out, "%.4f MHz", hz / 1.0e6);
    return out;
}

// The frequencies a fragment listens on, and the sample rate it asks for.
void describeRadioNeed(const pc::Graph& fragment, QuickCardInfo& card) {
    const pc::Node* radio = pc::fragmentRadio(fragment);
    if (radio == nullptr) { return; }
    double lo = 0.0, hi = 0.0;
    for (const pc::Demand& d : pc::demandsOf(fragment, radio->id)) {
        if (!(d.airHz > 0.0)) { continue; }
        lo = lo > 0.0 ? std::min(lo, d.airHz) : d.airHz;
        hi = std::max(hi, d.airHz);
    }
    if (!(lo > 0.0)) {
        card.freq_text = tr("No preset frequency: type one after placing");
    } else if (hi - lo < 1.0) {
        card.freq_text = megahertz(lo);
    } else {
        cc::formatUtf8(card.freq_text, tr("%s to %s"), megahertz(lo).c_str(), megahertz(hi).c_str());
    }
    if (!(lo > 0.0)) {
        card.need_text = tr("Needs any radio");
    } else if (radio->rateHz > 0.0) {
        cc::formatUtf8(card.need_text, tr("Needs a radio that tunes it at %.3f MS/s"), radio->rateHz / 1.0e6);
    } else {
        card.need_text = tr("Needs a radio that tunes it, at any sample rate");
    }
}

std::string generatedPurpose(const pc::Blueprint& bp) {
    std::string out;
    if (!bp.listen.empty()) {
        out = tr("Plays the airport's tower frequencies, one speaker each.");
    } else if (bp.decoder.image) {
        cc::formatUtf8(out, tr("Receives pictures with %s."), bp.decoder.name.c_str());
    } else if (bp.decoder.feed == pc::PortType::Iq) {
        cc::formatUtf8(out, tr("Decodes %s straight from the radio's I/Q."), bp.decoder.name.c_str());
    } else {
        cc::formatUtf8(out, tr("Tunes the channel, demodulates it and decodes %s."), bp.decoder.name.c_str());
    }
    return out;
}

// Why a radio cannot take a card, as a person reads it.
std::string whyNot(const pc::RadioOption& o) {
    std::string out;
    switch (o.refusal) {
        case pc::QuickRefusal::DeviceHeld:
            cc::formatUtf8(out, tr("in use by Radio %d"), o.heldByReceiver);
            return out;
        case pc::QuickRefusal::PatchRadiosFull:
            cc::formatUtf8(out, tr("the patch already has %zu radios"), pc::kMaxRadios);
            return out;
        case pc::QuickRefusal::OpenRadiosFull:
            cc::formatUtf8(out, tr("at most %zu radios can be open at once"), pc::kMaxOpenRadios);
            return out;
        case pc::QuickRefusal::DoesNotShare:
            switch (o.shareWhy) {
                case pc::ShareWhy::TwoCentres:
                    cc::formatUtf8(out, tr("does not fit beside %s: each needs the radio centred on its own frequency"), o.sharesWith.c_str());
                    return out;
                case pc::ShareWhy::TwoRates:
                    cc::formatUtf8(out, tr("does not fit beside %s: they need different sample rates"), o.sharesWith.c_str());
                    return out;
                case pc::ShareWhy::OnCentre:
                    cc::formatUtf8(out, tr("does not fit beside %s: one would sit on the spike at the radio's centre"), o.sharesWith.c_str());
                    return out;
                default:
                    cc::formatUtf8(out, tr("does not fit beside %s: both are not inside one radio's band"), o.sharesWith.c_str());
                    return out;
            }
        case pc::QuickRefusal::CannotTune:
            switch (o.fit.why) {
                case pc::FitWhy::SoundCard: return tr("a sound card is tuned by its own hardware");
                case pc::FitWhy::Recording: return tr("a recording cannot be tuned");
                case pc::FitWhy::RateTooHigh:
                case pc::FitWhy::RateTooLow: return tr("cannot run at the sample rate this needs");
                default:
                    if (o.fit.hiHz > 0.0) {
                        cc::formatUtf8(out, tr("cannot tune this: it tunes %.3f to %.3f MHz"), o.fit.loHz / 1.0e6, o.fit.hiHz / 1.0e6);
                        return out;
                    }
                    return tr("cannot tune this frequency");
            }
        case pc::QuickRefusal::BadTemplate: return tr("this template cannot be placed");
        case pc::QuickRefusal::None: break;
    }
    return out;
}

std::string optionName(const pc::RadioOption& o) {
    if (o.target.kind == pc::RadioTarget::Kind::Generator) { return tr("Signal generator"); }
    if (o.target.kind == pc::RadioTarget::Kind::NewSlot) { return tr("A new radio slot"); }
    return o.label;
}

// What the chosen radio's note says: sharing, or what is not certain about it.
std::string chosenNote(const pc::RadioOption& o) {
    std::string out;
    if (!o.offered) {
        cc::formatUtf8(out, tr("Not possible: %s."), whyNot(o).c_str());
        return out;
    }
    if (o.shares && !o.sharesWith.empty()) {
        cc::formatUtf8(out, tr("Shares this radio with %s: both fit in its band."), o.sharesWith.c_str());
        return out;
    }
    if (o.target.kind == pc::RadioTarget::Kind::Generator) { return tr("Test signals only: nothing from the air."); }
    if (o.target.kind == pc::RadioTarget::Kind::NewSlot) { return tr("Choose its device on the Radio part before START."); }
    if (o.fit.why == pc::FitWhy::NeedsHfPath) { return tr("Below 24 MHz only an RTL-SDR Blog V4, a Blog V4L or direct sampling hears it."); }
    if (o.fit.why == pc::FitWhy::RangeUnknown) { return tr("Its tuning range is not known until it opens."); }
    return out;
}

bool sameTarget(const pc::RadioTarget& a, const pc::RadioTarget& b) { return a.kind == b.kind && a.key == b.key; }

}  // namespace

// =================================================================================================================================
// THE CARDS AND THE RADIOS
// =================================================================================================================================

int PatchPage::quickCardIndex(const std::string& key) const {
    for (std::size_t i = 0; i < quick_cards_.size(); ++i) {
        if (quick_cards_[i].key == key) { return static_cast<int>(i); }
    }
    return -1;
}

void PatchPage::quickBuild(TableReader& table) {
    quick_listseq_ = listseq_;
    quick_dirty_ = true;

    // --- the radios the picker offers ------------------------------------------------------------------------------------------------------------------
    std::map<std::string, cc::ConverterSetting> converters;
    quickItems(table, FOXAPI_LIST_CONVERTERS, [&converters, &table](const FoxListItem& it) {
        cc::ConverterSetting c;
        const int mode = static_cast<int>(it.value[0]);
        c.mode = mode == 1 ? cc::ConverterMode::Up : (mode == 2 ? cc::ConverterMode::Down : cc::ConverterMode::Off);
        c.loHz = it.value[1];
        c.inverted = it.value[2] != 0.0;
        // A radio key can be longer than the item's detail: then the whole one is in the fact, and a setting filed under half a key is a setting the radio never gets.
        std::string key = it.detail;
        if (cc::listTextMayBeCut(it.detail)) {
            const std::string whole = quickFact(table, "fact.converter.key." + std::to_string(it.index + 1));
            if (!whole.empty()) { key = whole; }
        }
        converters[key] = c;
    });
    const int count = std::max(1, std::atoi(quickFact(table, "fact.radio.count").c_str()));
    std::map<int, std::string> held;
    for (int n = 2; n <= static_cast<int>(pc::kMaxOpenRadios); ++n) {
        const std::string key = quickFact(table, "fact.radio." + std::to_string(n) + ".device");
        if (!key.empty()) { held[n] = key; }
    }
    quick_ctx_ = pc::QuickContext{};
    quick_ctx_.otherOpenRadios = count;
    quick_ctx_.defaultRateHz = kBlueprintDefaultRateHz;
    for (const DeviceRow& d : lists_.devices) {
        // The generator is a choice of its own, and a recording is not a radio a template can be tuned on.
        if (d.key.empty() || pc::isGeneratorKey(d.key) || pc::isIqFileKey(d.key)) { continue; }
        pc::AttachedRadio r;
        r.key = d.key;
        r.label = d.label;
        const auto c = converters.find(pc::converterKeyForDevice(d.key));
        if (c != converters.end()) { r.conv = c->second; }
        for (const auto& [n, key] : held) {
            if (pc::sameDevice(key, d.key)) { r.heldByReceiver = n; }
        }
        quick_ctx_.radios.push_back(std::move(r));
    }

    // --- the store's entries, by name: a purpose and a category for the installed, and the cards of the ones that are not ----------------------------------
    struct Entry {
        std::string id, name, summary, category;
        bool offer = false;
    };
    std::vector<Entry> entries;
    quickItems(table, FOXAPI_LIST_CATALOGUE, [&](const FoxListItem& it) {
        Entry e;
        e.id = it.detail;
        e.name = it.name;
        e.summary = quickFact(table, "fact.store." + e.id + ".summary");
        e.category = quickFact(table, "fact.store." + e.id + ".category");
        const bool installable = (it.flags & FOXAPI_ITEM_INSTALLED) == 0u && (it.flags & FOXAPI_ITEM_COMPATIBLE) != 0u && (it.flags & FOXAPI_ITEM_BUILD_HERE) != 0u;
        if (installable) {
            const auto caps = static_cast<std::uint32_t>(std::strtoul(quickFact(table, "fact.store." + e.id + ".capabilities").c_str(), nullptr, 10));
            e.offer = (caps & (CASCADE_CAP_DECODER | CASCADE_CAP_IQ_DECODER | CASCADE_CAP_IMAGE_DECODER)) != 0u;
        }
        entries.push_back(std::move(e));
    });
    quick_have_catalogue_ = !entries.empty();
    const auto entryNamed = [&entries](const std::string& name) -> const Entry* {
        for (const Entry& e : entries) {
            if (e.name == name) { return &e; }
        }
        return nullptr;
    };

    quick_cards_.clear();
    // --- the installed: one card a blueprint, as the blueprint list has them ----------------------------------------------------------------------------
    std::set<std::string> installedNames;
    for (const pc::Blueprint& bp : buildBlueprints(table)) {
        QuickCardInfo card;
        card.kind = QuickKind::Ready;
        card.title = bp.title;
        if (bp.decoder.image) { cc::formatUtf8(card.title, tr("%s (picture)"), bp.title.c_str()); }
        card.key = "bp:" + bp.decoder.key + "|" + card.title;
        card.fragment = pc::fragmentFor(bp, kBlueprintDefaultRateHz);
        const Entry* e = nullptr;
        if (!bp.listen.empty()) {
            card.category = "aircraft";
            card.status_text = tr("Built in");
        } else {
            installedNames.insert(bp.decoder.name);
            e = entryNamed(bp.decoder.name);
            // The install record's fourth field is the category the plugin was fitted from: known without the store being read this session.
            const std::string record = quickFact(table, "fact.plugin." + moduleOf(bp.decoder.key) + ".record");
            std::size_t at = 0;
            for (int skip = 0; skip < 3 && at != std::string::npos; ++skip) {
                at = record.find('\t', at);
                if (at != std::string::npos) { ++at; }
            }
            if (at != std::string::npos && at < record.size()) { card.category = knownCategory(record.substr(at, record.find('\t', at) - at)); }
            if (card.category.empty() && e != nullptr) { card.category = knownCategory(e->category); }
            card.status_text = tr("Installed");
        }
        card.purpose = e != nullptr && !e->summary.empty() ? e->summary : generatedPurpose(bp);
        describeRadioNeed(card.fragment, card);
        quick_cards_.push_back(std::move(card));
    }
    // --- the missing: a decoder the store has that is not fitted. Its frequency is the plugin's own preset, which is not known until it is installed, so none is shown. --
    std::vector<QuickCardInfo> missing;
    for (const Entry& e : entries) {
        if (!e.offer || installedNames.count(e.name) != 0u) { continue; }
        QuickCardInfo card;
        card.kind = QuickKind::Missing;
        card.key = "get:" + e.id;
        card.title = e.name;
        card.store_name = e.name;
        card.category = knownCategory(e.category);
        card.purpose = e.summary.empty() ? std::string(tr("A decoder in the plugin store.")) : e.summary;
        card.status_text = tr("Not installed");
        card.freq_text = tr("Its frequency and radio are known once it is installed");
        missing.push_back(std::move(card));
    }
    std::stable_sort(missing.begin(), missing.end(), [](const QuickCardInfo& a, const QuickCardInfo& b) { return lower(a.title) < lower(b.title); });
    for (QuickCardInfo& c : missing) { quick_cards_.push_back(std::move(c)); }
    quickBuildMine();
}

// MY TEMPLATES go first. Rebuilt by itself when one is saved or deleted: it needs nothing from the table.
void PatchPage::quickBuildMine() {
    quick_cards_.erase(std::remove_if(quick_cards_.begin(), quick_cards_.end(), [](const QuickCardInfo& c) { return c.kind == QuickKind::Mine; }), quick_cards_.end());
    std::vector<QuickCardInfo> mine;
    for (const cc::PatchPreset& p : templates_.list()) {
        QuickCardInfo card;
        card.kind = QuickKind::Mine;
        card.key = "mine:" + p.name;
        card.title = p.name;
        card.category = "mine";
        if (!pc::fragmentFromText(p.text, card.fragment)) { continue; }
        cc::formatUtf8(card.purpose, tr("Your saved workflow: %zu parts."), card.fragment.nodes().size());
        card.status_text = tr("Saved by you");
        card.saved_device = pc::templateDevice(card.fragment);
        describeRadioNeed(card.fragment, card);
        mine.push_back(std::move(card));
    }
    quick_cards_.insert(quick_cards_.begin(), mine.begin(), mine.end());
    quick_ticked_.erase(std::remove_if(quick_ticked_.begin(), quick_ticked_.end(), [this](const std::string& k) { return quickCardIndex(k) < 0; }), quick_ticked_.end());
    quick_dirty_ = true;
}

std::vector<pc::QuickPick> PatchPage::quickPicks() {
    std::vector<pc::QuickPick> picks;
    for (const std::string& key : quick_ticked_) {
        const int i = quickCardIndex(key);
        if (i < 0) { continue; }
        const QuickCardInfo& card = quick_cards_[static_cast<std::size_t>(i)];
        pc::QuickPick p;
        p.name = card.title;
        p.fragment = card.fragment;
        const auto chosen = quick_chosen_.find(key);
        bool have = chosen != quick_chosen_.end();
        // A radio the user chose that has since been unplugged is forgotten: the best fit takes over.
        if (have && chosen->second.kind == pc::RadioTarget::Kind::Device) {
            have = std::any_of(quick_ctx_.radios.begin(), quick_ctx_.radios.end(), [&chosen](const pc::AttachedRadio& r) { return r.key == chosen->second.key; });
        }
        if (have) {
            p.target = chosen->second;
        } else {
            const pc::Graph before = pc::patchBefore(draft_.graph(), picks, picks.size(), quick_ctx_);
            p.target = pc::defaultTarget(before, p.fragment, quick_ctx_, card.saved_device);
        }
        picks.push_back(std::move(p));
    }
    return picks;
}

void PatchPage::quickRefresh() {
    quick_options_.clear();
    quick_target_.clear();
    const std::vector<pc::QuickPick> picks = quickPicks();
    std::size_t at = 0;
    for (const std::string& key : quick_ticked_) {
        if (quickCardIndex(key) < 0 || at >= picks.size()) { continue; }
        quick_options_[key] = pc::radioOptions(draft_.graph(), picks, at, quick_ctx_);
        quick_target_[key] = picks[at].target;
        ++at;
    }
    quick_graph_ = draft_.graph();
    quick_dirty_ = false;
}

void PatchPage::quickTick_(TableReader& table, Submitter& sub) {
    if (pending_run_) { flowStartWhenTaken(sub); }
    if (!quick_open_) { return; }
    if (quick_listseq_ != listseq_) { quickBuild(table); }
    if (quick_dirty_ || !pc::graphsEqual(quick_graph_, draft_.graph())) { quickRefresh(); }
}

// =================================================================================================================================
// THE GALLERY'S KEYS
// =================================================================================================================================

void PatchPage::quickOpen(TableReader& table, Submitter& sub) {
    quick_open_ = true;
    quick_invite_dismissed_ = true;
    quick_note_.clear();
    quick_delete_asked_.clear();
    // THE NATIVE LIST is asked for, as adding a Radio part asks: the picker offers the radios that are attached. It opens none of them.
    (void)sub.submit(opScanNativeOnly());
    quickBuild(table);
    quickRefresh();
}

void PatchPage::quickClose() {
    quick_open_ = false;
    quick_delete_asked_.clear();
    quick_remove_asked_ = 0;
}

void PatchPage::quickTab(int tab) {
    quick_tab_ = tab == 1 ? 1 : 0;
    quick_note_.clear();
    quick_remove_asked_ = 0;
}

void PatchPage::quickSearch(const std::string& text) { quick_search_ = cutBytes(text, 127); }

void PatchPage::quickCategory(int index) {
    const QuickModel m = quickModel();
    if (index <= 0 || static_cast<std::size_t>(index) >= m.categories.size()) {
        quick_category_ = "*";
        return;
    }
    for (const char* c : kQuickCategories) {
        if (categoryLabel(c) == m.categories[static_cast<std::size_t>(index)].label) { quick_category_ = c; }
    }
}

void PatchPage::quickTick(int card, bool on) {
    if (card < 0 || static_cast<std::size_t>(card) >= quick_cards_.size()) { return; }
    const QuickCardInfo& c = quick_cards_[static_cast<std::size_t>(card)];
    if (c.kind == QuickKind::Missing) { return; }
    const auto at = std::find(quick_ticked_.begin(), quick_ticked_.end(), c.key);
    if (on && at == quick_ticked_.end()) { quick_ticked_.push_back(c.key); }
    if (!on && at != quick_ticked_.end()) {
        quick_ticked_.erase(at);
        quick_chosen_.erase(c.key);
    }
    quick_note_.clear();
    quickRefresh();
}

void PatchPage::quickRadio(int card, int option) {
    if (card < 0 || static_cast<std::size_t>(card) >= quick_cards_.size()) { return; }
    const std::string key = quick_cards_[static_cast<std::size_t>(card)].key;
    const auto it = quick_options_.find(key);
    if (it == quick_options_.end() || option < 0 || static_cast<std::size_t>(option) >= it->second.size()) { return; }
    const pc::RadioOption& o = it->second[static_cast<std::size_t>(option)];
    if (!o.offered) { return; }
    quick_chosen_[key] = o.target;
    quick_note_.clear();
    quickRefresh();
}

std::string PatchPage::quickStoreName(int card) const {
    if (card < 0 || static_cast<std::size_t>(card) >= quick_cards_.size()) { return {}; }
    return quick_cards_[static_cast<std::size_t>(card)].store_name;
}

void PatchPage::quickDeleteTemplate(int card) {
    if (card < 0 || static_cast<std::size_t>(card) >= quick_cards_.size()) { return; }
    const QuickCardInfo c = quick_cards_[static_cast<std::size_t>(card)];
    if (c.kind != QuickKind::Mine) { return; }
    // ASKED TWICE: the first press turns the key into the question.
    if (quick_delete_asked_ != c.key) {
        quick_delete_asked_ = c.key;
        return;
    }
    quick_delete_asked_.clear();
    const cc::PatchPresetStatus st = templates_.remove(c.title);
    if (st == cc::PatchPresetStatus::Deleted && config_ != nullptr) { config_->saveTemplates(templates_.list()); }
    quick_note_ = presetSentence(st, c.title);
    quick_note_good_ = st == cc::PatchPresetStatus::Deleted;
    quickBuildMine();
    quickRefresh();
}

void PatchPage::quickPlace(Submitter& sub) {
    if (quick_ticked_.empty()) { return; }
    draft_.sync(look_, lists_, canvas_.interacting());
    const std::vector<pc::QuickPick> picks = quickPicks();
    const pc::QuickResult r = pc::placeQuickStart(draft_.graph(), picks, quick_ctx_);
    if (r.refusal != pc::QuickRefusal::None) {
        // NOTHING WAS PLACED, and the words say which card stopped it and why.
        pc::RadioOption o;
        o.refusal = r.refusal;
        o.fit = r.fit;
        o.shareWhy = r.shareWhy;
        o.sharesWith = r.sharedWith;
        const std::size_t failed = r.failedPick >= 0 ? static_cast<std::size_t>(r.failedPick) : 0u;
        if (failed < picks.size()) {
            for (const pc::AttachedRadio& a : quick_ctx_.radios) {
                if (a.key == picks[failed].target.key) { o.heldByReceiver = a.heldByReceiver; }
            }
        }
        cc::formatUtf8(quick_note_, tr("Nothing was placed. \"%s\": %s."), failed < picks.size() ? picks[failed].name.c_str() : "", whyNot(o).c_str());
        quick_note_good_ = false;
        return;
    }
    draft_.graph() = r.graph;

    // Everything just placed, fitted to the canvas, as one blueprint is.
    if (canvas_.canvas_w > 0.0f && canvas_.canvas_h > 0.0f) {
        pc::Graph only;
        std::set<pc::NodeId> ids;
        for (const pc::QuickPlaced& p : r.placed) {
            ids.insert(p.radio);
            ids.insert(p.added.begin(), p.added.end());
        }
        for (const pc::NodeId id : ids) {
            const pc::Node* n = draft_.graph().find(id);
            if (n == nullptr) { continue; }
            if (pc::Node* c = only.mutableNode(only.addNode(n->kind, n->name))) {
                c->x = n->x;
                c->y = n->y;
                c->w = n->w;
                c->h = n->h;
            }
        }
        canvas_.ui.view = pg::fitView(only, canvas_.canvas_w, canvas_.canvas_h, 1.0f);
    }
    canvas_.ui.selected = pc::kNoNode;
    const bool running = (flags_ & FOXAPI_RX_PATCH_RUNNING) != 0u;
    if (r.placed.size() == 1u && !running) {
        const pc::Workflow* f = draft_.graph().findFlow(r.placed[0].flow);
        cc::formatUtf8(blueprint_note_, tr("Placed \"%s\". Press START to run it."), f != nullptr ? f->name.c_str() : "");
    } else if (running) {
        cc::formatUtf8(blueprint_note_, tr("Templates placed: %zu. The patch is running, so they start now."), r.placed.size());
    } else {
        cc::formatUtf8(blueprint_note_, tr("Templates placed: %zu. Press START to run them."), r.placed.size());
    }
    quick_ticked_.clear();
    quick_chosen_.clear();
    quick_options_.clear();
    quick_target_.clear();
    quick_note_.clear();
    quick_open_ = false;
    draft_.dirty = true;
    draft_.commit(look_, sub);
}

// =================================================================================================================================
// EACH WORKFLOW'S OWN KEYS
// =================================================================================================================================

void PatchPage::flowCommit(Submitter& sub) {
    draft_.dirty = true;
    draft_.commit(look_, sub);
    if (pending_run_) { flowStartWhenTaken(sub); }
}

// A START or STOP that follows a change of switches goes only once the switches are with the engine (or the engine already holds them): sent first, START
// would open the radios as they were.
void PatchPage::flowStartWhenTaken(Submitter& sub) {
    const bool onItsWay = draft_.send().state != PatchDraft::Send::State::Idle && pc::graphsEqual(draft_.send().sent, draft_.graph());
    if (!onItsWay && !pc::graphsEqual(draft_.graph(), draft_.base())) { return; }
    if (((flags_ & FOXAPI_RX_PATCH_RUNNING) != 0u) != pending_run_stops_) {
        pending_run_ = false;   // someone else started or stopped it meanwhile: opRun is a toggle, and must not undo that
        return;
    }
    if (sub.submit(opRun(flags_)) != 0u) { pending_run_ = false; }
}

void PatchPage::flowRun(int flow, Submitter& sub) {
    draft_.sync(look_, lists_, canvas_.interacting());
    pc::Graph& g = draft_.graph();
    const auto id = static_cast<pc::FlowId>(flow);
    const pc::Workflow* f = g.findFlow(id);
    if (f == nullptr) { return; }
    const pc::Node* radio = g.find(pc::radioOfFlow(g, id));
    const bool patchRunning = (flags_ & FOXAPI_RX_PATCH_RUNNING) != 0u;
    pending_run_ = false;
    if (patchRunning && f->on && radio != nullptr && radio->on) {
        pc::setWorkflowRunning(g, id, false);
        // With no radio left switched on there is nothing to run: the patch stops, and the receiver gets its radio back.
        const bool anyOn = std::any_of(g.nodes().begin(), g.nodes().end(), [](const pc::Node& n) { return n.kind == pc::NodeKind::Radio && n.on; });
        pending_run_ = !anyOn;
        pending_run_stops_ = true;
    } else if (patchRunning) {
        pc::setWorkflowRunning(g, id, true);
    } else {
        pc::runWorkflowAlone(g, id);
        pending_run_ = true;
        pending_run_stops_ = false;
    }
    flowCommit(sub);
}

void PatchPage::flowRemove(int flow, Submitter& sub) {
    draft_.sync(look_, lists_, canvas_.interacting());
    const auto id = static_cast<pc::FlowId>(flow);
    const pc::Workflow* f = draft_.graph().findFlow(id);
    if (f == nullptr) { return; }
    // ASKED TWICE, as a saved template's DELETE is: the parts it takes with it cannot be brought back.
    if (quick_remove_asked_ != flow) {
        quick_remove_asked_ = flow;
        return;
    }
    quick_remove_asked_ = 0;
    const std::string name = f->name;
    if (!pc::removeWorkflow(draft_.graph(), id)) { return; }
    if (canvas_.ui.selected != pc::kNoNode && draft_.graph().find(canvas_.ui.selected) == nullptr) { canvas_.ui.selected = pc::kNoNode; }
    cc::formatUtf8(quick_note_, tr("Removed \"%s\"."), name.c_str());
    quick_note_good_ = true;
    flowCommit(sub);
}

void PatchPage::flowRename(int flow, const std::string& name, Submitter& sub) {
    draft_.sync(look_, lists_, canvas_.interacting());
    if (!pc::renameWorkflow(draft_.graph(), static_cast<pc::FlowId>(flow), name)) {
        quick_note_ = tr("Type a name first.");
        quick_note_good_ = false;
        return;
    }
    quick_note_.clear();
    flowCommit(sub);
}

void PatchPage::flowSaveTemplate(int flow) {
    const auto id = static_cast<pc::FlowId>(flow);
    const pc::Workflow* f = draft_.graph().findFlow(id);
    if (f == nullptr) { return; }
    const std::string name = f->name;
    const cc::PatchPresetStatus st = templates_.save(name, pc::templateText(draft_.graph(), id), false);
    quick_note_good_ = st == cc::PatchPresetStatus::Saved;
    if (st == cc::PatchPresetStatus::Saved) {
        if (config_ != nullptr) { config_->saveTemplates(templates_.list()); }
        cc::formatUtf8(quick_note_, tr("Saved \"%s\" to My templates."), name.c_str());
        quickBuildMine();
    } else if (st == cc::PatchPresetStatus::Exists) {
        cc::formatUtf8(quick_note_, tr("My templates already has \"%s\": rename this workflow first."), name.c_str());
    } else {
        quick_note_ = presetSentence(st, name);
    }
}

// =================================================================================================================================
// THE MODEL
// =================================================================================================================================

QuickModel PatchPage::quickModel() const {
    QuickModel m;
    const pc::Graph& g = draft_.graph();
    m.open = quick_open_;
    m.tab = quick_tab_;
    // THE EMPTY PATCH - radios and nothing wired to them, which is what a new user opens on - is offered the gallery, until it is opened or put away.
    m.invite = !quick_open_ && !quick_invite_dismissed_ && seeded_ && g.wires().empty() &&
               std::all_of(g.nodes().begin(), g.nodes().end(), [](const pc::Node& n) { return n.kind == pc::NodeKind::Radio; });
    m.invite_text = tr("Start from a ready-made template: pick one or several and give each its radio.");
    cc::formatUtf8(m.workflows_tab_label, tr("MY WORKFLOWS (%zu)"), g.flows().size());
    if (!quick_open_) { return m; }

    m.search = quick_search_;
    m.note = quick_note_;
    m.note_good = quick_note_good_;
    if (!quick_have_catalogue_) { m.store_hint = tr("Plugins that are not fitted are listed here once the plugin store has been read."); }
    cc::formatUtf8(m.place_label, tr("PLACE %zu"), quick_ticked_.size());
    m.place_enabled = !quick_ticked_.empty();

    // The chips: ALL, then each category that has a card. "*" is ALL; "" is the OTHER category.
    const bool showAll = quick_category_ == "*";
    m.categories.push_back({tr("ALL"), showAll});
    for (const char* c : kQuickCategories) {
        if (std::any_of(quick_cards_.begin(), quick_cards_.end(), [c](const QuickCardInfo& card) { return card.category == c; })) {
            m.categories.push_back({categoryLabel(c), !showAll && quick_category_ == c});
        }
    }

    const std::string needle = lower(quick_search_);
    for (std::size_t i = 0; i < quick_cards_.size(); ++i) {
        const QuickCardInfo& card = quick_cards_[i];
        const bool ticked = std::find(quick_ticked_.begin(), quick_ticked_.end(), card.key) != quick_ticked_.end();
        if (!showAll && card.category != quick_category_) { continue; }
        const std::string heading = categoryLabel(card.category);
        if (!needle.empty() && lower(card.title + "\n" + card.purpose + "\n" + heading + "\n" + card.freq_text).find(needle) == std::string::npos) { continue; }
        QuickCardModel c;
        c.index = static_cast<int>(i);
        c.kind = static_cast<int>(card.kind);
        c.title = card.title;
        c.purpose = card.purpose;
        c.category_label = heading;
        c.freq_text = card.freq_text;
        c.need_text = card.need_text;
        c.status_text = card.status_text;
        c.ticked = ticked;
        if (card.kind == QuickKind::Mine) { c.delete_label = quick_delete_asked_ == card.key ? tr("DELETE?") : tr("DELETE"); }
        const auto options = quick_options_.find(card.key);
        const auto target = quick_target_.find(card.key);
        if (ticked && options != quick_options_.end() && target != quick_target_.end()) {
            for (std::size_t k = 0; k < options->second.size(); ++k) {
                const pc::RadioOption& o = options->second[k];
                SelectItem item;
                item.label = optionName(o);
                item.enabled = o.offered;
                if (!o.offered) {
                    item.note = whyNot(o);
                    if (!c.not_offered.empty()) { c.not_offered += '\n'; }
                    c.not_offered += optionName(o) + ": " + item.note;
                } else if (o.shares && !o.sharesWith.empty()) {
                    cc::formatUtf8(item.note, tr("shares with %s"), o.sharesWith.c_str());
                }
                if (sameTarget(o.target, target->second)) {
                    c.radio_index = static_cast<int>(k);
                    c.radio_label = item.label;
                    c.radio_note = chosenNote(o);
                }
                c.radios.push_back(std::move(item));
            }
        }
        m.cards.push_back(std::move(c));
    }
    if (m.cards.empty()) {
        m.empty_text = quick_cards_.empty() ? tr("There is no template: fit a decoder plugin from the plugin store.") : tr("No template matches.");
    }

    // --- the workflows ---------------------------------------------------------------------------------------------------------------------------------
    const bool patchRunning = (flags_ & FOXAPI_RX_PATCH_RUNNING) != 0u;
    for (const pc::Workflow& f : g.flows()) {
        QuickFlowModel row;
        row.id = static_cast<int>(f.id);
        row.name = f.name;
        const pc::Node* radio = g.find(pc::radioOfFlow(g, f.id));
        if (radio != nullptr) {
            cc::formatUtf8(row.radio_text, tr("On %s"), pc::deviceLabelFor(lists_.devices, radio->device).c_str());
        } else {
            row.radio_text = tr("No radio is wired to it");
        }
        const bool on = f.on && radio != nullptr && radio->on;
        row.running = patchRunning && on;
        row.state_text = row.running ? tr("Running") : (on ? tr("Ready: START runs it") : tr("Stopped"));
        row.run_label = row.running ? tr("STOP") : tr("RUN");
        row.remove_label = quick_remove_asked_ == row.id ? tr("REMOVE?") : tr("REMOVE");
        m.flows.push_back(std::move(row));
    }
    m.flows_empty_text = tr("There is no workflow. Place a template and it appears here.");
    return m;
}

}  // namespace foxsdr::slintpatch
