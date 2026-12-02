// test_engine_api_patch_table.cpp - WHERE A PATCH DECODER'S WORDS GO (lane E32, the patch's Table part). The real engine, a running patch on the signal generator, and two real
// plugin modules (tests/fixtures/pager_probe_plugin.cpp): one that sets CASCADE_FLAG_PRIVATE_DATA, as the pager plugins do, and one that does not.
//
//   T1  the host's own window (a LOCAL session) reads both decoders' lines, each under its decoder node
//   T2  a REMOTE session reads the private decoder's lines blank, and the open one's whole
//   T3  the web page's status, the copied diagnostics and the other plugins' event feed carry none of the private decoder's text
//   T4  the same for what a decoder's face shows (PATCH_LIVE): the newest line is blank for a REMOTE session
//   T5  with a TABLE as the only thing the decoders are wired to, T1 to T4 hold, and the Table's rows (core/patch_table_feed.hpp, fed from the engine's list as a window feeds it) are the
//       pages split into their columns and the long line put together as the decoder wrote it; a Table drawn from a REMOTE session has no row of the private decoder's at all
//   T6  adding, wiring, unwiring and removing a Table while the patch runs: the radio stays open and no new DSP set is built (docs/feature-records/patch-live-edit.md)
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
#include "core/patch_radio.hpp"
#include "core/patch_table_feed.hpp"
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

// `view` is what the two decoders are wired into: a Text out, or a Table.
Nodes buildPatch(pc::Graph& g, const std::string& secretKey, const std::string& openKey, pc::NodeKind view) {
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
    n.text = g.addNode(view, view == NodeKind::Table ? "Table" : "Text out", PortType::Text, 1240.0f, 60.0f);
    CHECK(g.connect(n.radio, 0, n.channel, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.channel, 0, n.demod, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.demod, 0, n.secret, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.demod, 0, n.open, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.secret, 0, n.text, 0) == pc::Connect::Ok);
    CHECK(g.connect(n.open, 0, n.text, 0) == pc::Connect::Ok);
    return n;
}

// The two parts as the window's catalogue has them (the window reads PATCH_PARTS; a Table's receiver lines are matched by these names).
std::vector<pc::DecoderInfo> catalogueOf(const std::string& secretKey, const std::string& openKey) {
    pc::DecoderInfo a;
    a.key = secretKey;
    a.name = "Private Pager Probe";
    a.feed = pc::PortType::Audio;
    pc::DecoderInfo b;
    b.key = openKey;
    b.name = "Open Line Probe";
    b.feed = pc::PortType::Audio;
    return {a, b};
}

// DECODER_LINES as a window hands it to a Table.
std::vector<pc::DecoderRowIn> rowsOf(testing::Session& s) {
    std::vector<pc::DecoderRowIn> out;
    for (const FoxListItem& it : listOf(s, FOXAPI_LIST_DECODER_LINES)) {
        pc::DecoderRowIn r;
        r.id = it.id;
        r.node = static_cast<pc::NodeId>(it.value[0]);
        r.part = static_cast<std::uint32_t>(it.value[2]);
        r.spaces = static_cast<int>(it.value[3]);
        r.name = it.name;
        r.text = it.detail;
        out.push_back(r);
    }
    return out;
}

// The line the open probe writes every third time, whole.
std::string longLine(const std::string& head) {
    std::string s = head;
    char word[16];
    for (int w = 0; w < 40; ++w) {
        std::snprintf(word, sizeof(word), " word%02d", w);
        s += word;
    }
    return s + " TAIL";
}

void theTable(Rig& r, testing::Session& remote, const pc::Graph& g, const Nodes& n, const std::vector<pc::DecoderInfo>& cat) {
    std::printf("T5: the Table's rows, from this PC's window and from a remote session\n");
    pc::TableFeed here, away;
    here.take(rowsOf(*r.local), g, cat, 1000, "%s (receiver)");
    away.take(rowsOf(remote), g, cat, 1000, "%s (receiver)");
    const pc::TableData* mine = here.find(n.text);
    CHECK(mine != nullptr);
    if (mine == nullptr) { return; }
    std::size_t pages = 0, longs = 0, wrong = 0;
    for (const pc::TableRow* row : mine->view()) {
        if (row->from == "Pager") {
            ++pages;
            if (row->address != "1234567" || row->function != "3" || row->message.rfind("SECRET page ", 0) != 0) { ++wrong; }
        } else if (row->message.find("word00") != std::string::npos) {
            ++longs;
            const std::string head = row->message.substr(0, row->message.find(" word00"));
            if (row->message != longLine(head)) {
                ++wrong;
                std::printf("  a long line came back as %zu characters: %.60s...\n", row->message.size(), row->message.c_str());
            }
        } else if (row->from != "Open" || row->message.rfind("OPENLINE ", 0) != 0) {
            ++wrong;
            std::printf("  an unexpected row: %s | %.60s\n", row->from.c_str(), row->message.c_str());
        }
    }
    CHECK(pages > 0u);
    CHECK(longs > 0u);
    CHECK_EQ(wrong, std::size_t{0});
    const pc::TableData* theirs = away.find(n.text);
    CHECK(theirs != nullptr);
    if (theirs != nullptr) {
        std::size_t privateRows = 0, openRows = 0;
        for (const pc::TableRow* row : theirs->view()) {
            if (row->from == "Pager" || row->message.find("SECRET") != std::string::npos || row->address == "1234567") { ++privateRows; }
            if (row->from == "Open") { ++openRows; }
        }
        CHECK_EQ(privateRows, std::size_t{0});
        CHECK(openRows > 0u);
    }
}

