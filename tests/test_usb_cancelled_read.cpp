// test_usb_cancelled_read.cpp - A BULK READ THAT WAS CANCELLED BECAUSE THE THREAD THAT QUEUED IT ENDED IS NOT A DEVICE FAULT (0.99.120).
//
// Windows cancels a thread's pending I/O when the thread ends: the read completes with ERROR_OPERATION_ABORTED (995). Every native radio queues its bulk ring on
// whichever thread starts the stream (a start, a rate change, a decimation change), so a ring queued by a thread that ends before the ring has gone round once -
// or that never received anything since - was reported as a dead radio: "reading samples: a bulk read failed (Windows error 995)". The RTL-SDR met it in 0.99.118
// and was cured in its own driver (tests/test_rtlsdr_rate_thread.cpp); the transport every native radio shares still called it a fault.
//
// WHAT IS REAL HERE. The shipping WinUsbDevice, over a table whose readPipe is ReadFile on a named pipe, so the cancellation is Windows' own and nothing pretends
// a read was cancelled. The far end of the pipe is the radio: one message written is one transfer delivered.
//
//   1  a stream begun by a thread that ends: nothing fails, and the samples the device sends afterwards arrive, in order.
//   2  a read cancelled while the thread that queued it LIVES (the device or the system did it, not us) is still a failure.
//   3  a device that has gone: queueing the read again fails, and the read says so.
//   4  the shipping Mirics driver on that transport: 2 to 3 to 2 MS/s, each change and a start on a thread that ends, and re-picks in quick succession.
//
// No radio is opened. SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "test_check.hpp"

#if defined(_WIN32)

#include <process.h>

#include "source/mirisdr_source.hpp"
#include "source/msi2500.hpp"
#include "usb/usb_device.hpp"
#include "usb/winusb_device.hpp"

using cascade::source::MiriSdrSource;
using cascade::usb::UsbDevice;
using cascade::usb::WinUsbApi;

namespace {

// THE WIRE: the driver's reads wait on `server`, the "radio" writes to `client`.
struct Wire {
    HANDLE server = INVALID_HANDLE_VALUE;
    HANDLE client = INVALID_HANDLE_VALUE;
} g_wire;
std::atomic<bool> g_gone{false};   // the device has left: nothing more can be queued

void openWire() {
    static int serial = 0;
    const std::string name = "\\\\.\\pipe\\foxsdr-cancelled-read-" + std::to_string(_getpid()) + "-" + std::to_string(++serial);
    g_wire.server = CreateNamedPipeA(name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 1 << 20,
                                     1 << 20, 0, nullptr);
    g_wire.client = CreateFileA(name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(g_wire.server != INVALID_HANDLE_VALUE);
    CHECK(g_wire.client != INVALID_HANDLE_VALUE);
    g_gone = false;
}

void closeWire() {
    CloseHandle(g_wire.client);
    CloseHandle(g_wire.server);
    g_wire = Wire{};
}

// One transfer from the radio.
void send(std::size_t bytes, std::uint8_t fill) {
    const std::vector<std::uint8_t> data(bytes, fill);
    DWORD wrote = 0;
    CHECK(WriteFile(g_wire.client, data.data(), static_cast<DWORD>(data.size()), &wrote, nullptr) != FALSE);
}

BOOL __stdcall pipeControlTransfer(WINUSB_INTERFACE_HANDLE, WINUSB_SETUP_PACKET, PUCHAR, ULONG len, PULONG moved, LPOVERLAPPED ov) {
    ov->Internal = 0;
    ov->InternalHigh = len;
    SetEvent(ov->hEvent);
    if (moved != nullptr) { *moved = len; }
    return TRUE;
}
BOOL __stdcall pipeReadPipe(WINUSB_INTERFACE_HANDLE, UCHAR, PUCHAR buf, ULONG len, PULONG, LPOVERLAPPED ov) {
    if (g_gone) {
        SetLastError(ERROR_DEVICE_NOT_CONNECTED);
        return FALSE;
    }
    return ReadFile(g_wire.server, buf, len, nullptr, ov);
}
BOOL __stdcall pipeGetOverlappedResult(WINUSB_INTERFACE_HANDLE, LPOVERLAPPED ov, LPDWORD moved, BOOL wait) {
    return GetOverlappedResult(g_wire.server, ov, moved, wait);
}
BOOL __stdcall pipeAbortPipe(WINUSB_INTERFACE_HANDLE, UCHAR) {
    CancelIoEx(g_wire.server, nullptr);
    return TRUE;
}
BOOL __stdcall pipeResetPipe(WINUSB_INTERFACE_HANDLE, UCHAR) { return TRUE; }
BOOL __stdcall pipeSetPipePolicy(WINUSB_INTERFACE_HANDLE, UCHAR, ULONG, ULONG, PVOID) { return TRUE; }
BOOL __stdcall pipeSetPowerPolicy(WINUSB_INTERFACE_HANDLE, ULONG, ULONG, PVOID) { return TRUE; }
BOOL __stdcall pipeFree(WINUSB_INTERFACE_HANDLE) { return TRUE; }
BOOL __stdcall pipeCancelIoEx(HANDLE, LPOVERLAPPED ov) { return CancelIoEx(g_wire.server, ov); }
BOOL __stdcall pipeCloseFile(HANDLE) { return TRUE; }

const WinUsbApi kPipeApi = {
    &pipeControlTransfer, &pipeReadPipe,      &pipeGetOverlappedResult, &pipeAbortPipe,
    &pipeResetPipe,       &pipeSetPipePolicy, &pipeSetPowerPolicy,      &pipeFree,
    &pipeCancelIoEx,      &pipeCloseFile,
};

std::unique_ptr<UsbDevice> makeDevice() {
    // Handles only the table above ever sees.
    return cascade::usb::makeWinUsbDeviceForTest(kPipeApi, reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x1234)),
                                                 reinterpret_cast<WINUSB_INTERFACE_HANDLE>(static_cast<std::uintptr_t>(0x5678)), "fake:winusb");
}

