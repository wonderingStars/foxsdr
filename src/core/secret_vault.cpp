// secret_vault.cpp - see core/secret_vault.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/secret_vault.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>

#include "core/file_read.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "crypt32.lib")
#endif
#endif

namespace fs = std::filesystem;
using nlohmann::json;

namespace cascade::core::vault {

namespace {

std::string hexOf(const std::string& bytes) {
    static const char* d = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char c : bytes) { out.push_back(d[c >> 4]); out.push_back(d[c & 15]); }
    return out;
}

bool bytesOf(const std::string& hex, std::string& out) {
    if (hex.size() % 2 != 0) { return false; }
    out.clear();
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') { return c - '0'; }
        if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
        if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
        return -1;
    };
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int a = nib(hex[i]);
        const int b = nib(hex[i + 1]);
        if (a < 0 || b < 0) { return false; }
        out.push_back(static_cast<char>((a << 4) | b));
    }
    return true;
}

// The replace of a file written here is tried this many times, the first pause this long, doubling: 30 + 60 + 120 = 210 ms of pauses at the most. Shorter than the
// settings writer's own (config.cpp, 1260 ms) because a save makes BOTH replaces one after the other, and the two together stay inside the 1500 ms the quit waits
// for a save (ConfigWriter::kSaveBound).
constexpr int kVaultReplaceTries = 4;
constexpr std::chrono::milliseconds kVaultReplaceFirstPause{30};

std::atomic<ReplaceStepHook> g_replaceStepHook{nullptr};

// A name that is not a regular file reads as empty. (libstdc++ opens a folder happily and THROWS std::ios_base::failure from the first read: a person's folder squatting on
// "config.json.secrets" ended the program on Linux, where MSVC's stream just fails to open it.) The file is read through readTextFile (core/file_read.hpp), which
// opens with delete sharing, so this reader never refuses a replace. `refused` is set when a regular file IS there and could not be read: its bytes are not known.
std::string slurp(const fs::path& p, bool* refused = nullptr) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) { return std::string(); }
    std::string text;
    if (readTextFile(p, text) != ReadResult::Ok) {
        if (refused != nullptr) { *refused = true; }
        return std::string();
    }
    return text;
}

// Temp file in the same folder, then a rename over the target (the way the settings writer does it). `priv`: the file is CREATED readable by its owner only (L10, security
// review 1): on Linux the default mode left the temporary copy readable by other users until the rename and the permission call after it. (Windows files take the folder's access
// rights and the value inside is DPAPI-protected; there is no mode to set.)
bool writeAtomic(const fs::path& target, const std::string& text, bool priv = false) {
    fs::path tmp = target;
    tmp += ".vtmp";
#ifndef _WIN32
    if (priv) {
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) { return false; }
        ::fchmod(fd, 0600);   // (an older temporary file kept its old mode: the open above only sets it for a file it creates)
        std::size_t done = 0;
        bool ok = true;
        while (ok && done < text.size()) {
            const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
            if (n <= 0) { ok = false; } else { done += static_cast<std::size_t>(n); }
        }
        if (::close(fd) != 0) { ok = false; }
        if (!ok) { std::error_code rm; fs::remove(tmp, rm); return false; }
    } else
#else
    (void)priv;
#endif
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) { return false; }
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        f.flush();
        if (!f) { return false; }
    }
    if (const ReplaceStepHook hook = g_replaceStepHook.load(); hook != nullptr) { hook(tmp, target); }
    // ONE RENAME OVER THE TARGET, TRIED AGAIN WHILE SOMETHING HOLDS IT (the settings writer's two functions, config.cpp writeFile): the old file is whole until the
    // rename succeeds, and stays so when it never does. The settings writer calls this inside its write fence: a newer write waits at most the pauses above for it,
    // well inside the fence's own bound.
    std::error_code ec;
    for (int attempt = 0;; ++attempt) {
        replaceFile(tmp, target, ec);
        if (!ec || attempt >= kVaultReplaceTries - 1 || !replaceMayClear(ec)) { break; }
        std::this_thread::sleep_for(kVaultReplaceFirstPause * (1 << attempt));
    }
    if (ec) { std::error_code rm; fs::remove(tmp, rm); return false; }
    return true;
}

void tightenPermissions(const fs::path& p) {
#ifndef _WIN32
    std::error_code ec;
    fs::permissions(p, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
#else
    (void)p;
#endif
}

// `refused`: see slurp. A copy that could not be read is NOT an empty copy, and the callers must not write one over it.
json readSidecar(const std::string& settingsPath, bool* refused) {
    const std::string text = slurp(sidecarPath(settingsPath), refused);
    if (text.empty()) { return json::object(); }
    const json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("items") || !j["items"].is_object()) { return json::object(); }
    return j["items"];
}

