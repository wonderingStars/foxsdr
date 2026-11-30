// THE LAST STEP OF A VERIFIED DOWNLOAD: putting the file in place (PluginRepo::fetchVerifiedFile - the app update, a plugin helper, a companion
// program). The owner's own update of 2026-11-26 failed here and said why in the worst possible way: the update setup he had already started was
// still running, so the new download could not be renamed over its .exe, and the message read "cannot move the verified file into place: The
// operation completed successfully." - fs::remove of the .part had written its success over the rename's error.
//
//   B1  the error a failed move reports is the MOVE's error.
//   B2  a target that is in use is tried again for a short, bounded time, so a program that is just closing (or a scanner that has the new file
//       open for a moment) does not fail the download; a target that stays in use still fails, in bounded time, and a cancel ends the wait.
//
// The bytes come from PluginRepo's transport seam, so no network is used; the hash, the .part file and the rename run for real. On Windows the
// "in use" cases use a really running program (tests/fixtures/update_setup_fixture.cpp, copied to the target's name) and a really open handle.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_repo.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <thread>

#include "fixture_process.hpp"
#include "test_check.hpp"

#ifdef _WIN32
#include <process.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

using cascade::core::PluginRepo;
namespace fs = std::filesystem;

namespace {

const std::string kNewBytes = "MZ the new installer's bytes";
const char* const kUrl = "https://foxsdr.com/download/foxsdr-setup-9.9.9.exe";

std::string readAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct Attempt {
    bool ok = false;
    std::string error;
    PluginRepo::FetchFailure why = PluginRepo::FetchFailure::None;
    long long ms = 0;
};

Attempt fetchTo(const fs::path& dest, std::atomic<bool>* cancel = nullptr) {
    std::string sha;
    std::string hashError;
    CHECK(PluginRepo::sha256Hex(kNewBytes.data(), kNewBytes.size(), sha, hashError));
    Attempt a;
    const auto t0 = std::chrono::steady_clock::now();
    a.ok = PluginRepo::fetchVerifiedFile(kUrl, sha, dest.string(), 1024 * 1024, a.error, nullptr, cancel, &a.why);
    a.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  fetch: ok=%d ms=%lld error=\"%s\"\n", a.ok ? 1 : 0, a.ms, a.error.c_str());
    return a;
}

bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

// What every failed move must say, whatever made it fail.
void checkSaysTheMovesError(const Attempt& a) {
    CHECK(!a.ok);
    CHECK(a.why == PluginRepo::FetchFailure::Place);
    CHECK(contains(a.error, "cannot move the verified file into place: "));
#ifdef _WIN32
    const std::string successText = std::system_category().message(0);   // "The operation completed successfully."
#else
    const std::string successText = "Success";
#endif
    CHECK(!contains(a.error, successText));
}

fs::path freshDir(const char* name) {
    const fs::path d = fs::temp_directory_path() / ("foxsdr-fetch-place-" + std::to_string(TEST_GETPID())) / name;
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d, ec);
    return d;
}

// --- B1, on every platform: a target no file can be renamed over -------------
void testAFailedMoveSaysItsOwnError() {
    std::printf("-- a failed move reports the move's own error\n");
    const fs::path dir = freshDir("b1");
    const fs::path dest = dir / "target-is-a-folder";
    fs::create_directories(dest / "not-empty");

    // The same rename, made here, is the answer the message must carry.
    const fs::path probe = dir / "probe";
    { std::ofstream(probe, std::ios::binary) << "x"; }
    std::error_code expected;
    fs::rename(probe, dest, expected);
    CHECK(static_cast<bool>(expected));

    const Attempt a = fetchTo(dest);
    checkSaysTheMovesError(a);
    CHECK(contains(a.error, expected.message()));
    CHECK(!fs::exists(dir / "target-is-a-folder.part"));
    CHECK(fs::is_directory(dest));
    // A folder in the way is not "the file is in use": no waiting for it to go.
    CHECK(a.ms < 1000);
}

#ifdef _WIN32

