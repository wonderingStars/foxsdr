// test_plugin_setup.cpp - core/plugin_setup: what a plugin needs from the user, and whether this PC has it (docs/setup-walkthrough.md).
//
// The machine is FABRICATED: temporary folders and HAND-BUILT PE images (headers and an export table; no code), a fake environment and a fake Windows
// folder. Nothing is downloaded, loaded or run. One check reads a real Windows DLL's export names, to prove the reader on an image a real linker wrote.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "core/plugin_setup.hpp"
#include "test_check.hpp"

using namespace cascade::core::setup;
namespace fs = std::filesystem;

namespace {

// ---- hand-built images ----------------------------------------------------------------------------------------------------------------------------------------

using Bytes = std::vector<unsigned char>;
void put16(Bytes& b, std::size_t at, std::uint32_t v) {
    b[at] = static_cast<unsigned char>(v);
    b[at + 1] = static_cast<unsigned char>(v >> 8);
}
void put32(Bytes& b, std::size_t at, std::uint32_t v) {
    put16(b, at, v & 0xFFFF);
    put16(b, at + 2, v >> 16);
}

constexpr std::uint32_t kDll = 0x2022, kExe = 0x0022;

// One section at RVA 0x1000 holding an export directory and the names.
Bytes image(std::uint32_t machine, std::uint32_t characteristics, const std::vector<std::string>& exports = {}) {
    const bool wide = machine != kPe32;
    const std::size_t pe = 0x80, optSize = wide ? 240 : 224, table = pe + 24 + optSize, dataAt = 0x400;
    Bytes body(40 + exports.size() * 4, 0);
    const std::uint32_t va = 0x1000;
    put32(body, 24, static_cast<std::uint32_t>(exports.size()));
    put32(body, 32, va + 40);
    for (std::size_t i = 0; i < exports.size(); ++i) {
        put32(body, 40 + i * 4, va + static_cast<std::uint32_t>(body.size()));
        body.insert(body.end(), exports[i].begin(), exports[i].end());
        body.push_back(0);
    }
    const std::size_t rawSize = (body.size() + 0x1FF) & ~std::size_t{0x1FF};
    body.resize(rawSize, 0);
    Bytes b(dataAt, 0);
    b[0] = 'M';
    b[1] = 'Z';
    put32(b, 0x3C, static_cast<std::uint32_t>(pe));
    std::memcpy(&b[pe], "PE\0\0", 4);
    put16(b, pe + 4, machine);
    put16(b, pe + 6, 1);
    put16(b, pe + 20, static_cast<std::uint32_t>(optSize));
    put16(b, pe + 22, characteristics);
    put16(b, pe + 24, wide ? 0x20B : 0x10B);
    const std::size_t countAt = pe + 24 + (wide ? 108 : 92);
    put32(b, countAt, 16);
    if (!exports.empty()) {
        put32(b, countAt + 4, va);
        put32(b, countAt + 8, static_cast<std::uint32_t>(rawSize));
    }
    std::memcpy(&b[table], ".rdata", 6);
    put32(b, table + 8, static_cast<std::uint32_t>(rawSize));    // VirtualSize
    put32(b, table + 12, va);
    put32(b, table + 16, static_cast<std::uint32_t>(rawSize));   // SizeOfRawData
    put32(b, table + 20, static_cast<std::uint32_t>(dataAt));
    b.insert(b.end(), body.begin(), body.end());
    return b;
}

std::string S(const fs::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}
fs::path P(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

void writeFile(const fs::path& p, const Bytes& b) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}
void writeText(const fs::path& p, const std::string& t) { writeFile(p, Bytes(t.begin(), t.end())); }

struct Machine {
    fs::path root, home, module, pluginLib, system;
    std::map<std::string, std::string> vars, settings;
    std::vector<std::string> registry;
    Machine() {
        static int n = 0;
        root = fs::temp_directory_path() / ("fox_setup_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000000) + "_" + std::to_string(n++));
        home = root / "home";
        module = root / "plugins";
        pluginLib = root / "plugin-libs";
        system = root / "System32";
        for (const fs::path& d : {home / "Downloads", home / "Desktop", module, pluginLib, system, root / "local", root / "pf"}) { fs::create_directories(d); }
        vars["USERPROFILE"] = S(home);
        vars["LOCALAPPDATA"] = S(root / "local");
        vars["ProgramFiles"] = S(root / "pf");
    }
    ~Machine() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Env env() {
        Env e;
        e.getenv = [this](const char* k) {
            const auto it = vars.find(k);
            return it == vars.end() ? std::string() : it->second;
        };
        e.pythonRegistryFolders = [this] { return registry; };
        e.systemFolder = S(system);
        return e;
    }
    Context ctx() {
        Context c;
        c.moduleFolder = S(module);
        c.pluginLibFolder = S(pluginLib);
        c.setting = [this](const std::string& k) {
            const auto it = settings.find(k);
            return it == settings.end() ? std::string() : it->second;
        };
        return c;
    }
};

const Need& need(const char* guide, std::size_t i = 0) {
    const Guide* g = guideById(guide);
    if (g == nullptr || i >= g->needs.size()) {
        std::printf("FAIL no guide %s need %zu\n", guide, i);
        std::exit(1);
    }
    return g->needs[i];
}

#define CHECK_STATUS(result, want)                                                                                                            \
    do {                                                                                                                                      \
        const Result checked = (result);                                                                                                      \
        ++g_checksRun;                                                                                                                        \
        if (checked.status != (want)) {                                                                                                       \
            ++g_checksFailed;                                                                                                                 \
            std::printf("FAIL %s:%d  got %s, wanted %s: %s\n", __FILE__, __LINE__, statusWord(checked.status), statusWord(want), checked.sentence.c_str()); \
        }                                                                                                                                     \
    } while (0)

bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

// ---- the reader -------------------------------------------------------------------------------------------------------------------------------------------------

void testReader() {
    Machine m;
    const fs::path f = m.root / "r" / "a.dll";
    writeFile(f, image(kPeX64, kDll, {"alpha", "beta"}));
    const ImageInfo i = inspectImage(S(f), true);
    CHECK(i.kind == ImageKind::Library);
    CHECK(i.machine == kPeX64);
    CHECK(i.exports.size() == 2);
    CHECK(i.exports.count("beta") == 1);
    CHECK(inspectImage(S(f), false).exports.empty());
    writeFile(f, image(kPe32, kDll, {"alpha"}));
    CHECK(inspectImage(S(f), true).machine == kPe32);
    CHECK(inspectImage(S(f), true).exports.count("alpha") == 1);
    writeFile(f, image(kPeX64, kExe));
    CHECK(inspectImage(S(f), false).kind == ImageKind::Program);
    writeText(f, "<html>Download page</html>");
    CHECK(inspectImage(S(f), true).kind == ImageKind::NotAnImage);
    writeText(f, "");
    CHECK(inspectImage(S(f), true).kind == ImageKind::NotAnImage);
    Bytes cut = image(kPeX64, kDll, {"alpha"});
    cut.resize(cut.size() - 100);
    writeFile(f, cut);
    CHECK(inspectImage(S(f), true).kind == ImageKind::Truncated);
    CHECK(inspectImage(S(m.root / "nothing.dll"), true).kind == ImageKind::Missing);
    CHECK(inspectImage(S(m.root), true).kind == ImageKind::Missing);
    // An export table that points outside its section yields no names and no crash.
    Bytes wild = image(kPeX64, kDll, {"alpha"});
    put32(wild, 0x400 + 32, 0x7FFFFFF0u);
    writeFile(f, wild);
    CHECK(inspectImage(S(f), true).exports.empty());
    Bytes huge = image(kPeX64, kDll, {"alpha"});
    put32(huge, 0x400 + 24, 0xFFFFFFFFu);
    writeFile(f, huge);
    CHECK(inspectImage(S(f), true).exports.empty());
    // Random damage to the headers and the export table never throws or crashes.
    std::mt19937 rng(20261130);
    const Bytes good = image(kPeX64, kDll, {"alpha", "beta", "gamma"});
    for (int round = 0; round < 600; ++round) {
        Bytes b = good;
        for (int k = 0; k < 6; ++k) { b[rng() % b.size()] = static_cast<unsigned char>(rng()); }
        if (round % 3 == 0) { b.resize(rng() % b.size()); }
        writeFile(f, b);
        (void)inspectImage(S(f), true);
    }
    CHECK(true);
#ifdef _WIN32
    const Env real = defaultEnv();
    const ImageInfo k = inspectImage(S(P(real.systemFolder) / "kernel32.dll"), true);
    CHECK(k.kind == ImageKind::Library);
    CHECK(k.machine == kPeX64 || k.machine == kPeArm64);
    CHECK(k.exports.count("Sleep") == 1);
    CHECK(k.exports.count("GetProcAddress") == 1);
#endif
}

// ---- the table --------------------------------------------------------------------------------------------------------------------------------------------------

void testTable() {
    std::set<std::string> ids;
    int companions = 0, vc = 0, setups = 0;
    for (const Guide& g : guides()) {
        CHECK(ids.insert(g.catalogueId).second);
        CHECK(!g.title.empty());
        CHECK(!g.needs.empty());
        if (g.catalogueId.rfind("companion-", 0) == 0) { ++companions; }
        for (const Need& n : g.needs) {
            if (n.libraryId == "vc-runtime-x64") { ++vc; }
            const bool software = !isSetupOnly(n.check);
            const bool complete = !n.libraryId.empty() && !n.title.empty() && !n.why.empty() && !n.steps.empty() && !n.getNotes.empty() && !n.pluginSource.empty() &&
                                  (!software || (!n.kindLine.empty() && !n.licence.empty() && !n.publisher.empty() && !n.fileNames.empty()));
            if (!software) {
                ++setups;
                CHECK(g.needs.size() == 1);
                CHECK(n.pageUrl.empty());                                   // none of these plugins' outside pages was opened, so none is offered
                CHECK(n.check != CheckKind::Settings || !n.fields.empty());
                CHECK(!n.choosable);
                std::set<std::string> keys;
                bool somethingRequired = false;
                for (const SetupField& s : n.fields) {
                    CHECK(!s.key.empty() && !s.label.empty() && keys.insert(s.key).second);
                    // a secret is never a field of the walkthrough
                    CHECK(!has(s.key, "pass") && !has(s.key, ".key") && s.key != "key");
                    somethingRequired = somethingRequired || s.required || !s.anyOf.empty();
                    if (!s.when.empty()) {   // the tick it hangs on is a tick of this same need
                        bool found = false;
                        for (const SetupField& t : n.fields) { found = found || (t.key == s.when && t.tick); }
                        CHECK(found);
                    }
                }
                CHECK(n.check != CheckKind::Settings || somethingRequired);   // a Settings check with nothing to ask for would pass an untouched plugin
            }
            if (!complete) { std::printf("incomplete need: %s / %s\n", g.catalogueId.c_str(), n.libraryId.c_str()); }
            CHECK(complete);
            CHECK(n.pageUrl.empty() || n.pageUrl.rfind("https://", 0) == 0);
            // a direct download link is never offered: only a page
            CHECK(!has(n.pageUrl, ".exe") && !has(n.pageUrl, ".zip") && !has(n.pageUrl, ".7z") && !has(n.pageUrl, "aka.ms"));
            CHECK(!n.choosable || !n.chooseFilter.empty());
        }
    }
    CHECK(companions == 19);
    CHECK(vc == 18);
    // the survey's plugins that need setting up before their main job (docs/setup-walkthrough.md): twenty, less helper-bridge, which is not in the catalogue
    CHECK(setups == 19);
    for (const char* id : {"call-uploader", "clip-uploader", "dx-spots", "effect-chain", "event-outputs", "falcon9-legacy", "freq-counter", "metar", "operator-log", "packet-tnc", "per-tester",
                           "radio-email", "rf-measurements", "rig-link", "satellites", "sid-monitor", "station-labels", "tait-ccdi", "touchstone-viewer"}) {
        CHECK(guideById(id) != nullptr);
    }
    for (const char* id : {"dab", "drm", "dmr-monitor", "freedv-rx", "python-script", "python-script-audio", "iboc-radio", "propagation-tools", "screen-recorder"}) { CHECK(guideById(id) != nullptr); }
    for (const char* id : {"tetra-decoder", "m17-decoder", "rtty-decoder", "adsb-decoder", "helper-bridge"}) { CHECK(guideById(id) == nullptr); }

    CHECK(catalogueIdOfModule("dmr-monitor-0.9.3-abi3-win-x64.dll") == "dmr-monitor");
    CHECK(catalogueIdOfModule("C:\\x\\companion-rtl433-0.1.2-abi3-win-x64.dll") == "companion-rtl433");
    CHECK(catalogueIdOfModule("Python-Script-0.1.0-abi3-win-x64.DLL") == "python-script");
    CHECK(catalogueIdOfModule("dvmon_plugin.dll").empty());
    CHECK(catalogueIdOfModule("dmr-monitor-abi3-win-x64.dll").empty());
    CHECK(catalogueIdOfModule("dmr-monitor-0.9.3-abi3-linux-x64.so").empty());
    CHECK(catalogueIdOfModule("-1.0-abi3-win-x64.dll").empty());
    CHECK(catalogueIdOfModule("").empty());
#ifdef _WIN32
    CHECK(guideForModule("freedv-rx-0.1.1-abi3-win-x64.dll") == guideById("freedv-rx"));
#endif
    CHECK(guideForModule("adsb-decoder-1.13.0-abi3-win-x64.dll") == nullptr);
}

// ---- mbelib: every reason ---------------------------------------------------------------------------------------------------------------------------------------

const std::vector<std::string>& mbeCalls() { return need("dmr-monitor").exports; }

void testMbelibCheck() {
    const Need& n = need("dmr-monitor");
    {
        Machine m;
        const Result r = check(n, m.ctx(), m.env());
        CHECK_STATUS(r, Status::NotFound);
        CHECK(has(r.sentence, "mbelib.dll"));
        CHECK(r.lookedIn.size() == 1 && r.lookedIn.front() == S(m.module));
    }
    {
        Machine m;
        writeFile(m.module / "mbelib.dll", image(kPeX64, kDll, mbeCalls()));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        // the sentences name the PLUGIN that needs the file, never the file's own heading
        Context named = m.ctx();
        named.pluginTitle = "DMR Monitor";
        CHECK(has(check(n, named, m.env()).sentence, "what DMR Monitor needs"));
        CHECK(has(check(n, m.ctx(), m.env()).sentence, "what the plugin needs"));
        writeFile(m.module / "mbelib.dll", image(kPe32, kDll, mbeCalls()));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Wrong32Bit);
        writeFile(m.module / "mbelib.dll", image(kPeArm64, kDll, mbeCalls()));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongProcessor);
        writeText(m.module / "mbelib.dll", "<!DOCTYPE html>");
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongFile);
        writeFile(m.module / "mbelib.dll", image(kPeX64, kExe));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongFile);
        writeFile(m.module / "mbelib.dll", image(kPeX64, kDll, {mbeCalls()[0], mbeCalls()[1]}));
        const Result r = check(n, m.ctx(), m.env());
        CHECK_STATUS(r, Status::MissingFunctions);
        CHECK(has(r.sentence, "mbe_processAmbe2450Data"));
        writeFile(m.module / "mbelib.dll", image(kPeX64, kDll));   // a Windows build that exports nothing
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::MissingFunctions);
    }
    {   // the plugin takes the FIRST name there and looks no further
        Machine m;
        writeFile(m.module / "mbelib.dll", image(kPe32, kDll, mbeCalls()));
        writeFile(m.module / "mbe.dll", image(kPeX64, kDll, mbeCalls()));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Wrong32Bit);
    }
    {   // the setting names another folder: the copy in the plugin's folder is then in the wrong place
        Machine m;
        writeFile(m.module / "libmbe.dll", image(kPeX64, kDll, mbeCalls()));
        m.settings["voice.mbelib-folder"] = S(m.root / "chosen");
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongPlace);
        writeFile(m.root / "chosen" / "mbe.dll", image(kPeX64, kDll, mbeCalls()));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
    }
    {
        Machine m;
        writeFile(m.home / "Downloads" / "mbelib.dll", image(kPeX64, kDll, mbeCalls()));
        const Result r = check(n, m.ctx(), m.env());
        CHECK_STATUS(r, Status::WrongPlace);
        CHECK(has(r.sentence, "Downloads"));
        CHECK(!has(r.sentence, S(m.home)));   // the sentence names the kind of place, never the user's folder
    }
    {
        Machine m;
        writeFile(m.pluginLib / "mbelib.dll", image(kPeX64, kDll, mbeCalls()));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongPlace);
    }
}

