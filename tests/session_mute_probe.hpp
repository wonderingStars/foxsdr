// session_mute_probe.hpp - SCRATCH of the release lane REL (variant C, 3 Dec 2026): mute this process's own Windows audio session BEFORE any sound
// stream exists, prove that it is muted and that nothing of this process reaches the endpoint, and only then let the real output be used.
// Windows only. Everything is checked; the caller falls back to the null sound output when ok() is false.
#pragma once
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>

#include <cstdio>
#include <string>

namespace sessmute {

struct Probe {
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioSessionManager2* mgr = nullptr;
    ISimpleAudioVolume* vol = nullptr;       // kept alive: the session and its mute live as long as this reference
    IAudioMeterInformation* meter = nullptr;
    IAudioEndpointVolume* epVol = nullptr;
    BOOL oldMute = FALSE;
    bool haveOld = false;
    bool comInit = false;
    std::string why;
};

inline Probe& P() { static Probe p; return p; }

inline bool fail(const char* step, HRESULT hr) {
    char b[160];
    std::snprintf(b, sizeof(b), "%s failed, HRESULT 0x%08lX", step, static_cast<unsigned long>(hr));
    P().why = b;
    return false;
}

// 1. before any sound stream: the default render endpoint, this process's own (default) session, muted; read back.
inline bool muteOwnSession() {
    Probe& p = P();
    HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) { p.comInit = true; }
    else if (hr != RPC_E_CHANGED_MODE) { return fail("CoInitializeEx", hr); }
    hr = ::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&p.en));
    if (FAILED(hr)) { return fail("CoCreateInstance(MMDeviceEnumerator)", hr); }
    hr = p.en->GetDefaultAudioEndpoint(eRender, eMultimedia, &p.dev);
    if (FAILED(hr)) { return fail("GetDefaultAudioEndpoint", hr); }
    hr = p.dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&p.mgr));
    if (FAILED(hr)) { return fail("Activate(IAudioSessionManager2)", hr); }
    hr = p.mgr->GetSimpleAudioVolume(nullptr, 0, &p.vol);
    if (FAILED(hr)) { return fail("GetSimpleAudioVolume(nullptr, 0)", hr); }
    hr = p.vol->GetMute(&p.oldMute);
    if (FAILED(hr)) { return fail("ISimpleAudioVolume::GetMute (before)", hr); }
    p.haveOld = true;
    hr = p.vol->SetMute(TRUE, nullptr);
    if (FAILED(hr)) { return fail("ISimpleAudioVolume::SetMute(TRUE)", hr); }
    BOOL now = FALSE;
    hr = p.vol->GetMute(&now);
    if (FAILED(hr)) { return fail("ISimpleAudioVolume::GetMute (after)", hr); }
    if (now != TRUE) { p.why = "the session reads back as not muted"; return false; }
    hr = p.dev->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&p.meter));
    if (FAILED(hr)) { return fail("Activate(IAudioMeterInformation) of the endpoint", hr); }
    hr = p.dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&p.epVol));
    if (FAILED(hr)) { p.epVol = nullptr; }   // the endpoint's own mute is only printed when readable
    std::printf("session mute: set (was %d), read back 1; this process, default session, default render endpoint\n", p.oldMute ? 1 : 0);
    return true;
}

inline std::string imageName(DWORD pid) {
    std::string out = "?";
    if (pid == 0) { return "system sounds"; }
    if (HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        char buf[MAX_PATH] = {};
        DWORD n = MAX_PATH;
        if (::QueryFullProcessImageNameA(h, 0, buf, &n)) {
            const std::string full(buf, n);
            const std::size_t s = full.find_last_of("\\/");
            out = s == std::string::npos ? full : full.substr(s + 1);
        }
        ::CloseHandle(h);
    }
    return out;
}

