// SETUP MUST NOT BE ABLE TO DESTROY A USER'S DATA ON THE WAY IN (0.99.118: an update must never arrive as a fresh install; installer/cascade.iss).
//
// About one in five in-app updates to 0.99.117 came back as a new install with settings, and often plugins, gone. The cause was not proven, but the
// only code on the update path that deletes both of a user's folders is setup's "Clean install" (a wizard tick box; up to 0.99.115 a remembered one
// wiped with nothing ticked). So from 0.99.118: there is no tick box, only the explicit /CLEANINSTALL=1 switch asks for a clean install; what an
// INSTALL takes out of the way is RENAMED to a dated folder beside it, never deleted; and setup writes a log.
//
// WHAT THIS IS: a SOURCE test over the script's text and its [Code] call graph. It runs no setup program (a FoxSDR installer is never run on a
// person's own Windows account: Inno finds the real profile through Windows itself). The runs that need a real setup are in
// tests/test_installer_cleaninstall.ps1 and NEED A THROWAWAY MACHINE. Argument: the source root.
//
//   1  [Tasks] offers no clean install; nothing in the script reads such a task
//   2  SetupLogging=yes
//   3  a clean install is wanted for /CLEANINSTALL=1 and for nothing else
//   4  no code an INSTALL can reach deletes anything: no DelTree, DeleteFile or RemoveDir; the other-scope uninstaller is never told /CLEANDATA;
//      [InstallDelete] names no per-user folder
//   5  what the install does take out of the way is renamed to "<folder>-removed-<date and time>" (it reaches RenameFile)
//   6  UNINSTALL keeps its question (default No) and still removes on Yes; silent keeps
//   7  the remembered tick of an older setup is still stripped at both steps (a roll-back to such a setup must find nothing to act on)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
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

// A [Code] line without its // comment (a // inside a quoted Pascal string stays).
std::string withoutComment(const std::string& line) {
    bool inString = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\'') { inString = !inString; }
        if (!inString && line[i] == '/' && i + 1 < line.size() && line[i + 1] == '/') { return line.substr(0, i); }
    }
    return line;
}

// The lines of one [Section], without ';' comment lines (and, in [Code], without // comments).
std::vector<std::string> section(const std::string& iss, const std::string& name) {
    std::vector<std::string> out;
    bool in = false;
    for (const std::string& raw : linesOf(iss)) {
        std::size_t a = 0;
        while (a < raw.size() && (raw[a] == ' ' || raw[a] == '\t')) { ++a; }
        const std::string t = raw.substr(a);
        if (!t.empty() && t[0] == '[' && t.back() == ']') { in = (t == "[" + name + "]"); continue; }
        if (!in || t.empty() || t[0] == ';') { continue; }
        const std::string kept = name == "Code" ? withoutComment(raw) : raw;
        if (kept.find_first_not_of(" \t") != std::string::npos) { out.push_back(kept); }
    }
    return out;
}

std::string joined(const std::vector<std::string>& lines) {
    std::string s;
    for (const std::string& l : lines) { s += l + "\n"; }
    return s;
}

bool wordChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// `name` as a whole identifier, in any case (Pascal is not case sensitive).
bool names(const std::string& body, const std::string& name) {
    const std::string b = lower(body);
    const std::string n = lower(name);
    for (std::size_t at = b.find(n); at != std::string::npos; at = b.find(n, at + 1)) {
        const bool before = at == 0 || !wordChar(b[at - 1]);
        const bool after = at + n.size() >= b.size() || !wordChar(b[at + n.size()]);
        if (before && after) { return true; }
    }
    return false;
}

// The [Code] section's top-level functions and procedures: name -> the lines after the heading, up to the next heading.
std::map<std::string, std::string> routines(const std::vector<std::string>& code) {
    std::map<std::string, std::string> out;
    std::string current;
    for (const std::string& line : code) {
        for (const char* kind : {"function ", "procedure "}) {
            if (line.rfind(kind, 0) == 0) {
                std::size_t i = std::string(kind).size();
                current.clear();
                while (i < line.size() && wordChar(line[i])) { current += line[i++]; }
                out[current] = line.substr(i) + "\n";
                goto next;
            }
        }
        if (!current.empty()) { out[current] += line + "\n"; }
    next:;
    }
    return out;
}

std::set<std::string> reachable(const std::map<std::string, std::string>& all, const std::vector<std::string>& roots) {
    std::set<std::string> seen;
    std::vector<std::string> todo = roots;
    while (!todo.empty()) {
        const std::string at = todo.back();
        todo.pop_back();
        const auto it = all.find(at);
        if (it == all.end() || !seen.insert(at).second) { continue; }
        for (const auto& [other, body] : all) {
            (void)body;
            if (names(it->second, other)) { todo.push_back(other); }
        }
    }
    return seen;
}