// A chosen file is judged BEFORE anything is saved: only a pass gives a value to save.
void testMbelibChoice() {
    const Need& n = need("dmr-monitor");
    Machine m;
    std::string value = "stale";
    CHECK_STATUS(judgeChoice(n, S(m.root / "none.dll"), m.ctx(), m.env(), value), Status::NotFound);
    CHECK(value.empty());
    const fs::path d = m.root / "pick";
    writeFile(d / "mbe.dll", image(kPeX64, kDll, mbeCalls()));
    CHECK_STATUS(judgeChoice(n, S(d / "mbe.dll"), m.ctx(), m.env(), value), Status::Ready);
    CHECK(value == S(d));
    CHECK_STATUS(judgeChoice(n, "\"" + S(d) + "\"", m.ctx(), m.env(), value), Status::Ready);   // a pasted, quoted folder
    CHECK(value == S(d));
    writeFile(d / "my-mbelib.dll", image(kPeX64, kDll, mbeCalls()));
    CHECK_STATUS(judgeChoice(n, S(d / "my-mbelib.dll"), m.ctx(), m.env(), value), Status::WrongName);
    CHECK(value.empty());
    writeFile(d / "mbe.dll", image(kPe32, kDll, mbeCalls()));
    CHECK_STATUS(judgeChoice(n, S(d / "mbe.dll"), m.ctx(), m.env(), value), Status::Wrong32Bit);
    CHECK(value.empty());
    writeFile(d / "mbe.dll", image(kPeX64, kDll, {"something_else"}));
    CHECK_STATUS(judgeChoice(n, S(d / "mbe.dll"), m.ctx(), m.env(), value), Status::MissingFunctions);
    CHECK(value.empty());
    // a good file the plugin would NOT load, because a bad one with an earlier name sits beside it
    writeFile(d / "mbe.dll", image(kPeX64, kDll, mbeCalls()));
    writeFile(d / "mbelib.dll", image(kPe32, kDll, mbeCalls()));
    const Result r = judgeChoice(n, S(d / "mbe.dll"), m.ctx(), m.env(), value);
    CHECK_STATUS(r, Status::Wrong32Bit);
    CHECK(has(r.sentence, "mbelib.dll"));
    CHECK(value.empty());
    CHECK_STATUS(judgeChoice(n, S(m.module), m.ctx(), m.env(), value), Status::NotFound);
    CHECK(value.empty());
}

