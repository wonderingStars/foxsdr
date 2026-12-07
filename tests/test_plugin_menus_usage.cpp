// test_plugin_menus_usage.cpp - THE USAGE RECORD'S "plugin_menus" (0.99.119): "simple" or "expert", in a record of the NEW window and nowhere
// else, and never any other text. Whether a record is built and sent at all is not this field's business: the Usage gates are the engine's
// (tests/test_plugin_menus_profile.cpp reads the journal of a real service with Usage on and off).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>

#include "core/telemetry.hpp"
#include "nlohmann/json.hpp"
#include "test_check.hpp"

namespace {

std::string fieldOf(const std::string& window, const std::string& menus, bool& present) {
    cascade::core::TelemetryReport r;
    r.installId = "0000000000000000";
    r.window = window;
    r.pluginMenus = menus;
    const nlohmann::json j = nlohmann::json::parse(r.toJson(), nullptr, false);
    CHECK(j.is_object());
    present = j.is_object() && j.contains("plugin_menus");
    return present ? j["plugin_menus"].get<std::string>() : std::string();
}

}  // namespace

int main() {
    bool present = false;
    CHECK(fieldOf("new", "simple", present) == "simple" && present);
    CHECK(fieldOf("new", "expert", present) == "expert" && present);
    // the classic window has no such choice
    fieldOf("legacy", "simple", present);
    CHECK(!present);
    fieldOf("", "expert", present);
    CHECK(!present);
    // only the two words leave the machine
    fieldOf("new", "", present);
    CHECK(!present);
    fieldOf("new", "C:\\Users\\someone\\settings", present);
    CHECK(!present);
    fieldOf("new", "Simple", present);
    CHECK(!present);
    return testSummary("test_plugin_menus_usage");
}
