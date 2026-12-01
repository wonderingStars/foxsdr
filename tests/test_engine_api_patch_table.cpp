// test_engine_api_patch_table.cpp - WHERE A PATCH DECODER'S WORDS GO (lane E32, the patch's Table part). The real engine, a running patch on the signal generator, and two real
// plugin modules (tests/fixtures/pager_probe_plugin.cpp): one that sets CASCADE_FLAG_PRIVATE_DATA, as the pager plugins do, and one that does not.
//
//   T1  the host's own window (a LOCAL session) reads both decoders' lines, each under its decoder node
//   T2  a REMOTE session reads the private decoder's lines blank, and the open one's whole
//   T3  the web page's status, the copied diagnostics and the other plugins' event feed carry none of the private decoder's text
//   T4  the same for what a decoder's face shows (PATCH_LIVE): the newest line is blank for a REMOTE session
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "check.hpp"
#include "core/patch_draft.hpp"
#include "core/patch_graph.hpp"
#include "wire_a_rig.hpp"

#if defined(_WIN32)
#include <io.h>
#define E32_DUP _dup
#define E32_DUP2 _dup2
#define E32_CLOSE _close
#define E32_FILENO _fileno
#else
#include <unistd.h>
#define E32_DUP dup
#define E32_DUP2 dup2
#define E32_CLOSE close
#define E32_FILENO fileno
#endif

using namespace wire_a_rig;
namespace pc = cascade::core::patch;
namespace fs = std::filesystem;

namespace {

#if defined(_WIN32)
const char* const kModExt = ".dll";
#else
const char* const kModExt = ".so";
#endif

fs::path g_plugins;
std::string pluginDirHook() { return g_plugins.string(); }

std::string install(const char* fixture, const std::string& stem) {
    const std::string file = stem + "-1.0.0-abi3-win-x64" + kModExt;
    std::error_code ec;
    fs::create_directories(g_plugins, ec);
    ec.clear();
    fs::copy_file(fs::path(fixture), g_plugins / file, fs::copy_options::overwrite_existing, ec);
    CHECK(!ec);
    return file;
}

template <class Fn>
std::string captureStdout(Fn fn) {
    const std::string path = (g_plugins.parent_path() / "stdout.txt").string();
    std::fflush(stdout);
    const int saved = E32_DUP(E32_FILENO(stdout));
    std::FILE* f = std::fopen(path.c_str(), "w");
    E32_DUP2(E32_FILENO(f), E32_FILENO(stdout));
    fn();
    std::fflush(stdout);
    E32_DUP2(saved, E32_FILENO(stdout));
    E32_CLOSE(saved);
    std::fclose(f);
    std::string out;
    if (std::FILE* r = std::fopen(path.c_str(), "r")) {
        char buf[4096];
        std::size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, r)) > 0) { out.append(buf, n); }
        std::fclose(r);
    }
    return out;
}

std::vector<FoxListItem> listOf(testing::Session& s, std::uint32_t list) {
    std::vector<FoxListItem> out;
    const std::int32_t n = wire_a_rig::api()->read_list(s.raw(), list, 0, nullptr);
    for (std::int32_t i = 0; i < n; ++i) {
        FoxListItem it{};
        it.structSize = sizeof(it);
        wire_a_rig::api()->read_list(s.raw(), list, static_cast<std::uint32_t>(i), &it);
        out.push_back(it);
    }
    return out;
}

bool holds(const char* text, const char* word) { return std::strstr(text, word) != nullptr; }

struct Nodes {
    pc::NodeId radio = 0, channel = 0, demod = 0, secret = 0, open = 0, text = 0;
};

Nodes buildPatch(pc::Graph& g, const std::string& secretKey, const std::string& openKey) {
    using pc::NodeKind;
    using pc::PortType;
    Nodes n;
    n.radio = g.addNode(NodeKind::Radio, "Radio", PortType::Iq, 40.0f, 60.0f);
    pc::Node* r = g.mutableNode(n.radio);
    r->device = "siggen";
    r->freqHz = 100.0e6;
    r->centreChosen = true;
    r->rateHz = 2.0e6;
    n.channel = g.addNode(NodeKind::Channel, "Channel", PortType::Iq, 340.0f, 60.0f);
    g.mutableNode(n.channel)->freqHz = 100.3e6;
    n.demod = g.addNode(NodeKind::Demod, "Demod", PortType::Iq, 640.0f, 60.0f);
    g.mutableNode(n.demod)->squelch = false;
    n.secret = g.addNode(NodeKind::Decoder, "Pager", PortType::Audio, 940.0f, 60.0f);
    g.mutableNode(n.secret)->plugin = secretKey;
    n.open = g.addNode(NodeKind::Decoder, "Open", PortType::Audio, 940.0f, 260.0f);
    g.mutableNode(n.open)->plugin = openKey;
    n.text = g.addNode(NodeKind::Sink, "Text out", PortType::Text, 1240.0f, 60.0f);
    CHECK(g.connect(n.radio, 0, n.channel, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.channel, 0, n.demod, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.demod, 0, n.secret, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.demod, 0, n.open, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.secret, 0, n.text, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.open, 0, n.text, 0) == pc::Connect::Ok);
    return n;
}

