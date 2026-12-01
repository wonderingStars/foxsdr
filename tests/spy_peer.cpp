// spy_peer.cpp - see spy_peer.hpp. The stand-in is the model test's own (tests/test_spyserver_source.cpp: Server), compiled here in a translation unit of its own
// so that its helpers and check macros do not meet the engine test's.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#define main spy_peer_model_main
#include "test_spyserver_source.cpp"
#undef main

#include "spy_peer.hpp"

namespace spy_peer {

struct Peer::Impl {
    Server server{Spec{}};
};

Peer::Peer() : p_(std::make_unique<Impl>()) {}
Peer::~Peer() { p_->server.stop(); }
bool Peer::start() { return p_->server.start(); }
std::string Peer::sourceId() const { return "open-spyserver:" + p_->server.args(); }
void Peer::serverMovesTo(std::uint32_t centreHz) { p_->server.pushCentreHz.store(static_cast<long long>(centreHz)); }

}  // namespace spy_peer
