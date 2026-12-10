// A WINDOW WITH A UI AUTOMATION CLIENT ON IT (lane SP2, 0.99.121): foxsdr-slint, bounded and on a scratch profile, while this process holds a UI Automation
// client on its window (the way a screen reader or the tablet text-input service does): the client reads the window's whole element tree over and over and
// keeps focus and structure event handlers registered until the program has ended. The program must end with exit code 0 and without a Rust panic on its stderr.
//
// WHY: 0.99.119 reported one ending with exit code 0xC0000409 and "thread '<name>' panicked at <path>:47:5: assertion failed: !impl_ptr.is_null()", which is the
// AccessKit Windows window procedure (accesskit_windows 0.34.0 subclass.rs, linked into slint_cpp.dll) running for a window whose "AccessKitAdapter" property was
// gone. A UI Automation client is what makes that procedure do real work: every WM_GETOBJECT builds the window's accessibility tree through Slint.
//
// NOTHING is shown on a desktop somebody sits at: the test refuses unless it runs on a desktop that is not the interactive one (the GUI gate's hidden desktop,
// tests/gui_desktop_guard.hpp), sends no input, and the program under test is silent (the null sound output), on a scratch profile and with no report leaving.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "test_check.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <uiautomationclient.h>

#include "gui_desktop_guard.hpp"
#include "silent_run.hpp"
#endif

namespace fs = std::filesystem;

#if defined(_WIN32)
namespace {

void setEnv(const char* name, const std::string& value) {
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
    _putenv_s(name, value.c_str());
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string desktopName() {
    const HDESK d = ::GetThreadDesktop(::GetCurrentThreadId());
    wchar_t name[256] = {};
    DWORD need = 0;
    if (d == nullptr || !::GetUserObjectInformationW(d, UOI_NAME, name, sizeof(name), &need)) { return std::string(); }
    std::string out;
    for (const wchar_t* c = name; *c != 0; ++c) { out.push_back(static_cast<char>(*c)); }
    return out;
}

struct Find {
    DWORD pid = 0;
    HWND hwnd = nullptr;
};

BOOL CALLBACK pick(HWND h, LPARAM lp) {
    Find* f = reinterpret_cast<Find*>(lp);
    DWORD pid = 0;
    ::GetWindowThreadProcessId(h, &pid);
    if (pid != f->pid) { return TRUE; }
    wchar_t cls[64] = {};
    ::GetClassNameW(h, cls, 63);
    const std::wstring c(cls);
    if (c == L"ConsoleWindowClass" || c == L"IME" || c.rfind(L"MSCTFIME", 0) == 0) { return TRUE; }
    if (::GetWindow(h, GW_OWNER) != nullptr) { return TRUE; }
    f->hwnd = h;
    return FALSE;
}

// The client: a thread of its own in the multithreaded apartment. It finds the program's window, takes the element, and then reads the whole tree and the
// element's names again and again (each read is a WM_GETOBJECT answered by the program's accessibility adapter), with a focus handler and a structure
// handler registered, until `stop` is set. Counts what it read.
struct Client {
    DWORD pid = 0;
    volatile bool stop = false;
    int closeAfterReads = 0;   // > 0: after this many tree reads the window is asked to close (WM_CLOSE posted to it), as the close button does
    bool closed = false;
    int reads = 0;
    long elements = 0;
    bool attached = false;
};

class Sink : public IUIAutomationFocusChangedEventHandler, public IUIAutomationStructureChangedEventHandler {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --refs_; if (r == 0) { delete this; } return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == __uuidof(IUnknown) || id == __uuidof(IUIAutomationFocusChangedEventHandler)) { *out = static_cast<IUIAutomationFocusChangedEventHandler*>(this); }
        else if (id == __uuidof(IUIAutomationStructureChangedEventHandler)) { *out = static_cast<IUIAutomationStructureChangedEventHandler*>(this); }
        else { *out = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE HandleFocusChangedEvent(IUIAutomationElement*) override { ++events; return S_OK; }
    HRESULT STDMETHODCALLTYPE HandleStructureChangedEvent(IUIAutomationElement*, StructureChangeType, SAFEARRAY*) override { ++events; return S_OK; }
    volatile long events = 0;

private:
    ULONG refs_ = 1;
};

void clientMain(Client* c) {
    if (FAILED(::CoInitializeEx(nullptr, COINIT_MULTITHREADED))) { return; }
    IUIAutomation* uia = nullptr;
    if (SUCCEEDED(::CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation), reinterpret_cast<void**>(&uia))) && uia != nullptr) {
        IUIAutomationElement* root = nullptr;
        Sink* sink = new Sink();
        bool handlers = false;
        const auto began = std::chrono::steady_clock::now();
        while (!c->stop) {
            if (root == nullptr) {
                Find f;
                f.pid = c->pid;
                ::EnumWindows(&pick, reinterpret_cast<LPARAM>(&f));
                if (f.hwnd != nullptr && SUCCEEDED(uia->ElementFromHandle(f.hwnd, &root)) && root != nullptr) {
                    c->attached = true;
                    if (!handlers) {
                        uia->AddFocusChangedEventHandler(nullptr, static_cast<IUIAutomationFocusChangedEventHandler*>(sink));
                        uia->AddStructureChangedEventHandler(root, TreeScope_Subtree, nullptr, static_cast<IUIAutomationStructureChangedEventHandler*>(sink));
                        handlers = true;
                    }
                }
            }
            if (root != nullptr) {
                IUIAutomationCondition* all = nullptr;
                IUIAutomationElementArray* arr = nullptr;
                if (SUCCEEDED(uia->CreateTrueCondition(&all)) && all != nullptr) {
                    if (SUCCEEDED(root->FindAll(TreeScope_Subtree, all, &arr)) && arr != nullptr) {
                        int n = 0;
                        arr->get_Length(&n);
                        c->elements += n;
                        for (int i = 0; i < n && i < 40; ++i) {
                            IUIAutomationElement* e = nullptr;
                            if (SUCCEEDED(arr->GetElement(i, &e)) && e != nullptr) {
                                BSTR name = nullptr;
                                e->get_CurrentName(&name);
                                if (name != nullptr) { ::SysFreeString(name); }
                                e->Release();
                            }
                        }
                        arr->Release();
                    }
                    all->Release();
                }
                ++c->reads;
                if (c->closeAfterReads > 0 && c->reads >= c->closeAfterReads && !c->closed) {
                    Find g;
                    g.pid = c->pid;
                    ::EnumWindows(&pick, reinterpret_cast<LPARAM>(&g));
                    if (g.hwnd != nullptr) { ::PostMessageW(g.hwnd, WM_CLOSE, 0, 0); c->closed = true; }
                }
            }
            ::Sleep(root != nullptr ? 150 : 100);
            if (std::chrono::steady_clock::now() - began > std::chrono::seconds(180)) { break; }
        }
        if (handlers) { uia->RemoveAllEventHandlers(); }
        if (root != nullptr) { root->Release(); }
        sink->Release();
        uia->Release();
    }
    ::CoUninitialize();
}

