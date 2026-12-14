// Tests for winusb::installVia - the elevation route of the first-run setup (0.99.121, lane RK1).
//
// The setup always runs de-elevated and only the driver helper is elevated, with ONE prompt. An already-elevated process (somebody ran the program as administrator)
// installs in-process and must not raise a second prompt. Both routes are driven here with stand-in installers: no driver is touched and no prompt is raised.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/winusb_install.hpp"

#include <string>

#include "test_check.hpp"

namespace wu = cascade::core::winusb;

namespace {

struct Calls {
    int direct = 0;
    int prompted = 0;
    std::string lastId;
};

wu::Launchers stand(Calls& c, bool elevated, wu::Outcome directOutcome = wu::Outcome::Installed, wu::Outcome promptedOutcome = wu::Outcome::Installed) {
    wu::Launchers l;
    l.isElevated = [elevated] { return elevated; };
    l.direct = [&c, directOutcome](const std::string& id) {
        ++c.direct;
        c.lastId = id;
        wu::Result r;
        r.outcome = directOutcome;
        r.detail = "direct";
        return r;
    };
    l.prompted = [&c, promptedOutcome](const std::string& id) {
        ++c.prompted;
        c.lastId = id;
        wu::Result r;
        r.outcome = promptedOutcome;
        r.detail = "prompted";
        r.reboot = promptedOutcome == wu::Outcome::Installed;
        return r;
    };
    return l;
}

void testTheRouteFollowsTheToken() {
    CHECK(wu::chooseRoute(true) == wu::Route::Direct);
    CHECK(wu::chooseRoute(false) == wu::Route::Prompted);
}

// DE-ELEVATED (the setup's normal state): exactly one prompt, nothing run in-process.
void testADeElevatedProcessRaisesOnePromptAndInstallsNothingItself() {
    Calls c;
    const wu::Result r = wu::installVia("USB\\VID_0BDA&PID_2838&MI_00\\1", stand(c, /*elevated=*/false));
    CHECK(r.outcome == wu::Outcome::Installed);
    CHECK(r.detail == "prompted");
    CHECK(r.reboot);   // the helper's own result comes back whole
    CHECK(c.prompted == 1);
    CHECK(c.direct == 0);
    CHECK(c.lastId == "USB\\VID_0BDA&PID_2838&MI_00\\1");
}

// ELEVATED (somebody started the program as administrator): in-process, NO second prompt.
void testAnElevatedProcessInstallsInProcessWithoutAPrompt() {
    Calls c;
    const wu::Result r = wu::installVia("USB\\VID_0BDA&PID_2838&MI_00\\1", stand(c, /*elevated=*/true));
    CHECK(r.outcome == wu::Outcome::Installed);
    CHECK(r.detail == "direct");
    CHECK(c.direct == 1);
    CHECK(c.prompted == 0);
}

// The person said no to the prompt: the outcome says so, and nothing else ran.
void testASeparatePromptRefusalComesBackAsCancelled() {
    Calls c;
    const wu::Result r = wu::installVia("x", stand(c, false, wu::Outcome::Installed, wu::Outcome::Cancelled));
    CHECK(r.outcome == wu::Outcome::Cancelled);
    CHECK(c.prompted == 1);
    CHECK(c.direct == 0);
}

// A failure on either route is passed on unchanged: it is never turned into a success.
void testFailuresAreNeverTurnedIntoSuccess() {
    Calls a;
    CHECK(wu::installVia("x", stand(a, true, wu::Outcome::Refused)).outcome == wu::Outcome::Refused);
    Calls b;
    CHECK(wu::installVia("x", stand(b, false, wu::Outcome::Installed, wu::Outcome::Failed)).outcome == wu::Outcome::Failed);
}

// No isElevated function: treated as not elevated (the safe side: the prompt is raised, the install is never run unelevated in-process).
void testMissingPartsFailSafely() {
    Calls c;
    wu::Launchers l = stand(c, true);
    l.isElevated = nullptr;
    CHECK(wu::installVia("x", l).detail == "prompted");
    CHECK(c.direct == 0);
    wu::Launchers none;
    CHECK(wu::installVia("x", none).outcome == wu::Outcome::Failed);
}

}  // namespace

int main() {
    testTheRouteFollowsTheToken();
    testADeElevatedProcessRaisesOnePromptAndInstallsNothingItself();
    testAnElevatedProcessInstallsInProcessWithoutAPrompt();
    testASeparatePromptRefusalComesBackAsCancelled();
    testFailuresAreNeverTurnedIntoSuccess();
    testMissingPartsFailSafely();
    return testSummary("test_winusb_prompt");
}
