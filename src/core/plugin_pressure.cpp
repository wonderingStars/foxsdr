// plugin_pressure.cpp - STUB written first so the tests can be seen to fail for the right reason (lane TB1, phase 1). Replaced below.
#include "core/plugin_pressure.hpp"

namespace cascade::core {

const char* useReasonWord(UseReason) { return ""; }
UseReason classifyUse(const PressureDecoder&, const PressureConfig&) { return UseReason::None; }
bool loadSampleShort(const PressureLoad&, std::uint64_t) { return false; }
PluginPressurePolicy::PluginPressurePolicy(PressureConfig cfg) : cfg_(cfg) {}
std::vector<PressureAction> PluginPressurePolicy::step(std::int64_t, const PressureLoad&, const std::vector<PressureDecoder>&) { return {}; }
bool PluginPressurePolicy::paused(const std::string&) const { return false; }
std::vector<std::string> PluginPressurePolicy::pausedIds() const { return {}; }
std::int64_t PluginPressurePolicy::roomAfterNowMs() const { return 0; }
std::string pausedPluginSentence(const std::string&) { return ""; }

}  // namespace cascade::core