struct Run {
    bool started = false;
    DWORD exitCode = 0;
    std::string out;
    int reads = 0;
    long elements = 0;
    bool attached = false;
    bool closed = false;
};

Run runWithClient(const fs::path& dir, const std::string& tag, const std::string& args, int closeAfterReads = 0) {
    Run r;
    const fs::path diag = dir / (tag + "-diag");
    std::error_code ec;
    fs::create_directories(diag, ec);
    const fs::path cfg = dir / (tag + ".json");
    {
        std::ofstream f(cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"sourceKind\": \"siggen\", \"mainView\": \"receiver\", \"volume\": 0, "
             "\"diagnosticsEnabled\": false }\n";
    }
    std::string why;
    if (!silent_run::silenceSettingsFile(cfg, why)) {
        std::printf("  REFUSED to start the program, its settings would not be silent: %s\n", why.c_str());
        return r;
    }
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_DIAG_DIR", diag.string());

    const fs::path log = dir / (tag + ".out");
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    const HANDLE out = ::CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) { return r; }
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    std::string cmd = std::string("\"") + FOXSDR_SLINT_EXE + "\" " + args;
    if (!::CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        ::CloseHandle(out);
        return r;
    }
    r.started = true;
    Client client;
    client.pid = pi.dwProcessId;
    client.closeAfterReads = closeAfterReads;
    std::thread t(clientMain, &client);
    const DWORD w = ::WaitForSingleObject(pi.hProcess, 120000);
    client.stop = true;
    t.join();
    if (w != WAIT_OBJECT_0) { ::TerminateProcess(pi.hProcess, 99); }
    ::GetExitCodeProcess(pi.hProcess, &r.exitCode);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(out);
    r.out = readFile(log);
    r.reads = client.reads;
    r.elements = client.elements;
    r.attached = client.attached;
    r.closed = client.closed;
    return r;
}

}  // namespace
#endif