// ---- Codec 2: the name its own build gives is not the name the plugin looks for --------------------------------------------------------------------------------

void testCodec2() {
    const Need& n = need("freedv-rx");
    Machine m;
    const std::vector<std::string> calls = n.exports;
    CHECK(calls.size() == 16);
    writeFile(m.module / "libcodec2.dll", image(kPeX64, kDll, calls));
    const Result trap = check(n, m.ctx(), m.env());
    CHECK_STATUS(trap, Status::WrongName);
    CHECK(has(trap.sentence, "libcodec2.dll") && has(trap.sentence, "codec2.dll"));
    std::string value;
    CHECK_STATUS(judgeChoice(n, S(m.module / "libcodec2.dll"), m.ctx(), m.env(), value), Status::Ready);
    CHECK(value == S(m.module / "libcodec2.dll"));
    m.settings["freedv.library"] = value;
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
    CHECK_STATUS(judgeChoice(n, S(m.module), m.ctx(), m.env(), value), Status::Ready);   // a folder holding only libcodec2.dll: the FILE is saved
    CHECK(value == S(m.module / "libcodec2.dll"));
    // a Codec 2 without the FreeDV interface
    writeFile(m.root / "old" / "codec2.dll", image(kPeX64, kDll, {calls.begin(), calls.begin() + 5}));
    m.settings["freedv.library"] = S(m.root / "old");   // a folder (no dot in its last part)
    const Result r = check(n, m.ctx(), m.env());
    CHECK_STATUS(r, Status::MissingFunctions);
    CHECK(has(r.sentence, "freedv_open"));
}

