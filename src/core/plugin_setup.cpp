// plugin_setup.cpp - see plugin_setup.hpp and docs/setup-walkthrough.md.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_setup.hpp"

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace cascade::core::setup {
namespace {

namespace fs = std::filesystem;
using cascade::core::formatText;
using cascade::i18n::tr;

// ---- paths (UTF-8 in and out) ---------------------------------------------------------------------------------------------------------------------------------

fs::path P(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::string S(const fs::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}
std::string lower(std::string s) {
    for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return s;
}
std::string trimmed(std::string s) {
    const auto junk = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"'; };
    while (!s.empty() && junk(s.back())) { s.pop_back(); }
    std::size_t a = 0;
    while (a < s.size() && junk(s[a])) { ++a; }
    return s.substr(a);
}
bool isFile(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(p, ec);
}
bool isDir(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_directory(p, ec);
}
std::string join(const std::string& dir, const std::string& name) { return dir.empty() ? std::string() : S(P(dir) / P(name)); }
std::string parentOf(const std::string& p) { return S(P(p).parent_path()); }
std::string nameOf(const std::string& p) { return S(P(p).filename()); }
bool sameFolder(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) { return false; }
    std::error_code ec;
    if (fs::equivalent(P(a), P(b), ec) && !ec) { return true; }
    return lower(S(P(a).lexically_normal())) == lower(S(P(b).lexically_normal()));
}
std::string listNames(const std::vector<std::string>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i > 0) { out += (i + 1 == names.size()) ? std::string(" ") + tr("or") + " " : std::string(", "); }
        out += names[i];
    }
    return out;
}
// The immediate sub-folders of `dir` (bounded: a Downloads folder can hold thousands).
std::vector<std::string> subFolders(const std::string& dir, std::size_t cap = 2000) {
    std::vector<std::string> out;
    std::error_code ec;
    std::size_t seen = 0;
    for (fs::directory_iterator it(P(dir), ec), end; !ec && it != end && seen < cap; it.increment(ec), ++seen) {
        std::error_code e2;
        if (it->is_directory(e2) && !e2) { out.push_back(S(it->path())); }
    }
    return out;
}

// ---- the PE reader --------------------------------------------------------------------------------------------------------------------------------------------

std::uint32_t le16(const unsigned char* p) { return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8); }
std::uint32_t le32(const unsigned char* p) { return le16(p) | (le16(p + 2) << 16); }

bool readAt(std::ifstream& f, std::uint64_t fileSize, std::uint64_t at, std::size_t n, std::vector<unsigned char>& out) {
    if (at > fileSize || n > fileSize - at) { return false; }
    out.assign(n, 0);
    f.clear();
    f.seekg(static_cast<std::streamoff>(at));
    if (n > 0) { f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(n)); }
    return static_cast<bool>(f);
}

struct Section {
    std::uint32_t va = 0, vsize = 0, rawAt = 0, rawSize = 0;
};

const Section* sectionOf(const std::vector<Section>& all, std::uint32_t rva) {
    for (const Section& s : all) {
        const std::uint32_t span = std::max(s.vsize, s.rawSize);
        if (rva >= s.va && rva - s.va < span) { return &s; }
    }
    return nullptr;
}

constexpr std::uint32_t kMaxExportNames = 100000;
constexpr std::uint32_t kMaxExportSection = 64u * 1024u * 1024u;

void readExports(std::ifstream& f, std::uint64_t fileSize, const std::vector<Section>& sections, std::uint32_t dirRva, std::set<std::string>& out) {
    const Section* s = sectionOf(sections, dirRva);
    if (s == nullptr || s->rawSize == 0 || s->rawSize > kMaxExportSection) { return; }
    std::vector<unsigned char> body;
    if (!readAt(f, fileSize, s->rawAt, s->rawSize, body)) { return; }
    // an RVA as a place in `body`, or the section's size when it is outside it
    const auto at = [&](std::uint32_t rva, std::size_t need) -> std::size_t {
        if (rva < s->va) { return body.size(); }
        const std::size_t off = rva - s->va;
        return (off < body.size() && need <= body.size() - off) ? off : body.size();
    };
    const std::size_t dir = at(dirRva, 40);
    if (dir == body.size()) { return; }
    const std::uint32_t count = le32(&body[dir + 24]);
    if (count == 0 || count > kMaxExportNames) { return; }
    const std::size_t table = at(le32(&body[dir + 32]), static_cast<std::size_t>(count) * 4u);
    if (table == body.size()) { return; }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t name = at(le32(&body[table + static_cast<std::size_t>(i) * 4u]), 1);
        if (name == body.size()) { continue; }
        std::size_t end = name;
        while (end < body.size() && end - name < 512u && body[end] != 0) { ++end; }
        out.emplace(reinterpret_cast<const char*>(&body[name]), end - name);
    }
}

ImageInfo inspectUnguarded(const std::string& utf8Path, bool wantExports) {
    ImageInfo r;
    const fs::path path = P(utf8Path);
    if (!isFile(path)) { return r; }
    std::error_code ec;
    const std::uint64_t size = static_cast<std::uint64_t>(fs::file_size(path, ec));
    std::ifstream f(path, std::ios::binary);
    if (ec || !f) {
        r.kind = ImageKind::Unreadable;
        return r;
    }
    std::vector<unsigned char> dos;
    if (size < 2 || !readAt(f, size, 0, 2, dos) || dos[0] != 'M' || dos[1] != 'Z') {
        r.kind = ImageKind::NotAnImage;
        return r;
    }
    std::vector<unsigned char> at3c;
    if (!readAt(f, size, 0x3C, 4, at3c)) {
        r.kind = ImageKind::Truncated;
        return r;
    }
    const std::uint32_t pe = le32(at3c.data());
    std::vector<unsigned char> coff;
    if (!readAt(f, size, pe, 24, coff)) {
        r.kind = ImageKind::Truncated;
        return r;
    }
    if (coff[0] != 'P' || coff[1] != 'E' || coff[2] != 0 || coff[3] != 0) {
        r.kind = ImageKind::NotAnImage;
        return r;
    }
    r.machine = le16(&coff[4]);
    const std::uint32_t nSections = le16(&coff[6]);
    const std::uint32_t optSize = le16(&coff[20]);
    const std::uint32_t characteristics = le16(&coff[22]);
    if (nSections > 96 || optSize < 2) {
        r.kind = ImageKind::NotAnImage;
        return r;
    }
    std::vector<unsigned char> opt, table;
    if (!readAt(f, size, static_cast<std::uint64_t>(pe) + 24u, optSize, opt) ||
        !readAt(f, size, static_cast<std::uint64_t>(pe) + 24u + optSize, static_cast<std::size_t>(nSections) * 40u, table)) {
        r.kind = ImageKind::Truncated;
        return r;
    }
    const std::uint32_t magic = le16(opt.data());
    if (magic != 0x10B && magic != 0x20B) {
        r.kind = ImageKind::NotAnImage;
        return r;
    }
    std::vector<Section> sections;
    for (std::uint32_t i = 0; i < nSections; ++i) {
        const unsigned char* e = &table[static_cast<std::size_t>(i) * 40u];
        Section s{le32(e + 12), le32(e + 8), le32(e + 20), le32(e + 16)};
        if (s.rawSize != 0 && static_cast<std::uint64_t>(s.rawAt) + s.rawSize > size) {
            r.kind = ImageKind::Truncated;
            return r;
        }
        sections.push_back(s);
    }
    r.kind = (characteristics & 0x2000u) != 0 ? ImageKind::Library : ImageKind::Program;
    if (wantExports && r.kind == ImageKind::Library) {
        const std::size_t countAt = magic == 0x20B ? 108 : 92;
        const std::size_t dirAt = countAt + 4;
        if (opt.size() >= dirAt + 8 && le32(&opt[countAt]) >= 1) { readExports(f, size, sections, le32(&opt[dirAt]), r.exports); }
    }
    return r;
}

// ---- judging one file -----------------------------------------------------------------------------------------------------------------------------------------

Result make(Status status, std::string sentence, std::string found = std::string(), std::vector<std::string> looked = {}) {
    Result r;
    r.status = status;
    r.sentence = std::move(sentence);
    r.found = std::move(found);
    r.lookedIn = std::move(looked);
    return r;
}

std::string brokenSentence(const ImageInfo& i, const std::string& name) {
    if (i.kind == ImageKind::Unreadable) { return formatText(tr("%s is there, but Windows would not let it be read."), name.c_str()); }
    if (i.kind == ImageKind::Truncated) { return formatText(tr("%s is cut short, probably an unfinished download. Get it again."), name.c_str()); }
    return formatText(tr("%s is not a Windows library or program. It may be a saved web page, a text file or a packed download that was not unpacked."), name.c_str());
}

std::string missingOf(const std::vector<std::string>& wanted, const std::set<std::string>& have) {
    std::string out;
    int shown = 0, missing = 0;
    for (const std::string& w : wanted) {
        if (have.count(w) != 0) { continue; }
        ++missing;
        if (shown < 3) {
            out += (out.empty() ? "" : ", ") + w;
            ++shown;
        }
    }
    if (missing > shown) { out += ", ..."; }
    return out;
}

