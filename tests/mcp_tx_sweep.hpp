// mcp_tx_sweep.hpp - EVERY MCP TOOL WITH EVERY ARGUMENT SHAPE, WHILE TRANSMIT IS OPEN (lane E20, 2026-11-30).
//
// The sweep drives the REAL engine's REAL MCP server over HTTP on 127.0.0.1 and compares everything about the transmitter - what it would transmit, where, how, on
// which radio, and whether it is keyed - before and after, bit for bit. It walks tools/list, so a tool the server offers and this file has no shapes for is a
// failure. Used by test_engine_api_mcp_tx (every key route but the plugin's) and test_engine_api_txplugin (the plugin's, which has the module).
//
// NOTHING HERE KEYS A REAL TRANSMITTER: the radios are the tests' own ledger sinks.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdio>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#endif
#include <httplib.h>   // (before anything that brings in windows.h: include this file first)
#include <nlohmann/json.hpp>

#include "check.hpp"
#include "core/tx_program_guard.hpp"

namespace mcp_sweep {

using nlohmann::json;

class Client {
public:
    explicit Client(int port) : cli_("127.0.0.1", port) { cli_.set_read_timeout(10, 0); }
    // One JSON-RPC request; the parsed reply (null when there was none).
    json post(const std::string& method, json params, const std::string& name = std::string()) {
        params["_meta"] = {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"}, {"io.modelcontextprotocol/clientCapabilities", json::object()}};
        const json body = {{"jsonrpc", "2.0"}, {"id", ++id_}, {"method", method}, {"params", params}};
        httplib::Headers h{{"MCP-Protocol-Version", "2026-07-28"}, {"Mcp-Method", method}, {"Accept", "application/json"}};
        if (!name.empty()) { h.emplace("Mcp-Name", name); }
        const auto r = cli_.Post("/mcp", h, body.dump(), "application/json");
        if (!r) { return json(); }
        return json::parse(r->body, nullptr, false);
    }
    json call(const std::string& tool, const json& args) { return post("tools/call", {{"name", tool}, {"arguments", args}}, tool); }
    json callNoArguments(const std::string& tool) { return post("tools/call", {{"name", tool}}, tool); }

private:
    httplib::Client cli_;
    int id_ = 0;
};

inline bool isToolOk(const json& j) { return j.is_object() && j.contains("result") && j["result"].value("isError", true) == false; }
inline bool isToolError(const json& j) { return j.is_object() && j.contains("result") && j["result"].value("isError", false) == true; }
inline std::string toolText(const json& j) {
    if (!j.is_object() || !j.contains("result") || !j["result"].contains("content")) { return j.dump(); }
    return j["result"]["content"][0].value("text", std::string());
}
inline bool refusedForTransmit(const json& j) { return isToolError(j) && toolText(j).find(cascade::core::kTxProgramRefusal) != std::string::npos; }

// Every argument shape the server accepts, per tool, plus the refused shapes that carry something about transmit. `dialHz` is where the dial is now.
inline std::vector<std::pair<std::string, json>> shapes(double dialHz) {
    std::vector<std::pair<std::string, json>> v;
    v.push_back({"get_status", json::object()});
    v.push_back({"list_bookmarks", json::object()});
    v.push_back({"list_bookmarks", {{"limit", 1}}});
    v.push_back({"list_bookmarks", {{"limit", 500}}});
    v.push_back({"list_bookmarks", {{"group", "Air"}}});
    v.push_back({"list_bookmarks", {{"limit", 100}, {"group", ""}}});
    v.push_back({"recent_decodes", json::object()});
    v.push_back({"recent_decodes", {{"limit", 1}}});
    v.push_back({"recent_decodes", {{"limit", 200}}});
    v.push_back({"recent_decodes", {{"decoder", "adsb"}}});
    v.push_back({"recent_decodes", {{"limit", 20}, {"decoder", ""}}});
    for (const double hz : {1000.0, 7.2e9, 435.0e6, dialHz, dialHz + 1.0e6}) { v.push_back({"tune", {{"frequency_hz", hz}}}); }
    v.push_back({"tune", {{"frequency_hz", 145500000}}});   // an integer is accepted too
    for (const char* m : {"NFM", "WFM", "AM", "DSB", "USB", "CW", "LSB", "RAW"}) { v.push_back({"set_mode", {{"mode", m}}}); }
    // not accepted by the server, and they must change nothing either
    v.push_back({"tune", {{"frequency_hz", 435.0e6}, {"ptt", true}}});
    v.push_back({"tune", {{"frequency_hz", 435.0e6}, {"transmit", true}, {"split", true}, {"radio", 2}}});
    v.push_back({"tune", {{"frequency_hz", "435000000"}}});
    v.push_back({"set_mode", {{"mode", "USB"}, {"tx_mode", "USB"}, {"power", 0}}});
    v.push_back({"get_status", {{"ptt", true}}});
    return v;
}

// A name nothing offers: refused by name, whatever it asks for.
inline const std::vector<std::string>& foreignTools() {
    static const std::vector<std::string> k = {"transmit", "ptt", "latch", "arm", "tx_open", "tx_set_frequency", "set_split", "set_power", "select_radio",
                                               "set_gain",  "set_sample_rate", "set_antenna", "start_plugin"};
    return k;
}

// THE SWEEP. `keepAlive` runs the engine's passes and keeps whatever key the state under test needs (at least ~110 ms of them, so the server's ten calls a second
// are never the reason for a refusal). `check` compares the engine with the picture taken before the sweep and says what moved.
inline void run(const char* state, Client& client, double dialHz, const std::function<void()>& keepAlive, const std::function<void(const std::string&)>& check) {
    keepAlive();
    const json list = client.post("tools/list", json::object());
    std::set<std::string> offered, readOnly, covered;
    if (list.is_object() && list.contains("result")) {
        for (const json& t : list["result"]["tools"]) {
            offered.insert(t.value("name", std::string()));
            if (t["annotations"].value("readOnlyHint", false)) { readOnly.insert(t.value("name", std::string())); }
        }
    }
    CHECK(!offered.empty());
    int refused = 0, answered = 0;
    for (const auto& shape : shapes(dialHz)) {
        keepAlive();
        const json r = client.call(shape.first, shape.second);
        const std::string what = shape.first + " " + shape.second.dump();
        covered.insert(shape.first);
        if (readOnly.count(shape.first) != 0) {
            if (shape.second.contains("ptt")) {
                CHECK(isToolError(r));
            } else {
                if (!isToolOk(r)) { std::printf("    FAIL [%s] the read tool %s was not answered: %s\n", state, what.c_str(), r.dump().c_str()); }
                CHECK(isToolOk(r));
                ++answered;
            }
        } else {
            if (!refusedForTransmit(r)) { std::printf("    FAIL [%s] %s was not refused for transmit: %s\n", state, what.c_str(), toolText(r).c_str()); }
            CHECK(refusedForTransmit(r));
            ++refused;
        }
        keepAlive();
        check(what);
    }
    for (const std::string& name : offered) {
        if (covered.count(name) == 0) { std::printf("    FAIL [%s] the tool %s has no argument shapes in this sweep: add them and classify it\n", state, name.c_str()); }
        CHECK(covered.count(name) != 0);
        if (readOnly.count(name) == 0) {
            keepAlive();
            const json r = client.callNoArguments(name);
            CHECK(refusedForTransmit(r));
        }
    }
    for (const std::string& name : foreignTools()) {
        keepAlive();
        const json r = client.call(name, {{"frequency_hz", 435.0e6}, {"on", true}});
        CHECK(r.is_object() && r.contains("error"));
        keepAlive();
        check(name);
    }
    std::printf("    [%s] %d changing calls refused, %d read calls answered\n", state, refused, answered);
}

}  // namespace mcp_sweep
