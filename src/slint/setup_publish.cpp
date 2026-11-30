// setup_publish.cpp - see setup_publish.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "setup_publish.hpp"

#include "setup_logic.hpp"
#include "safe_text.hpp"

#include "core/i18n.hpp"
#include "core/plugin_abi.h"

#include <atomic>
#include <cctype>
#include <filesystem>
#include <map>
#include <system_error>
#include <thread>

namespace foxsdr::slintsetup {
namespace {

namespace cs = cascade::core::setup;
namespace sk = foxsdr::slintkit;
using cascade::i18n::tr;
using foxsdr::slintlanek::kWarn;

slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }

std::string utf8Of(const std::filesystem::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

// The folder name the host makes for a plugin's own libraries (engine/wire_c_open.cpp libraryFolderFor): looked at only to say "it is there, and the
// plugin does not look there".
std::string safeFolderName(const std::string& name) {
    std::string out;
    for (const char c : name) { out.push_back((std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '_' || c == '-') ? c : '_'); }
    return (out.empty() || out.find_first_not_of('.') == std::string::npos) ? std::string("plugin") : out;
}

KRow toK(const foxsdr::slintlanek::Row& r) {
    KRow k;
    k.kind = r.kind;
    k.id = ss(r.id);
    k.label = ss(r.label);
    k.value = ss(r.value);
    k.note = ss(r.note);
    k.on = r.on;
    k.enabled = r.enabled;
    k.options = std::make_shared<slint::VectorModel<slint::SharedString>>();
    k.pick = r.pick;
    k.level = r.level;
    k.tone = r.tone;
    return k;
}

// One run of the checks, owned jointly by the window and the worker: a window that closes the walkthrough while a check hangs on a dead network share
// simply lets go of it.
struct Job {
    std::atomic<bool> done{false};
    std::vector<std::size_t> which;
    std::vector<const cs::Need*> needs;
    cs::Context ctx;
    cs::Env env;
    std::vector<cs::Result> results;
    std::vector<std::string> folders;
    void run() {
        for (const cs::Need* n : needs) {
            results.push_back(cs::check(*n, ctx, env));
            folders.push_back(cs::folderToOpen(*n, ctx, env, results.back()));
        }
        done.store(true, std::memory_order_release);
    }
};

}  // namespace

struct SetupPublisher::Impl {
    Env env;
    View view;
    std::string file;                              // the module the walkthrough is about; "" = closed
    std::shared_ptr<Job> job;
    std::vector<bool> wanted;                      // needs waiting for a check
    std::optional<std::string> pickSeam;
    std::vector<foxsdr::slintlanek::Row> rows;
    std::vector<foxsdr::slintlanek::Row> shown;    // the rows the window's model holds
    std::shared_ptr<slint::VectorModel<KRow>> model;
    std::string signature;
    std::string opened;                            // "page" / "folder" the last thing a key opened (tests, drive scripts)
    std::uint64_t checksStarted = 0;

    const sk::PluginRow* moduleRow(const std::string& moduleFile) const {
        if (!env.lists) { return nullptr; }
        for (const sk::PluginRow& r : env.lists().rows) {
            if (r.file == moduleFile) { return &r; }
        }
        return nullptr;
    }
    const sk::SettingSpec* settingSpec(const std::string& key) const {
        if (key.empty() || !env.lists) { return nullptr; }
        const sk::SettingsSet* set = sk::settingsFor(env.lists().settings, file);
        if (set == nullptr) { return nullptr; }
        for (const sk::SettingSpec& s : set->fields) {
            if (s.key == key) { return &s; }
        }
        return nullptr;
    }
    cs::Context context(const sk::PluginRow& row) const {
        cs::Context c;
        if (view.guide != nullptr) { c.pluginTitle = view.guide->title; }
        const std::filesystem::path module(std::u8string(row.path.begin(), row.path.end()));
        if (!row.path.empty()) {
            c.moduleFolder = utf8Of(module.parent_path());
            c.pluginLibFolder = utf8Of(module.parent_path().parent_path() / "plugin-libs" / safeFolderName(row.name));
        }
        // a COPY of the saved settings: the worker thread never reads the window's lists
        std::map<std::string, std::string> saved;
        if (const sk::SettingsSet* set = sk::settingsFor(env.lists().settings, row.file)) {
            for (const sk::SettingSpec& s : set->fields) { saved[s.key] = s.value; }
        }
        c.setting = [saved](const std::string& key) {
            const auto it = saved.find(key);
            return it == saved.end() ? std::string() : it->second;
        };
        return c;
    }