// A library FoxSDR loads: 64-bit, a library, offering `exports`.
Result judgeLibrary(const std::string& path, const std::vector<std::string>& exports, const std::string& pluginTitle) {
    const std::string name = nameOf(path);
    const ImageInfo i = inspectImage(path, !exports.empty());
    if (i.kind == ImageKind::Missing) { return make(Status::NotFound, formatText(tr("%s is not there."), name.c_str()), path); }
    if (i.kind == ImageKind::Unreadable) { return make(Status::Unreadable, brokenSentence(i, name), path); }
    if (i.kind == ImageKind::NotAnImage || i.kind == ImageKind::Truncated) { return make(Status::WrongFile, brokenSentence(i, name), path); }
    if (i.kind == ImageKind::Program) { return make(Status::WrongFile, formatText(tr("%s is a program, not the library (DLL) that is needed."), name.c_str()), path); }
    if (i.machine == kPe32) { return make(Status::Wrong32Bit, formatText(tr("%s is a 32-bit file. FoxSDR is 64-bit and needs the 64-bit one."), name.c_str()), path); }
    if (i.machine != kPeX64) { return make(Status::WrongProcessor, formatText(tr("%s is built for another kind of processor. The 64-bit (x64) one is needed."), name.c_str()), path); }
    const std::string missing = missingOf(exports, i.exports);
    if (!missing.empty()) {
        return make(Status::MissingFunctions,
                    formatText(tr("%s does not offer %s, which %s needs. It is another library, another version, or a build that exports nothing."), name.c_str(), missing.c_str(),
                               pluginTitle.c_str()),
                    path);
    }
    return make(Status::Ready, formatText(tr("Found %s. It is a 64-bit library with what %s needs. The plugin loads it when it runs."), name.c_str(), pluginTitle.c_str()), path);
}

// A program the plugin runs beside itself: a program, 64- or 32-bit.
Result judgeProgram(const std::string& path) {
    const std::string name = nameOf(path);
    const ImageInfo i = inspectImage(path, false);
    if (i.kind == ImageKind::Missing) { return make(Status::NotFound, formatText(tr("%s is not there."), name.c_str()), path); }
    if (i.kind == ImageKind::Unreadable) { return make(Status::Unreadable, brokenSentence(i, name), path); }
    if (i.kind == ImageKind::NotAnImage || i.kind == ImageKind::Truncated) { return make(Status::WrongFile, brokenSentence(i, name), path); }
    if (i.kind == ImageKind::Library) { return make(Status::WrongFile, formatText(tr("%s is a library (DLL), not the program that is needed."), name.c_str()), path); }
    if (i.machine != kPeX64 && i.machine != kPe32) { return make(Status::WrongProcessor, formatText(tr("%s is built for another kind of processor and cannot run on this PC."), name.c_str()), path); }
    return make(Status::Ready, formatText(tr("Found the program %s. It has not been run by this check."), name.c_str()), path);
}

// The plugin as the sentences name it.
std::string pluginNameIn(const Context& ctx) { return ctx.pluginTitle.empty() ? std::string(tr("the plugin")) : ctx.pluginTitle; }

std::string settingOf(const Context& ctx, const std::string& key) {return (key.empty() || !ctx.setting) ? std::string() : trimmed(ctx.setting(key)); }
std::string envOf(const Env& env, const char* name) { return env.getenv ? env.getenv(name) : std::string(); }

struct Place {
    std::string dir;
    std::string words;   // "your Downloads folder"
};
std::vector<Place> wrongPlaces(const Context& ctx, const Env& env) {
    std::vector<Place> out;
    const std::string home = envOf(env, "USERPROFILE");
    if (!home.empty()) {
        out.push_back({join(home, "Downloads"), tr("your Downloads folder")});
        out.push_back({join(home, "Desktop"), tr("your Desktop")});
    }
    if (!ctx.pluginLibFolder.empty()) { out.push_back({ctx.pluginLibFolder, tr("the plugin-libs folder")}); }
    if (!ctx.moduleFolder.empty()) { out.push_back({ctx.moduleFolder, tr("the plugin's folder")}); }
    return out;
}

// A good copy of one of `names` somewhere the plugin does NOT look (`skip` = the folder it does).
bool findMisplaced(const std::vector<std::string>& names, const std::string& skip, const Context& ctx, const Env& env, const std::string& pluginTitle, Result& out) {
    for (const Place& p : wrongPlaces(ctx, env)) {
        if (sameFolder(p.dir, skip)) { continue; }
        for (const std::string& n : names) {
            const std::string path = join(p.dir, n);
            if (!isFile(P(path))) { continue; }
            out = make(Status::WrongPlace,
                       formatText(tr("%s is in %s, but %s does not look there. Press Choose the file and pick it, or move it."), n.c_str(), p.words.c_str(), pluginTitle.c_str()), path);
            return true;
        }
    }
    return false;
}

// ---- one library in a folder (mbelib) or at a path (Codec 2) --------------------------------------------------------------------------------------------------

Result checkLibraryFile(const Need& need, const Context& ctx, const Env& env, const std::string& pluginTitle, const std::string& settingValue) {
    std::string folder = ctx.moduleFolder;
    std::vector<std::string> names = need.fileNames;
    if (!settingValue.empty()) {
        if (need.settingTakesFile) {
            // freedv_plugin.cpp: a last part with a dot is the file, anything else the folder
            const std::string tail = nameOf(settingValue);
            if (tail.find('.') != std::string::npos) {
                folder = parentOf(settingValue);
                names = {tail};
            } else {
                folder = settingValue;
            }
        } else {
            folder = settingValue;
        }
    }
    for (const std::string& n : names) {   // the plugin takes the FIRST name that exists and looks no further
        const std::string path = join(folder, n);
        if (!isFile(P(path))) { continue; }
        Result r = judgeLibrary(path, need.exports, pluginTitle);
        r.lookedIn = {folder};
        return r;
    }
    for (const std::string& n : need.otherNames) {
        const std::string path = join(folder, n);
        if (!isFile(P(path))) { continue; }
        return make(Status::WrongName,
                    formatText(tr("%s is there, but %s looks for %s. Press Choose the file and pick it: naming the file tells the plugin to use it."), n.c_str(), pluginTitle.c_str(),
                               listNames(names).c_str()),
                    path, {folder});
    }
    std::vector<std::string> everyName = names;
    everyName.insert(everyName.end(), need.otherNames.begin(), need.otherNames.end());
    Result misplaced;
    if (findMisplaced(everyName, folder, ctx, env, pluginTitle, misplaced)) {
        misplaced.lookedIn = {folder};
        return misplaced;
    }
    if (!settingValue.empty() && !isDir(P(folder))) {
        return make(Status::NotFound, tr("The folder the plugin's setting names is not there."), std::string(), {folder});
    }
    return make(Status::NotFound, formatText(tr("Not found: there is no %s where the plugin looks."), listNames(names).c_str()), std::string(), {folder});
}

// ---- FFmpeg's two libraries -----------------------------------------------------------------------------------------------------------------------------------

