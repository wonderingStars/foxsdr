// THE INSTALLER STARTS FOXSDR AS THE ORDINARY USER, SHIPS THE FIRST-RUN SETUP'S DATA, AND ADDS NOTHING THAT CAN BE REMEMBERED (0.99.121, lane IN1).
//
// The first-run setup is a window inside foxsdr-slint.exe: the installer's end-of-install tick starts the ordinary program, and the program shows setup
// only on a new profile. Setup must NEVER run elevated (an elevated setup would put the user's plugins into Program Files), and the installer IS
// elevated (PrivilegesRequired=admin), so the one [Run] entry that starts the program must start it with the credentials of the user who launched Setup:
// Inno Setup's own help (ISetup.chm, topic "[Run] section", flag runasoriginaluser) says that is "the (normally non-elevated) credentials of the user
// that started Setup initially", and that it is already the default for an entry with postinstall; the flag is written out so the script says it.
//
// WHAT THIS IS: a SOURCE test over installer/cascade.iss, installer/msix/build-msix.ps1, the two Linux packaging scripts and the two launchers that start a
// downloaded installer. It runs no setup program and starts nothing. Argument: the source root.
//
//   1  every [Run] entry that starts the program says runasoriginaluser, none says runascurrentuser, and the tick is still postinstall + nowait + skipifsilent
//   2  nothing is REMEMBERED that could change a later update (0.99.115 history, ForgetCleanTask): [Tasks] holds exactly the desktop icon and none of its
//      entries is "checkedonce"; no [Run] entry is bound to a task, component or check; none passes the program a parameter (so nothing forces setup to
//      show); the protocol handler passes only the address
//   3  the setup data ships in the Windows installer without failing a build where the folder is absent
//   4  the Store package script copies it, guarded (the build must not fail where the folder is absent)
//   5  both Linux packaging scripts copy it, guarded
//   6  the two launchers of a downloaded installer pass no parameters and ask for no elevation of their own (the plain "open" verb only), so the
//      installer's own manifest is the only elevation and the update path adds no switch that could force setup
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "test_check.hpp"

namespace fs = std::filesystem;

namespace {

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

bool has(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

std::string lower(std::string s) {
    for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return s;
}

std::vector<std::string> linesOf(const std::string& text) {
    std::vector<std::string> out;
    std::string line;
    for (const char c : text) {
        if (c == '\n') { out.push_back(line); line.clear(); } else if (c != '\r') { line += c; }
    }
    out.push_back(line);
    return out;
}

std::string trimmed(const std::string& s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) { ++a; }
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) { --b; }
    return s.substr(a, b - a);
}

// The entry lines of one [Section] (no ';' comment lines, no preprocessor lines).
std::vector<std::string> section(const std::string& iss, const std::string& name) {
    std::vector<std::string> out;
    bool in = false;
    for (const std::string& raw : linesOf(iss)) {
        const std::string t = trimmed(raw);
        if (!t.empty() && t[0] == '[' && t.back() == ']') { in = (t == "[" + name + "]"); continue; }
        if (!in || t.empty() || t[0] == ';' || t[0] == '#') { continue; }
        out.push_back(t);
    }
    return out;
}

// The value of one parameter of an entry ("Flags: a b; Name: x" -> "a b"); empty when the entry has no such parameter. A value ends at the next ';' outside quotes.
std::string param(const std::string& entry, const std::string& key) {
    const std::string at = key + ": ";
    std::size_t i = 0;
    for (;;) {
        i = entry.find(at, i);
        if (i == std::string::npos) { return std::string(); }
        if (i == 0 || entry[i - 1] == ' ' || entry[i - 1] == ';') { break; }
        ++i;
    }
    i += at.size();
    bool quoted = false;
    std::size_t j = i;
    for (; j < entry.size(); ++j) {
        if (entry[j] == '"') { quoted = !quoted; }
        if (!quoted && entry[j] == ';') { break; }
    }
    return trimmed(entry.substr(i, j - i));
}

std::set<std::string> flagsOf(const std::string& entry) {
    std::set<std::string> out;
    std::string word;
    for (const char c : param(entry, "Flags") + " ") {
        if (c == ' ') { if (!word.empty()) { out.insert(lower(word)); word.clear(); } } else { word += c; }
    }
    return out;
}