    // Reads the settings the walkthrough shows; a value that changed asks for that need to be checked again.
    void followSettings() {
        for (std::size_t i = 0; i < view.facts.size(); ++i) {
            const cs::Need& n = view.guide->needs[i];
            NeedFacts& f = view.facts[i];
            const sk::SettingSpec* s = settingSpec(n.settingKey);
            const sk::SettingSpec* e = settingSpec(n.enableKey);
            const std::string now = s != nullptr ? s->value : std::string();
            if (f.settingExists && s != nullptr && now != f.settingNow) { wanted[i] = true; }
            std::vector<FieldNow> fields;
            fields.reserve(n.fields.size());
            for (std::size_t k = 0; k < n.fields.size(); ++k) {
                FieldNow one;
                if (const sk::SettingSpec* fs = settingSpec(n.fields[k].key)) {
                    one.exists = true;
                    one.tick = fs->kind == CASCADE_SETTING_BOOL;
                    one.isPath = fs->kind == CASCADE_SETTING_PATH;
                    one.value = fs->value;
                    one.hint = fs->placeholder;
                    if (!fs->choices.empty()) { one.choices = sk::parseChoices(fs->choices); }
                }
                if (k < f.fields.size() && f.fields[k].value != one.value) { wanted[i] = true; }
                fields.push_back(std::move(one));
            }
            f.fields = std::move(fields);
            f.settingExists = s != nullptr;
            f.settingNow = now;
            f.enableExists = e != nullptr;
            f.enableOn = e != nullptr && e->value == "1";
        }
    }

    void startWanted() {
        if (job || view.guide == nullptr) { return; }
        const sk::PluginRow* row = moduleRow(file);
        if (row == nullptr) { return; }
        auto j = std::make_shared<Job>();
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            if (!wanted[i]) { continue; }
            wanted[i] = false;
            j->which.push_back(i);
            j->needs.push_back(&view.guide->needs[i]);   // the table is static
        }
        if (j->which.empty()) { return; }
        j->ctx = context(*row);
        j->env = env.machine;
        ++checksStarted;
        job = j;
        view.checking = true;
        if (env.checksInline) {
            j->run();
            takeJob();
        } else {
            try {
                std::thread([j] { j->run(); }).detach();
            } catch (const std::system_error&) {   // no thread to be had: run it here rather than never
                j->run();
                takeJob();
            }
        }
    }

    void takeJob() {
        if (!job || !job->done.load(std::memory_order_acquire)) { return; }
        for (std::size_t k = 0; k < job->which.size() && k < job->results.size(); ++k) {
            const std::size_t i = job->which[k];
            if (i >= view.facts.size()) { continue; }
            view.facts[i].checked = true;
            view.facts[i].result = job->results[k];
            view.facts[i].folder = job->folders[k];
        }
        job.reset();
        view.checking = false;
    }

    void want(std::size_t i) {
        if (i < wanted.size()) { wanted[i] = true; }
    }

    void publish() {
        rows = buildRows(view);
        if (env.ui == nullptr) { return; }
        auto& g = env.ui->global<SetupGuide>();
        g.set_open(!file.empty());
        if (file.empty()) { return; }
        g.set_title(ss(titleOf(view)));
        g.set_step_line(ss(stepLineOf(view)));
        g.set_back_shown(canBack(view));
        g.set_next_shown(canNext(view));
        g.set_next_label(ss(nextLabelOf(view)));
        const std::string sig = foxsdr::slintlanek::signatureOf(rows);
        if (sig == signature && model) { return; }
        signature = sig;
        std::vector<std::size_t> changed;
        if (model && foxsdr::slintlanek::sameRowShape(shown, rows, changed)) {   // the same controls with other figures: they stay, so a box being typed in keeps its text
            for (const std::size_t i : changed) { model->set_row_data(i, toK(rows[i])); }
            shown = rows;
            return;
        }
        shown = rows;
        std::vector<KRow> ks;
        ks.reserve(rows.size());
        for (const auto& r : rows) { ks.push_back(toK(r)); }
        model = std::make_shared<slint::VectorModel<KRow>>(std::move(ks));
        g.set_rows(model);
    }

    void shut() {
        file.clear();
        job.reset();
        view = View{};
        wanted.clear();
        signature.clear();
        rows.clear();
        shown.clear();
        model.reset();
        if (env.ui != nullptr) { env.ui->global<SetupGuide>().set_open(false); }
    }