bool writeSidecar(const std::string& settingsPath, const json& items) {
    const fs::path p(sidecarPath(settingsPath));
    if (items.empty()) {
        std::error_code ec;
        fs::remove(p, ec);
        return true;
    }
    json j;
    j["format"] = "foxsdr-secrets";
    j["version"] = 1;
    j["items"] = items;
    const bool ok = writeAtomic(p, j.dump(2, ' ', false, json::error_handler_t::replace) + "\n", /*priv=*/true);
    if (ok) { tightenPermissions(p); }
    return ok;
}

std::string dumpDoc(const json& j) { return j.dump(4, ' ', false, json::error_handler_t::replace) + "\n"; }

std::mutex& declMutex() { static std::mutex m; return m; }
std::set<std::string>& declared() { static std::set<std::string> s; return s; }
std::string pluginItem(const std::string& plugin, const std::string& key) { return std::string("pluginSettings\x1f") + plugin + "\x1f" + key; }

bool keyNamesASecret(const std::string& key) {
    std::string k;
    for (const unsigned char c : key) { k.push_back(static_cast<char>(std::tolower(c))); }
    for (const char* frag : {"password", "passwd", "passphrase", "secret", "token", "apikey", "api_key", "privatekey", "private_key", "credential"}) {
        if (k.find(frag) != std::string::npos) { return true; }
    }
    return false;
}

// One value of the document that belongs in the protected store: the item's name and where it sits.
struct Slot {
    std::string item;
    json* value;
};

std::vector<Slot> slotsOf(json& j) {
    std::vector<Slot> out;
    for (const std::string& k : secretKeys()) {
        if (j.contains(k) && j[k].is_string()) { out.push_back({k, &j[k]}); }
    }
    if (j.contains("pluginSettings") && j["pluginSettings"].is_object()) {
        for (auto p = j["pluginSettings"].begin(); p != j["pluginSettings"].end(); ++p) {
            if (!p.value().is_object()) { continue; }
            for (auto e = p.value().begin(); e != p.value().end(); ++e) {
                if (e.value().is_string() && isPluginSecret(p.key(), e.key())) { out.push_back({pluginItem(p.key(), e.key()), &e.value()}); }
            }
        }
    }
    return out;
}

// ITEMS THE READER COULD NOT OPEN, per settings file (M3): the writer must not take them for items the person cleared.
std::mutex& unreadableMutex() { static std::mutex m; return m; }
std::map<std::string, std::set<std::string>>& unreadableMap() { static std::map<std::string, std::set<std::string>> m; return m; }
void setUnreadable(const std::string& path, const std::string& item, bool on) {
    std::lock_guard<std::mutex> lk(unreadableMutex());
    if (on) { unreadableMap()[path].insert(item); } else { unreadableMap()[path].erase(item); }
}
bool isUnreadableAt(const std::string& path, const std::string& item) {
    std::lock_guard<std::mutex> lk(unreadableMutex());
    const auto it = unreadableMap().find(path);
    return it != unreadableMap().end() && it->second.count(item) != 0;
}
void clearUnreadableAt(const std::string& path) {
    std::lock_guard<std::mutex> lk(unreadableMutex());
    unreadableMap().erase(path);
}

std::string labelOf(std::string item) {
    for (char& c : item) { if (c == '\x1f') { c = '/'; } }
    return item;
}

}  // namespace

const std::vector<std::string>& secretKeys() {
    static const std::vector<std::string> k = {"testerToken", "testerAppToken", "webPasswordRecord", "webListenerPasswordRecord",
                                                      // screen lane S4 (engine/wire_c.cpp, wirec.json): the MQTT password and the webhook address (it may carry a token)
                                                      "out.mqtt.password", "out.webhook.url", "out.influx.token",
                                                      // screen lane S4b: the MCP server's bearer token
                                                      "srv.mcp.token",
                                                      // the program interface's own token (R2-01)
                                                      "srv.api.token"};
    return k;
}

void declarePluginSecret(const std::string& plugin, const std::string& key) {
    std::lock_guard<std::mutex> lk(declMutex());
    declared().insert(pluginItem(plugin, key));
}

bool isPluginSecret(const std::string& plugin, const std::string& key) {
    if (keyNamesASecret(key)) { return true; }
    std::lock_guard<std::mutex> lk(declMutex());
    return declared().count(pluginItem(plugin, key)) != 0;
}

void forgetDeclaredPluginSecretsForTest() {
    std::lock_guard<std::mutex> lk(declMutex());
    declared().clear();
}

std::string sidecarPath(const std::string& settingsPath) { return settingsPath + ".secrets"; }

void setReplaceStepHookForTest(ReplaceStepHook hook) { g_replaceStepHook.store(hook); }

bool hasProtectedStore() {
#ifdef _WIN32
    return true;
#else
    return false;
#endif
}