void theWords(const std::string& secretKey, const std::string& openKey) {
    Rig r;
    r.settle(200);
    testing::Session remote(wire_a_rig::api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS, "s3cret");
    CHECK(remote.ok());
    CHECK(r.send(testing::cmd(FOXAPP_OP_SET_PATCH_PAGE_OPEN, 0.0, 1)).landed);
    pc::Graph g;
    const Nodes n = buildPatch(g, secretKey, openKey);
    const std::string text = pc::graphCommandText(g);
    const testing::Outcome sent = r.send(testing::cmd(FOXAPP_OP_PATCH_SET_GRAPH, 0.0, 0), &text);
    CHECK(sent.landed && sent.result.status == FOXAPI_OK);
    CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 1)).landed);

    // Wait until both decoders have spoken, the open one at least once with a line that crosses as several rows.
    const bool spoke = r.until(
        [&] {
            bool secret = false, tail = false;
            for (const FoxListItem& it : listOf(*r.local, FOXAPI_LIST_DECODER_LINES)) {
                secret = secret || holds(it.detail, "SECRET");
                tail = tail || holds(it.detail, "TAIL");
            }
            return secret && tail;
        },
        30000);
    CHECK(spoke);
    if (!spoke) {
        std::printf("  no lines: fact patch.runnable=%s, %zu decoder rows\n", r.fact("patch.runnable").c_str(), listOf(*r.local, FOXAPI_LIST_DECODER_LINES).size());
        return;
    }
    // Stop the patch so every later read sees the same list.
    CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 0)).landed);
    r.settle(300);

    std::printf("T1: the host's own window reads both decoders\n");
    std::size_t localSecret = 0, localOpen = 0;
    for (const FoxListItem& it : listOf(*r.local, FOXAPI_LIST_DECODER_LINES)) {
        const auto node = static_cast<pc::NodeId>(it.value[0]);
        if (holds(it.detail, "SECRET")) {
            ++localSecret;
            CHECK_EQ(node, n.secret);
        }
        if (holds(it.detail, "OPENLINE")) {
            ++localOpen;
            CHECK_EQ(node, n.open);
        }
    }
    CHECK(localSecret > 0u);
    CHECK(localOpen > 0u);

    std::printf("T2: a remote session reads the private decoder's lines blank\n");
    std::size_t remoteSecretText = 0, remoteSecretRows = 0, remoteOpen = 0;
    for (const FoxListItem& it : listOf(remote, FOXAPI_LIST_DECODER_LINES)) {
        if (holds(it.detail, "SECRET") || holds(it.detail, "addr=")) { ++remoteSecretText; }
        if (static_cast<pc::NodeId>(it.value[0]) == n.secret) { ++remoteSecretRows; }
        if (holds(it.detail, "OPENLINE")) { ++remoteOpen; }
    }
    CHECK_EQ(remoteSecretText, std::size_t{0});
    CHECK(remoteSecretRows > 0u);   // still numbered, so a reader's cursor stays true
    CHECK(remoteOpen > 0u);

    std::printf("T3: the web page, the copied diagnostics and the event feed\n");
    {
        const cascade::net::RadioStatus st = r.eng.webStatusNow();
        std::size_t secret = 0, open = 0;
        for (const auto& line : st.decoded) {
            if (line.text.find("SECRET") != std::string::npos) { ++secret; }
            if (line.text.find("OPENLINE") != std::string::npos) { ++open; }
        }
        CHECK_EQ(secret, std::size_t{0});
        CHECK(open > 0u);
    }
    {
        const std::string out = captureStdout([&] { Access::diagnostics(r.eng); });
        CHECK(out.find("plugin text: [Open] ") != std::string::npos);
        CHECK(out.find("SECRET") == std::string::npos);
    }
    {
        std::size_t leaked = 0;
        for (const CascadeEvent& e : r.eng.pluginApiShared()->hostEvents(0)) {
            if (std::strstr(e.text, "SECRET") != nullptr && (e.flags & CASCADE_EVENT_FLAG_PRIVATE) == 0u) { ++leaked; }
        }
        CHECK_EQ(leaked, std::size_t{0});
    }

    std::printf("T4: the decoder's face (PATCH_LIVE)\n");
    // The patch runs again so the faces are there, with the newest line on each.
    CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 1)).landed);
    const bool faces = r.until(
        [&] {
            bool secret = false, open = false;
            for (const FoxListItem& it : listOf(*r.local, FOXAPI_LIST_PATCH_LIVE)) {
                if (static_cast<int>(it.value[2]) != 4) { continue; }
                secret = secret || (it.id == n.secret && holds(it.detail, "SECRET"));
                open = open || (it.id == n.open && it.detail[0] != '\0');
            }
            return secret && open;
        },
        30000);
    CHECK(faces);
    std::size_t faceLeak = 0, faceRows = 0, faceOpen = 0;
    for (const FoxListItem& it : listOf(remote, FOXAPI_LIST_PATCH_LIVE)) {
        if (static_cast<int>(it.value[2]) != 4) { continue; }
        if (it.id == n.secret) {
            ++faceRows;
            if (it.detail[0] != '\0') { ++faceLeak; }
        }
        if (it.id == n.open && it.detail[0] != '\0') { ++faceOpen; }
    }
    CHECK(faceRows == 1u);
    CHECK_EQ(faceLeak, std::size_t{0});
    CHECK(faceOpen == 1u);
    CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 0)).landed);
    r.settle(300);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    engine_api_test::hermetic("patch_table");
    g_plugins = fs::temp_directory_path() / "e32_plugins";
    std::error_code ec;
    fs::remove_all(g_plugins, ec);
    const std::string secretKey = install(FIXTURE_PAGER_PRIVATE, "pager-private-probe");
    const std::string openKey = install(FIXTURE_PAGER_OPEN, "line-open-probe");
    Access::pluginDir(&pluginDirHook);
    theWords(secretKey, openKey);
    return check::finish("test_engine_api_patch_table");
}
