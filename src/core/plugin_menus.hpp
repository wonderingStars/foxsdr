// plugin_menus.hpp - THE TWO PLUGIN-MENU MODES (0.99.119; docs: the new window's DECODE panel and plugin pages).
//
// SIMPLE is one list of the installed plugins and one page for each. EXPERT is every row and window. The person picks with the switch at
// the top of the DECODE panel; the choice is the settings key "pluginMenus": "" never chosen, "simple", "expert". The usage record's
// "plugin_menus" says which of the two is in use (new window only), so that it can be counted.
//
// The two defaults below are ONE constant each so that either can be changed on its own. Nothing else may assume their values.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>

namespace cascade::core {

enum class PluginMenus { Simple, Expert };

// A profile that has never run this program: written into its settings during the first restore (engine_service.cpp).
inline constexpr PluginMenus kPluginMenusForNewProfile = PluginMenus::Simple;
// A profile that has a settings file and never chose: nothing is written for it, so this constant can still move it later.
inline constexpr PluginMenus kPluginMenusForExistingProfile = PluginMenus::Expert;

inline const char* pluginMenusWord(PluginMenus m) { return m == PluginMenus::Simple ? "simple" : "expert"; }

// The saved key as it is kept: only the two words; anything else reads as never chosen.
inline std::string pluginMenusSaved(const std::string& text) { return text == "simple" || text == "expert" ? text : std::string(); }

// The mode in use for a saved key.
inline PluginMenus effectivePluginMenus(const std::string& saved) {
    if (saved == "simple") { return PluginMenus::Simple; }
    if (saved == "expert") { return PluginMenus::Expert; }
    return kPluginMenusForExistingProfile;
}

}  // namespace cascade::core
