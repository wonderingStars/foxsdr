// session_format.cpp - see session_format.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/session_format.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>

#include <nlohmann/json.hpp>

#include "core/plugin_abi.h"

namespace cascade::core::session {

namespace fs = std::filesystem;
using Json = nlohmann::json;

const char* stopReasonWord(StopReason r) {
    switch (r) {
        case StopReason::LowDisk: return "low_disk";
        case StopReason::DiskError: return "disk_error";
        default: return "";
    }
}

// ============================================================ the manifest ============================================================
std::string manifestToJson(const Manifest& m) {
    Json j = Json::object();
    j["format"] = m.format;
    j["app"] = "FoxSDR";
    j["kind"] = m.kind;
    j["rate"] = kRateHz;
    j["startMs"] = m.startMs;
    j["endMs"] = m.endMs;
    j["radios"] = m.radios;
    j["plugins"] = m.plugins;
    Json cs = Json::array();
    for (const ChunkInfo& c : m.chunks) {
        Json o = Json::object();
        o["k"] = c.sound ? "s" : "m";
        if (c.sound) { o["radio"] = c.radio; }
        o["file"] = c.file;
        o["startMs"] = c.startMs;
        o["endMs"] = c.endMs;
        if (c.sound) {
            o["firstSample"] = c.firstSample;
            o["frames"] = c.frames;
        } else {
            o["records"] = c.records;
        }
        o["closed"] = c.closed;
        cs.push_back(std::move(o));
    }
    j["chunks"] = std::move(cs);
    Json gs = Json::array();
    for (const GapInfo& g : m.gaps) { gs.push_back({{"radio", g.radio}, {"atMs", g.atMs}, {"frames", g.frames}}); }
    j["gaps"] = std::move(gs);
    if (!m.stopReason.empty()) { j["stopped"] = m.stopReason; }
    return j.dump(1, ' ', false, Json::error_handler_t::replace);
}

bool manifestFromJson(const std::string& text, Manifest& out, std::string& error) {
    Json j = Json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { error = "the manifest is not JSON"; return false; }
    const int fmt = j.value("format", 0);
    if (fmt < 1) { error = "the manifest has no format number"; return false; }
    if (fmt > kFormatVersion) { error = "this session was made by a newer FoxSDR"; return false; }
    Manifest m;
    m.format = fmt;
    m.kind = j.value("kind", std::string("session"));
    m.startMs = j.value("startMs", static_cast<std::int64_t>(0));
    m.endMs = j.value("endMs", static_cast<std::int64_t>(0));
    if (j.contains("radios") && j["radios"].is_array()) { for (const Json& r : j["radios"]) { if (r.is_number_integer()) { m.radios.push_back(r.get<int>()); } } }
    if (j.contains("plugins") && j["plugins"].is_array()) { for (const Json& r : j["plugins"]) { if (r.is_string()) { m.plugins.push_back(r.get<std::string>()); } } }
    if (j.contains("chunks") && j["chunks"].is_array()) {
        for (const Json& o : j["chunks"]) {
            if (!o.is_object() || !o.contains("file") || !o["file"].is_string()) { continue; }
            ChunkInfo c;
            c.sound = o.value("k", std::string("s")) != "m";
            c.radio = o.value("radio", 0);
            c.file = o["file"].get<std::string>();
            // a name is a file in this folder and nothing else: a manifest that names a path is damaged, and what it names is never touched
            if (c.file.empty() || c.file.find_first_of("/\\") != std::string::npos || c.file == "." || c.file == "..") { continue; }
            c.startMs = o.value("startMs", static_cast<std::int64_t>(0));
            c.endMs = o.value("endMs", static_cast<std::int64_t>(0));
            c.firstSample = o.value("firstSample", static_cast<std::uint64_t>(0));
            c.frames = o.value("frames", static_cast<std::uint64_t>(0));
            c.records = o.value("records", static_cast<std::uint64_t>(0));
            c.closed = o.value("closed", false);
            m.chunks.push_back(std::move(c));
        }
    }
    if (j.contains("gaps") && j["gaps"].is_array()) {
        for (const Json& o : j["gaps"]) {
            if (!o.is_object()) { continue; }
            m.gaps.push_back({o.value("radio", 0), o.value("atMs", static_cast<std::int64_t>(0)), o.value("frames", static_cast<std::uint64_t>(0))});
        }
    }
    m.stopReason = j.value("stopped", std::string());
    out = std::move(m);
    return true;
}

// ============================================================ the map record ============================================================
namespace {
Json numOrNull(double v) { return std::isfinite(v) ? Json(v) : Json(nullptr); }
double numOr(const Json& j, const char* key, double dflt) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) { return dflt; }
    return it->get<double>();
}
}  // namespace

// THE ONE FUNCTION. Every value of CascadeTrack, and the plugin's name.
std::string trackToLine(std::int64_t tMs, const HostTrack& h) {
    const CascadeTrack& t = h.t;
    Json j = Json::object();
    j["t"] = tMs;
    j["p"] = h.plugin;
    j["id"] = std::string(t.id, strnlen(t.id, CASCADE_TRACK_ID_CHARS));
    if (t.label[0] != '\0') { j["l"] = std::string(t.label, strnlen(t.label, CASCADE_TRACK_LABEL_CHARS)); }
    j["kd"] = t.kind;
    j["fl"] = t.flags;
    j["lat"] = numOrNull(t.latDeg);
    j["lon"] = numOrNull(t.lonDeg);
    j["alt"] = numOrNull(t.altM);
    j["crs"] = numOrNull(t.courseDeg);
    j["spd"] = numOrNull(t.speedMps);
    j["age"] = t.ageMs;
    return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}