// The source with comments and the insides of string literals blanked to spaces (same length): the pattern of test_installer_wiring.
std::string codeOnly(const std::string& s) {
    std::string out = s;
    enum { Code, Line, Block, Str, Chr } st = Code;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const char n = i + 1 < s.size() ? s[i + 1] : '\0';
        const auto blank = [&](std::size_t k) {
            if (s[k] != '\n' && s[k] != '\r') { out[k] = ' '; }
        };
        switch (st) {
            case Code:
                if (c == '/' && n == '/') { st = Line; blank(i); }
                else if (c == '/' && n == '*') { st = Block; blank(i); blank(i + 1); ++i; }
                else if (c == '"') { st = Str; }
                else if (c == '\'') {
                    const bool sep = i > 0 && std::isalnum(static_cast<unsigned char>(s[i - 1])) && std::isalnum(static_cast<unsigned char>(n));
                    if (!sep) { st = Chr; }
                }
                break;
            case Line:
                if (c == '\n') { st = Code; } else { blank(i); }
                break;
            case Block:
                if (c == '*' && n == '/') { blank(i); blank(i + 1); ++i; st = Code; } else { blank(i); }
                break;
            case Str:
                if (c == '\\') { blank(i); if (i + 1 < s.size()) { blank(++i); } }
                else if (c == '"') { st = Code; }
                else { blank(i); }
                break;
            case Chr:
                if (c == '\\') { blank(i); if (i + 1 < s.size()) { blank(++i); } }
                else if (c == '\'') { st = Code; }
                else { blank(i); }
                break;
        }
    }
    return out;
}

// The text of the function whose definition starts with `signature` (braces matched in the blanked code); empty when it is not found.
std::string bodyOf(const std::string& code, const std::string& signature) {
    const std::size_t at = code.find(signature);
    if (at == std::string::npos) { return std::string(); }
    const std::size_t open = code.find_first_of("{;", at);
    if (open == std::string::npos || code[open] != '{') { return std::string(); }
    int depth = 0;
    for (std::size_t i = open; i < code.size(); ++i) {
        if (code[i] == '{') { ++depth; }
        if (code[i] == '}' && --depth == 0) { return code.substr(open, i - open + 1); }
    }
    return std::string();
}

// True when a line of a script that is not a comment line names `needle`.
bool anyLineHas(const std::string& text, const std::string& needle) {
    for (const std::string& l : linesOf(text)) {
        const std::string t = trimmed(l);
        if (!t.empty() && t[0] != '#' && t[0] != ';' && has(t, needle)) { return true; }
    }
    return false;
}

// One launcher of a downloaded installer: one ShellExecuteExW, no parameters, the plain "open" verb (read from the raw text of the same function).
void checkLauncher(const char* what, const std::string& raw, const char* signature) {
    const std::string body = bodyOf(codeOnly(raw), signature);
    CHECK(!body.empty());
    if (body.empty()) { std::printf("  %s: function not found\n", what); return; }
    CHECK(has(body, "ShellExecuteExW("));
    if (has(body, "lpParameters")) { std::printf("FAIL %s passes parameters to the installer\n", what); }
    CHECK(!has(body, "lpParameters"));
    const std::size_t at = raw.find(signature);
    const std::size_t end = raw.find("\n}\n", at);
    const std::string fn = raw.substr(at, end == std::string::npos ? std::string::npos : end - at);
    CHECK(has(fn, "sei.lpVerb = L\"open\""));
    CHECK(!has(lower(fn), "\"runas\""));
}