// avcodec-NN.dll -> NN, -1 when the name is not of that shape (avcodec_bridge.cpp picks the highest).
int majorOf(const std::string& file, const std::string& base) {
    const std::string f = lower(file), head = base + "-";
    if (f.size() <= head.size() + 4 || f.compare(0, head.size(), head) != 0 || f.compare(f.size() - 4, 4, ".dll") != 0) { return -1; }
    int v = 0;
    for (std::size_t i = head.size(); i < f.size() - 4; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(f[i])) || v > 9999) { return -1; }
        v = v * 10 + (f[i] - '0');
    }
    return v;
}
std::string pickDll(const std::string& dir, const std::string& base) {
    std::string best;
    int bestV = -1;
    std::error_code ec;
    for (fs::directory_iterator it(P(dir), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = S(it->path().filename());
        const int v = majorOf(n, base);
        if (v > bestV) {
            bestV = v;
            best = n;
        }
    }
    return best;
}

const std::vector<std::string>& avcodecExports() {
    static const std::vector<std::string> v = {"avcodec_version",       "avcodec_find_decoder_by_name", "avcodec_alloc_context3", "avcodec_open2",   "avcodec_free_context",
                                               "avcodec_send_packet",   "avcodec_receive_frame",        "av_packet_alloc",        "av_packet_free",  "av_packet_unref",
                                               "av_packet_from_data"};
    return v;
}
const std::vector<std::string>& avutilExports() {
    static const std::vector<std::string> v = {"av_malloc", "av_mallocz", "av_free", "av_frame_alloc", "av_frame_free", "av_opt_find", "av_opt_get_int"};
    return v;
}

Result checkPairIn(const std::string& folder, const std::string& pluginTitle) {
    const std::string codec = pickDll(folder, "avcodec"), util = pickDll(folder, "avutil");
    if (codec.empty() && util.empty()) {
        return make(Status::NotFound, tr("Not found: that folder holds no avcodec-NN.dll and avutil-NN.dll. A shared FFmpeg build keeps them in its bin folder."), folder, {folder});
    }
    if (codec.empty() || util.empty()) {
        return make(Status::WrongVersion,
                    formatText(tr("Only %s is there. avcodec-NN.dll and avutil-NN.dll from the same shared build are both needed."), (codec.empty() ? util : codec).c_str()), folder, {folder});
    }
    for (int k = 0; k < 2; ++k) {
        Result r = judgeLibrary(join(folder, k == 0 ? util : codec), k == 0 ? avutilExports() : avcodecExports(), pluginTitle);
        if (!r.ready()) {
            r.lookedIn = {folder};
            return r;
        }
    }
    return make(Status::Ready,
                formatText(tr("Found %s and %s. They are 64-bit libraries with what %s needs. The plugin loads them when it runs."), codec.c_str(), util.c_str(), pluginTitle.c_str()), folder,
                {folder});
}

// ---- programs ---------------------------------------------------------------------------------------------------------------------------------------------------

std::string programIn(const std::string& dir, const std::string& exe) {
    for (const std::string& c : {join(dir, exe), join(join(dir, "bin"), exe)}) {
        if (isFile(P(c))) { return c; }
    }
    return std::string();
}

std::vector<std::string> pathFolders(const Env& env) {
    std::vector<std::string> out;
    const std::string all = envOf(env, "PATH");
    std::size_t b = 0;
    while (b <= all.size() && out.size() < 200) {
        std::size_t e = all.find(';', b);
        if (e == std::string::npos) { e = all.size(); }
        const std::string d = trimmed(all.substr(b, e - b));
        if (!d.empty()) { out.push_back(d); }
        b = e + 1;
    }
    return out;
}

// dab_extdec.cpp resolve(): where winget, Chocolatey and a hand install leave ffmpeg.
std::string findFfmpegUsual(const std::string& exe, const Env& env, std::vector<std::string>& looked) {
    const auto in = [&](const std::string& d) {
        if (d.empty()) { return std::string(); }
        looked.push_back(d);
        return programIn(d, exe);
    };
    std::string hit = in(join(envOf(env, "ProgramFiles"), "ffmpeg"));
    const std::string local = envOf(env, "LOCALAPPDATA");
    if (hit.empty() && !local.empty()) {
        const std::string packages = join(join(join(local, "Microsoft"), "WinGet"), "Packages");
        looked.push_back(packages);
        for (const std::string& pkg : subFolders(packages)) {
            if (lower(nameOf(pkg)).find("ffmpeg") == std::string::npos) { continue; }
            std::vector<std::string> level = {pkg};
            for (int depth = 0; depth <= 3 && hit.empty(); ++depth) {
                std::vector<std::string> next;
                for (const std::string& d : level) {
                    hit = programIn(d, exe);
                    if (!hit.empty()) { break; }
                    for (const std::string& s : subFolders(d, 200)) { next.push_back(s); }
                }
                level = std::move(next);
            }
            if (!hit.empty()) { break; }
        }
        if (hit.empty()) { hit = in(join(join(join(local, "Microsoft"), "WinGet"), "Links")); }
    }
    const std::string drive = envOf(env, "SystemDrive");
    if (hit.empty() && !drive.empty()) { hit = in(drive + "\\ffmpeg"); }
    if (hit.empty()) {
        const std::string choco = envOf(env, "ChocolateyInstall"), data = envOf(env, "ProgramData");
        if (!choco.empty()) {
            hit = in(join(choco, "bin"));
        } else if (!data.empty()) {
            hit = in(join(join(data, "chocolatey"), "bin"));
        }
    }
    return hit;
}

// iboc_bridge.cpp: where a person leaves a program they have just built or installed.
std::string findNrsc5Usual(const std::string& exe, const Env& env, std::vector<std::string>& looked) {
    const auto in = [&](const std::string& d, bool scan) {
        if (d.empty()) { return std::string(); }
        looked.push_back(d);
        std::string hit = programIn(d, exe);
        if (hit.empty() && scan) {
            for (const std::string& s : subFolders(d)) {
                if (lower(nameOf(s)).compare(0, 5, "nrsc5") != 0) { continue; }
                hit = programIn(s, exe);
                if (!hit.empty()) { break; }
            }
        }
        return hit;
    };
    const std::string home = envOf(env, "USERPROFILE"), local = envOf(env, "LOCALAPPDATA");
    std::string hit = in(join(home, "Downloads"), true);
    if (hit.empty()) { hit = in(join(home, "Desktop"), true); }
    if (hit.empty()) { hit = in(join(envOf(env, "ProgramFiles"), "nrsc5"), false); }
    if (hit.empty() && !local.empty()) { hit = in(join(join(local, "Programs"), "nrsc5"), false); }
    return hit;
}

Result checkProgram(const Need& need, const Context& ctx, const Env& env, const std::string& pluginTitle, const std::string& settingValue) {
    const std::string exe = need.fileNames.empty() ? std::string() : need.fileNames.front();
    std::vector<std::string> looked;
    std::string settingProblem;
    if (!settingValue.empty()) {
        std::string path = isDir(P(settingValue)) ? programIn(settingValue, exe) : (isFile(P(settingValue)) ? settingValue : std::string());
        looked.push_back(settingValue);
        if (!path.empty()) {
            Result r = judgeProgram(path);
            if (r.ready()) {
                r.lookedIn = looked;
                return r;
            }
            settingProblem = r.sentence;   // the plugin goes on to the other places when the setting's file will not do
        }
    }
    std::string hit;
    for (const std::string& d : pathFolders(env)) {
        const std::string c = join(d, exe);
        if (isFile(P(c))) {
            hit = c;
            break;
        }
    }
    looked.push_back(tr("the folders on the PATH"));
    if (hit.empty()) {
        if (need.libraryId == "ffmpeg") {
            hit = findFfmpegUsual(exe, env, looked);
        } else if (need.libraryId == "nrsc5") {
            hit = findNrsc5Usual(exe, env, looked);
        }
    }
    if (!hit.empty()) {
        Result r = judgeProgram(hit);
        r.lookedIn = looked;
        return r;
    }
    if (!settingProblem.empty()) { return make(Status::WrongFile, settingProblem, settingValue, looked); }
    Result misplaced;
    if (findMisplaced({exe}, std::string(), ctx, env, pluginTitle, misplaced)) {
        misplaced.lookedIn = looked;
        return misplaced;
    }
    if (!settingValue.empty()) { return make(Status::NotFound, formatText(tr("Not found: the plugin's setting names a place with no %s in it, and it is nowhere else the plugin looks."), exe.c_str()), std::string(), looked); }
    return make(Status::NotFound, formatText(tr("Not found: there is no %s where the plugin looks."), exe.c_str()), std::string(), looked);
}

// ---- Python (pyscript_python.cpp) -------------------------------------------------------------------------------------------------------------------------------

constexpr int kPythonMinMinor = 10, kPythonMaxMinor = 30;

Result judgePythonFolder(const std::string& dir) {
    if (!isFile(P(join(dir, "python3.dll")))) { return make(Status::NotFound, tr("That folder holds no Python (there is no python3.dll in it)."), dir); }
    for (int minor = kPythonMaxMinor; minor >= kPythonMinMinor; --minor) {
        const std::string tag = "python3" + std::to_string(minor);
        const std::string dll = join(dir, tag + ".dll");
        if (!isFile(P(dll))) { continue; }
        if (!isFile(P(join(join(join(dir, "Lib"), "encodings"), "__init__.py"))) && !isFile(P(join(dir, tag + ".zip")))) {
            return make(Status::WrongFile, formatText(tr("Python 3.%d is there without its standard library. Install it again with the installer."), minor), dir);
        }
        const ImageInfo i = inspectImage(dll, false);
        if (i.kind != ImageKind::Library) { return make(Status::WrongFile, brokenSentence(i, tag + ".dll"), dir); }
        if (i.machine == kPe32) { return make(Status::Wrong32Bit, formatText(tr("Python 3.%d there is 32-bit. The 64-bit one is needed."), minor), dir); }
        if (i.machine != kPeX64) { return make(Status::WrongProcessor, formatText(tr("Python 3.%d there is built for another kind of processor. The 64-bit (x64) one is needed."), minor), dir); }
        return make(Status::Ready, formatText(tr("Found Python 3.%d, 64-bit."), minor), dir);
    }
    for (int minor = kPythonMinMinor - 1; minor >= 0; --minor) {
        if (isFile(P(join(dir, "python3" + std::to_string(minor) + ".dll")))) {
            return make(Status::WrongVersion, formatText(tr("That is Python 3.%d. Python 3.10 or newer is needed."), minor), dir);
        }
    }
    return make(Status::WrongVersion, tr("That folder has no Python 3.10 or newer in it."), dir);
}

Result checkPython(const Context& ctx, const Env& env, const std::string& settingValue) {
    (void)ctx;
    if (!envOf(env, "PYTHONHOME").empty()) {
        return make(Status::Blocked, tr("The PYTHONHOME environment variable is set, so the node does not start Python. Remove PYTHONHOME and restart FoxSDR."));
    }
    if (!settingValue.empty()) {   // only the chosen folder is looked at
        Result r = judgePythonFolder(settingValue);
        r.lookedIn = {settingValue};
        return r;
    }
    std::vector<std::string> dirs = env.pythonRegistryFolders ? env.pythonRegistryFolders() : std::vector<std::string>();
    const std::string local = envOf(env, "LOCALAPPDATA"), program = envOf(env, "ProgramFiles");
    for (int minor = kPythonMaxMinor; minor >= kPythonMinMinor; --minor) {
        const std::string v = "Python3" + std::to_string(minor);
        if (!local.empty()) { dirs.push_back(join(join(join(local, "Programs"), "Python"), v)); }
        if (!program.empty()) { dirs.push_back(join(program, v)); }
    }
    std::vector<std::string> looked;
    Result firstBad;
    bool haveBad = false;
    for (const std::string& d : dirs) {
        if (!isDir(P(d))) { continue; }
        looked.push_back(d);
        Result r = judgePythonFolder(d);
        if (r.ready()) {
            r.lookedIn = looked;
            return r;
        }
        if (!haveBad && r.status != Status::NotFound) {
            firstBad = r;
            haveBad = true;
        }
    }
    if (haveBad) {
        firstBad.lookedIn = looked;
        return firstBad;
    }
    return make(Status::NotFound, tr("Not found: no Python is installed where the node looks (the registry and the usual install folders)."), std::string(), looked);
}

// ---- VOACAP (prop_voacap_ext.cpp) -------------------------------------------------------------------------------------------------------------------------------

Result judgeVoacapFolder(const std::string& dir) {
    if (!isDir(P(dir))) { return make(Status::NotFound, tr("That folder is not there."), dir); }
    if (!isDir(P(join(dir, "run"))) || !isDir(P(join(dir, "antennas")))) { return make(Status::WrongFile, tr("That folder is not a whole itshfbc folder: it needs its run and antennas folders."), dir); }
    const std::string exe = join(join(dir, "bin_win"), "voacapw.exe");
    if (!isFile(P(exe))) { return make(Status::NotFound, tr("That itshfbc folder has no bin_win\\voacapw.exe."), dir); }
    Result r = judgeProgram(exe);
    r.found = dir;
    return r;
}
// A chosen or configured voacapw.exe, or the itshfbc folder itself.
Result judgeVoacapChoice(const std::string& chosen) {
    if (isFile(P(chosen))) {
        std::string dir = parentOf(chosen);
        if (lower(nameOf(dir)) == "bin_win") { dir = parentOf(dir); }
        return judgeVoacapFolder(dir);
    }
    return judgeVoacapFolder(chosen);
}

Result checkVoacap(const Env& env, const std::string& settingValue) {
    std::vector<std::string> looked;
    if (!settingValue.empty()) {
        looked.push_back(settingValue);
        Result r = judgeVoacapChoice(settingValue);
        if (r.ready()) {
            r.lookedIn = looked;
            return r;
        }
    }
    std::vector<std::string> dirs;
    for (const char* v : {"ProgramFiles", "ProgramFiles(x86)"}) {
        if (!envOf(env, v).empty()) { dirs.push_back(join(envOf(env, v), "itshfbc")); }
    }
    if (!envOf(env, "SystemDrive").empty()) { dirs.push_back(envOf(env, "SystemDrive") + "\\itshfbc"); }
    if (!envOf(env, "LOCALAPPDATA").empty()) { dirs.push_back(join(join(join(envOf(env, "LOCALAPPDATA"), "foxsdr"), "propagation"), "itshfbc")); }
    for (const std::string& d : pathFolders(env)) {
        if (isFile(P(join(d, "voacapw.exe")))) { dirs.push_back(lower(nameOf(d)) == "bin_win" ? parentOf(d) : d); }
    }
    Result firstBad;
    bool haveBad = false;
    for (const std::string& d : dirs) {
        looked.push_back(d);
        Result r = judgeVoacapFolder(d);
        if (r.ready()) {
            r.lookedIn = looked;
            return r;
        }
        if (!haveBad && isDir(P(d))) {
            firstBad = r;
            haveBad = true;
        }
    }
    if (haveBad) {
        firstBad.lookedIn = looked;
        return firstBad;
    }
    return make(Status::NotFound, tr("Not found: no installed VOACAP (an itshfbc folder) was found."), std::string(), looked);
}

// ---- files of Windows, and the companion program ----------------------------------------------------------------------------------------------------------------

Result checkWindowsFiles(const Need& need, const Env& env) {
    for (const std::string& n : need.fileNames) {
        const std::string path = join(env.systemFolder, n);
        const ImageInfo i = inspectImage(path, false);
        if (i.kind == ImageKind::Missing) { return make(Status::NotFound, formatText(tr("Not found: Windows has no %s on this PC."), n.c_str()), std::string(), {env.systemFolder}); }
        if (i.kind != ImageKind::Library) { return make(Status::WrongFile, brokenSentence(i, n), path, {env.systemFolder}); }
        if (i.machine == kPe32) { return make(Status::Wrong32Bit, formatText(tr("%s is a 32-bit file. FoxSDR is 64-bit and needs the 64-bit one."), n.c_str()), path, {env.systemFolder}); }
    }
    return make(Status::Ready, tr("The files are in Windows. They have not been loaded by this check."), env.systemFolder, {env.systemFolder});
}

Result checkCompanion(const Need& need, const Context& ctx, const Env& env, const std::string& pluginTitle, const std::string& settingValue) {
    const std::string exe = need.fileNames.empty() ? std::string() : need.fileNames.front();
    std::vector<std::string> dirs;
    for (const std::string& d : {settingValue, ctx.moduleFolder, join(ctx.moduleFolder, "helpers")}) {
        if (!d.empty()) { dirs.push_back(d); }
    }
    for (const std::string& d : dirs) {
        const std::string path = join(d, exe);
        if (!isFile(P(path))) { continue; }
        Result r = judgeProgram(path);
        r.lookedIn = dirs;
        return r;
    }
    Result misplaced;
    if (findMisplaced({exe}, ctx.moduleFolder, ctx, env, pluginTitle, misplaced)) {
        misplaced.lookedIn = dirs;
        return misplaced;
    }
    return make(Status::NotFound, formatText(tr("Not found: the companion program %s is not installed."), exe.c_str()), std::string(), dirs);
}

// ---- setup that is not software -----------------------------------------------------------------------------------------------------------------------------------

Result checkSettings(const Need& need, const Context& ctx) {
    const auto value = [&](const std::string& key) { return settingOf(ctx, key); };
    const auto counts = [&](const SetupField& f) { return f.when.empty() || value(f.when) == "1"; };
    const auto filled = [&](const SetupField& f) {
        const std::string v = value(f.key);
        return f.tick ? v == "1" : !v.empty();
    };
    const auto quoted = [](const std::string& label) { return "\"" + label + "\""; };
    // every group of "at least one of these" first: with none of them filled, the single fields that hang on one of them do not count yet
    std::vector<std::string> problems;
    std::vector<std::string> done;
    for (const SetupField& f : need.fields) {
        if (f.anyOf.empty() || !counts(f) || std::find(done.begin(), done.end(), f.anyOf) != done.end()) { continue; }
        done.push_back(f.anyOf);
        std::string names;
        bool any = false;
        for (const SetupField& g : need.fields) {
            if (g.anyOf != f.anyOf || !counts(g)) { continue; }
            any = any || filled(g);
            names += (names.empty() ? "" : ", ") + quoted(g.label);
        }
        if (!any) { problems.push_back(formatText(tr("Fill in or turn on at least one of: %s."), names.c_str())); }
    }
    std::string missing;
    for (const SetupField& f : need.fields) {
        if (!f.required || !counts(f) || filled(f)) { continue; }
        missing += (missing.empty() ? "" : ", ") + quoted(f.label);
    }
    if (!missing.empty()) { problems.push_back(formatText(tr("Still to fill in or turn on: %s."), missing.c_str())); }
    if (!problems.empty()) {
        std::string all;
        for (const std::string& p : problems) { all += (all.empty() ? "" : " ") + p; }
        return make(Status::NotSet, all);
    }
    for (const SetupField& f : need.fields) {
        if (f.mustExist == 0 || !counts(f) || !filled(f)) { continue; }
        const std::string v = value(f.key);
        if (f.mustExist == 1 && !isFile(P(v))) { return make(Status::NotFound, formatText(tr("The file named in %s is not there."), quoted(f.label).c_str()), v); }
        if (f.mustExist == 2 && !isDir(P(v))) { return make(Status::NotFound, formatText(tr("The folder named in %s is not there."), quoted(f.label).c_str()), v); }
    }
    return make(Status::Ready, tr("What the plugin needs is filled in. FoxSDR has not tested that it works: the plugin's own panel says what it is doing."));
}

std::string satelliteConfigPath(const Env& env) {
    const std::string over = envOf(env, "FOXSDR_SAT_DIR");
    if (!over.empty()) { return join(over, "satellite.cfg"); }
    const std::string local = envOf(env, "LOCALAPPDATA");
    return local.empty() ? std::string() : join(join(join(local, "foxsdr"), "satellite"), "satellite.cfg");
}

// "observer <lat> <lon> <alt>" on a line that is not commented out. THE VALUES ARE A POSITION: they are never put in a sentence, a Result or a log.
Result checkSatelliteConfig(const Env& env) {
    const std::string path = satelliteConfigPath(env);
    if (!isFile(P(path))) { return make(Status::NotSet, tr("There is no satellite.cfg: start the Satellites plugin once and it writes one."), std::string(), {path}); }
    std::ifstream f(P(path));
    std::string line;
    int lines = 0;
    while (f && lines++ < 5000 && std::getline(f, line)) {
        const std::string l = trimmed(line);
        if (l.size() < 10 || l.compare(0, 8, "observer") != 0 || (l[8] != ' ' && l[8] != '\t')) { continue; }
        const char* p = l.c_str() + 9;
        int numbers = 0;
        for (int i = 0; i < 3; ++i) {
            char* end = nullptr;
            (void)std::strtod(p, &end);
            if (end == p) { break; }
            ++numbers;
            p = end;
        }
        if (numbers == 3) { return make(Status::Ready, tr("satellite.cfg has an observer line. The plugin reads it when it is stopped and started."), path, {path}); }
        return make(Status::WrongFile, tr("The observer line in satellite.cfg needs three numbers: latitude, longitude and altitude in metres."), path, {path});
    }
    return make(Status::NotSet, tr("satellite.cfg has no observer line of your own (the example line starts with # and is ignored)."), path, {path});
}

// ---- the table ----------------------------------------------------------------------------------------------------------------------------------------------

const char* const kFfmpegPage = "https://ffmpeg.org/download.html";
const char* const kVcPage = "https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist";

Need ffmpegShared() {
    Need n;
    n.libraryId = "ffmpeg-shared";
    n.title = FOX_TR_NOOP("FFmpeg libraries (a shared build)");
    n.check = CheckKind::FfmpegPair;
    n.fileNames = {"avcodec-NN.dll", "avutil-NN.dll"};
    n.kindLine = FOX_TR_NOOP("Two 64-bit libraries (DLLs) from the same shared build. NN is a version number.");
    n.licence = FOX_TR_NOOP("FFmpeg is free software and each build carries its own licence. The gyan.dev builds are GPL version 3.");
    n.publisher = "FFmpeg";
    n.pageUrl = kFfmpegPage;
    n.getNotes = {FOX_TR_NOOP("The FFmpeg project publishes source code only. Its download page links Windows builds made by others (gyan.dev and BtbN)."),
                  FOX_TR_NOOP("Take a 64-bit SHARED build. On gyan.dev it is called release full shared.")};
    n.chooseFilter.clear();
    n.choosable = true;
    return n;
}

Need vcRuntime() {
    Need n;
    n.libraryId = "vc-runtime-x64";
    n.title = FOX_TR_NOOP("Microsoft Visual C++ runtime, 64-bit");
    n.check = CheckKind::WindowsFiles;
    n.fileNames = {"vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll"};
    n.why = FOX_TR_NOOP("The companion program is built with it and cannot start without it.");
    n.kindLine = FOX_TR_NOOP("Files that Microsoft's installer puts into Windows.");
    n.licence = FOX_TR_NOOP("Microsoft's own terms.");
    n.publisher = "Microsoft";
    n.pageUrl = kVcPage;
    n.getNotes = {FOX_TR_NOOP("Microsoft's page lists the latest supported downloads. Take the X64 one.")};
    n.steps = {FOX_TR_NOOP("On Microsoft's page, take the X64 file."), FOX_TR_NOOP("Run it and follow Microsoft's installer."), FOX_TR_NOOP("Stop and start the decoder, then press Check again.")};
    n.pluginSource = "src/helper_host/helper_bridge.cpp:1806";
    return n;
}

struct Companion {
    const char* id;
    const char* title;
    const char* exe;
};
// src/helper_host/helper_table.cpp kRows (the ids of CMakeLists.txt FOXSDR_COMPANION_IDS)
constexpr Companion kCompanions[] = {
    {"multimon", "Pager and tone decoders (multimon-ng)", "multimon-helper.exe"},
    {"hfmodes", "HF telegraphy decoders (OnAir)", "hfmodes.exe"},
    {"trunkfmt", "Radio signalling decoders (sdrtrunk ports)", "trunkfmt.exe"},
    {"atn", "Aircraft data link upper layers (dumpvdl2)", "atn.exe"},
    {"rtl433", "Short-range radio devices (rtl_433)", "rtl433-helper.exe"},
    {"packet", "Packet radio (Dire Wolf)", "packet-helper.exe"},
    {"js8", "JS8 (JS8Call)", "js8-helper.exe"},
    {"tetrapol", "TETRAPOL control channel", "tetrapol-helper.exe"},
    {"stdc", "Inmarsat-C (STD-C)", "stdc-helper.exe"},
    {"sondes", "Radiosondes (weather balloons)", "sondes.exe"},
    {"dvframes", "Digital voice frames (DSD-FME)", "dvframes.exe"},
    {"trunkctl", "Trunking control channels (SmartNet, EDACS)", "trunkctl.exe"},
    {"weakmodes", "WSJT-X weak-signal modes (FT2, MSK144, JT9)", "weakmodes-helper.exe"},
    {"weakmodes2", "WSJT-X weak-signal modes (FST4, FST4W, Q65)", "weakmodes2-helper.exe"},
    {"fldigimodes", "Olivia, Contestia, MFSK, MT63 and THOR (fldigi)", "fldigimodes.exe"},
    {"hfdl", "HFDL aircraft data link (dumphfdl)", "hfdl.exe"},
    {"hamdrm", "HamDRM digital pictures (QSSTV)", "hamdrm.exe"},
    {"msumrcal", "Meteor MSU-MR infrared calibration (SatDump)", "msumrcal.exe"},
    {"mdc", "MDC-1200 and Fleetsync I", "mdc-helper.exe"},
};

#include "core/plugin_setup_guides.inc"

std::vector<Guide> buildGuides() {
    std::vector<Guide> all;

    // ---- DAB ----
    {
        Need program;
        program.libraryId = "ffmpeg";
        program.title = FOX_TR_NOOP("ffmpeg (DAB+ sound)");
        program.check = CheckKind::Program;
        program.fileNames = {"ffmpeg.exe"};
        program.why = FOX_TR_NOOP("DAB+ stations play. The plugin contains no AAC decoder of its own.");
        program.without = FOX_TR_NOOP("DAB stations (MPEG Layer II) play without it.");
        program.kindLine = FOX_TR_NOOP("A program that runs beside FoxSDR.");
        program.licence = FOX_TR_NOOP("FFmpeg is free software and each build carries its own licence. The gyan.dev builds are GPL version 3.");
        program.publisher = "FFmpeg";
        program.pageUrl = kFfmpegPage;
        program.getNotes = {FOX_TR_NOOP("The FFmpeg project publishes source code only. Its download page links Windows builds made by others (gyan.dev and BtbN).")};
        program.steps = {FOX_TR_NOOP("On the download page, take one of the Windows builds linked there."),
                         FOX_TR_NOOP("Unpack it into a folder of your own."),
                         FOX_TR_NOOP("Press Choose the file and pick ffmpeg.exe in the build's bin folder. Nothing is copied: the plugin is told where it is."),
                         FOX_TR_NOOP("Press Check again.")};
        program.settingKey = "decoder_path";
        program.settingTakesFile = true;
        program.choosable = true;
        program.chooseFilter = "*.exe";
        program.loadedByFoxSdr = false;
        program.pluginSource = "src/dab/dab_extdec.cpp:433";

        Need libs = ffmpegShared();
        libs.optional = true;
        libs.why = FOX_TR_NOOP("DAB+ sound is decoded inside the plugin instead of by running ffmpeg.exe.");
        libs.without = FOX_TR_NOOP("The ffmpeg program above does the same job. These are not needed as well.");
        libs.steps = {FOX_TR_NOOP("Download a 64-bit shared FFmpeg build and unpack it."),
                      FOX_TR_NOOP("Press Choose the file and pick avcodec-NN.dll in the build's bin folder. The plugin is told that folder."),
                      FOX_TR_NOOP("Press Check again.")};
        libs.settingKey = "aac_library";
        libs.chooseFilter = "*.dll";
        libs.pluginSource = "src/dab/dab_plugin.cpp:1456";
        all.push_back({"dab", "DAB", {program, libs}});
    }

    // ---- DRM ----
    {
        Need libs = ffmpegShared();
        libs.check = CheckKind::DrmFfmpegPair;
        libs.optional = true;
        libs.why = FOX_TR_NOOP("The sound of xHE-AAC broadcasts plays.");
        libs.without = FOX_TR_NOOP("It is needed only for xHE-AAC sound.");
        libs.steps = {FOX_TR_NOOP("Download a 64-bit shared FFmpeg build and unpack it."),
                      FOX_TR_NOOP("Press Choose the file and pick avcodec-NN.dll in the build's bin folder. FoxSDR shows the line to write; it does not edit the plugin's file."),
                      FOX_TR_NOOP("Press Open that folder, open drm.cfg in Notepad, add that line and save."),
                      FOX_TR_NOOP("Press Check again.")};
        libs.chooseFilter = "*.dll";
        libs.pluginSource = "src/drm/drm_config.cpp:153";
        all.push_back({"drm", "DRM", {libs}});
    }

    // ---- DMR: mbelib ----
    {
        Need n;
        n.libraryId = "mbelib";
        n.title = FOX_TR_NOOP("mbelib (DMR voice)");
        n.optional = true;
        n.check = CheckKind::LibraryFile;
        n.fileNames = {"mbelib.dll", "libmbe.dll", "mbe.dll"};
        n.exports = {"mbe_initMbeParms", "mbe_processAmbe3600x2450Frame", "mbe_processAmbe2450Data"};
        n.why = FOX_TR_NOOP("DMR voice plays, for calls that are known to be unencrypted only.");
        n.without = FOX_TR_NOOP("Data is decoded without it. DMR voice then sounds like noise: it is the raw radio signal.");
        n.kindLine = FOX_TR_NOOP("A 64-bit library (DLL).");
        n.licence = FOX_TR_NOOP("ISC (the project's COPYRIGHT file).");
        n.caution = FOX_TR_NOOP("The project's own page carries a patent notice: programs built from it may be covered by patents. Check what applies where you are.");
        n.publisher = "szechyjs/mbelib (GitHub)";
        n.pageUrl = "https://github.com/szechyjs/mbelib";
        n.getNotes = {FOX_TR_NOOP("The project publishes source code only. Its page offers no ready-made Windows file."),
                      FOX_TR_NOOP("You build it yourself as a 64-bit DLL, with developer tools (CMake and a C compiler). Its page gives Linux steps only."),
                      FOX_TR_NOOP("A Windows build has to export its functions: give CMake -DCMAKE_WINDOWS_EXPORT_ALL_SYMBOLS=ON. FoxSDR has not tried this build.")};
        n.steps = {FOX_TR_NOOP("Build mbelib as a 64-bit DLL."),
                   FOX_TR_NOOP("Press Choose the file and pick the DLL where it is, or press Open that folder and copy it in."),
                   FOX_TR_NOOP("Turn on the plugin's voice tick with the key below. The plugin looks again when the tick or the folder changes."),
                   FOX_TR_NOOP("Press Check again.")};
        n.settingKey = "voice.mbelib-folder";
        n.choosable = true;
        n.chooseFilter = "*.dll";
        n.enableKey = "voice.halfrate";
        n.enableLabel = "Half-rate voice (your mbelib)";
        n.pluginSource = "src/dvmon/dvmon_plugin.cpp:425, src/mbe_voice/mbelib_bridge.cpp:143";
        all.push_back({"dmr-monitor", "DMR Monitor", {n}});
    }

    // ---- FreeDV: Codec 2 ----
    {
        Need n;
        n.libraryId = "codec2";
        n.title = FOX_TR_NOOP("Codec 2 (FreeDV voice)");
        n.check = CheckKind::LibraryFile;
        n.fileNames = {"codec2.dll"};
        n.otherNames = {"libcodec2.dll"};
        n.exports = {"codec2_create",      "codec2_destroy",     "codec2_decode",
                     "codec2_samples_per_frame", "codec2_bits_per_frame", "freedv_open",
                     "freedv_close",       "freedv_nin",         "freedv_rx",
                     "freedv_get_n_max_modem_samples", "freedv_get_n_max_speech_samples", "freedv_get_modem_sample_rate",
                     "freedv_get_speech_sample_rate", "freedv_get_sync", "freedv_get_modem_stats",
                     "freedv_set_callback_txt"};
        n.why = FOX_TR_NOOP("FreeDV digital voice is received and played. The plugin does nothing without it.");
        n.kindLine = FOX_TR_NOOP("A 64-bit library (DLL) that includes FreeDV.");
        n.licence = FOX_TR_NOOP("LGPL 2.1 (the project's COPYING file).");
        n.publisher = "drowe67/codec2 (GitHub)";
        n.pageUrl = "https://github.com/drowe67/codec2";
        n.getNotes = {FOX_TR_NOOP("The project publishes source code only. Its page offers no ready-made Windows file."),
                      FOX_TR_NOOP("Its README builds a Windows DLL with MinGW and gives the commands for Ubuntu Linux. That build is called libcodec2.dll.")};
        n.steps = {FOX_TR_NOOP("Build Codec 2 as a 64-bit Windows DLL, as the project's README describes."),
                   FOX_TR_NOOP("Press Choose the file and pick the DLL. It may be called libcodec2.dll: naming the file tells the plugin to use it."),
                   FOX_TR_NOOP("Or press Open that folder and copy it in under the name codec2.dll."),
                   FOX_TR_NOOP("Stop and start FreeDV so that it loads the library, then press Check again.")};
        n.settingKey = "freedv.library";
        n.settingTakesFile = true;
        n.choosable = true;
        n.chooseFilter = "*.dll";
        n.pluginSource = "src/freedv/freedv_plugin.cpp:457, src/mbe_voice/codec2_bridge.cpp:243";
        all.push_back({"freedv-rx", "FreeDV", {n}});
    }

    // ---- Python Script (two modules) ----
    {
        Need n;
        n.libraryId = "python";
        n.title = FOX_TR_NOOP("Python 3.10 or newer, 64-bit");
        n.check = CheckKind::PythonInstall;
        n.fileNames = {"python3.dll"};
        n.why = FOX_TR_NOOP("Your Python scripts run in the node.");
        n.kindLine = FOX_TR_NOOP("Python installed on this PC: version 3.10 or newer, 64-bit.");
        n.licence = FOX_TR_NOOP("Python carries its own licence.");
        n.publisher = "Python Software Foundation";
        n.pageUrl = "https://www.python.org/downloads/windows/";
        n.getNotes = {FOX_TR_NOOP("The page offers Windows installer (64-bit) and the Python install manager."),
                      FOX_TR_NOOP("FoxSDR has not checked that this node finds a Python put there by the install manager. The 64-bit installer puts it where the node looks.")};
        n.steps = {FOX_TR_NOOP("On the download page, take Windows installer (64-bit)."),
                   FOX_TR_NOOP("Run it and follow Python's installer."),
                   FOX_TR_NOOP("Press Check again. If your Python is in another folder, press Choose the file and pick python.exe in it."),
                   FOX_TR_NOOP("If the node had already started another Python, restart FoxSDR.")};
        n.settingKey = "python.home";
        n.choosable = true;
        n.chooseFilter = "*.exe";
        n.pluginSource = "src/pyscript/pyscript_python.cpp:116";
        all.push_back({"python-script", "Python Script", {n}});
        all.push_back({"python-script-audio", "Python Script (audio)", {n}});
    }

    // ---- HD Radio: nrsc5 ----
    {
        Need n;
        n.libraryId = "nrsc5";
        n.title = FOX_TR_NOOP("nrsc5 (HD Radio sound)");
        n.check = CheckKind::Program;
        n.fileNames = {"nrsc5.exe"};
        n.why = FOX_TR_NOOP("HD Radio digital sound plays.");
        n.kindLine = FOX_TR_NOOP("A program that runs beside FoxSDR.");
        n.licence = FOX_TR_NOOP("GNU GPL version 3 or later (the project's LICENSE file). It stays a separate program.");
        n.publisher = "theori-io/nrsc5 (GitHub)";
        n.pageUrl = "https://github.com/theori-io/nrsc5";
        n.getNotes = {FOX_TR_NOOP("The project publishes source code only. Its page offers no ready-made Windows program."),
                      FOX_TR_NOOP("Its README builds one with MSYS2. nrsc5.exe needs the DLL files it was built with beside it.")};
        n.steps = {FOX_TR_NOOP("Build nrsc5 as the project's README describes."),
                   FOX_TR_NOOP("Keep nrsc5.exe and the DLL files it needs in one folder."),
                   FOX_TR_NOOP("Press Choose the file and pick nrsc5.exe."),
                   FOX_TR_NOOP("Press Check again.")};
        n.settingKey = "nrsc5_path";
        n.settingTakesFile = true;
        n.choosable = true;
        n.chooseFilter = "*.exe";
        n.loadedByFoxSdr = false;
        n.pluginSource = "src/iboc/iboc_bridge.cpp:113";
        all.push_back({"iboc-radio", "HD Radio", {n}});
    }

    // ---- Propagation tools: VOACAP ----
    {
        Need n;
        n.libraryId = "voacap";
        n.title = FOX_TR_NOOP("VOACAP (your own installation)");
        n.optional = true;
        n.check = CheckKind::VoacapInstall;
        n.fileNames = {"voacapw.exe"};
        n.why = FOX_TR_NOOP("Predictions come from the VOACAP you installed.");
        n.without = FOX_TR_NOOP("The built-in propagation engines work without it.");
        n.kindLine = FOX_TR_NOOP("The itshfbc folder that VOACAP's installer makes.");
        n.licence = FOX_TR_NOOP("NTIA's own terms: free of charge, with no warranty.");
        n.publisher = "NTIA Institute for Telecommunication Sciences";
        n.pageUrl = "https://its.ntia.gov/software/high-frequency/windows-32-bit-hf-propagation-models/";
        n.getNotes = {FOX_TR_NOOP("The page offers HFWIN32, a zip file holding VOACAP, ICEPAC and REC533."),
                      FOX_TR_NOOP("NTIA's page says not to install it on a compressed NTFS disk.")};
        n.steps = {FOX_TR_NOOP("Download HFWIN32 from NTIA's page and run the installer inside it."),
                   FOX_TR_NOOP("Keep the folder it proposes (itshfbc)."),
                   FOX_TR_NOOP("Press Check again. If you put it elsewhere, press Choose the file and pick voacapw.exe in the bin_win folder inside itshfbc.")};
        n.settingKey = "voacap_path";
        n.settingTakesFile = true;
        n.choosable = true;
        n.chooseFilter = "*.exe";
        n.loadedByFoxSdr = false;
        n.pluginSource = "src/propagation/prop_voacap_ext.cpp:445";
        all.push_back({"propagation-tools", "Propagation Tools", {n}});
    }

    // ---- Screen recorder: Media Foundation ----
    {
        Need n;
        n.libraryId = "media-feature-pack";
        n.title = FOX_TR_NOOP("Windows Media Foundation");
        n.check = CheckKind::WindowsFiles;
        n.fileNames = {"mfplat.dll", "mfreadwrite.dll"};
        n.why = FOX_TR_NOOP("The screen recorder writes its video file.");
        n.kindLine = FOX_TR_NOOP("Part of Windows. The N editions of Windows leave it out.");
        n.licence = FOX_TR_NOOP("Microsoft's own terms.");
        n.publisher = "Microsoft";
        n.pageUrl = "https://support.microsoft.com/en-us/topic/media-feature-pack-list-for-windows-n-editions-c1c6fffa-d052-8338-7a79-a4bb980a700a";
        n.getNotes = {FOX_TR_NOOP("On an N edition, Windows adds it itself as the Media Feature Pack. Microsoft's page explains it.")};
        n.steps = {FOX_TR_NOOP("Windows 11 N: Settings, Apps, Optional features, View features, then add Media Feature Pack."),
                   FOX_TR_NOOP("Windows 10 N: Settings, Apps, Apps and features, Optional features, Add a feature, then add Media Feature Pack."),
                   FOX_TR_NOOP("Restart the PC if Windows asks, then press Check again.")};
        n.pluginSource = "src/screenrec/screenrec_engine.cpp:536";
        all.push_back({"screen-recorder", "Screen Recorder", {n}});
    }

    addSetupGuides(all);

    // ---- the companion programs ----
    for (const Companion& c : kCompanions) {
        Need program;
        program.libraryId = std::string("companion-") + c.id;
        program.title = FOX_TR_NOOP("The companion program");
        program.check = CheckKind::CompanionProgram;
        program.fileNames = {c.exe};
        program.why = FOX_TR_NOOP("It does the decoding. It is a separate program with its own licence, which the plugin talks to.");
        program.kindLine = FOX_TR_NOOP("A program that runs beside FoxSDR.");
        program.licence = FOX_TR_NOOP("The companion's own licence, shown in the Plugin store and on the plugin's page.");
        program.publisher = FOX_TR_NOOP("FoxSDR Plugin store");
        program.getNotes = {FOX_TR_NOOP("The Plugin store fits it: open the store and find this companion.")};
        program.steps = {FOX_TR_NOOP("Open the Plugin store, find this companion and install it."),
                         FOX_TR_NOOP("If you built the program yourself, press Choose the file and pick it."),
                         FOX_TR_NOOP("Press Check again.")};
        program.settingKey = "helper_folder";
        program.choosable = true;
        program.chooseFilter = "*.exe";
        program.loadedByFoxSdr = false;
        program.pluginSource = "src/helper_host/helper_bridge.cpp:911";
        Guide g{std::string("companion-") + c.id, c.title, {program}};
        if (std::string(c.id) != "packet") { g.needs.push_back(vcRuntime()); }   // Packet is built without it
        all.push_back(std::move(g));
    }
    return all;
}

}  // namespace