void onAThreadThatEnds(const std::function<void()>& work) {
    std::thread(work).join();
    Sleep(50);   // the cancellation is made as the thread goes; let it land
}

void aStreamBegunByAThreadThatEnds() {
    std::printf("1  a stream begun by a thread that then ends\n");
    openWire();
    {
        auto dev = makeDevice();
        onAThreadThatEnds([&] { CHECK(dev->beginBulkStream(0x81, 512, 4)); });
        std::vector<std::uint8_t> buf(512);
        const int quiet = dev->readBulk(buf.data(), buf.size(), 200);
        std::printf("      first read: %d (%s)\n", quiet, quiet < 0 ? dev->lastError().c_str() : "no failure");
        CHECK(quiet == 0);   // nothing has been sent: nothing yet, not a failure
        for (int i = 1; i <= 9; ++i) {   // more than twice round the ring
            send(512, static_cast<std::uint8_t>(i));
            const int got = dev->readBulk(buf.data(), buf.size(), 1000);
            CHECK(got == 512);
            if (got != 512) {
                std::printf("      transfer %d: %d (%s)\n", i, got, dev->lastError().c_str());
                break;
            }
            CHECK(buf[0] == static_cast<std::uint8_t>(i) && buf[511] == static_cast<std::uint8_t>(i));
        }
        dev->endBulkStream();
    }
    closeWire();
}

void aReadCancelledByAnythingElseStillFails() {
    std::printf("2  a read cancelled while the thread that queued it lives is still a failure\n");
    openWire();
    {
        auto dev = makeDevice();
        CHECK(dev->beginBulkStream(0x81, 512, 4));
        CHECK(CancelIoEx(g_wire.server, nullptr) != FALSE);
        std::vector<std::uint8_t> buf(512);
        const int got = dev->readBulk(buf.data(), buf.size(), 1000);
        std::printf("      read: %d (%s)\n", got, got < 0 ? dev->lastError().c_str() : "no failure");
        CHECK(got < 0);
        CHECK(dev->lastError().find("Windows error 995") != std::string::npos);
        dev->endBulkStream();
    }
    closeWire();
}