void run(const fs::path& root) {
    const std::string iss = slurp(root / "installer" / "cascade.iss");
    CHECK(!iss.empty());

    // ---- 1. the program is started as the user who started Setup ----
    {
        const std::vector<std::string> runs = section(iss, "Run");
        CHECK(!runs.empty());
        int starts = 0;
        for (const std::string& e : runs) {
            const std::set<std::string> fl = flagsOf(e);
            if (has(param(e, "Filename"), "{app}\\{#AppExe}")) {
                ++starts;
                if (!fl.count("runasoriginaluser")) { std::printf("FAIL the [Run] entry that starts the program lacks runasoriginaluser: %s\n", e.c_str()); }
                CHECK(fl.count("runasoriginaluser") == 1u);
                CHECK(fl.count("postinstall") == 1u);
                CHECK(fl.count("nowait") == 1u);
                CHECK(fl.count("skipifsilent") == 1u);
            }
            // No entry of any kind may run with Setup's own (administrator) credentials.
            if (fl.count("runascurrentuser")) { std::printf("FAIL a [Run] entry says runascurrentuser: %s\n", e.c_str()); }
            CHECK(fl.count("runascurrentuser") == 0u);
        }
        CHECK(starts == 1);
    }

    // ---- 2. nothing remembered, nothing forced ----
    {
        std::set<std::string> tasks;
        for (const std::string& e : section(iss, "Tasks")) {
            tasks.insert(param(e, "Name"));
            CHECK(flagsOf(e).count("checkedonce") == 0u);   // "checkedonce" is a REMEMBERED choice
        }
        const std::set<std::string> only = {"\"desktopicon\""};
        if (tasks != only) { std::printf("FAIL [Tasks] is not exactly the desktop icon (%zu entries)\n", tasks.size()); }
        CHECK(tasks == only);
        for (const std::string& e : section(iss, "Run")) {
            if (!param(e, "Tasks").empty()) { std::printf("FAIL a [Run] entry is bound to a task: %s\n", e.c_str()); }
            CHECK(param(e, "Tasks").empty());
            CHECK(param(e, "Check").empty());
            CHECK(param(e, "Components").empty());
            if (!param(e, "Parameters").empty()) { std::printf("FAIL a [Run] entry passes the program parameters: %s\n", e.c_str()); }
            CHECK(param(e, "Parameters").empty());
        }
        // The protocol handler passes the address and nothing else.
        int handlers = 0;
        for (const std::string& e : section(iss, "Registry")) {
            if (has(e, "shell\\open\\command")) {
                ++handlers;
                CHECK(has(e, "ValueData: \"\"\"{app}\\{#AppExe}\"\" \"\"%1\"\"\""));
            }
        }
        CHECK(handlers == 1);
    }

    // ---- 3. the setup data in the Windows installer ----
    {
        bool found = false;
        for (const std::string& e : section(iss, "Files")) {
            if (!has(e, "resources\\setup\\*.json")) { continue; }
            found = true;
            CHECK(param(e, "DestDir") == "\"{app}\\resources\\setup\"");
            const std::set<std::string> fl = flagsOf(e);
            // The build must not fail where the folder is absent: Inno's own flag for a missing source.
            if (!fl.count("skipifsourcedoesntexist")) { std::printf("FAIL the setup data entry fails a build where resources\\setup is absent\n"); }
            CHECK(fl.count("skipifsourcedoesntexist") == 1u);
            CHECK(fl.count("ignoreversion") == 1u);
        }
        if (!found) { std::printf("FAIL [Files] ships no resources\\setup\\*.json\n"); }
        CHECK(found);
    }

    // ---- 4. the Store package script ----
    {
        const std::string msix = slurp(root / "installer" / "msix" / "build-msix.ps1");
        CHECK(!msix.empty());
        const bool names = anyLineHas(msix, "resources\\setup");
        if (!names) { std::printf("FAIL build-msix.ps1 does not copy resources\\setup\n"); }
        CHECK(names);
        // guarded: the copy sits under a Test-Path test of the source folder, and a missing folder is a note, not a Fail
        const bool guarded = anyLineHas(msix, "Test-Path -LiteralPath $setupSrc");
        if (!guarded) { std::printf("FAIL build-msix.ps1 copies resources\\setup without testing that it exists\n"); }
        CHECK(guarded);
        CHECK(!anyLineHas(msix, "Fail \"no setup data"));
    }

    // ---- 5. Linux packaging ----
    for (const char* rel : {"installer/linux/build-appimage.sh", "tools/package-linux-tarball.sh"}) {
        const std::string sh = slurp(root / rel);
        CHECK(!sh.empty());
        const bool names = anyLineHas(sh, "resources/setup");
        if (!names) { std::printf("FAIL %s does not copy resources/setup\n", rel); }
        CHECK(names);
        const bool guarded = anyLineHas(sh, "[ -d \"$REPO_ROOT/resources/setup\" ]") || anyLineHas(sh, "[ -d \"$here/resources/setup\" ]");
        if (!guarded) { std::printf("FAIL %s copies resources/setup without testing that it exists\n", rel); }
        CHECK(guarded);
    }

    // ---- 6. the update path ----
    checkLauncher("AppWindow::launchInstaller", slurp(root / "src" / "gui" / "app_window.cpp"), "bool AppWindow::launchInstaller(");
    checkLauncher("shellOpenInstaller", slurp(root / "src" / "slint" / "host_duties.cpp"), "bool shellOpenInstaller(");
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_installer_setup_start\n");
    fs::path root = argc > 1 ? fs::path(argv[1]) : fs::current_path();
    if (argc <= 1) {
        while (!fs::exists(root / "installer" / "cascade.iss") && root.has_parent_path() && root != root.parent_path()) { root = root.parent_path(); }
    }
    run(root);
    return testSummary("test_installer_setup_start");
}
