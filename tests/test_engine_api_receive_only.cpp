// test_engine_api_receive_only.cpp - VEHICLE MODE IS RECEIVE ONLY (CV1c), held against the REAL engine through the C table: FOXAPP_OP_RECEIVE_ONLY opens every key at
// once and refuses every way of keying until it is lifted. The transmitter is the table's dummy load ("test:tx:dummy", testHooks=1): no device, no radio, nothing is
// transmitted by anything here.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

#include "check.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "core/app_commands.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_test_env.hpp"
#include "engine_api_serial.hpp"

using testing::cmd;
using testing::kAllGrants;

namespace {

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

constexpr const char* kOptions = "testHooks=1;pttHoldMs=2000;latchTimeoutMs=30000;keepaliveMs=2000;token=t";

bool keyed(testing::Session& s) { return (s.state().flags & FOXAPI_RX_TX_KEYED) != 0u; }

std::string fact(testing::Session& s, const char* key) {
    char buf[128] = {};
    const std::int32_t n = api()->get_setting(s.raw(), key, buf, sizeof(buf));
    return n < 0 ? std::string("?") : std::string(buf);
}

// The facts are published a moment after the command's own answer.
bool waitFact(testing::Session& s, const char* want) {
    return check::waitFor([&] { s.beat(); return fact(s, "fact.receiveOnly") == want; }, 1500);
}

// Waits for the published state to answer `want` (the TX thread plays a key down within a block).
bool waitKeyed(testing::Session& s, bool want) {
    for (int i = 0; i < 100; ++i) {
        s.beat();
        if (keyed(s) == want) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

std::int32_t hold(testing::Session& s, int on) { return s.run(cmd(FOXAPP_OP_RECEIVE_ONLY, 0, on)).status(); }

void theHoldOpensEveryKeyAtOnce() {
    engine_api_test::SerialEngine e(api(), kOptions);
    testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")).status(), FOXAPI_OK);
    CHECK_EQ(fact(s, "fact.receiveOnly"), std::string("0"));
    s.beat();
    // PROOF THAT THIS TRANSMITTER KEYS AT ALL, or every refusal below would prove nothing
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1)).status(), FOXAPI_OK);
    CHECK(waitKeyed(s, true));

    CHECK_EQ(hold(s, 1), FOXAPI_OK);
    CHECK(waitKeyed(s, false));
    CHECK(waitFact(s, "1"));
    CHECK(std::strstr(s.state().txUnkeyReason, "receive only") != nullptr);
    CHECK_EQ(hold(s, 1), FOXAPI_NO_CHANGE);
}

void nothingKeysWhileItIsOn() {
    engine_api_test::SerialEngine e(api(), kOptions);
    testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
    testing::Session remote(api(), e.raw(), FOXAPI_SESSION_REMOTE, kAllGrants, "t");
    CHECK(remote.ok());
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")).status(), FOXAPI_OK);
    // the operator had consented to a remote PTT before the mode was entered
    s.beat();
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)).status(), FOXAPI_OK);
    CHECK_EQ(hold(s, 1), FOXAPI_OK);

    for (const std::uint32_t op : {FOXAPI_OP_TX_PTT, FOXAPI_OP_TX_LATCH, FOXAPI_OP_TX_REMOTE_ARM}) {
        s.beat();
        const auto o = s.run(cmd(op, 0, 1));
        CHECK_EQ(o.status(), FOXAPI_DENIED);
        CHECK(std::strstr(o.result.message, "receive only") != nullptr);
        CHECK(!keyed(s));
    }
    remote.beat();
    s.beat();
    CHECK_EQ(remote.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_DENIED);
    CHECK(!keyed(s));
    // a plugin's arming window cannot be opened
    const auto arm = s.run(cmd(FOXAPP_OP_TX_PLUGIN_ARM, 0, 5));
    CHECK_EQ(arm.status(), FOXAPI_DENIED);
    CHECK(std::strstr(arm.result.message, "receive only") != nullptr);
    // and the safer direction still goes through
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_PTT, 0, 0)).status(), FOXAPI_OK);
    CHECK(s.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0)).status() != FOXAPI_DENIED);
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_CLOSE)).status(), FOXAPI_OK);
    // no transmitter can be opened either
    const auto open = s.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy"));
    CHECK_EQ(open.status(), FOXAPI_DENIED);
    CHECK((s.state().flags & FOXAPI_RX_TX_AVAILABLE) == 0u);
}

