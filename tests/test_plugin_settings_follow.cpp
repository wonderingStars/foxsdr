// test_plugin_settings_follow.cpp - A PLUGIN'S SETTINGS FOLLOW ITS CATALOGUE ID, NOT ITS NAME (0.99.118, lane E22).
//
// The store files a plugin's settings under the plugin's display NAME (so they survive an update, which changes the file name, and so that a
// settings file stays readable by every earlier FoxSDR). A plugin that is RENAMED therefore found nothing. core/plugin_settings_follow.hpp
// is the rule that carries them across; it is pure, and this file holds it:
//   N1  the first sight of a plugin records the name its settings are filed under, and moves nothing;
//   N2  a rename copies every setting to the new name, keeps the old entry, and happens ONCE;
//   N3  what is already under the new name is never overwritten;
//   N4  two plugins that once shared a display name do not take each other's settings;
//   N5  only a plugin with a known catalogue id moves anything;
//   N6  the one rename made before FoxSDR kept this record (ble-advertising, "Bluetooth LE Advertising" to "Drone Tracking") is known to it,
//       for the official catalogue only, and not while another plugin is using the old name;
//   N7  the store's limits hold: a carry never pushes the store past what a reload keeps;
//   N8  the record itself survives a save and a load, junk is dropped, and the settings are in the file exactly where 0.99.117 reads them.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "core/config.hpp"
#include "core/plugin_api.hpp"
#include "core/plugin_settings_follow.hpp"
#include "test_check.hpp"

using cascade::core::followPluginSettings;
using cascade::core::PluginIdentity;
using cascade::core::PluginNameHistory;
using cascade::core::PluginSettingsMap;
using cascade::core::SettingsFollowPlan;

namespace fs = std::filesystem;

