// test_plugin_load_words.cpp - what the plugin list says when Windows refused to load a plugin file (lane KM1, 0.99.121; core/plugin_load_words.hpp).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>

#include "core/plugin_load_words.hpp"
#include "test_check.hpp"

using namespace cascade::core::pluginload;

int main() {
    // every listed code gets its own plain sentence, which starts by saying WINDOWS refused and ends with a full stop
    const unsigned long listed[] = {2, 3, 5, 8, 14, 126, 127, 193, 225, 226, 577, 1114, 1260};
    for (const unsigned long c : listed) {
        const std::string s = windowsRefusedSentence(c);
        CHECK(s.rfind("Windows refused to load this plugin", 0) == 0 && s.back() == '.');
        CHECK(s.find("error") == std::string::npos);   // a listed code is said in words, not as a number
    }
    CHECK(windowsRefusedSentence(126) == "Windows refused to load this plugin: a file the plugin needs could not be found.");
    CHECK(windowsRefusedSentence(193) == "Windows refused to load this plugin: the file is not a valid program file for this PC.");
    CHECK(windowsRefusedSentence(577) == "Windows refused to load this plugin: it cannot verify the file's digital signature.");
    CHECK(windowsRefusedSentence(5) != windowsRefusedSentence(126));
    // an unlisted code: the general sentence and the number
    CHECK(windowsRefusedSentence(31337) == "Windows refused to load this plugin (error 31337).");
    // no code (the loader gave none): empty, and the line is the old one
    CHECK(windowsRefusedSentence(0).empty());
    CHECK(loadRefusedLine(0, "libfoo.so: cannot open shared object file") == "cannot be loaded as a module: libfoo.so: cannot open shared object file");
    // the line: the plain sentence, then what Windows said, unchanged
    CHECK(loadRefusedLine(126, "The specified module could not be found. (error 126)") ==
          "Windows refused to load this plugin: a file the plugin needs could not be found. Windows said: The specified module could not be found. (error 126)");
    CHECK(loadRefusedLine(31337, "x").find("Windows said: x") != std::string::npos);
    return testSummary("test_plugin_load_words");
}
