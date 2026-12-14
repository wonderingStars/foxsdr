// plugin_load_words.hpp - WHAT THE PLUGIN LIST SAYS WHEN WINDOWS REFUSED TO LOAD A PLUGIN FILE (lane KM1, 0.99.121; ledger row 105, five groups of the `pluginload` report, 12 Dec on 0.99.119).
//
// Until now the line read "cannot be loaded as a module: <the system's own text> (error N)": the system's text in the PC's language and a number, nothing that said what to do or
// even that Windows was the one that said no. Now the line starts with one plain sentence made from the code and ends with what Windows itself said. Every code below is one whose
// meaning was read on Microsoft's own pages (System Error Codes, 0-499 / 500-999 / 1000-1299, learn.microsoft.com/en-us/windows/win32/debug/system-error-codes--0-499- and its
// two neighbours); the sentence says what the page says and no more. A code that is not listed gets the general sentence and the number.
// NOTHING IS SENT: this text is shown on the plugin list on this PC. The `pluginload` report still carries the word "os-refused" alone (whether it should carry the code is the owner's call).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::pluginload {

// "" for no code (0: the loader gave none, as on Linux).
inline std::string windowsRefusedSentence(unsigned long code) {
    switch (code) {
        case 0: return std::string();
        case 2:     // ERROR_FILE_NOT_FOUND: "The system cannot find the file specified."
        case 3:     // ERROR_PATH_NOT_FOUND: "The system cannot find the path specified."
            return i18n::tr("Windows refused to load this plugin: it cannot find the plugin's file, or a file the plugin needs.");
        case 5:     // ERROR_ACCESS_DENIED: "Access is denied."
            return i18n::tr("Windows refused to load this plugin: access to the file was denied.");
        case 8:     // ERROR_NOT_ENOUGH_MEMORY
        case 14:    // ERROR_OUTOFMEMORY
            return i18n::tr("Windows refused to load this plugin: there was not enough memory.");
        case 126:   // ERROR_MOD_NOT_FOUND: "The specified module could not be found."
            return i18n::tr("Windows refused to load this plugin: a file the plugin needs could not be found.");
        case 127:   // ERROR_PROC_NOT_FOUND: "The specified procedure could not be found."
            return i18n::tr("Windows refused to load this plugin: a file on this PC lacks a function the plugin needs.");
        case 193:   // ERROR_BAD_EXE_FORMAT: "%1 is not a valid Win32 application."
            return i18n::tr("Windows refused to load this plugin: the file is not a valid program file for this PC.");
        case 225:   // ERROR_VIRUS_INFECTED
        case 226:   // ERROR_VIRUS_DELETED
            return i18n::tr("Windows refused to load this plugin: it reports that the file contains a virus or unwanted software.");
        case 577:   // ERROR_INVALID_IMAGE_HASH: "Windows cannot verify the digital signature for this file."
            return i18n::tr("Windows refused to load this plugin: it cannot verify the file's digital signature.");
        case 1114:  // ERROR_DLL_INIT_FAILED: "A dynamic link library (DLL) initialization routine failed."
            return i18n::tr("Windows refused to load this plugin: its start-up code failed.");
        case 1260:  // ERROR_ACCESS_DISABLED_BY_POLICY: "This program is blocked by group policy."
            return i18n::tr("Windows refused to load this plugin: this program is blocked by group policy.");
        default:
            return formatText(i18n::tr("Windows refused to load this plugin (error %lu)."), code);
    }
}

// The whole line for the plugin list: with a code, the plain sentence and then what Windows said; without one (Linux), the old line.
inline std::string loadRefusedLine(unsigned long code, const std::string& systemText) {
    const std::string plain = windowsRefusedSentence(code);
    if (plain.empty()) { return "cannot be loaded as a module: " + systemText; }
    return plain + " " + formatText(i18n::tr("Windows said: %s"), systemText.c_str());
}

}  // namespace cascade::core::pluginload