bool protectValue(const std::string& key, const std::string& plain, std::string& hexOut, std::string& why) {
    hexOut.clear();
    why.clear();
#ifdef _WIN32
    DATA_BLOB in{static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
    const std::string ent = "foxsdr-settings-v1/" + key;
    DATA_BLOB entropy{static_cast<DWORD>(ent.size()), reinterpret_cast<BYTE*>(const_cast<char*>(ent.data()))};
    DATA_BLOB out{0, nullptr};
    // CRYPTPROTECT_UI_FORBIDDEN: a failure is an error return, never a window. Current-user scope (no LOCAL_MACHINE flag).
    if (!CryptProtectData(&in, L"FoxSDR setting", &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        why = "the Windows protected store refused the value (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    hexOut = "dpapi:" + hexOf(std::string(reinterpret_cast<const char*>(out.pbData), out.cbData));
    LocalFree(out.pbData);
    return true;
#else
    (void)key;
    hexOut = "plain:" + hexOf(plain);
    return true;
#endif
}

bool unprotectValue(const std::string& key, const std::string& hexIn, std::string& plainOut, std::string& why) {
    plainOut.clear();
    why.clear();
    if (hexIn.rfind("plain:", 0) == 0) {
        if (!bytesOf(hexIn.substr(6), plainOut)) { why = "the stored value is damaged"; return false; }
        return true;
    }
    if (hexIn.rfind("dpapi:", 0) != 0) { why = "the stored value is in a form this build does not know"; return false; }
#ifdef _WIN32
    std::string blob;
    if (!bytesOf(hexIn.substr(6), blob)) { why = "the stored value is damaged"; return false; }
    DATA_BLOB in{static_cast<DWORD>(blob.size()), reinterpret_cast<BYTE*>(blob.data())};
    const std::string ent = "foxsdr-settings-v1/" + key;
    DATA_BLOB entropy{static_cast<DWORD>(ent.size()), reinterpret_cast<BYTE*>(const_cast<char*>(ent.data()))};
    DATA_BLOB out{0, nullptr};
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        why = "the Windows protected store cannot open the value for this user on this PC (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    plainOut.assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
#else
    (void)key;
    why = "this build has no Windows protected store to open the value with";
    return false;
#endif
}

int scrubBackups(const std::string& settingsPath) {
    int scrubbed = 0;
    const fs::path target(settingsPath);
    const std::string stem = target.filename().string() + ".";
    const std::string sidecar = fs::path(sidecarPath(settingsPath)).filename().string();
    const fs::path dir = target.parent_path().empty() ? fs::path(".") : target.parent_path();
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        // EVERY copy of the settings file in its folder (L11, security review 1): the dated ".bak" the writer makes, the "<name>.before-import-<stamp>" an import keeps, the "<name>.before-reset-..."
        // a reset keeps, a hand-made "<name>.old". Anything that is not a JSON object holding a secret is left alone, and so is the protected copy itself.
        const std::string name = e.path().filename().string();
        if (name.rfind(stem, 0) != 0 || name == sidecar || name.size() == stem.size()) { continue; }
        std::error_code isFile;
        if (!e.is_regular_file(isFile)) { continue; }
        if (fs::file_size(e.path(), isFile) > 8u * 1024u * 1024u) { continue; }   // (a settings copy is a few kilobytes)
        if (name.size() >= 5 && name.compare(name.size() - 5, 5, ".vtmp") == 0) { continue; }
        const std::string text = slurp(e.path());
        json j = json::parse(text, nullptr, false);
        if (j.is_discarded() || !j.is_object()) { continue; }
        bool changed = false;
        for (Slot& sl : slotsOf(j)) {
            if (!sl.value->get<std::string>().empty()) { *sl.value = ""; changed = true; }
        }
        if (changed && writeAtomic(e.path(), dumpDoc(j))) { ++scrubbed; }
    }
    return scrubbed;
}

std::string splitForWrite(const std::string& settingsPath, const std::string& text, std::string& why, bool& kept) {
    why.clear();
    kept = false;
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { return text; }
    std::vector<Slot> slots = slotsOf(j);
    if (slots.empty()) { return text; }   // nothing of ours in this document
    bool refused = false;
    json items = readSidecar(settingsPath, &refused);
    const json before = items;
    bool changedDoc = false;
    std::set<std::string> present;
    for (Slot& sl : slots) {
        present.insert(sl.item);
        const std::string value = sl.value->get<std::string>();
        if (value.empty()) {
            // present and empty: the person cleared it - UNLESS the reader could not open the stored item (then the empty value is only its
            // stand-in, and erasing the item would destroy a secret that a later fix of the Windows side could have opened).
            if (!isUnreadableAt(settingsPath, sl.item)) { items.erase(sl.item); }
            continue;
        }
        std::string blob;
        std::string w;
        if (!protectValue(sl.item, value, blob, w)) {
            why = w;
            kept = true;      // nothing is lost: the value stays in the file
            continue;
        }
        items[sl.item] = blob;
        setUnreadable(settingsPath, sl.item, false);   // a new value replaces the one that could not be opened
        *sl.value = "";
        changedDoc = true;
    }
    // A plugin field that is no longer in the document at all (its settings were removed): its protected copy goes too.
    for (auto it = items.begin(); it != items.end();) {
        if (it.key().rfind("pluginSettings\x1f", 0) == 0 && present.count(it.key()) == 0) { it = items.erase(it); } else { ++it; }
    }
    // A copy that could not be read is left alone: `items` was built without what it holds, and the replace's own retry could otherwise outlast the hold and land.
    if (items != before && (refused || !writeSidecar(settingsPath, items))) {
        why = "the protected copy could not be written beside the settings file";
        kept = true;
        return text;      // nothing was taken out of the text
    }
    return changedDoc ? dumpDoc(j) : text;
}

std::string mergeAfterRead(const std::string& settingsPath, const std::string& text, bool& migrated, std::string& note) {
    migrated = false;
    note.clear();
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { return text; }
    bool refused = false;
    json items = readSidecar(settingsPath, &refused);
    std::vector<Slot> slots = slotsOf(j);
    clearUnreadableAt(settingsPath);   // this read decides afresh which items cannot be opened
    if (slots.empty() && items.empty()) { return text; }

    bool fileHadPlain = false;
    bool changedItems = false;
    std::vector<std::string> movedItems;
    auto addNote = [&](const std::string& item, const std::string& w) {
        note += (note.empty() ? "" : "; ") + labelOf(item) + ": " + w;   // names the field, never a value
    };
    // A sidecar that EXISTS but cannot be parsed may have held any of the secrets: every secret the document keeps (empty) is then unreadable too,
    // so a guard that depends on one (the web password) fails closed instead of starting with nothing.
    {
        const std::string raw = slurp(sidecarPath(settingsPath));
        if (!raw.empty()) {
            const json probe = json::parse(raw, nullptr, false);
            if (probe.is_discarded() || !probe.is_object() || !probe.contains("items") || !probe["items"].is_object()) {
                for (Slot& sl : slots) {
                    if (sl.value->get<std::string>().empty()) { setUnreadable(settingsPath, sl.item, true); }
                }
                addNote("the protected copy", "the file beside the settings is damaged");
            }
        }
    }
    for (Slot& sl : slots) {
        const std::string inFile = sl.value->get<std::string>();
        if (!inFile.empty()) {
            // A value still in the file as text: it wins (an older build wrote it, or a person pasted it) and is migrated.
            std::string blob;
            std::string w;
            if (protectValue(sl.item, inFile, blob, w)) { items[sl.item] = blob; changedItems = true; fileHadPlain = true; movedItems.push_back(sl.item); }
            else { addNote(sl.item, w); }
            continue;
        }
        if (items.contains(sl.item) && items[sl.item].is_string()) {
            std::string plain;
            std::string w;
            if (unprotectValue(sl.item, items[sl.item].get<std::string>(), plain, w)) { *sl.value = plain; }
            else { addNote(sl.item, w); setUnreadable(settingsPath, sl.item, true); }
        }
    }
    if (fileHadPlain) {
        // The file is rewritten without the plain values, once, and the older copies are scrubbed.
        bool ok = changedItems ? (!refused && writeSidecar(settingsPath, items)) : true;   // (as in splitForWrite)
        if (ok) {
            json stripped = json::parse(text, nullptr, false);
            for (Slot& sl : slotsOf(stripped)) {
                for (const std::string& m : movedItems) { if (m == sl.item) { *sl.value = ""; } }
            }
            ok = writeAtomic(fs::path(settingsPath), dumpDoc(stripped));
            if (ok) { scrubBackups(settingsPath); migrated = true; }
        }
        if (!ok) { note += (note.empty() ? "" : "; ") + std::string("the settings file could not be rewritten without its secrets"); }
    }
    return dumpDoc(j);
}

bool wasUnreadableAt(const std::string& settingsPath, const std::string& item) { return isUnreadableAt(settingsPath, item); }

bool wasUnreadable(const std::string& item) {
    std::lock_guard<std::mutex> lk(unreadableMutex());
    for (const auto& kv : unreadableMap()) {
        if (kv.second.count(item) != 0) { return true; }
    }
    return false;
}

void forget(const std::string& settingsPath) {
    clearUnreadableAt(settingsPath);
    std::error_code ec;
    fs::remove(sidecarPath(settingsPath), ec);
}

}  // namespace cascade::core::vault