ImageInfo inspectImage(const std::string& utf8Path, bool wantExports) {
    try {
        return inspectUnguarded(utf8Path, wantExports);
    } catch (...) {
        ImageInfo r;
        r.kind = ImageKind::Unreadable;
        return r;
    }
}

const std::vector<Guide>& guides() {
    static const std::vector<Guide> table = buildGuides();
    return table;
}

std::string catalogueIdOfModule(const std::string& moduleFileName) {
    const std::string name = lower(nameOf(moduleFileName));
    const std::string tail = "-win-x64.dll";
    if (name.size() <= tail.size() || name.compare(name.size() - tail.size(), tail.size(), tail) != 0) { return std::string(); }
    std::string head = name.substr(0, name.size() - tail.size());
    const std::size_t abi = head.rfind("-abi");
    if (abi == std::string::npos || abi + 4 >= head.size()) { return std::string(); }
    for (std::size_t i = abi + 4; i < head.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(head[i]))) { return std::string(); }
    }
    head.resize(abi);
    const std::size_t dash = head.rfind('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 >= head.size()) { return std::string(); }
    for (std::size_t i = dash + 1; i < head.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(head[i])) && head[i] != '.') { return std::string(); }
    }
    return head.substr(0, dash);
}

const Guide* guideById(const std::string& catalogueId) {
    for (const Guide& g : guides()) {
        if (g.catalogueId == catalogueId) { return &g; }
    }
    return nullptr;
}