    void choose() {
        const std::size_t i = static_cast<std::size_t>(view.need);
        const cs::Need& n = view.guide->needs[i];
        NeedFacts& f = view.facts[i];
        if (!n.choosable) { return; }
        std::string chosen;
        bool got = false;
        if (pickSeam.has_value()) {
            chosen = *pickSeam;
            got = !chosen.empty();
        } else if (env.pickFile) {
            got = env.pickFile(n.chooseFilter == "*.exe", f.settingNow, chosen);
        }
        const sk::PluginRow* row = moduleRow(file);
        if (!got || chosen.empty() || row == nullptr) { return; }
        std::string value;
        f.choice = cs::judgeChoice(n, chosen, context(*row), env.machine, value);
        f.choiceMade = true;
        f.choiceSaved = false;
        if (f.choice.ready() && !value.empty()) {
            const sk::SettingSpec* s = settingSpec(n.settingKey);
            if (s != nullptr && env.editSetting) {
                const sk::SettingSpec field = *s;   // the edit may re-read the lists under us
                env.editSetting(file, field, value);
                f.choiceSaved = true;
                want(i);
            }
        }
    }

    // THE ONLY SETTINGS THE WALKTHROUGH WRITES are the ones its own table names for the need on screen.
    bool listed(std::size_t i, const std::string& key) const {
        for (const cs::SetupField& s : view.guide->needs[i].fields) {
            if (s.key == key) { return true; }
        }
        return false;
    }
    void saveField(std::size_t i, const std::string& key, const std::string& text) {
        const sk::SettingSpec* s = settingSpec(key);
        if (!listed(i, key) || s == nullptr || !env.editSetting) { return; }
        std::string value = text;
        if (s->kind == CASCADE_SETTING_BOOL) {
            value = text == "1" ? "1" : "";
        } else if (!s->choices.empty()) {
            const auto options = sk::parseChoices(s->choices);
            if (text.empty() || text.size() > 3 || text.find_first_not_of("0123456789") != std::string::npos) { return; }
            const std::size_t pick = static_cast<std::size_t>(std::stoi(text));
            if (pick >= options.size()) { return; }
            value = options[pick].first;
        }
        if (value == s->value || (s->kind == CASCADE_SETTING_BOOL && value.empty() && s->value != "1")) { return; }   // nothing changed
        const sk::SettingSpec field = *s;   // the edit may re-read the lists under us
        env.editSetting(file, field, value);
        want(i);
    }
    void browseField(std::size_t i, const std::string& key) {
        const sk::SettingSpec* s = settingSpec(key);
        if (!listed(i, key) || s == nullptr || s->kind != CASCADE_SETTING_PATH || !env.editSetting) { return; }
        const sk::SettingSpec field = *s;
        std::string chosen;
        bool got = false;
        if (pickSeam.has_value()) {
            chosen = *pickSeam;
            got = !chosen.empty();
        } else if (env.pickFile) {
            got = env.pickFile(false, field.value, chosen);
        }
        if (!got || chosen.empty()) { return; }
        env.editSetting(file, field, chosen);
        want(i);
    }

    void act(const std::string& id, const std::string& text) {
        if (file.empty() || view.guide == nullptr) { return; }
        if (id == "close") {
            shut();
            return;
        }
        view.notice.clear();
        const bool onNeed = view.need >= 0 && static_cast<std::size_t>(view.need) < view.guide->needs.size();
        if (id == "back") {
            goBack(view);
        } else if (id == "next") {
            if (!goNext(view)) {
                shut();
                return;
            }
            if (view.need >= 0 && view.step == kSteps) { want(static_cast<std::size_t>(view.need)); }
        } else if (id.rfind("g.need.", 0) == 0) {
            const std::string digits = id.substr(7);
            if (!digits.empty() && digits.size() < 4 && digits.find_first_not_of("0123456789") == std::string::npos) {
                const std::size_t i = static_cast<std::size_t>(std::stoi(digits));
                if (i < view.guide->needs.size()) {
                    view.need = static_cast<int>(i);
                    view.step = 1;
                }
            }
        } else if (onNeed) {
            const std::size_t i = static_cast<std::size_t>(view.need);
            const cs::Need& n = view.guide->needs[i];
            if (id == "g.page" && !n.pageUrl.empty()) {
                // ONLY an address of the built-in table is ever opened: nothing a plugin or a file says reaches this call
                if (env.openUrl && env.openUrl(n.pageUrl)) {
                    opened = "page " + n.pageUrl;
                } else {
                    view.notice = tr("The page could not be opened. Copy the address above into your web browser.");
                    view.noticeTone = kWarn;
                }
            } else if (id == "g.folder" && !view.facts[i].folder.empty()) {
                if (env.openFolder && env.openFolder(view.facts[i].folder)) {
                    opened = "folder " + view.facts[i].folder;
                } else {
                    view.notice = tr("The folder could not be opened.");
                    view.noticeTone = kWarn;
                }
            } else if (id == "g.choose") {
                choose();
            } else if (id == "g.enable") {
                const sk::SettingSpec* s = settingSpec(n.enableKey);
                if (s != nullptr && s->kind == CASCADE_SETTING_BOOL && env.editSetting) {
                    const sk::SettingSpec field = *s;
                    env.editSetting(file, field, "1");
                }
            } else if (id == "g.check") {
                want(i);
            } else if (id.rfind("g.f.", 0) == 0) {
                saveField(i, id.substr(4), text);
            } else if (id.rfind("g.browse.", 0) == 0) {
                browseField(i, id.substr(9));
            }
        }
        if (file.empty()) { return; }
        followSettings();
        startWanted();
        publish();
    }
};