// THE KEY ROUTES OF THE TRANSMIT BRANCHES merged beside vehicle mode (lane O2: E14 "every key route", E20B's consented remote - the web page's PTT and a REMOTE
// session are the same engine route): a REMOTE session that was KEYED when the hold came is let go in that pass, and is refused the next time it asks, with the
// desk's consent still given. Without the hold, the same sequence keys (the proof that this route keys at all).
void aKeyedRemoteIsLetGoAndNotKeyedAgain() {
    engine_api_test::SerialEngine e(api(), kOptions);
    testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
    testing::Session remote(api(), e.raw(), FOXAPI_SESSION_REMOTE, kAllGrants, "t");
    CHECK(remote.ok());
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")).status(), FOXAPI_OK);
    s.beat();
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)).status(), FOXAPI_OK);   // the desk's consent
    remote.beat();
    s.beat();
    CHECK_EQ(remote.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_OK);      // PROOF: this route keys
    CHECK(waitKeyed(s, true));

    CHECK_EQ(hold(s, 1), FOXAPI_OK);
    CHECK(waitKeyed(s, false));
    for (int i = 0; i < 5; ++i) {
        remote.beat();
        s.beat();
        const auto o = remote.run(cmd(FOXAPI_OP_TX_PTT, 0, 1));
        CHECK_EQ(o.status(), FOXAPI_DENIED);
        CHECK(std::strstr(o.result.message, "receive only") != nullptr);
        CHECK(!keyed(s));
    }
    CHECK_EQ(hold(s, 0), FOXAPI_OK);
}

void liftedItKeysAgain() {
    engine_api_test::SerialEngine e(api(), kOptions);
    testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")).status(), FOXAPI_OK);
    CHECK_EQ(hold(s, 1), FOXAPI_OK);
    CHECK_EQ(hold(s, 0), FOXAPI_OK);
    CHECK(waitFact(s, "0"));
    CHECK(!keyed(s));   // lifting the hold keys nothing by itself
    s.beat();
    (void)s.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));   // (the API's rule after any end of a latch that was not its owner's release)
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_OK);
    CHECK(waitKeyed(s, true));
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_PTT, 0, 0)).status(), FOXAPI_OK);
}

void onlyThisMachineSetsIt() {
    engine_api_test::SerialEngine e(api(), kOptions);
    testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
    testing::Session remote(api(), e.raw(), FOXAPI_SESSION_REMOTE, kAllGrants, "t");
    CHECK_EQ(hold(remote, 1), FOXAPI_DENIED);
    CHECK_EQ(hold(s, 1), FOXAPI_OK);
    CHECK_EQ(hold(remote, 0), FOXAPI_DENIED);
    CHECK(waitFact(s, "1"));
    CHECK_EQ(hold(s, 2), FOXAPI_OUT_OF_RANGE);
    CHECK(waitFact(s, "1"));
    // THE WATCHDOG'S OWN SELECT is the same: a REMOTE session (the web page's is one) cannot send it. It is why the route list of test_engine_api_remote_tx (G) counts the
    // engine's own call of SELECT_SOURCE inside it as the person's own and not an outside route (lane O2: this proof stands behind that row).
    CHECK_EQ(remote.run(cmd(FOXAPP_OP_UNATTENDED_SELECT, 0, 1, "siggen")).status(), FOXAPI_DENIED);
    CHECK_EQ(s.run(cmd(FOXAPP_OP_UNATTENDED_SELECT, 0, 1, "siggen")).status(), FOXAPI_OK);
}

void anUnattendedSelectAnswersAsSelectDoes() {
    engine_api_test::SerialEngine e(api(), kOptions);
    testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK_EQ(s.run(cmd(FOXAPP_OP_UNATTENDED_SELECT, 0, 1, "siggen")).status(), FOXAPI_OK);
    CHECK_EQ(s.run(cmd(FOXAPP_OP_UNATTENDED_SELECT, 0, 1, "rtlsdr:serial=none")).status(), FOXAPI_NOT_FOUND);
    CHECK_EQ(s.run(cmd(FOXAPP_OP_UNATTENDED_SELECT, 0, 0, "siggen")).status(), FOXAPI_OUT_OF_RANGE);
    CHECK_EQ(s.run(cmd(FOXAPP_OP_UNATTENDED_SELECT, 0, 1, "")).status(), FOXAPI_BAD_ARGUMENT);
}

}  // namespace

int main() {
    engine_api_test::hermetic("receive_only");
    theHoldOpensEveryKeyAtOnce();
    nothingKeysWhileItIsOn();
    aKeyedRemoteIsLetGoAndNotKeyedAgain();
    liftedItKeysAgain();
    onlyThisMachineSetsIt();
    anUnattendedSelectAnswersAsSelectDoes();
    return check::finish("test_engine_api_receive_only");
}
