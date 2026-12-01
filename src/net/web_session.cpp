// web_session.cpp - see web_session.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "net/web_session.hpp"

#include "core/tx_program_guard.hpp"
#include "net/control_ops.hpp"

namespace cascade::net {

ControlHandOver handOverControl(WebSession& session, const ControlRequest& request, std::vector<FoxCommandResult>* results, bool listener, std::string* why) {
    // First: what the pass has answered since the last request. A session that is not read is answered BUSY past 256 outstanding commands,
    // and this is the one place that reads it for a browser that only ever posts.
    session.pollResults(results);

    // The context is taken NOW, at the post. The rows of a bookmark request name the ids of the block /api/status is serving at this moment
    // (an entry removed since answers NOT_FOUND when the pass reaches it; one inserted since moves no other row), and a scan that is started
    // carries the range the last publish stored, with this request's own range fields merged in by the translation.
    const bool wantIds = request.bookmarkTune.has_value() || request.bookmarkRemove.has_value();
    const bool wantRange = request.scannerActive.value_or(false);
    WebControlContext have;
    if ((wantIds || wantRange) && !session.context(wantIds, wantRange, have)) { return ControlHandOver::NoContext; }
    ControlOpsContext ctx;
    ctx.bookmarkIdByRow = std::move(have.bookmarkIdByRow);
    ctx.scanStartHz = have.scanStartHz;
    ctx.scanStopHz = have.scanStopHz;
    ctx.scanStepHz = have.scanStepHz;

    std::vector<cascade::core::cmd::QueuedCommand> commands = controlRequestToCommands(request, ctx);
    // TRANSMIT (lane E20B, core/tx_program_guard.hpp). While the engine says this browser may not change the receiver, a request that asks for any change is
    // turned down WHOLE - nothing of it is half-made - except what only makes transmit safer, which is handed on whatever else came with it.
    const char* refusal = session.changeRefusal(listener);
    bool refused = false;
    if (refusal[0] != '\0') {
        std::vector<cascade::core::cmd::QueuedCommand> safer;
        for (const cascade::core::cmd::QueuedCommand& q : commands) {
            if (cascade::core::txOutsideMakesSafer(q.c)) { safer.push_back(q); }
            if (!cascade::core::txOutsideAllows(q.c)) { refused = true; }
        }
        if (refused) {
            if (why != nullptr) { *why = refusal; }
            commands = std::move(safer);
        }
    }
    if (!commands.empty()) { (void)(listener ? session.submitListener(commands) : session.submit(commands)); }
    session.pollResults(results);
    return refused ? ControlHandOver::Refused : ControlHandOver::Handed;
}

}  // namespace cascade::net
