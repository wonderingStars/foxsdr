// net_post.cpp - see net_post.hpp for why this file exists at all.
//
// TWO HALVES. Everything above the "The Android transport" banner is compiled
// on EVERY platform and has no platform code in it: the request shapes, the
// URL split, the loopback rule, the scheme gate and the test hook. That is
// deliberate - it is the half tests/test_net_post.cpp can reach on a Linux
// host, and it is the half that decides what leaves the machine.
//
// Below the banner is the Java transport, and only its BODY is behind
// __ANDROID__ (which the NDK toolchain defines and a host compiler does not) -
// the same shape sink/audio_out_aaudio.cpp uses to stay host-compilable. The
// entry point androidNetPost() exists everywhere, applies the same gate and
// honours the same test hook, so a host test can drive the Android code path
// itself rather than a lookalike.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/net_post.hpp"

#include "core/diag_log.hpp"
#include "core/utf8_text.hpp"

#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#if defined(__ANDROID__)
// NO <android/log.h> any more: netNote below writes through diagLogf/diagWarnf
// only, and DiagLog is what reaches logcat on this platform.
#include <jni.h>
#endif

namespace cascade::core {

namespace {

// THE ONLY ACCOUNT ANYONE GETS OF A FAILED UPLOAD ON A PHONE. The diagnostics
// ring is memory-only in an Android build - android_main configures DiagLog
// with no file on purpose - and there is no console, so a transport that
// refused or failed would be invisible to the person holding the device and to
// anyone helping them. These lines also go to logcat, where `adb logcat -s
// FoxSDR` finds them. There are very few of them: arming, a refusal, a failure.
// A successful post says nothing, exactly as on every other platform.
//
// THE __android_log_print THAT USED TO BE HERE IS GONE, and that is a repair
// rather than a removal. DiagLog::write now copies every line to logcat under
// this same tag on Android (see core/diag_log.cpp for why a phone needs that
// and a desktop does not), so this function printed each of its notes TWICE -
// measured on the emulator, where "net: Java transport armed" appeared twice
// in one launch. One place decides what reaches logcat.
void netNote(bool warn, const char* fmt, ...) {
    std::string buf;
    va_list args;
    va_start(args, fmt);
    vformatUtf8(buf, fmt, args);
    va_end(args);
    if (warn) {
        diagWarnf("%s", buf.c_str());
    } else {
        diagLogf("%s", buf.c_str());
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// The two requests this program makes
// ---------------------------------------------------------------------------

NetPost telemetryPost(const std::string& url, const std::string& json) {
    NetPost p;
    p.url = url;
    p.body = json;
    p.contentType = "application/json";
    // 4 s / 6 s / 6 s - the numbers the WinHTTP branch has used since usage
    // reporting was written, and the ones the cpp-httplib branch was given to
    // match it. Short on purpose: this runs on a thread the destructor joins.
    p.connectTimeoutMs = 4000;
    p.readTimeoutMs = 6000;
    p.writeTimeoutMs = 6000;
#if defined(CASCADE_ANDROID)
    // See the comment on telemetryPost() in net_post.hpp. Narrow, Android
    // only, and unreachable without an explicit FOXSDR_TELEMETRY_URL naming a
    // loopback address.
    p.allowPlainLoopback = true;
#else
    p.allowPlainLoopback = false;
#endif
    p.userAgent = "FoxSDR-usage/1.0";
    return p;
}

NetPost crashPost(const std::string& url, const std::string& json) {
    NetPost p;
    p.url = url;
    p.body = json;
    p.contentType = "application/json";
    // 3 s / 5 s / 5 s, matching the WinHTTP and cpp-httplib uploaders. These
    // bound the worst case even when cancellation is never asked for.
    p.connectTimeoutMs = 3000;
    p.readTimeoutMs = 5000;
    p.writeTimeoutMs = 5000;
    p.allowPlainLoopback = true;
    p.userAgent = "FoxSDR-crash/1.0";
    return p;
}

// ---------------------------------------------------------------------------
// The gate
// ---------------------------------------------------------------------------

bool netPostLoopbackHost(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

bool netPostSplitUrl(const std::string& url, NetPostUrl& out) {
    out = NetPostUrl();
    const std::size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) { return false; }
    out.scheme = url.substr(0, schemeEnd);
    if (out.scheme.empty()) { return false; }
    out.port = (out.scheme == "https") ? 443 : 80;
    const std::string rest = url.substr(schemeEnd + 3);
    const std::size_t slash = rest.find('/');
    out.authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    out.target = (slash == std::string::npos) ? std::string("/") : rest.substr(slash);
    if (out.authority.empty()) { return false; }
    const std::size_t colon = out.authority.find(':');
    if (colon == std::string::npos) {
        out.host = out.authority;
    } else {
        out.host = out.authority.substr(0, colon);
        const std::string portText = out.authority.substr(colon + 1);
        if (portText.empty() || portText.find_first_not_of("0123456789") != std::string::npos) {
            return false;
        }
        const long p = std::strtol(portText.c_str(), nullptr, 10);
        if (p <= 0 || p > 65535) { return false; }
        out.port = static_cast<int>(p);
    }
    return !out.host.empty();
}

bool netPostAllowed(const NetPost& p) {
    if (p.url.empty() || p.body.empty()) { return false; }
    NetPostUrl u;
    if (!netPostSplitUrl(p.url, u)) { return false; }
    if (u.scheme == "https") { return true; }
    // Anything that is not https is refused outright unless it is plain http
    // to a loopback address AND the caller asked for that exception. A usage
    // report is not secret, but sending one in clear would put an install id
    // on the wire for any network in between to collect.
    if (!p.allowPlainLoopback) { return false; }
    return u.scheme == "http" && netPostLoopbackHost(u.host);
}

// ---------------------------------------------------------------------------
// The test seam
// ---------------------------------------------------------------------------

namespace {

std::mutex& hookMutex() {
    static std::mutex m;
    return m;
}

NetPostHook& hookSlot() {
    static NetPostHook h;
    return h;
}

}  // namespace

void setNetPostHookForTest(NetPostHook hook) {
    const std::lock_guard<std::mutex> lock(hookMutex());
    hookSlot() = std::move(hook);
}

NetPostResult runNetPostHook(const NetPost& p, bool& handled) {
    NetPostHook copy;
    {
        // Copied under the lock and called outside it: a transport runs on a
        // worker thread, and a hook that itself posted would otherwise
        // deadlock against a concurrent setNetPostHookForTest.
        const std::lock_guard<std::mutex> lock(hookMutex());
        copy = hookSlot();
    }
    handled = static_cast<bool>(copy);
    if (!handled) { return NetPostResult(); }
    return copy(p);
}

// ---------------------------------------------------------------------------
// A debuggable build posts nowhere - see the long comment in net_post.hpp
// ---------------------------------------------------------------------------

namespace {

std::atomic<bool> gDebuggableBuild{false};

}  // namespace

void setNetPostDebuggableBuild(bool debuggable) { gDebuggableBuild.store(debuggable); }

bool netPostDebuggableBuild() { return gDebuggableBuild.load(); }

bool netPostUploadsGoNowhere() {
    if (!gDebuggableBuild.load()) { return false; }
    // Read through getenv on every call rather than cached at init, and that
    // is deliberate: it is the SAME probe telemetryEndpoint() makes, so "where
    // this build would post" and "whether it may post at all" cannot drift
    // apart. An empty value counts as unset, matching every other reader of
    // this variable in the program.
    const char* sink = std::getenv("FOXSDR_TELEMETRY_URL");
    return sink == nullptr || sink[0] == '\0';
}

// ---------------------------------------------------------------------------
// The Android transport
// ---------------------------------------------------------------------------

namespace {

// The cancellation key. An int rather than a pointer, because what it names
// lives on the Java side (a HttpURLConnection in Net.java's in-flight map) and
// there is no C++ object to point at. Shared rather than Android-only so the
// skeleton below - publish, send, take - is the same code a host test drives
// and a device runs; only the "send" step differs.
int nextCallToken() {
    static std::atomic<int> next{1};
    int t = next.fetch_add(1);
    if (t <= 0) {  // wrapped: still a usable, non-zero key
        next.store(2);
        t = 1;
    }
    return t;
}

}  // namespace

#if defined(__ANDROID__)
namespace {

JavaVM* gVm = nullptr;
jobject gActivity = nullptr;       // global ref
jclass gNetClass = nullptr;        // global ref, resolved lazily
jmethodID gPostMethod = nullptr;
jmethodID gCancelMethod = nullptr;
std::mutex gJniMutex;

// Attaches this thread to the VM if it is not already attached. `detach` says
// whether the caller must detach when it is done: detaching a thread somebody
// else attached would pull the env out from under them.
JNIEnv* attach(bool& detach) {
    detach = false;
    if (gVm == nullptr) { return nullptr; }
    JNIEnv* env = nullptr;
    const jint got = gVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (got == JNI_OK && env != nullptr) { return env; }
    if (gVm->AttachCurrentThread(&env, nullptr) != JNI_OK) { return nullptr; }
    detach = true;
    return env;
}

// Clears a pending Java exception and says whether there was one. Every JNI
// call below is followed by this: a pending exception makes the NEXT JNI call
// undefined, which is how a missing method turns into a process abort instead
// of a failed upload.
bool failed(JNIEnv* env, const char* what) {
    if (env->ExceptionCheck() == JNI_FALSE) { return false; }
    env->ExceptionDescribe();
    env->ExceptionClear();
    netNote(true, "net: JNI %s threw; nothing sent", what);
    return true;
}

// Resolves com.foxsdr.app.Net THROUGH THE APPLICATION CLASS LOADER. See
// androidNetInit's comment in the header: FindClass() on a worker thread uses
// the system loader, which cannot see this application's own classes.
// Caller holds gJniMutex.
bool resolveNetClass(JNIEnv* env) {
    if (gNetClass != nullptr) { return true; }
    if (gActivity == nullptr) { return false; }

    jclass activityCls = env->GetObjectClass(gActivity);
    if (activityCls == nullptr || failed(env, "GetObjectClass(activity)")) { return false; }
    jmethodID getLoader =
        env->GetMethodID(activityCls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    if (getLoader == nullptr || failed(env, "getClassLoader id")) { return false; }
    jobject loader = env->CallObjectMethod(gActivity, getLoader);
    if (loader == nullptr || failed(env, "getClassLoader()")) { return false; }

    jclass loaderCls = env->FindClass("java/lang/ClassLoader");
    if (loaderCls == nullptr || failed(env, "FindClass(ClassLoader)")) { return false; }
    jmethodID loadClass =
        env->GetMethodID(loaderCls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    if (loadClass == nullptr || failed(env, "loadClass id")) { return false; }

    jstring name = env->NewStringUTF("com.foxsdr.app.Net");
    if (name == nullptr) { return false; }
    jobject cls = env->CallObjectMethod(loader, loadClass, name);
    env->DeleteLocalRef(name);
    if (cls == nullptr || failed(env, "loadClass(com.foxsdr.app.Net)")) { return false; }

    jmethodID post = env->GetStaticMethodID(
        static_cast<jclass>(cls), "post",
        "(Ljava/lang/String;[BLjava/lang/String;Ljava/lang/String;III)[I");
    if (post == nullptr || failed(env, "Net.post id")) { return false; }
    jmethodID cancel = env->GetStaticMethodID(static_cast<jclass>(cls), "cancel", "(I)V");
    if (cancel == nullptr || failed(env, "Net.cancel id")) { return false; }

    gNetClass = static_cast<jclass>(env->NewGlobalRef(cls));
    gPostMethod = post;
    gCancelMethod = cancel;
    return gNetClass != nullptr;
}

// Reads ApplicationInfo.flags & ApplicationInfo.FLAG_DEBUGGABLE off the
// activity. Answers FALSE on any failure, and that direction is chosen rather
// than defaulted: a build this could not identify is treated as a release
// build and is allowed to post. The alternative silences a real user's reports
// because one JNI call failed, and this call cannot realistically fail on a
// device where the rest of the transport works - it is two framework classes
// and a field.
// Caller holds gJniMutex.
bool readDebuggableFlag(JNIEnv* env) {
    if (gActivity == nullptr) { return false; }
    jclass ctxCls = env->FindClass("android/content/Context");
    if (ctxCls == nullptr || failed(env, "FindClass(Context)")) { return false; }
    jmethodID getInfo = env->GetMethodID(ctxCls, "getApplicationInfo",
                                         "()Landroid/content/pm/ApplicationInfo;");
    if (getInfo == nullptr || failed(env, "getApplicationInfo id")) { return false; }
    jobject info = env->CallObjectMethod(gActivity, getInfo);
    if (info == nullptr || failed(env, "getApplicationInfo()")) { return false; }

    jclass infoCls = env->FindClass("android/content/pm/ApplicationInfo");
    if (infoCls == nullptr || failed(env, "FindClass(ApplicationInfo)")) { return false; }
    jfieldID flagsId = env->GetFieldID(infoCls, "flags", "I");
    jfieldID debugId = env->GetStaticFieldID(infoCls, "FLAG_DEBUGGABLE", "I");
    if (flagsId == nullptr || debugId == nullptr || failed(env, "ApplicationInfo fields")) {
        return false;
    }
    const jint flags = env->GetIntField(info, flagsId);
    const jint debugBit = env->GetStaticIntField(infoCls, debugId);
    env->DeleteLocalRef(info);
    if (failed(env, "ApplicationInfo.flags")) { return false; }
    return (flags & debugBit) != 0;
}

}  // namespace

void androidNetInit(void* javaVm, void* activityObject) {
    const std::lock_guard<std::mutex> lock(gJniMutex);
    gVm = static_cast<JavaVM*>(javaVm);
    if (gVm == nullptr || activityObject == nullptr) { return; }
    bool detach = false;
    JNIEnv* env = attach(detach);
    if (env == nullptr) {
        gVm = nullptr;
        return;
    }
    // A global ref, because the activity object handed to android_main is a
    // local ref belonging to a frame that is long gone by the time a usage
    // report is sent.
    gActivity = env->NewGlobalRef(static_cast<jobject>(activityObject));
    // THE APPLICATION'S OWN DEBUGGABLE FLAG, read here because here is the one
    // place that has a Context to ask. Not BuildConfig.DEBUG and not a
    // compile-time macro: what decides is the flag the INSTALLED package
    // carries, which is what actually separates an APK a developer sideloaded
    // from one a user downloaded.
    //
    // getApplicationInfo() is declared on android.content.Context and the
    // activity is a Context; a method id resolved on the base class dispatches
    // virtually, which is ordinary JNI. FLAG_DEBUGGABLE is read from the class
    // rather than written as 0x2, so a magic number cannot go stale.
    const bool debuggable = readDebuggableFlag(env);
    setNetPostDebuggableBuild(debuggable);
    if (detach) { gVm->DetachCurrentThread(); }
    netNote(false, "net: Java transport armed (HttpsURLConnection over JNI)%s",
            debuggable ? "; this is a DEBUGGABLE build" : "");
}

bool androidNetReady() {
    const std::lock_guard<std::mutex> lock(gJniMutex);
    return gVm != nullptr && gActivity != nullptr;
}

namespace {

// The JNI half only. The gate, the hook and the cancellation skeleton around
// it live in androidNetPost() below, which is compiled on every platform.
NetPostResult javaPost(const NetPost& p, int token) {
    NetPostResult res;
    JNIEnv* env = nullptr;
    bool detach = false;
    {
        const std::lock_guard<std::mutex> lock(gJniMutex);
        if (gVm == nullptr) {
            netNote(true, "net: no Java VM registered; nothing sent");
            return res;
        }
        env = attach(detach);
        if (env == nullptr) { return res; }
        if (!resolveNetClass(env)) {
            if (detach) { gVm->DetachCurrentThread(); }
            return res;
        }
    }

    jstring url = env->NewStringUTF(p.url.c_str());
    jstring type = env->NewStringUTF(p.contentType.c_str());
    jstring agent = env->NewStringUTF(p.userAgent.c_str());
    jbyteArray body = env->NewByteArray(static_cast<jsize>(p.body.size()));
    if (url != nullptr && type != nullptr && agent != nullptr && body != nullptr) {
        env->SetByteArrayRegion(body, 0, static_cast<jsize>(p.body.size()),
                                reinterpret_cast<const jbyte*>(p.body.data()));
        if (!failed(env, "SetByteArrayRegion")) {
            res.attempted = true;
            jobject out = env->CallStaticObjectMethod(gNetClass, gPostMethod, url, body, type,
                                                      agent, p.connectTimeoutMs, p.readTimeoutMs,
                                                      token);
            if (failed(env, "Net.post")) {
                out = nullptr;
            }
            if (out == nullptr) {
                // Java refused the request before opening it (a URL it could
                // not parse, a scheme it would not take). Not an attempt.
                res.attempted = false;
                netNote(true, "net: Java refused %s before opening it; nothing sent",
                        p.url.c_str());
            } else {
                jint vals[2] = {0, 0};
                env->GetIntArrayRegion(static_cast<jintArray>(out), 0, 2, vals);
                if (!failed(env, "GetIntArrayRegion")) {
                    res.status = static_cast<int>(vals[0]);
                    res.retryAfterSeconds =
                        vals[1] > 0 ? static_cast<std::uint64_t>(vals[1]) : 0;
                }
                env->DeleteLocalRef(out);
                // Quiet on success, exactly as the other two transports are.
                // A status outside 2xx, or the 0 that means the connection
                // failed after the request was opened, is the only thing worth
                // a line - and on a phone it is the only account there is.
                if (res.status < 200 || res.status >= 300) {
                    netNote(true, "net: post to %s answered %d", p.url.c_str(), res.status);
                }
            }
        }
    }
    if (url != nullptr) { env->DeleteLocalRef(url); }
    if (type != nullptr) { env->DeleteLocalRef(type); }
    if (agent != nullptr) { env->DeleteLocalRef(agent); }
    if (body != nullptr) { env->DeleteLocalRef(body); }

    if (detach) { gVm->DetachCurrentThread(); }
    return res;
}

}  // namespace

void androidNetCancel(void* tokenHandle) {
    if (tokenHandle == nullptr) { return; }
    const int token = static_cast<int>(reinterpret_cast<intptr_t>(tokenHandle));
    const std::lock_guard<std::mutex> lock(gJniMutex);
    if (gVm == nullptr || gNetClass == nullptr || gCancelMethod == nullptr) { return; }
    bool detach = false;
    JNIEnv* env = attach(detach);
    if (env == nullptr) { return; }
    env->CallStaticVoidMethod(gNetClass, gCancelMethod, token);
    (void)failed(env, "Net.cancel");
    if (detach) { gVm->DetachCurrentThread(); }
}

#else  // __ANDROID__

namespace {

// The host build has no Java to reach. It still compiles the WHOLE skeleton
// below, which is the point of the seam: a test on this machine drives the
// Android entry point itself - gate, hook and cancellation - rather than a
// lookalike, and only this one step is missing.
NetPostResult javaPost(const NetPost& p, int token) {
    (void)p;
    (void)token;
    netNote(true, "net: the Java transport is Android-only; nothing sent");
    return NetPostResult();
}

}  // namespace

void androidNetInit(void* javaVm, void* activityObject) {
    (void)javaVm;
    (void)activityObject;
}

bool androidNetReady() { return false; }

void androidNetCancel(void* tokenHandle) { (void)tokenHandle; }

#endif  // __ANDROID__

// ONE SKELETON FOR BOTH BUILDS. The gate, the fake-transport hook and the
// publish/send/take cancellation dance are compiled identically on a phone and
// on a test machine; javaPost() above is the only step that differs.
NetPostResult androidNetPost(const NetPost& p, const NetPostCancel* cancel) {
    NetPostResult res;
    // THE GATE FIRST, before the hook: a request the rules refuse must never
    // be visible to a transport, real or fake.
    if (!netPostAllowed(p)) { return res; }

    // ...AND THE DEBUGGABLE-BUILD RULE SECOND, still before the hook and still
    // before any token is minted. Nothing is attempted, nothing is published
    // to the cancel, and the fake transport a test installs never sees the
    // request either - because "a development build sends nothing" has to be
    // true of every transport this door leads to, not only the real one.
    //
    // Said on EVERY refusal rather than once per process. logcat is a ring
    // buffer: a line printed at the first heartbeat and never again is gone by
    // the time anyone wonders why their dataset is empty, and one line per
    // report in a build that is by definition on a developer's desk is not a
    // cost worth optimising away.
    if (netPostUploadsGoNowhere()) {
        netNote(true,
                "net: debuggable build: uploads go nowhere unless FOXSDR_TELEMETRY_URL "
                "names a sink (dropping a %zu-byte report for %s)",
                p.body.size(), p.url.c_str());
        return res;
    }

    const int token = nextCallToken();
    if (cancel != nullptr && cancel->publish) {
        // A cancel that already landed means nothing is sent at all - not an
        // attempt, not a failure, cancelled.
        if (!cancel->publish(reinterpret_cast<void*>(static_cast<std::intptr_t>(token)))) {
            res.cancelled = true;
            return res;
        }
    }

    bool handled = false;
    const NetPostResult hooked = runNetPostHook(p, handled);
    res = handled ? hooked : javaPost(p, token);

    if (cancel != nullptr) {
        // Taken before anything reads the result, so a later cancel() finds
        // nullptr and touches a token this call has finished with - the same
        // ordering the cpp-httplib uploader uses around its ClientImpl.
        if (cancel->take) { cancel->take(); }
        if (!res.cancelled && res.status == 0 && cancel->cancelled && cancel->cancelled()) {
            res.cancelled = true;
        }
    }
    return res;
}

}  // namespace cascade::core