// ---- FFmpeg's pair, and DRM's drm.cfg ---------------------------------------------------------------------------------------------------------------------------

void ffmpegPair(const fs::path& dir, std::uint32_t machine = kPeX64, const std::string& nn = "61") {
    writeFile(dir / ("avcodec-" + nn + ".dll"),
              image(machine, kDll, {"avcodec_version", "avcodec_find_decoder_by_name", "avcodec_alloc_context3", "avcodec_open2", "avcodec_free_context", "avcodec_send_packet",
                                    "avcodec_receive_frame", "av_packet_alloc", "av_packet_free", "av_packet_unref", "av_packet_from_data"}));
    writeFile(dir / ("avutil-" + nn + ".dll"), image(machine, kDll, {"av_malloc", "av_mallocz", "av_free", "av_frame_alloc", "av_frame_free", "av_opt_find", "av_opt_get_int"}));
}

void testFfmpegPair() {
    const Need& n = need("dab", 1);
    Machine m;
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotFound);   // the plugin uses them only through its setting
    const fs::path d = m.root / "ff" / "bin";
    m.settings["aac_library"] = S(d);
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotFound);
    ffmpegPair(d);
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
    fs::remove(d / "avutil-61.dll");
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongVersion);
    ffmpegPair(d, kPe32);
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Wrong32Bit);
    ffmpegPair(d);
    writeText(d / "avcodec-62.dll", "not a library");   // the plugin picks the highest number
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongFile);
    fs::remove(d / "avcodec-62.dll");
    std::string value;
    CHECK_STATUS(judgeChoice(n, S(m.root / "ff"), m.ctx(), m.env(), value), Status::Ready);   // the build's top folder: its bin folder is what is saved
    CHECK(value == S(d));
    CHECK_STATUS(judgeChoice(n, S(d / "avcodec-61.dll"), m.ctx(), m.env(), value), Status::Ready);
    CHECK(value == S(d));
}

