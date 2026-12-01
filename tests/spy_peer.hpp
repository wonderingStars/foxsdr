// spy_peer.hpp - the SpyServer stand-in of test_spyserver_source.cpp, as a peer an engine test can start and tell to MOVE (lane E20B).
//
// A SpyServer's synchronisation message carries the frequency the server's radio is on, and a server may send one at any time - nobody here asked for it. This is
// that: the stand-in on 127.0.0.1, with one extra thing it can be told to do. No real server and no radio.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace spy_peer {

class Peer {
public:
    Peer();
    ~Peer();
    bool start();
    std::string sourceId() const;                 // the id FOXAPI_OP_SELECT_SOURCE opens it by
    void serverMovesTo(std::uint32_t centreHz);   // an UNASKED synchronisation message with this I/Q centre

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace spy_peer