bool trackFromLine(const std::string& line, TrackRec& out) {
    Json j = Json::parse(line, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("t") || !j["t"].is_number() || !j.contains("id") || !j["id"].is_string()) { return false; }
    TrackRec r;
    r.tMs = j["t"].get<std::int64_t>();
    r.track.plugin = j.value("p", std::string());
    CascadeTrack& t = r.track.t;
    std::memset(&t, 0, sizeof t);
    const std::string id = j["id"].get<std::string>();
    std::snprintf(t.id, sizeof t.id, "%s", id.c_str());
    if (j.contains("l") && j["l"].is_string()) { std::snprintf(t.label, sizeof t.label, "%s", j["l"].get<std::string>().c_str()); }
    t.kind = j.value("kd", 0u);
    t.flags = j.value("fl", 0u);
    const double nan = std::numeric_limits<double>::quiet_NaN();
    t.latDeg = numOr(j, "lat", nan);
    t.lonDeg = numOr(j, "lon", nan);
    t.altM = numOr(j, "alt", nan);
    t.courseDeg = numOr(j, "crs", nan);
    t.speedMps = numOr(j, "spd", nan);
    t.ageMs = j.value("age", static_cast<std::uint64_t>(0));
    out = std::move(r);
    return true;
}

std::string trackKey(const HostTrack& t) {
    return t.plugin + '\x1f' + std::to_string(t.t.kind) + '\x1f' + std::string(t.t.id, strnlen(t.t.id, CASCADE_TRACK_ID_CHARS));
}

// ============================================================ names ============================================================
std::string folderNameFor(std::int64_t startMs) {
    const std::time_t s = static_cast<std::time_t>(startMs / 1000);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &s);
#else
    gmtime_r(&s, &tm);
#endif
    char b[32];
    std::snprintf(b, sizeof b, "%04d%02d%02d_%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return b;
}
std::string soundFileName(int radio, std::int64_t startMs) { return "radio" + std::to_string(radio) + "_" + std::to_string(startMs) + ".wav"; }
std::string mapFileName(std::int64_t startMs) { return "map_" + std::to_string(startMs) + ".jsonl"; }

// ============================================================ the list ============================================================
bool summaryOf(const std::string& folder, Summary& out) {
    Summary s;
    s.folder = folder;
    s.id = fs::path(folder).filename().string();
    std::ifstream in(fs::path(folder) / kManifestName, std::ios::binary);
    if (!in) { s.note = "no manifest"; out = std::move(s); return false; }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Manifest m;
    std::string err;
    if (!manifestFromJson(text, m, err)) { s.note = err; out = std::move(s); return false; }
    std::int64_t a = 0, b = 0;
    bool any = false;
    for (const ChunkInfo& c : m.chunks) {
        ChunkInfo cc = c;
        if (!cc.closed) { recoverChunk(folder, cc); }
        if (!any) { a = cc.startMs; b = cc.endMs; any = true; }
        a = std::min(a, cc.startMs);
        b = std::max(b, cc.endMs);
        s.objects += cc.sound ? 0u : cc.records;
    }
    s.startMs = any ? a : m.startMs;
    s.lengthMs = any ? std::max<std::int64_t>(0, b - a) : 0;
    s.radios = m.radios;
    s.ok = true;
    out = std::move(s);
    return true;
}

std::vector<Summary> listSessions(const std::string& recordingsDir) {
    std::vector<Summary> v;
    std::error_code ec;
    const fs::path root = fs::path(recordingsDir) / kSessionsFolder;
    if (!fs::is_directory(root, ec)) { return v; }
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_directory(e2)) { continue; }
        const std::string name = it->path().filename().string();
        if (name.empty() || name[0] == '.') { continue; }    // the buffer is not a kept session
        Summary s;
        summaryOf(it->path().string(), s);
        v.push_back(std::move(s));
    }
    std::sort(v.begin(), v.end(), [](const Summary& a, const Summary& b) { return a.startMs != b.startMs ? a.startMs > b.startMs : a.id > b.id; });
    return v;
}

bool recoverChunk(const std::string& folder, ChunkInfo& c) {
    std::error_code ec;
    const fs::path p = fs::path(folder) / c.file;
    if (!fs::is_regular_file(p, ec)) { return false; }
    if (c.sound) {
        const std::uintmax_t size = fs::file_size(p, ec);
        if (ec) { return false; }
        c.frames = size > 44u ? static_cast<std::uint64_t>((size - 44u) / 2u) : 0u;
        c.endMs = c.startMs + static_cast<std::int64_t>(c.frames * 1000ull / static_cast<std::uint64_t>(kRateHz));
    } else {
        std::ifstream in(p, std::ios::binary);
        std::string line;
        std::uint64_t n = 0;
        while (std::getline(in, line)) { if (!line.empty() && line.back() == '}') { ++n; } }   // a half-written last line is not a record
        c.records = n;
        if (c.endMs < c.startMs) { c.endMs = c.startMs + kChunkMs; }
    }
    c.closed = true;
    return true;
}

}  // namespace cascade::core::session