void testDrm() {
    const Need& n = need("drm");
    Machine m;
    const fs::path cfg = m.root / "local" / "foxsdr" / "drm" / "drm.cfg";
    CHECK(drmConfigPath(m.env()) == S(cfg));
    const Result none = check(n, m.ctx(), m.env());
    CHECK_STATUS(none, Status::NotFound);
    CHECK(has(none.sentence, "run the DRM plugin once"));
    writeText(cfg, "# xhe_library C:/commented\nxhe_library\n");
    const Result blank = check(n, m.ctx(), m.env());
    CHECK_STATUS(blank, Status::NotFound);
    CHECK(has(blank.sentence, "xhe_library"));
    const fs::path d = m.root / "ff dir" / "bin";
    ffmpegPair(d);
    writeText(cfg, "robustness e\r\nxhe_libraryX nothing\r\n  xhe_library   " + S(d) + "  \r\n");
    CHECK(drmConfigLibraryFolder(S(cfg)) == S(d));
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
    // a chosen build is judged, and the person is shown the line: FoxSDR writes nothing
    std::string value = "stale";
    const Result r = judgeChoice(n, S(d / "avcodec-61.dll"), m.ctx(), m.env(), value);
    CHECK_STATUS(r, Status::Ready);
    CHECK(value.empty());
    CHECK(has(r.sentence, "xhe_library " + S(d)));
    CHECK(folderToOpen(n, m.ctx(), m.env(), r) == S(cfg.parent_path()));
}