int main() {
    std::printf("test_slint_uia_exit\n");
#if !defined(_WIN32)
    ++g_checksSkipped;
    std::printf("SKIP: test_slint_uia_exit is about the Windows accessibility adapter\n");
    return testSummary("test_slint_uia_exit");
#else
    const cascade::testguard::Verdict v = cascade::testguard::judge(desktopName(), std::getenv("FOXSDR_ALLOW_VISIBLE_GUI_TESTS"));
    if (!v.allowed) {
        ++g_checksSkipped;
        std::printf("SKIP: test_slint_uia_exit opens a window and holds a UI Automation client on it: %s\n", v.message.c_str());
        return testSummary("test_slint_uia_exit");
    }
    const fs::path dir = fs::temp_directory_path() / ("foxsdr-slint-uia-" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "profile" / "AppData" / "Roaming", ec);
    fs::create_directories(dir / "profile" / "AppData" / "Local", ec);
    setEnv("USERPROFILE", (dir / "profile").string());
    setEnv("APPDATA", (dir / "profile" / "AppData" / "Roaming").string());
    setEnv("LOCALAPPDATA", (dir / "profile" / "AppData" / "Local").string());
    setEnv("FOXSDR_INSTANCE_SCOPE", "sp2uia" + std::to_string(::GetCurrentProcessId()));
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }

    std::printf("a window read by a UI Automation client ends in order\n");
    {
        const Run r = runWithClient(dir, "uia", "--frames 600");
        std::printf("  client attached=%d, %d tree reads, %ld elements; program exit code 0x%lX\n", r.attached ? 1 : 0, r.reads, r.elements, static_cast<unsigned long>(r.exitCode));
        CHECK(r.started);
        CHECK(r.attached);                                        // the client really reached the window (otherwise the test proves nothing)
        CHECK(r.reads >= 3);
        CHECK(r.out.find("panicked at") == std::string::npos);    // no Rust panic: the AccessKit assert would be here
        CHECK(r.out.find("impl_ptr") == std::string::npos);
        CHECK(r.exitCode == 0);
        if (r.exitCode != 0 || r.out.find("panicked at") != std::string::npos) {
            const std::size_t from = r.out.size() > 1500 ? r.out.size() - 1500 : 0;
            std::printf("  --- the program's last output ---\n%s\n", r.out.substr(from).c_str());
        }
    }

    // THE WAY A PERSON ENDS IT: the window is asked to close (what the close button posts) while the client is still reading it. Slint hides the window, the event loop
    // ends, and Slint's hidden-window clean-up drops the window's AccessKit adapter while the window itself lives on: the order in which the adapter is taken from under
    // the window procedures. The frame bound is far away, so only the close ends this run.
    std::printf("a window read by a UI Automation client and then closed ends in order\n");
    {
        const Run r = runWithClient(dir, "uia-close", "--frames 20000", 6);
        std::printf("  client attached=%d, closed=%d, %d tree reads, %ld elements; program exit code 0x%lX\n", r.attached ? 1 : 0, r.closed ? 1 : 0, r.reads, r.elements, static_cast<unsigned long>(r.exitCode));
        CHECK(r.started);
        CHECK(r.attached);
        CHECK(r.closed);
        CHECK(r.out.find("panicked at") == std::string::npos);
        CHECK(r.out.find("impl_ptr") == std::string::npos);
        CHECK(r.exitCode == 0);
        if (r.exitCode != 0 || r.out.find("panicked at") != std::string::npos) {
            const std::size_t from = r.out.size() > 1500 ? r.out.size() - 1500 : 0;
            std::printf("  --- the program's last output ---\n%s\n", r.out.substr(from).c_str());
        }
    }
    fs::remove_all(dir, ec);
    return testSummary("test_slint_uia_exit");
#endif
}
