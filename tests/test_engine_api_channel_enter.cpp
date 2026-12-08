// test_engine_api_channel_enter.cpp - THE CHANNEL OP'S "ENTER A PLAN AT A CHANNEL" (lane CH1), held against the real engine through its API with its own signal generator.
// The "Channels" control's offer, the search box ("cb 19") and a band's name enter a plan at ONE channel: text "planId<TAB>label". The radio goes there in one
// retune (never by way of channel 1), in the plan's mode; an unknown label or plan is refused and changes nothing.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <string>

#ifndef _WIN32
#include <unistd.h>
#define _getpid getpid
#endif
#include "wire_a_rig.hpp"

using namespace wire_a_rig;

namespace {

FoxCommand chan(int what, const char* text = nullptr) { return testing::cmd(FOXAPP_OP_CHANNEL, 0.0, what, text); }

void testEnterAtAChannel() {
    Rig r;
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RUN, 0, 1)).status(), FOXAPI_OK);
    testing::Outcome o = r.send(chan(0, "cb-cept-40\t19"));
    CHECK_EQ(o.status(), FOXAPI_OK);
    CHECK(std::fabs(o.result.applied[0] - 27.185e6) < 2.0);
    CHECK_EQ(r.fact("channel.1.plan"), std::string("cb-cept-40"));
    CHECK_EQ(r.fact("channel.1.label"), std::string("19"));
    CHECK_EQ(r.fact("tuned.1.mode"), std::string("AM"));
    // from one plan straight to a channel of another
    o = r.send(chan(0, "pmr446-analogue\t8"));
    CHECK_EQ(o.status(), FOXAPI_OK);
    CHECK(std::fabs(o.result.applied[0] - 446.09375e6) < 2.0);
    CHECK_EQ(r.fact("channel.1.label"), std::string("8"));
    // next goes on from the channel entered
    CHECK_EQ(r.send(chan(1)).status(), FOXAPI_OK);
    CHECK_EQ(r.fact("channel.1.label"), std::string("9"));
    // refusals change nothing: a label the plan does not have, an unknown plan, an empty label
    CHECK_EQ(r.send(chan(0, "cb-cept-40\t41")).status(), FOXAPI_OUT_OF_RANGE);
    CHECK_EQ(r.send(chan(0, "no-such-plan\t1")).status(), FOXAPI_OUT_OF_RANGE);
    CHECK_EQ(r.send(chan(0, "cb-cept-40\t")).status(), FOXAPI_OUT_OF_RANGE);
    CHECK_EQ(r.fact("channel.1.plan"), std::string("pmr446-analogue"));
    CHECK_EQ(r.fact("channel.1.label"), std::string("9"));
    // a plan id alone still starts at its first channel
    o = r.send(chan(0, "cb-cept-40"));
    CHECK(std::fabs(o.result.applied[0] - 26.965e6) < 2.0);
    CHECK_EQ(r.fact("channel.1.label"), std::string("1"));
}

}  // namespace

int main() {
    engine_api_test::hermetic("channel_enter");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testEnterAtAChannel();
    return check::finish("test_engine_api_channel_enter");
}