SetupPublisher::SetupPublisher(Env env) : p_(std::make_unique<Impl>()) { p_->env = std::move(env); }
SetupPublisher::~SetupPublisher() = default;

void SetupPublisher::wire() {
    if (p_->env.ui == nullptr) { return; }
    p_->env.ui->global<SetupGuide>().on_act([this](slint::SharedString id, slint::SharedString text) { act(std::string(id.data(), id.size()), std::string(text.data(), text.size())); });
}

void SetupPublisher::tick() {
    if (p_->file.empty()) { return; }
    if (p_->moduleRow(p_->file) == nullptr) {   // the module was removed while the walkthrough showed
        p_->shut();
        return;
    }
    p_->takeJob();
    p_->followSettings();
    p_->startWanted();
    p_->publish();
}

std::vector<std::pair<std::string, std::string>> SetupPublisher::modules() const {
    std::vector<std::pair<std::string, std::string>> out;
    if (!p_->env.lists) { return out; }
    for (const sk::PluginRow& r : p_->env.lists().rows) {
        if (cs::guideForModule(r.file) != nullptr) { out.emplace_back(r.file, r.name.empty() ? r.file : r.name); }
    }
    return out;
}

bool SetupPublisher::hasGuide(const std::string& moduleFile) const { return cs::guideForModule(moduleFile) != nullptr; }

bool SetupPublisher::open(const std::string& moduleFile) {
    const cs::Guide* g = cs::guideForModule(moduleFile);
    if (g == nullptr || p_->moduleRow(moduleFile) == nullptr) { return false; }
    p_->shut();
    p_->file = moduleFile;
    p_->view = openView(*g);
    p_->wanted.assign(g->needs.size(), true);
    p_->followSettings();
    p_->startWanted();
    p_->publish();
    return true;
}

void SetupPublisher::close() { p_->shut(); }
bool SetupPublisher::isOpen() const { return !p_->file.empty(); }
void SetupPublisher::act(const std::string& id, const std::string& text) { p_->act(id, text); }
void SetupPublisher::setFilePickSeam(const std::string& path) { p_->pickSeam = path; }
const std::vector<foxsdr::slintlanek::Row>& SetupPublisher::rowsNow() const { return p_->rows; }

std::string SetupPublisher::readState(const std::string& what, std::string& out) const {
    const Impl& p = *p_;
    const std::size_t i = p.view.need >= 0 ? static_cast<std::size_t>(p.view.need) : 0;
    const bool haveFacts = i < p.view.facts.size();
    if (what == "open") {
        out = p.file.empty() ? "0" : "1";
    } else if (what == "plugin") {
        out = p.view.guide != nullptr ? p.view.guide->catalogueId : std::string();
    } else if (what == "need") {
        out = std::to_string(p.view.need);
    } else if (what == "step") {
        out = std::to_string(p.view.step);
    } else if (what == "checking") {
        out = p.view.checking ? "1" : "0";
    } else if (what == "modules") {
        out = std::to_string(modules().size());
    } else if (what.rfind("state.", 0) == 0) {
        const std::string digits = what.substr(6);
        if (digits.empty() || digits.size() > 3 || digits.find_first_not_of("0123456789") != std::string::npos) { return "setup.state.<number>"; }
        out = stateWordOf(p.view, static_cast<std::size_t>(std::stoi(digits)));
    } else if (what == "result") {
        out = haveFacts && p.view.facts[i].checked ? cs::statusWord(p.view.facts[i].result.status) : "";
    } else if (what == "choice") {
        out = haveFacts && p.view.facts[i].choiceMade ? std::string(cs::statusWord(p.view.facts[i].choice.status)) + (p.view.facts[i].choiceSaved ? " saved" : "") : "";
    } else if (what == "opened") {
        out = p.opened.substr(0, p.opened.find(' '));   // the kind only: the target may be a folder of the user's
    } else if (what == "rows") {
        out.clear();
        for (const auto& r : p.rows) { out += r.label + (r.value.empty() ? std::string() : " = " + r.value) + " | "; }
    } else {
        return "unknown setup state: " + what;
    }
    return std::string();
}

}  // namespace foxsdr::slintsetup