const Guide* guideForModule(const std::string& moduleFileName) {
#ifdef _WIN32
    const std::string id = catalogueIdOfModule(moduleFileName);
    return id.empty() ? nullptr : guideById(id);
#else
    (void)moduleFileName;   // the table holds the Windows rules only
    return nullptr;
#endif
}

bool isSetupOnly(CheckKind k) { return k == CheckKind::Settings || k == CheckKind::SatelliteConfig || k == CheckKind::Manual; }

const char* statusWord(Status s) {
    switch (s) {
        case Status::Ready: return "ready";
        case Status::NotFound: return "not-found";
        case Status::WrongPlace: return "wrong-place";
        case Status::WrongName: return "wrong-name";
        case Status::Wrong32Bit: return "wrong-32-bit";
        case Status::WrongProcessor: return "wrong-processor";
        case Status::WrongFile: return "wrong-file";
        case Status::MissingFunctions: return "missing-functions";
        case Status::WrongVersion: return "wrong-version";
        case Status::Unreadable: return "unreadable";
        case Status::Blocked: return "blocked";
        case Status::NotSet: return "not-set";
        case Status::CannotCheck: return "cannot-check";
    }
    return "unknown";
}

Env defaultEnv() {
    Env e;
    e.getenv = [](const char* name) -> std::string {
#ifdef _WIN32
        std::wstring wname;
        for (const char* p = name; *p != 0; ++p) { wname.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p))); }
        const DWORD n = ::GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
        if (n == 0) { return std::string(); }
        std::wstring v(n, L'\0');
        const DWORD got = ::GetEnvironmentVariableW(wname.c_str(), v.data(), n);
        v.resize(got < n ? got : 0);
        return S(fs::path(v));
