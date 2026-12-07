// net_radio_setup_publish.cpp - see net_radio_setup_publish.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "net_radio_setup_publish.hpp"

#include "core/i18n.hpp"
#include "safe_text.hpp"

#include <source_location>
#include <utility>
#include <vector>

namespace foxsdr::slintnetradio {
namespace {

namespace slk = foxsdr::slintlanek;

slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }

KRow toK(const Row& r) {
    KRow k;
    k.kind = r.kind;
    k.id = ss(r.id);
    k.label = ss(r.label);
    k.value = ss(r.value);
    k.note = ss(r.note);
    k.on = r.on;
    k.enabled = r.enabled;
    std::vector<slint::SharedString> opts;
    for (const auto& o : r.options) { opts.push_back(ss(o)); }
    k.options = std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(opts));
    k.pick = r.pick;
    k.level = r.level;
    k.tone = r.tone;
    return k;
}

}  // namespace

struct NetRadioSetupPublisher::Impl {
    Env env;
    State st;
    std::vector<Row> rows;
    std::vector<Row> shown;
    std::shared_ptr<slint::VectorModel<KRow>> model;
    std::string signature;
    std::uint64_t ticket = 0;      // the open this screen sent and waits to hear about
    std::string lastSent;          // the id of the last open (tests)

    std::vector<RadioInfo> radios() const { return env.radiosFact ? parseRadios(env.radiosFact()) : std::vector<RadioInfo>(); }

    void publish() {
        rows = buildRows(st);
        if (env.ui == nullptr) { return; }
        auto& g = env.ui->global<NetRadioSetup>();
        g.set_open(st.shown);
        if (!st.shown) { return; }
        g.set_title(ss(titleOf(st)));
        const std::string sig = slk::signatureOf(rows);
        if (sig == signature && model) { return; }
        signature = sig;
        std::vector<std::size_t> changed;
        if (model && slk::sameRowShape(shown, rows, changed)) {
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
        st = State{};
        ticket = 0;
        signature.clear();
        rows.clear();
        shown.clear();
        model.reset();
        if (env.ui != nullptr) { env.ui->global<NetRadioSetup>().set_open(false); }
    }
};

NetRadioSetupPublisher::NetRadioSetupPublisher(Env env) : p_(std::make_unique<Impl>()) { p_->env = std::move(env); }
NetRadioSetupPublisher::~NetRadioSetupPublisher() = default;

void NetRadioSetupPublisher::wire() {
    if (p_->env.ui == nullptr) { return; }
    p_->env.ui->global<NetRadioSetup>().on_act([this](slint::SharedString id, slint::SharedString text) { act(std::string(id.data(), id.size()), std::string(text.data(), text.size())); });
}

void NetRadioSetupPublisher::tick() {
    if (!p_->st.shown) { return; }
    // the search may find the radio (or lose it) while the screen is up: what it said about itself follows
    const std::vector<RadioInfo> now = p_->radios();
    if (const RadioInfo* r = findRadio(now, p_->st.rowId)) {
        if (!p_->st.listed || r->inUse != p_->st.radio.inUse || r->fw != p_->st.radio.fw || r->board != p_->st.radio.board) {
            p_->st.radio = *r;
            p_->st.listed = true;
        }
    }
    p_->publish();
}

bool NetRadioSetupPublisher::open(const std::string& rowId, Mode mode, int slot) {
    if (!isNetworkRowId(rowId)) { return false; }
    p_->shut();
    p_->st = openState(rowId, mode, slot, p_->radios());
    p_->publish();
    return true;
}

void NetRadioSetupPublisher::close() {
    p_->shut();
}

bool NetRadioSetupPublisher::isOpen() const { return p_->st.shown; }

void NetRadioSetupPublisher::act(const std::string& id, const std::string& text) {
    if (!p_->st.shown) { return; }
    if (id == "cancel") {
        close();
        return;
    }
    if (id == "open") {
        const std::string sendId = openId(p_->st);
        p_->lastSent = sendId;
        p_->st.error.clear();
        p_->ticket = p_->env.send ? p_->env.send(p_->st.mode, p_->st.slot, sendId) : 0;
        if (p_->ticket == 0) { p_->st.error = cascade::i18n::tr("The open could not be sent to the engine. Try again."); }
        p_->publish();
        return;
    }
    if (applyChoice(p_->st, id, text)) { p_->publish(); }
}

void NetRadioSetupPublisher::onAnswer(const FoxCommandResult& r) {
    if (!p_->st.shown || p_->ticket == 0 || r.ticket != p_->ticket) { return; }
    p_->ticket = 0;
    if (r.status == FOXAPI_OK) {
        close();   // taken: the radio opens (or is refused later, in the radio's own words, in its pane)
        return;
    }
    // refused: the engine's own sentence, unchanged; its absence is a plain one
    p_->st.error = r.message[0] != '\0' ? std::string(r.message) : std::string(cascade::i18n::tr("The radio could not be opened. It may have stopped answering: press Look for radios again."));
    p_->publish();
}

std::string NetRadioSetupPublisher::readState(const std::string& what, std::string& out) const {
    const State& s = p_->st;
    if (what == "open") { out = s.shown ? "1" : "0"; }
    else if (what == "name") { out = s.radio.name; }
    else if (what == "family") { out = s.radio.family; }
    else if (what == "address") { out = s.radio.ip + ":" + std::to_string(s.radio.port); }
    else if (what == "board") { out = std::to_string(s.radio.board); }
    else if (what == "firmware") { out = s.radio.fw; }
    else if (what == "status") { out = inUseWords(s.radio.inUse); }
    else if (what == "listed") { out = s.listed ? "1" : "0"; }
    else if (what == "rate") { out = std::to_string(s.rate); }
    else if (what == "profile") { out = std::to_string(s.profile); }
    else if (what == "id") { out = openId(s); }
    else if (what == "sent") { out = p_->lastSent; }
    else if (what == "error") { out = s.error; }
    else if (what == "mode") { out = s.mode == Mode::Add ? "add" : "source"; }
    else if (what == "rows") {
        out.clear();
        for (const Row& r : p_->rows) { out += r.label + " = " + r.value + (r.note.empty() ? "" : " | " + r.note) + "\n"; }
    } else { out = "?"; return "?"; }
    return std::string();
}

}  // namespace foxsdr::slintnetradio
