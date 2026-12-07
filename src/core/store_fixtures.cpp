// store_fixtures.cpp - the plugin store served from a folder for a bounded run (store_fixtures.hpp). SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/store_fixtures.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <system_error>
#include <algorithm>
#include <vector>

#include "core/plugin_host.hpp"
#include "core/plugin_repo.hpp"

namespace cascade::core {

bool serveStoreFixtures(const std::string& folder) {
    namespace fs = std::filesystem;
    const fs::path root(std::u8string(folder.begin(), folder.end()));
    std::error_code ec;
    if (folder.empty() || !fs::is_directory(root, ec)) { return false; }
    // A SLOW CATALOGUE (store_fixtures.hpp): how long each index waits before it answers.
    int slowMs = 0;
    if (const char* s = std::getenv("FOXSDR_STORE_FIXTURES_SLOW_MS"); s != nullptr) { slowMs = std::clamp(std::atoi(s), 0, 10000); }
    PluginRepo::setTransportForTest([root, slowMs](const std::string& url, std::uint64_t maxBytes, const std::function<bool(const void*, std::size_t)>& sink,
                                                   std::string& error) {
        static const std::string kHead = "https://fixtures.invalid/";
        const std::string rest = url.rfind(kHead, 0) == 0 ? url.substr(kHead.size()) : std::string();
        if (rest.empty() || rest.find("..") != std::string::npos || rest.find(':') != std::string::npos || rest.front() == '/' || rest.front() == '\\') {
            error = "this run serves the plugin store from a fixture folder only";
            return false;
        }
        if (slowMs > 0 && rest.ends_with(".json")) { std::this_thread::sleep_for(std::chrono::milliseconds(slowMs)); }
        std::ifstream in(root / fs::path(std::u8string(rest.begin(), rest.end())), std::ios::binary);
        if (!in) {
            error = "the server does not have that file (HTTP 404)";
            return false;
        }
        const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (body.size() > maxBytes) {
            error = "the fixture is over the cap";
            return false;
        }
        return sink(body.data(), body.size());
    });
    return true;
}

std::string pluginFolderFiles() {
    namespace fs = std::filesystem;
    std::vector<std::string> names;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(PluginHost::defaultPluginDir(), ec)) {
        const std::string name = e.path().filename().string();
        // (a module's half-written download is "<module file>.<pid>.part"; the catalogue's own "catalogue.json.part" is not a module)
        const bool modulePart = e.path().extension() == ".part" && name.find("-abi") != std::string::npos;
        if (PluginHost::hasPluginExtension(name) || modulePart) { names.push_back(name); }
    }
    std::sort(names.begin(), names.end());
    std::string out;
    for (const std::string& n : names) { out += n + ";"; }
    return out.empty() ? std::string("-") : out;
}

}  // namespace cascade::core