// ---- programs ---------------------------------------------------------------------------------------------------------------------------------------------------

void testPrograms() {
    const Need& n = need("dab", 0);
    {
        Machine m;
        const Result r = check(n, m.ctx(), m.env());
        CHECK_STATUS(r, Status::NotFound);
        CHECK(r.lookedIn.size() >= 2);
        writeFile(m.root / "onpath" / "ffmpeg.exe", image(kPeX64, kExe));
        m.vars["PATH"] = S(m.root / "nowhere") + ";\"" + S(m.root / "onpath") + "\"";
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        writeFile(m.root / "onpath" / "ffmpeg.exe", image(kPe32, kExe));   // a program runs beside FoxSDR: 32-bit is fine
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        writeFile(m.root / "onpath" / "ffmpeg.exe", image(kPeX64, kDll));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongFile);
        writeText(m.root / "onpath" / "ffmpeg.exe", "<html>");
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongFile);
    }
    {   // winget unpacks a few folders deep
        Machine m;
        writeFile(m.root / "local" / "Microsoft" / "WinGet" / "Packages" / "Some.FFmpeg_1" / "ffmpeg-9-full_build" / "bin" / "ffmpeg.exe", image(kPeX64, kExe));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
    }
    {
        Machine m;
        writeFile(m.home / "Downloads" / "ffmpeg.exe", image(kPeX64, kExe));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongPlace);
        std::string value;
        CHECK_STATUS(judgeChoice(n, S(m.home / "Downloads" / "ffmpeg.exe"), m.ctx(), m.env(), value), Status::Ready);
        CHECK(value == S(m.home / "Downloads" / "ffmpeg.exe"));
        m.settings["decoder_path"] = value;
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        m.settings["decoder_path"] = S(m.home / "Downloads");   // a folder will do too
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
    }
    {   // nrsc5 IS looked for in Downloads, in a folder whose name starts nrsc5
        Machine m;
        const Need& hd = need("iboc-radio");
        writeFile(m.home / "Downloads" / "nrsc5-build" / "nrsc5.exe", image(kPeX64, kExe));
        CHECK_STATUS(check(hd, m.ctx(), m.env()), Status::Ready);
        std::string value = "stale";
        CHECK_STATUS(judgeChoice(hd, S(m.pluginLib), m.ctx(), m.env(), value), Status::NotFound);
        CHECK(value.empty());
    }
}

// ---- Python -----------------------------------------------------------------------------------------------------------------------------------------------------

void python(const fs::path& dir, int minor, std::uint32_t machine = kPeX64, bool lib = true) {
    writeFile(dir / "python3.dll", image(machine, kDll));
    writeFile(dir / ("python3" + std::to_string(minor) + ".dll"), image(machine, kDll));
    if (lib) { writeText(dir / "Lib" / "encodings" / "__init__.py", "# stand-in"); }
}

