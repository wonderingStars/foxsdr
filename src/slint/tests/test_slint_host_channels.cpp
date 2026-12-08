// test_slint_host_channels.cpp - WHAT THE "Channels" CONTROL ASKS OF THE WINDOW'S OWN RULES (lane CH1; the control's own rules are tests/test_channel_ui.cpp):
//   - THE PADLOCK: a channel command retunes the radio, so a locked radio refuses it like any tuning (the deck, SYSTEM > Tuning and memories, the search box and a
//     band's name all send this command); leaving channel mode retunes nothing and passes;
//   - THE HELP: one short topic, found by what a person would type.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdint>
#include <string>

#include "core/app_commands.hpp"
#include "core/wire_a_ops.hpp"
#include "gaps_logic.hpp"
#include "lanex_help.hpp"
#include "test_check.hpp"

namespace {

int g_submitted = 0;

int32_t FOXAPI_CALL fakeSubmit(FoxSession*, const FoxCommand*, uint32_t count, FoxSubmitResult* results) {
    g_submitted += static_cast<int>(count);
    if (results != nullptr) { for (uint32_t i = 0; i < count; ++i) { results[i].structSize = sizeof(FoxSubmitResult); results[i].status = FOXAPI_OK; results[i].ticket = 7; } }
    return static_cast<int32_t>(count);
}

FoxCommand channel(int what) {
    FoxCommand c{};
    c.structSize = sizeof(c);
    c.op = FOXAPP_OP_CHANNEL;
    c.ival[0] = what;
    return c;
}

void padlock() {
    using namespace foxsdr::slintgaps;
    for (const int what : {0, 1, 2, 3}) { CHECK(isTuningCommand(channel(what))); }   // choose a plan, next, previous, go to
    CHECK(!isTuningCommand(channel(4)));                                           // leave: nothing is retuned

    FoxEngineApi real{};
    real.structSize = sizeof(real);
    real.submit = &fakeSubmit;
    const FoxEngineApi* api = lockedApi(&real);
    FrequencyLock& lock = FrequencyLock::instance();
    lock.setSelected(1);
    lock.setMask(1u);
    lock.resetRefusals();
    FoxSubmitResult r{};
    r.structSize = sizeof(r);
    const FoxCommand next = channel(1);
    (void)api->submit(nullptr, &next, 1, &r);
    CHECK(r.status == FOXAPI_DENIED && g_submitted == 0 && lock.refusals() == 1);
    const FoxCommand leave = channel(4);
    (void)api->submit(nullptr, &leave, 1, &r);
    CHECK(r.status == FOXAPI_OK && g_submitted == 1);
    FoxCommand other = channel(1);   // another radio is not locked
    other.target = 2;
    (void)api->submit(nullptr, &other, 1, &r);
    CHECK(r.status == FOXAPI_OK && g_submitted == 2);
    lock.setMask(0u);
}

void help() {
    using namespace foxsdr::slintlanex;
    const int at = topicIndex("channels");
    CHECK(at >= 0);
    if (at < 0) { return; }
    for (const char* q : {"CB", "PMR", "channel", "marine"}) {
        const auto found = searchTopics(q);
        CHECK(!found.empty() && found.front() == at);
    }
}

}  // namespace

int main() {
    padlock();
    help();
    return testSummary("test_slint_host_channels");
}