void theWords(const std::string& secretKey, const std::string& openKey, pc::NodeKind view) {
    std::printf("== the decoders wired into %s\n", view == pc::NodeKind::Table ? "a TABLE" : "a TEXT OUT");
    Rig r;
    r.settle(200);
    testing::Session remote(wire_a_rig::api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS, "s3cret");
    CHECK(remote.ok());
    CHECK(r.send(testing::cmd(FOXAPP_OP_SET_PATCH_PAGE_OPEN, 0.0, 1)).landed);
    pc::Graph g;
    const Nodes n = buildPatch(g, secretKey, openKey, view);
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

    if (view == pc::NodeKind::Table) { theTable(r, remote, g, n, catalogueOf(secretKey, openKey)); }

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

// T6: what each edit of a Table does to the running radio. "kept" = the same open radio, still reading, with the same DSP set.
void editedWhileRunning(const std::string& secretKey, const std::string& openKey) {
    std::printf("T6: a Table added, wired, unwired and removed while the patch runs\n");
    Rig r;
    r.settle(200);
    CHECK(r.send(testing::cmd(FOXAPP_OP_SET_PATCH_PAGE_OPEN, 0.0, 1)).landed);
    pc::Graph g;
    const Nodes n = buildPatch(g, secretKey, openKey, pc::NodeKind::Sink);   // starts with a Text out
    const auto send = [&r](const pc::Graph& graph) {
        const std::string text = pc::graphCommandText(graph);
        const testing::Outcome o = r.send(testing::cmd(FOXAPP_OP_PATCH_SET_GRAPH, 0.0, 0), &text);
        CHECK(o.landed && o.result.status == FOXAPI_OK);
    };
    send(g);
    CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 1)).landed);
    const auto blocks = [&]() -> std::uint64_t {
        pc::PatchRadio* p = Access::patchRadio(r.eng, n.radio);
        return p != nullptr ? p->blocksRead() : 0u;
    };
    CHECK(r.until([&] { return blocks() > 20u; }, 20000));
    pc::PatchRadio* const radio = Access::patchRadio(r.eng, n.radio);
    CHECK(radio != nullptr);
    if (radio == nullptr) { return; }
    r.settle(600);
    const std::uint64_t sets = radio->runner().generation();
    const auto kept = [&](const char* what, const pc::Graph& graph) {
        const std::uint64_t before = blocks();
        send(graph);
        CHECK(r.until([&] { return blocks() >= before + 8u; }, 30000));
        const bool same = Access::patchRadio(r.eng, n.radio) == radio && radio->runner().generation() == sets;
        std::printf("  | %-52s | radio %s |\n", what, same ? "kept" : "REBUILT OR REOPENED");
        CHECK(same);
    };
    const pc::NodeId table = g.addNode(pc::NodeKind::Table, "Table", pc::PortType::Text, 1240.0f, 400.0f);
    kept("add a Table with no wire", g);
    CHECK(g.connect(n.secret, 0, table, 0) == pc::Connect::Ok);
    kept("wire one decoder into it", g);
    CHECK(g.connect(n.open, 0, table, 0) == pc::Connect::Ok);
    kept("wire a second decoder into it", g);
    CHECK(g.disconnect({n.secret, 0, table, 0}));
    kept("cut one of its wires", g);
    CHECK(g.removeNode(n.text));
    kept("remove the Text out beside it", g);
    CHECK(g.removeNode(table));
    CHECK(g.connect(n.secret, 0, g.addNode(pc::NodeKind::Sink, "Text out", pc::PortType::Text, 1240.0f, 60.0f), 0) == pc::Connect::Ok);
    kept("remove the Table (a Text out takes its place)", g);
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
    theWords(secretKey, openKey, pc::NodeKind::Sink);
    theWords(secretKey, openKey, pc::NodeKind::Table);
    editedWhileRunning(secretKey, openKey);
    return check::finish("test_engine_api_patch_table");
}