// --- B1, the owner's case: the target is a program that is running -----------
void testARunningTargetFailsHonestlyAndInBoundedTime(const fs::path& fixture) {
    std::printf("-- the target is a running program that stays running\n");
    const fs::path dir = freshDir("running");
    // NOT a setup's name: ctest runs tests side by side, and test_update_setup must be the only one that has a "setup" running.
    const fs::path dest = dir / "held-program.exe";
    fs::copy_file(fixture, dest);
    const std::string before = readAll(dest);
    testfixture::RunningCopy setup;
    CHECK(setup.start(dest, 60000));

    const Attempt a = fetchTo(dest);
    CHECK(setup.running());                       // the case really was "still running" throughout
    checkSaysTheMovesError(a);
    CHECK(contains(a.error, std::system_category().message(ERROR_ACCESS_DENIED)) ||
          contains(a.error, std::system_category().message(ERROR_SHARING_VIOLATION)));
    CHECK(!fs::exists(dir / "held-program.exe.part"));
    CHECK(readAll(dest) == before);               // the running program's file is untouched
    // B2: it tried again for a while (not one attempt), and gave up in bounded time.
    CHECK(a.ms >= 1500);
    CHECK(a.ms < 15000);
}

// --- B2: a program that is just closing --------------------------------------
void testAProgramThatClosesIsWaitedFor(const fs::path& fixture) {
    std::printf("-- the target is a running program that exits during the wait\n");
    const fs::path dir = freshDir("closing");
    const fs::path dest = dir / "held-program.exe";
    fs::copy_file(fixture, dest);
    testfixture::RunningCopy setup;
    CHECK(setup.start(dest, 700));

    const Attempt a = fetchTo(dest);
    CHECK(a.ok);
    CHECK(a.why == PluginRepo::FetchFailure::None);
    CHECK(a.error.empty());
    CHECK(readAll(dest) == kNewBytes);
    CHECK(!fs::exists(dir / "held-program.exe.part"));
}

// --- B2: a handle without delete sharing (a scanner, an indexer) -------------
void testAHandleThatClosesIsWaitedFor() {
    std::printf("-- the target is held open without delete sharing, then released\n");
    const fs::path dir = freshDir("handle");
    const fs::path dest = dir / "held.bin";
    { std::ofstream(dest, std::ios::binary) << "old"; }
    HANDLE h = ::CreateFileW(dest.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    std::thread releaser([h] {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        ::CloseHandle(h);
    });
    const Attempt a = fetchTo(dest);
    releaser.join();
    CHECK(a.ok);
    CHECK(readAll(dest) == kNewBytes);
    CHECK(!fs::exists(dir / "held.bin.part"));
}

// --- B2: a cancel ends the wait ----------------------------------------------
void testACancelEndsTheWait() {
    std::printf("-- a cancel during the wait ends it\n");
    const fs::path dir = freshDir("cancel");
    const fs::path dest = dir / "held.bin";
    { std::ofstream(dest, std::ios::binary) << "old"; }
    HANDLE h = ::CreateFileW(dest.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    std::atomic<bool> cancel{false};
    std::thread canceller([&cancel] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        cancel.store(true);
    });
    const Attempt a = fetchTo(dest, &cancel);
    canceller.join();
    ::CloseHandle(h);
    CHECK(!a.ok);
    CHECK(a.why == PluginRepo::FetchFailure::Cancelled);
    CHECK(a.error == "cancelled");
    CHECK(a.ms < 1500);                            // well short of the whole wait
    CHECK(!fs::exists(dir / "held.bin.part"));
    CHECK(readAll(dest) == "old");
}

#endif  // _WIN32

}  // namespace

int main(int argc, char** argv) {
    PluginRepo::setTransportForTest([](const std::string&, std::uint64_t,
                                       const std::function<bool(const void*, std::size_t)>& sink, std::string& error) {
        if (!sink(kNewBytes.data(), kNewBytes.size())) {
            error = "the sink refused";
            return false;
        }
        return true;
    });

    testAFailedMoveSaysItsOwnError();
#ifdef _WIN32
    if (argc < 2 || !fs::exists(argv[1])) {
        std::printf("FAIL: pass the path of update_setup_fixture.exe\n");
        return 1;
    }
    const fs::path fixture = argv[1];
    testARunningTargetFailsHonestlyAndInBoundedTime(fixture);
    testAProgramThatClosesIsWaitedFor(fixture);
    testAHandleThatClosesIsWaitedFor();
    testACancelEndsTheWait();
#else
    (void)argc;
    (void)argv;
    SKIP_LINUX("a running program's file can be replaced on Linux; the in-use cases are Windows'");
#endif

    PluginRepo::setTransportForTest({});
    std::error_code ec;
    fs::remove_all(fs::temp_directory_path() / ("foxsdr-fetch-place-" + std::to_string(TEST_GETPID())), ec);
    return testSummary("test_fetch_place");
}