void testPython() {
    const Need& n = need("python-script");
    {
        Machine m;
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotFound);
        python(m.root / "local" / "Programs" / "Python" / "Python314", 14);
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
    }
    {
        Machine m;
        python(m.root / "reg", 12);
        m.registry = {S(m.root / "reg")};
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        m.vars["PYTHONHOME"] = "C:/x";
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Blocked);
    }
    {
        Machine m;
        const fs::path d = m.root / "p";
        std::string value = "stale";
        python(d, 9);
        CHECK_STATUS(judgeChoice(n, S(d), m.ctx(), m.env(), value), Status::WrongVersion);
        CHECK(value.empty());
        fs::remove_all(d);
        python(d, 13, kPe32);
        CHECK_STATUS(judgeChoice(n, S(d), m.ctx(), m.env(), value), Status::Wrong32Bit);
        fs::remove_all(d);
        python(d, 13, kPeX64, false);
        CHECK_STATUS(judgeChoice(n, S(d), m.ctx(), m.env(), value), Status::WrongFile);
        fs::remove_all(d);
        python(d, 13);
        writeFile(d / "python.exe", image(kPeX64, kExe));
        CHECK_STATUS(judgeChoice(n, S(d / "python.exe"), m.ctx(), m.env(), value), Status::Ready);
        CHECK(value == S(d));
        // a chosen folder is the ONLY place looked at, as in the plugin
        m.registry = {S(d)};
        m.settings["python.home"] = S(m.pluginLib);
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotFound);
    }
}

// ---- VOACAP, Windows' own files, the companions ----------------------------------------------------------------------------------------------------------------

void testVoacapWindowsCompanion() {
    {
        const Need& n = need("propagation-tools");
        Machine m;
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotFound);
        const fs::path d = m.root / "pf" / "itshfbc";
        writeFile(d / "bin_win" / "voacapw.exe", image(kPe32, kExe));   // ITS's models are 32-bit programs
        fs::create_directories(d / "run");
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongFile);
        fs::create_directories(d / "antennas");
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        std::string value;
        CHECK_STATUS(judgeChoice(n, S(d / "bin_win" / "voacapw.exe"), m.ctx(), m.env(), value), Status::Ready);
        CHECK(value == S(d / "bin_win" / "voacapw.exe"));
    }
    {
        const Need& n = need("screen-recorder");
        Machine m;
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotFound);
        writeFile(m.system / "mfplat.dll", image(kPeX64, kDll));
        const Result half = check(n, m.ctx(), m.env());
        CHECK_STATUS(half, Status::NotFound);
        CHECK(has(half.sentence, "mfreadwrite.dll"));
        writeFile(m.system / "mfreadwrite.dll", image(kPeX64, kDll));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        std::string value;
        CHECK_STATUS(judgeChoice(n, S(m.system), m.ctx(), m.env(), value), Status::Blocked);
    }
    {
        const Need& n = need("companion-rtl433");
        Machine m;
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotFound);
        writeFile(m.module / "helpers" / "rtl433-helper.exe", image(kPeX64, kExe));
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        std::string value = "stale";
        writeFile(m.root / "mine" / "other.exe", image(kPeX64, kExe));
        CHECK_STATUS(judgeChoice(n, S(m.root / "mine" / "other.exe"), m.ctx(), m.env(), value), Status::WrongName);
        CHECK(value.empty());
        writeFile(m.root / "mine" / "rtl433-helper.exe", image(kPeX64, kExe));
        CHECK_STATUS(judgeChoice(n, S(m.root / "mine" / "rtl433-helper.exe"), m.ctx(), m.env(), value), Status::Ready);
        CHECK(value == S(m.root / "mine"));
    }
}

// ---- setup that is not software ---------------------------------------------------------------------------------------------------------------------------------