namespace {

PluginSettingsMap withEntry(const std::string& name) {
    PluginSettingsMap m;
    m[name]["station"] = "IO91";
    m[name]["zone"] = "A";
    return m;
}

void testFirstSight() {
    std::printf("[N1] first sight\n");
    const PluginSettingsMap settings = withEntry("Old Name");
    PluginNameHistory history;
    const SettingsFollowPlan plan = followPluginSettings(settings, history, {{"thing", "Old Name"}}, {"Old Name"});
    CHECK(plan.carries.empty());
    CHECK(plan.refused.empty());
    CHECK(history.size() == 1u);
    CHECK((history["thing"] == std::vector<std::string>{"Old Name"}));
}

void testRename() {
    std::printf("[N2] a rename\n");
    PluginSettingsMap settings = withEntry("Old Name");
    PluginNameHistory history{{"thing", {"Old Name"}}};
    const SettingsFollowPlan plan = followPluginSettings(settings, history, {{"thing", "New Name"}}, {"New Name"});
    CHECK(plan.carries.size() == 1u);
    if (plan.carries.size() == 1u) {
        CHECK(plan.carries[0].id == "thing");
        CHECK(plan.carries[0].from == "Old Name");
        CHECK(plan.carries[0].to == "New Name");
    }
    CHECK((history["thing"] == std::vector<std::string>{"Old Name", "New Name"}));

    // Through the live store, as the engine applies it: every key is there under the new name, the old entry is untouched, the store
    // says it changed (so the host saves) and the plugin's own counter moves (so a running instance reads again).
    cascade::core::PluginApiCore core(nullptr);
    core.loadSettings(settings);
    const std::uint64_t gen = core.settingsGeneration();
    const std::uint64_t seq = core.settingsUiSeq("New Name");
    CHECK(core.adoptSettings("Old Name", "New Name"));
    const PluginSettingsMap after = core.settingsSnapshot();
    CHECK(after.count("Old Name") == 1u);
    CHECK(after.count("New Name") == 1u);
    if (after.count("Old Name") == 1u && after.count("New Name") == 1u) { CHECK(after.at("Old Name") == after.at("New Name")); }
    CHECK(core.settingsGeneration() != gen);
    CHECK(core.settingsUiSeq("New Name") != seq);

    // ONCE: the same scan again carries nothing - even after the user has cleared every setting under the new name, which is how a
    // second carry would show (the old values coming back).
    CHECK(followPluginSettings(after, history, {{"thing", "New Name"}}, {"New Name"}).carries.empty());
    PluginSettingsMap cleared = after;
    cleared.erase("New Name");
    CHECK(followPluginSettings(cleared, history, {{"thing", "New Name"}}, {"New Name"}).carries.empty());
}

void testNeverOverwrites() {
    std::printf("[N3] what is under the new name stays\n");
    PluginSettingsMap settings = withEntry("Old Name");
    settings["New Name"]["station"] = "JO01";
    PluginNameHistory history{{"thing", {"Old Name"}}};
    CHECK(followPluginSettings(settings, history, {{"thing", "New Name"}}, {"New Name"}).carries.empty());
    CHECK((history["thing"] == std::vector<std::string>{"Old Name", "New Name"}));
    cascade::core::PluginApiCore core(nullptr);
    core.loadSettings(settings);
    CHECK(!core.adoptSettings("Old Name", "New Name"));
    CHECK(core.settingsSnapshot().at("New Name").at("station") == "JO01");
    CHECK(core.settingsSnapshot().at("New Name").size() == 1u);
    // ...and nothing to adopt is not an adoption.
    CHECK(!core.adoptSettings("Nobody", "Somebody"));
    CHECK(core.settingsSnapshot().count("Somebody") == 0u);
}

void testSharedName() {
    std::printf("[N4] a name two plugins shared\n");
    // Both were once filed under "Radio Log": the one entry holds a mixture, or the other's. Neither may walk off with it.
    PluginSettingsMap settings = withEntry("Radio Log");
    PluginNameHistory history{{"log-a", {"Radio Log"}}, {"log-b", {"Radio Log"}}};
    const SettingsFollowPlan plan =
        followPluginSettings(settings, history, {{"log-a", "A Log"}, {"log-b", "Radio Log"}}, {"A Log", "Radio Log"});
    CHECK(plan.carries.empty());
    CHECK(plan.refused.size() == 1u);
    if (plan.refused.size() == 1u) { CHECK(plan.refused[0].id == "log-a" && plan.refused[0].from == "Radio Log"); }
    // The other having LEFT the name later does not make it the first one's.
    PluginNameHistory moved{{"log-a", {"Radio Log"}}, {"log-b", {"Radio Log", "B Log"}}};
    PluginSettingsMap both = withEntry("Radio Log");
    both["B Log"]["station"] = "x";
    CHECK(followPluginSettings(both, moved, {{"log-a", "A Log"}, {"log-b", "B Log"}}, {"A Log", "B Log"}).carries.empty());

    // A NEW plugin that takes a name in the same scan its owner leaves it: the record says whose the settings were.
    PluginNameHistory one{{"log-a", {"Radio Log"}}};
    const SettingsFollowPlan take =
        followPluginSettings(withEntry("Radio Log"), one, {{"log-b", "Radio Log"}, {"log-a", "A Log"}}, {"Radio Log", "A Log"});
    CHECK(take.carries.size() == 1u);
    if (take.carries.size() == 1u) { CHECK(take.carries[0].id == "log-a" && take.carries[0].to == "A Log"); }
}

void testUnknownId() {
    std::printf("[N5] no catalogue id\n");
    PluginNameHistory history;
    CHECK(followPluginSettings(withEntry("Old Name"), history, {{"", "New Name"}}, {"New Name"}).carries.empty());
    CHECK(history.empty());
    // The same id found twice in one scan under two names: which is the rename? Neither is judged.
    PluginNameHistory two{{"thing", {"Old Name"}}};
    CHECK(followPluginSettings(withEntry("Old Name"), two, {{"thing", "New Name"}, {"thing", "Other Name"}}, {"New Name", "Other Name"})
              .carries.empty());
    CHECK((two["thing"] == std::vector<std::string>{"Old Name"}));
}

void testKnownRename() {
    std::printf("[N6] the rename made before the record existed\n");
    const PluginSettingsMap settings = withEntry("Bluetooth LE Advertising");
    {
        PluginNameHistory history;
        const SettingsFollowPlan p =
            followPluginSettings(settings, history, {{"ble-advertising", "Drone Tracking"}}, {"Drone Tracking"});
        CHECK(p.carries.size() == 1u);
        if (p.carries.size() == 1u) { CHECK(p.carries[0].from == "Bluetooth LE Advertising" && p.carries[0].to == "Drone Tracking"); }
        CHECK((history["ble-advertising"] == std::vector<std::string>{"Drone Tracking"}));
    }
    {
        // A plugin SITE's module of the same id is not the official one (the key carries the site).
        PluginNameHistory history;
        const std::string site = cascade::core::pluginIdentityKey("https://example.org/index.json", "ble-advertising");
        CHECK(site != "ble-advertising");
        CHECK(followPluginSettings(settings, history, {{site, "Drone Tracking"}}, {"Drone Tracking"}).carries.empty());
    }
    CHECK(cascade::core::pluginIdentityKey("", "ble-advertising") == "ble-advertising");
    {
        // Another loaded plugin is using the old name: those may be its settings.
        PluginNameHistory history;
        CHECK(followPluginSettings(settings, history, {{"ble-advertising", "Drone Tracking"}},
                                   {"Drone Tracking", "Bluetooth LE Advertising"})
                  .carries.empty());
    }
    {
        // Still the old plugin: only recorded.
        PluginNameHistory history;
        CHECK(followPluginSettings(settings, history, {{"ble-advertising", "Bluetooth LE Advertising"}}, {"Bluetooth LE Advertising"})
                  .carries.empty());
    }
}

void testLimit() {
    std::printf("[N7] the store's limit\n");
    PluginSettingsMap full;
    for (std::size_t i = 0; i < cascade::core::kMaxSettingsPlugins; ++i) { full["p" + std::to_string(i)]["k"] = "v"; }
    cascade::core::PluginApiCore core(nullptr);
    core.loadSettings(full);
    CHECK(!core.adoptSettings("p1", "A New Name"));
    CHECK(core.settingsSnapshot().size() == cascade::core::kMaxSettingsPlugins);
}

void testConfig() {
    std::printf("[N8] in the settings file\n");
    const fs::path dir = fs::temp_directory_path() /
                         ("foxsdr_settings_follow_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const std::string path = (dir / "config.json").string();
    cascade::core::AppConfig out;
    out.pluginSettings["Old Name"]["station"] = "IO91";
    out.pluginSettings["New Name"]["station"] = "IO91";
    out.pluginSettingsNames["thing"] = {"Old Name", "New Name"};
    std::string err;
    CHECK(cascade::core::ConfigStore::save(path, out, err));
    cascade::core::AppConfig in;
    CHECK(cascade::core::ConfigStore::load(path, in, err));
    CHECK((in.pluginSettingsNames == out.pluginSettingsNames));
    // WHERE AN EARLIER FOXSDR READS THEM: "pluginSettings", by name, the old entry still there. 0.99.117 ignores the new key.
    const std::string text = cascade::core::ConfigStore::serialize(out);
    CHECK(text.find("\"pluginSettingsNames\"") != std::string::npos);
    CHECK(in.pluginSettings.at("Old Name").at("station") == "IO91");
    CHECK(in.pluginSettings.at("New Name").at("station") == "IO91");

    // Junk in a hand-edited file is dropped, and the lists are bounded (the newest names are the ones kept).
    std::FILE* f = std::fopen(path.c_str(), "wb");
    CHECK(f != nullptr);
    if (f != nullptr) {
        std::fputs("{\"pluginSettingsNames\":{\"a\":[\"One\",5,\"\",\"Two\"],\"b\":7,\"c\":[],\"\":[\"x\"],"
                   "\"d\":[\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\",\"10\"]}}",
                   f);
        std::fclose(f);
    }
    cascade::core::AppConfig junk;
    CHECK(cascade::core::ConfigStore::load(path, junk, err));
    CHECK(junk.pluginSettingsNames.size() == 2u);
    CHECK((junk.pluginSettingsNames["a"] == std::vector<std::string>{"One", "Two"}));
    CHECK(junk.pluginSettingsNames["d"].size() == cascade::core::kMaxPluginNameHistory);
    CHECK(!junk.pluginSettingsNames["d"].empty() && junk.pluginSettingsNames["d"].back() == "10");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    testFirstSight();
    testRename();
    testNeverOverwrites();
    testSharedName();
    testUnknownId();
    testKnownRename();
    testLimit();
    testConfig();
    return testSummary("test_plugin_settings_follow");
}