#else
        const char* v = std::getenv(name);
        return v != nullptr ? std::string(v) : std::string();
#endif
    };
    e.pythonRegistryFolders = []() {
        std::vector<std::string> out;
#ifdef _WIN32
        for (HKEY hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {   // PEP 514, as pyscript_python.cpp reads it
            HKEY core = nullptr;
            if (::RegOpenKeyExW(hive, L"Software\\Python\\PythonCore", 0, KEY_READ | KEY_WOW64_64KEY, &core) != ERROR_SUCCESS) { continue; }
            for (DWORD i = 0; i < 64; ++i) {
                wchar_t tag[64];
                DWORD len = 64;
                if (::RegEnumKeyExW(core, i, tag, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) { break; }
                const std::wstring sub = std::wstring(tag) + L"\\InstallPath";
                HKEY k = nullptr;
                if (::RegOpenKeyExW(core, sub.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) { continue; }
                wchar_t value[1024] = {};
                DWORD bytes = sizeof(value) - sizeof(wchar_t), type = 0;
                if (::RegQueryValueExW(k, nullptr, nullptr, &type, reinterpret_cast<LPBYTE>(value), &bytes) == ERROR_SUCCESS && type == REG_SZ) { out.push_back(S(fs::path(value))); }
                ::RegCloseKey(k);
            }
            ::RegCloseKey(core);
        }
#endif
        return out;
    };
#ifdef _WIN32
    wchar_t sys[MAX_PATH] = {};
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    if (n > 0 && n < MAX_PATH) { e.systemFolder = S(fs::path(sys)); }
#endif
    return e;
}

std::string drmConfigPath(const Env& env) {
    const std::string over = envOf(env, "FOXSDR_DRM_DIR");
    if (!over.empty()) { return join(over, "drm.cfg"); }
    const std::string local = envOf(env, "LOCALAPPDATA");
    return local.empty() ? std::string() : join(join(join(local, "foxsdr"), "drm"), "drm.cfg");
}

std::string drmConfigLibraryFolder(const std::string& configPath) {
    std::ifstream f(P(configPath));
    std::string line, found;
    int lines = 0;
    while (f && lines++ < 2000 && std::getline(f, line)) {
        const std::string l = trimmed(line);
        if (l.compare(0, 11, "xhe_library") != 0) { continue; }
        if (l.size() > 11 && l[11] != ' ' && l[11] != '\t') { continue; }
        found = trimmed(l.substr(11));   // the last line wins, as the plugin's reader has it
    }
    return found;
}

Result check(const Need& need, const Context& ctx, const Env& env) {
    try {
        const std::string value = settingOf(ctx, need.settingKey);
        const std::string title = pluginNameIn(ctx);
        switch (need.check) {
            case CheckKind::LibraryFile: return checkLibraryFile(need, ctx, env, title, value);
            case CheckKind::FfmpegPair:
                if (value.empty()) { return make(Status::NotFound, tr("No folder is chosen: the plugin uses these libraries only when its setting names their folder.")); }
                return checkPairIn(value, title);
            case CheckKind::DrmFfmpegPair: {
                const std::string cfg = drmConfigPath(env);
                const std::string folder = drmConfigLibraryFolder(cfg);
                if (folder.empty()) {
                    return make(Status::NotFound, isFile(P(cfg)) ? tr("drm.cfg has no folder on its xhe_library line.") : tr("There is no drm.cfg: run the DRM plugin once and it writes one."), std::string(), {cfg});
                }
                return checkPairIn(folder, title);
            }
            case CheckKind::Program: return checkProgram(need, ctx, env, title, value);
            case CheckKind::PythonInstall: return checkPython(ctx, env, value);
            case CheckKind::VoacapInstall: return checkVoacap(env, value);
            case CheckKind::WindowsFiles: return checkWindowsFiles(need, env);
            case CheckKind::CompanionProgram: return checkCompanion(need, ctx, env, title, value);
            case CheckKind::Settings: return checkSettings(need, ctx);
            case CheckKind::SatelliteConfig: return checkSatelliteConfig(env);
            case CheckKind::Manual: return make(Status::CannotCheck, tr("FoxSDR cannot check this from here. The plugin's own panel says whether it is working."));
        }
    } catch (...) {   // a path the filesystem calls throw on: the person is told, in the result itself
        return make(Status::Unreadable, tr("The check could not be made."));
    }
    return make(Status::Unreadable, tr("The check could not be made."));
}

Result judgeChoice(const Need& need, const std::string& chosenRaw, const Context& ctx, const Env& env, std::string& settingValue) {
    settingValue.clear();
    try {
        const std::string chosen = trimmed(chosenRaw);
        const std::string title = pluginNameIn(ctx);
        if (!need.choosable) { return make(Status::Blocked, tr("There is nothing to choose for this one.")); }
        if (chosen.empty() || (!isFile(P(chosen)) && !isDir(P(chosen)))) { return make(Status::NotFound, tr("Nothing is there."), chosen); }
        const bool folder = isDir(P(chosen));
        const std::string dir = folder ? chosen : parentOf(chosen);
        switch (need.check) {
            case CheckKind::LibraryFile: {
                if (folder) {   // a chosen folder is judged on its own: the first of the names that is in it, as the plugin takes it
                    std::vector<std::string> names = need.fileNames;
                    if (need.settingTakesFile) { names.insert(names.end(), need.otherNames.begin(), need.otherNames.end()); }   // naming the file makes any name work
                    for (const std::string& n : names) {
                        const std::string path = join(chosen, n);
                        if (!isFile(P(path))) { continue; }
                        Result r = judgeLibrary(path, need.exports, title);
                        if (r.ready()) { settingValue = need.settingTakesFile ? path : chosen; }
                        return r;
                    }
                    return make(Status::NotFound, formatText(tr("That folder has no %s in it."), listNames(names).c_str()), chosen);
                }
                Result r = judgeLibrary(chosen, need.exports, title);
                if (!r.ready()) { return r; }
                if (need.settingTakesFile) {
                    settingValue = chosen;
                    return r;
                }
                // the setting holds a FOLDER and the plugin takes the first of its own names there: the chosen file must be that one
                const std::string name = lower(nameOf(chosen));
                bool known = false;
                for (const std::string& n : need.fileNames) { known = known || lower(n) == name; }
                if (!known) {
                    return make(Status::WrongName,
                                formatText(tr("This is a good file, but the plugin would not find it: it looks for %s. Rename the file and choose it again."), listNames(need.fileNames).c_str()), chosen);
                }
                for (const std::string& n : need.fileNames) {
                    if (!isFile(P(join(dir, n)))) { continue; }
                    if (lower(n) != name) {
                        Result first = judgeLibrary(join(dir, n), need.exports, title);
                        if (!first.ready()) {
                            first.sentence = formatText(tr("The plugin would load %s from that folder before the file you chose. %s"), n.c_str(), first.sentence.c_str());
                            return first;
                        }
                    }
                    break;
                }
                settingValue = dir;
                return r;
            }
            case CheckKind::FfmpegPair:
            case CheckKind::DrmFfmpegPair: {
                std::string where = dir;
                if (pickDll(where, "avcodec").empty() && isDir(P(join(where, "bin")))) { where = join(where, "bin"); }
                Result r = checkPairIn(where, title);
                if (r.ready()) {
                    if (need.check == CheckKind::FfmpegPair) {
                        settingValue = where;
                    } else {
                        r.sentence += " " + formatText(tr("Now write this line in drm.cfg: xhe_library %s"), where.c_str());
                    }
                }
                return r;
            }
            case CheckKind::Program: {
                const std::string path = folder ? programIn(chosen, need.fileNames.front()) : chosen;
                if (path.empty()) { return make(Status::NotFound, formatText(tr("That folder has no %s in it."), need.fileNames.front().c_str()), chosen); }
                Result r = judgeProgram(path);
                if (r.ready()) { settingValue = path; }
                return r;
            }
            case CheckKind::PythonInstall: {
                Result r = judgePythonFolder(dir);
                if (r.ready()) { settingValue = dir; }
                return r;
            }
            case CheckKind::VoacapInstall: {
                Result r = judgeVoacapChoice(chosen);
                if (r.ready()) { settingValue = chosen; }
                return r;
            }
            case CheckKind::CompanionProgram: {
                const std::string exe = need.fileNames.front();
                if (!folder && lower(nameOf(chosen)) != lower(exe)) { return make(Status::WrongName, formatText(tr("The plugin looks for a program called %s."), exe.c_str()), chosen); }
                if (!isFile(P(join(dir, exe)))) { return make(Status::NotFound, formatText(tr("That folder has no %s in it."), exe.c_str()), chosen); }
                Result r = judgeProgram(join(dir, exe));
                if (r.ready()) { settingValue = dir; }
                return r;
            }
            case CheckKind::WindowsFiles:
            case CheckKind::Settings:
            case CheckKind::SatelliteConfig:
            case CheckKind::Manual: break;
        }
    } catch (...) {   // as in check(): the failure is the answer
        settingValue.clear();
        return make(Status::Unreadable, tr("The check could not be made."));
    }
    return make(Status::Unreadable, tr("The check could not be made."));
}

std::string folderToOpen(const Need& need, const Context& ctx, const Env& env, const Result& last) {
    const std::string value = settingOf(ctx, need.settingKey);
    const auto asFolder = [](const std::string& p) { return isDir(P(p)) ? p : (isFile(P(p)) ? parentOf(p) : std::string()); };
    switch (need.check) {
        case CheckKind::LibraryFile: {
            if (!value.empty()) {
                const std::string d = need.settingTakesFile && nameOf(value).find('.') != std::string::npos ? parentOf(value) : value;
                if (isDir(P(d))) { return d; }
            }
            return asFolder(ctx.moduleFolder);
        }
        case CheckKind::CompanionProgram: return !asFolder(value).empty() ? asFolder(value) : asFolder(ctx.moduleFolder);
        case CheckKind::DrmFfmpegPair: {
            const std::string cfg = drmConfigPath(env);
            return cfg.empty() ? std::string() : asFolder(parentOf(cfg));
        }
        case CheckKind::FfmpegPair:
        case CheckKind::Program:
        case CheckKind::PythonInstall:
        case CheckKind::VoacapInstall: return !asFolder(last.found).empty() ? asFolder(last.found) : asFolder(value);
        case CheckKind::SatelliteConfig: {
            const std::string cfg = satelliteConfigPath(env);
            return cfg.empty() ? std::string() : asFolder(parentOf(cfg));
        }
        case CheckKind::WindowsFiles:
        case CheckKind::Settings:
        case CheckKind::Manual: break;
    }
    return std::string();
}

}  // namespace cascade::core::setup