void run(const fs::path& root) {
    const std::string iss = slurp(root / "installer" / "cascade.iss");
    const std::string rep = slurp(root / "installer" / "install-report.iss");
    CHECK(!iss.empty());
    const std::vector<std::string> code = section(iss, "Code");
    std::map<std::string, std::string> all = routines(code);
    // (install-report.iss is included inside [Code]; it has no section heading of its own)
    for (const auto& [n, body] : routines(linesOf(rep))) { all[n] = body; }
    CHECK(all.count("CurStepChanged") == 1);
    CHECK(all.count("CurUninstallStepChanged") == 1);

    // ---- 1. no tick box ----
    {
        const std::string tasks = joined(section(iss, "Tasks"));
        CHECK(has(tasks, "Name: \"desktopicon\""));   // (the section was found)
        CHECK(!has(lower(tasks), "cleaninstall"));
        CHECK(!has(lower(tasks), "clean install"));
        const std::string codeText = joined(code);
        CHECK(!names(codeText, "WizardIsTaskSelected"));
        CHECK(!names(codeText, "WizardSelectTasks"));
    }

    // ---- 2. setup writes a log ----
    CHECK(has(joined(section(iss, "Setup")), "SetupLogging=yes"));

    // ---- 3. only the explicit switch ----
    {
        const std::string body = all.count("CleanInstallWanted") ? all["CleanInstallWanted"] : std::string();
        CHECK(!body.empty());
        CHECK(has(body, "{param:cleaninstall|0}"));
        CHECK(!names(body, "WizardSilent"));
        std::string squeezed;
        for (const char c : body) { if (c != ' ' && c != '\n' && c != '\t') { squeezed += c; } }
        CHECK(has(squeezed, "begin" "Result:=ExpandConstant('{param:cleaninstall|0}')='1';" "end;"));
    }

    // ---- 4 and 5. what an install can reach ----
    {
        std::vector<std::string> installRoots;
        for (const auto& [n, body] : all) {
            (void)body;
            // Every Inno event function of the install side, by name; an event this script does not define is simply not there.
            for (const char* ev : {"InitializeSetup", "InitializeWizard", "DeinitializeSetup", "CurStepChanged", "CurPageChanged", "CurInstallProgressChanged",
                                   "NextButtonClick", "BackButtonClick", "CancelButtonClick", "ShouldSkipPage", "PrepareToInstall", "NeedRestart",
                                   "UpdateReadyMemo", "RegisterPreviousData", "CheckPassword", "GetCustomSetupExitCode"}) {
                if (lower(n) == lower(ev)) { installRoots.push_back(n); }
            }
        }
        CHECK(!installRoots.empty());
        const std::set<std::string> install = reachable(all, installRoots);
        CHECK(install.count("CurStepChanged") == 1);
        bool renames = false;
        for (const std::string& n : install) {
            const std::string& body = all.at(n);
            for (const char* destroyer : {"DelTree", "DeleteFile", "RemoveDir", "RemoveUserData", "DeleteDataTree"}) {
                const bool found = names(body, destroyer);
                if (found) { std::printf("FAIL an install can reach %s through %s\n", destroyer, n.c_str()); }
                CHECK(!found);
            }
            if (has(lower(body), "/cleandata")) { std::printf("FAIL an install can pass /CLEANDATA through %s\n", n.c_str()); }
            CHECK(!has(lower(body), "/cleandata"));
            renames = renames || names(body, "RenameFile");
        }
        CHECK(renames);
        std::string reach;
        for (const std::string& n : install) { reach += all.at(n); }
        CHECK(has(reach, "-removed-"));
        CHECK(has(reach, "CleanInstallWanted()"));
        // Run-time commands and the install-time delete list name nothing of the user's.
        for (const char* s : {"InstallDelete", "Run"}) {
            const std::string text = lower(joined(section(iss, s)));
            for (const char* userPlace : {"{userappdata}", "{localappdata}", "{userdocs}", "{%appdata", "{%localappdata", "{%userprofile", "/cleandata"}) {
                CHECK(!has(text, userPlace));
            }
        }
        // And an uninstall's delete list stays empty of them too (removal is the question's, below).
        CHECK(!has(lower(joined(section(iss, "UninstallDelete"))), "appdata"));
    }

    // ---- 6. uninstall keeps its question ----
    {
        const std::string& body = all.at("CurUninstallStepChanged");
        CHECK(has(body, "Also remove your FoxSDR settings and data?"));
        CHECK(has(body, "MB_YESNO or MB_DEFBUTTON2"));
        CHECK(has(body, "UninstallSilent"));
        CHECK(has(body, "{param:keepdata|0}"));
        const std::set<std::string> un = reachable(all, {"CurUninstallStepChanged"});
        CHECK(un.count("RemoveUserData") == 1);
        CHECK(un.count("DeleteDataTree") == 1);
        CHECK(names(all.at("DeleteDataTree"), "DelTree"));
    }

    // ---- 7. the remembered tick of an older setup ----
    {
        const std::string& step = all.at("CurStepChanged");
        CHECK(has(step, "ForgetCleanTask('ssPostInstall')"));
        CHECK(has(step, "ForgetCleanTask('ssDone')"));
        CHECK(all.count("ForgetCleanTask") == 1);
        if (all.count("ForgetCleanTask")) { CHECK(has(all.at("ForgetCleanTask"), "Inno Setup: Selected Tasks")); }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_installer_userdata\n");
    fs::path root = argc > 1 ? fs::path(argv[1]) : fs::current_path();
    if (argc <= 1) {
        while (!fs::exists(root / "installer" / "cascade.iss") && root.has_parent_path() && root != root.parent_path()) { root = root.parent_path(); }
    }
    run(root);
    return testSummary("test_installer_userdata");
}