void testSettingsNeeds() {
    {   // one required tick and one required text
        const Need& n = need("sid-monitor");
        Machine m;
        Result r = check(n, m.ctx(), m.env());
        CHECK_STATUS(r, Status::NotSet);
        CHECK(has(r.sentence, "\"Carriers (kHz, a name each)\"") && has(r.sentence, "\"Monitor on\""));
        CHECK(!has(r.sentence, "CSV"));   // an optional field is never asked for
        m.settings["sid.carriers"] = "24.0 Alpha";
        m.settings["sid.on"] = "0";       // a tick is on only at "1"
        r = check(n, m.ctx(), m.env());
        CHECK_STATUS(r, Status::NotSet);
        CHECK(has(r.sentence, "\"Monitor on\"") && !has(r.sentence, "Carriers"));
        m.settings["sid.on"] = "1";
        const Result ok = check(n, m.ctx(), m.env());
        CHECK_STATUS(ok, Status::Ready);
        CHECK(has(ok.sentence, "has not tested that it works"));
    }
    {   // at least one of, and fields that count only under a tick
        const Need& n = need("event-outputs");
        Machine m;
        Result r = check(n, m.ctx(), m.env());
        CHECK_STATUS(r, Status::NotSet);
        CHECK(has(r.sentence, "at least one of") && has(r.sentence, "\"PostgreSQL output\"") && has(r.sentence, "\"E-mail rule\""));
        CHECK(!has(r.sentence, "Mail server host") && !has(r.sentence, "Rule: event kind"));   // nothing under an unticked output is asked for
        m.settings["mail.on"] = "1";
        r = check(n, m.ctx(), m.env());
        CHECK_STATUS(r, Status::NotSet);
        CHECK(has(r.sentence, "\"Rule: event kind\"") && has(r.sentence, "\"Mail server host\"") && !has(r.sentence, "PostgreSQL host"));
        for (const char* k : {"mail.host", "mail.port", "mail.from", "mail.to"}) { m.settings[k] = "x"; }
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotSet);   // the rule still names nothing
        m.settings["mail.text"] = "alert";
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
    }
    {   // a named file or folder must be there
        const Need& n = need("touchstone-viewer");
        Machine m;
        m.settings["touchstone.path"] = S(m.root / "sweep.s1p");
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotFound);
        writeText(m.root / "sweep.s1p", "# Hz S RI R 50\n");
        CHECK_STATUS(check(n, m.ctx(), m.env()), Status::Ready);
        const Need& up = need("clip-uploader");
        m.settings = {{"clipupload.folder", S(m.root / "sweep.s1p")}, {"clipupload.url", "http://127.0.0.1:8080/upload"}, {"clipupload.on", "1"}};
        CHECK_STATUS(check(up, m.ctx(), m.env()), Status::NotFound);   // a file is not a folder
        m.settings["clipupload.folder"] = S(m.root);
        CHECK_STATUS(check(up, m.ctx(), m.env()), Status::Ready);
    }
    {   // what FoxSDR cannot see is said to be unchecked, never passed
        Machine m;
        for (const char* id : {"packet-tnc", "per-tester", "falcon9-legacy", "station-labels"}) {
            const Result r = check(need(id), m.ctx(), m.env());
            CHECK_STATUS(r, Status::CannotCheck);
            CHECK(!r.ready());
        }
    }
}

void testSatelliteConfig() {
    const Need& n = need("satellites");
    Machine m;
    const fs::path cfg = m.root / "local" / "foxsdr" / "satellite" / "satellite.cfg";
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotSet);
    writeText(cfg, "# Satellites\n#observer 53.6 -2.2 100\nobserver-also 1 2 3 Elsewhere\ntrack 25544\n");
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotSet);
    writeText(cfg, "observer 53.6\n");
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::WrongFile);
    writeText(cfg, "  observer   12.345678  -98.765432 100\r\n");
    const Result r = check(n, m.ctx(), m.env());
    CHECK_STATUS(r, Status::Ready);
    // THE POSITION IS NEVER REPEATED: not in the sentence, not in what was looked at
    std::string said = r.sentence + r.found;
    for (const auto& l : r.lookedIn) { said += l; }
    CHECK(!has(said, "12.345") && !has(said, "98.765"));
    CHECK(folderToOpen(n, m.ctx(), m.env(), r) == S(cfg.parent_path()));
    m.vars["FOXSDR_SAT_DIR"] = S(m.root / "other");
    CHECK_STATUS(check(n, m.ctx(), m.env()), Status::NotSet);
}

void testFolders() {
    Machine m;
    const Need& n = need("dmr-monitor");
    const Result none;
    CHECK(folderToOpen(n, m.ctx(), m.env(), none) == S(m.module));
    fs::create_directories(m.root / "chosen");
    m.settings["voice.mbelib-folder"] = S(m.root / "chosen");
    CHECK(folderToOpen(n, m.ctx(), m.env(), none) == S(m.root / "chosen"));
    m.settings["voice.mbelib-folder"] = S(m.root / "gone");
    CHECK(folderToOpen(n, m.ctx(), m.env(), none) == S(m.module));
    CHECK(folderToOpen(need("screen-recorder"), m.ctx(), m.env(), none).empty());
}

}  // namespace

int main() {
    testReader();
    testTable();
    testMbelibCheck();
    testMbelibChoice();
    testCodec2();
    testFfmpegPair();
    testDrm();
    testPrograms();
    testPython();
    testVoacapWindowsCompanion();
    testSettingsNeeds();
    testSatelliteConfig();
    testFolders();
    return testSummary("test_plugin_setup");
}