void aDeviceThatHasGoneStillFails() {
    std::printf("3  a device that has gone is a failure, whoever queued the reads\n");
    openWire();
    {
        auto dev = makeDevice();
        onAThreadThatEnds([&] { CHECK(dev->beginBulkStream(0x81, 512, 4)); });
        g_gone = true;
        std::vector<std::uint8_t> buf(512);
        const int got = dev->readBulk(buf.data(), buf.size(), 1000);
        std::printf("      read: %d (%s)\n", got, got < 0 ? dev->lastError().c_str() : "no failure");
        CHECK(got < 0);
        dev->endBulkStream();
    }
    closeWire();
}

// Samples the driver hands out after the radio sends `transfers` transfers.
std::size_t deliver(MiriSdrSource& src, int transfers) {
    std::vector<std::complex<float>> out(65536);
    std::size_t total = 0;
    for (int i = 0; i < transfers; ++i) {
        send(cascade::source::msi2500::kTransferBytes, 0x11);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        const std::size_t before = total;
        while (total == before && !src.faulted() && std::chrono::steady_clock::now() < until) { total += src.read(out.data(), out.size()); }
        for (std::size_t n = src.read(out.data(), out.size()); n > 0; n = src.read(out.data(), out.size())) { total += n; }
        if (total == before) { break; }
    }
    return total;
}

// Time enough for the reader to meet a cancelled read and say so (its read bound is 100 ms).
void settle() { std::this_thread::sleep_for(std::chrono::milliseconds(400)); }

std::vector<cascade::usb::UsbDeviceInfo> oneDevice() {
    cascade::usb::UsbDeviceInfo d;
    d.vid = 0x1DF7;
    d.pid = 0x2500;
    d.path = "\\\\?\\usb#vid_1df7&pid_2500#fake#{a5dcbf10}";
    d.description = "MSi2500";
    return {d};
}

void theMiricsDriver() {
    std::printf("4  the Mirics driver: rate changes and a start on threads that end, and re-picks\n");
    openWire();
    {
        MiriSdrSource src;
        src.setTransportForTest(oneDevice(), [](const std::string&, std::string&) { return makeDevice(); });
        CHECK(src.open(""));
        CHECK(src.start());
        CHECK(deliver(src, 12) > 0);

        for (const double hz : {3.0e6, 2.0e6}) {
            bool ok = false;
            onAThreadThatEnds([&] { ok = src.setSampleRateHz(hz); });
            CHECK(ok);
        }
        settle();
        std::printf("      after 2 to 3 to 2 MS/s: %s\n", src.faulted() ? src.lastError() : "no fault");
        CHECK(!src.faulted());
        CHECK(deliver(src, 12) > 0);

        src.stop();
        onAThreadThatEnds([&] { CHECK(src.start()); });
        settle();
        std::printf("      after a start on a thread that ended: %s\n", src.faulted() ? src.lastError() : "no fault");
        CHECK(!src.faulted());
        CHECK(deliver(src, 12) > 0);

        // RE-PICKS IN QUICK SUCCESSION, on one thread that lives, as the engine makes them.
        for (int i = 0; i < 5; ++i) {
            src.closeDevice();
            CHECK(src.open(""));
            CHECK(src.start());
            CHECK(src.setSampleRateHz(3.0e6));
            CHECK(src.setSampleRateHz(2.0e6));
            CHECK(!src.faulted());
        }
        settle();
        CHECK(!src.faulted());
        CHECK(deliver(src, 12) > 0);
        src.closeDevice();
    }
    closeWire();
}

}  // namespace

int main() {
    aStreamBegunByAThreadThatEnds();
    aReadCancelledByAnythingElseStillFails();
    aDeviceThatHasGoneStillFails();
    theMiricsDriver();
    return testSummary("test_usb_cancelled_read");
}

#else  // !_WIN32

int main() {
    SKIP_LINUX("the WinUSB transport and Windows' cancelling of an ended thread's reads exist only on Windows");
    return testSummary("test_usb_cancelled_read");
}

#endif  // _WIN32