// Every session of the default render endpoint: process, state, session mute, session peak (what the session's own meter reads).
inline int listSessions(const char* label, bool) {
    int ownMute = -1;
    Probe& p = P();
    std::printf("sessions %s:\n", label);
    if (p.mgr == nullptr) { std::printf("  (no session manager)\n"); return ownMute; }
    IAudioSessionEnumerator* se = nullptr;
    if (FAILED(p.mgr->GetSessionEnumerator(&se)) || se == nullptr) { std::printf("  (cannot enumerate)\n"); return ownMute; }
    int n = 0;
    se->GetCount(&n);
    for (int i = 0; i < n; ++i) {
        IAudioSessionControl* c = nullptr;
        if (FAILED(se->GetSession(i, &c)) || c == nullptr) { continue; }
        IAudioSessionControl2* c2 = nullptr;
        DWORD pid = 0;
        AudioSessionState st = AudioSessionStateInactive;
        c->GetState(&st);
        if (SUCCEEDED(c->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&c2))) && c2 != nullptr) { c2->GetProcessId(&pid); }
        BOOL mute = FALSE;
        float peak = -1.0f;
        if (ISimpleAudioVolume* v = nullptr; SUCCEEDED(c->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&v))) && v != nullptr) {
            v->GetMute(&mute);
            v->Release();
        }
        if (IAudioMeterInformation* m = nullptr; SUCCEEDED(c->QueryInterface(__uuidof(IAudioMeterInformation), reinterpret_cast<void**>(&m))) && m != nullptr) {
            m->GetPeakValue(&peak);
            m->Release();
        }
        std::printf("  pid %lu %-26s state %d  session mute %d  session peak %.6f\n", static_cast<unsigned long>(pid), imageName(pid).c_str(), static_cast<int>(st),
                    mute ? 1 : 0, static_cast<double>(peak));
        if (pid == ::GetCurrentProcessId()) { ownMute = mute ? 1 : 0; }
        if (c2 != nullptr) { c2->Release(); }
        c->Release();
    }
    se->Release();
    return ownMute;
}

// The endpoint's own peak meter (everything that reaches the loudspeakers, from every process), read `count` times `gapMs` apart; returns the largest.
inline float endpointPeaks(const char* label, int count, int gapMs) {
    Probe& p = P();
    float worst = 0.0f;
    std::printf("endpoint peak (%s):", label);
    for (int i = 0; i < count; ++i) {
        float v = -1.0f;
        if (p.meter != nullptr) { p.meter->GetPeakValue(&v); }
        std::printf(" %.6f", static_cast<double>(v));
        if (v > worst) { worst = v; }
        ::Sleep(static_cast<DWORD>(gapMs));
    }
    std::printf("\n");
    return worst;
}

inline void printEndpointMute() {
    Probe& p = P();
    BOOL m = FALSE;
    if (p.epVol != nullptr && SUCCEEDED(p.epVol->GetMute(&m))) { std::printf("endpoint (device) mute: %d\n", m ? 1 : 0); }
    else { std::printf("endpoint (device) mute: not readable\n"); }
}

inline void printOwnMute(const char* label) {
    Probe& p = P();
    BOOL m = FALSE;
    if (p.vol != nullptr && SUCCEEDED(p.vol->GetMute(&m))) { std::printf("own session mute (%s): %d\n", label, m ? 1 : 0); }
    else { std::printf("own session mute (%s): not readable\n", label); }
}

inline void restoreAndRelease() {
    Probe& p = P();
    if (p.vol != nullptr && p.haveOld) { p.vol->SetMute(p.oldMute, nullptr); }
    if (p.vol != nullptr) { p.vol->Release(); p.vol = nullptr; }
    if (p.meter != nullptr) { p.meter->Release(); p.meter = nullptr; }
    if (p.epVol != nullptr) { p.epVol->Release(); p.epVol = nullptr; }
    if (p.mgr != nullptr) { p.mgr->Release(); p.mgr = nullptr; }
    if (p.dev != nullptr) { p.dev->Release(); p.dev = nullptr; }
    if (p.en != nullptr) { p.en->Release(); p.en = nullptr; }
}

}  // namespace sessmute
#endif
