// test_rx888_source.cpp - the RX888 mk2 driver, proven byte for byte against
// a fake that answers as the SDDC firmware does, and sample for sample
// against a second implementation of its own DSP.
//
// WHERE THE EXPECTATIONS COME FROM. There is no RX888 on this bench, so an
// expectation invented here would only prove this file agrees with itself.
// Every protocol number below is read straight out of ExtIO_sddc or out of
// the SDDC_FX3 firmware it ships, and each block names the file and line it
// came from:
//
//   Interface.h                  the command and argument numbers, the GPIO bits
//   Core/RadioHandler.{h,cpp}    the open order, the dither/random/bias controls
//   Core/RX888R2Radio.cpp        the mk2's gain tables and its HF/VHF switching
//   Core/arch/win32/FX3handler.cpp   how a command's payload is laid out
//   Core/arch/linux/usb_device.c     the two USB identities
//   SDDC_FX3/USBhandler.c        what the firmware does with each request
//   SDDC_FX3/Application.h       the bulk endpoint
//   Cypress AN76405              the FX3 boot image format, verified against
//                                the actual bytes of the shipped image
//
// The DSP is a different kind of claim and needs a different kind of proof.
// It is NOT a port of the reference's FFT engine (rx888_protocol.hpp says why
// at length), so "the same bytes as the reference" is not available for it.
// What is available is better: the fast structure is checked against a
// brute-force rotate-filter-decimate written a second time in this file, and
// the whole chain is measured - tone frequency, amplitude, image rejection,
// spectrum inversion - with the numbers pinned.
//
// THE FIVE DELIBERATE BREAKS. Every block that matters was watched go RED
// against a broken driver before it was trusted green:
//   - a wrong command number (STARTADC 0xB2 -> 0xB3)
//   - a wrong attenuator code (the DAT-31 code sent uninverted)
//   - a firmware chunk size of 8192 instead of 4096
//   - the fs/4 rotation's per-output sign deleted
//   - the bounded join replaced by a plain one
// The report for this change-set carries the failing line each of them
// produced.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/health_events.hpp"
#include "rx888_fake_usb.hpp"
#include "source/rx888_firmware.hpp"
#include "source/rx888_protocol.hpp"
#include "source/rx888_source.hpp"
#include "test_check.hpp"

using cascade::source::NativeDeviceInfo;
using cascade::source::Rx888Source;
using cascade::test::FakeRx888Bus;
using cascade::test::FakeRx888Usb;
using cascade::test::Rx888ControlRecord;
namespace rx888 = cascade::source::rx888;

namespace {

// --- helpers ---------------------------------------------------------------

// Bounds-safe indexing. A `CHECK(v.size() == n)` followed by `v[i]` is an
// out-of-bounds read in exactly the run that has something to report - the
// harness records a failed check and carries on, so the crash lands instead of
// the message. (mayhem-b200, 2026-08-13; the same trap cost a whole session.)
const Rx888ControlRecord& at(const std::vector<Rx888ControlRecord>& v, std::size_t i) {
    static const Rx888ControlRecord kAbsent{};
    return i < v.size() ? v[i] : kAbsent;
}

std::string hexOf(const std::vector<std::uint8_t>& b) {
    std::string out;
    char buf[8];
    for (const std::uint8_t x : b) {
        std::snprintf(buf, sizeof(buf), "%02x ", static_cast<unsigned>(x));
        out += buf;
    }
    return out;
}

bool sameBytes(const char* label, const std::vector<std::uint8_t>& got,
               const std::vector<int>& want) {
    bool ok = got.size() == want.size();
    if (ok) {
        std::size_t i = 0;
        for (const int w : want) {
            if (got[i++] != static_cast<std::uint8_t>(w)) {
                ok = false;
                break;
            }
        }
    }
    if (!ok) {
        std::string wantHex;
        char buf[8];
        for (const int w : want) {
            std::snprintf(buf, sizeof(buf), "%02x ", static_cast<unsigned>(w) & 0xFFu);
            wantHex += buf;
        }
        std::printf("     %s payload: got [%s] want [%s]\n", label, hexOf(got).c_str(),
                    wantHex.c_str());
    }
    return ok;
}

// One control transfer, whole. Compared as a unit rather than as four
// separate CHECKs so a failure names the transfer that is wrong instead of
// leaving four lines to be reassembled by hand.
bool isControl(const char* label, const Rx888ControlRecord& r, bool in, int request, int value,
               int index) {
    const std::uint8_t wantType = in ? 0xC0 : 0x40;
    const bool ok = r.in == in && r.requestType == wantType &&
                    r.request == static_cast<std::uint8_t>(request) &&
                    r.value == static_cast<std::uint16_t>(value) &&
                    r.index == static_cast<std::uint16_t>(index);
    if (!ok) {
        std::printf(
            "     %s: got %s type 0x%02x request 0x%02x value 0x%04x index 0x%04x;"
            " want %s type 0x%02x request 0x%02x value 0x%04x index 0x%04x\n",
            label, r.in ? "IN" : "OUT", static_cast<unsigned>(r.requestType),
            static_cast<unsigned>(r.request), static_cast<unsigned>(r.value),
            static_cast<unsigned>(r.index), in ? "IN" : "OUT", static_cast<unsigned>(wantType),
            static_cast<unsigned>(request), static_cast<unsigned>(value),
            static_cast<unsigned>(index));
    }
    return ok;
}

// The four bytes a little-endian uint32 payload should be.
std::vector<int> le32(std::uint32_t v) {
    return {static_cast<int>(v & 0xFF), static_cast<int>((v >> 8) & 0xFF),
            static_cast<int>((v >> 16) & 0xFF), static_cast<int>((v >> 24) & 0xFF)};
}

std::vector<int> le64(std::uint64_t v) {
    std::vector<int> out;
    for (int b = 0; b < 8; ++b) { out.push_back(static_cast<int>((v >> (8 * b)) & 0xFF)); }
    return out;
}

template <typename Fn>
bool waitFor(Fn fn, std::chrono::milliseconds bound) {
    const auto deadline = std::chrono::steady_clock::now() + bound;
    while (std::chrono::steady_clock::now() < deadline) {
        if (fn()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return fn();
}

// True when the transcript holds a request with this number.
bool sentRequest(const std::vector<Rx888ControlRecord>& c, int request) {
    for (const Rx888ControlRecord& r : c) {
        if (r.request == static_cast<std::uint8_t>(request)) { return true; }
    }
    return false;
}

// True when the stand-in firmware saw nothing it has no good answer to: no
// request out of order, none with the wrong length, none the mk2 does not know
// (rx888_fake_usb.hpp, violations()). Each one found is printed.
bool noViolations(const char* label, const FakeRx888Usb& fake) {
    const std::vector<std::string> v = fake.violations();
    for (const std::string& s : v) {
        std::printf("     %s: the firmware would not accept: %s\n", label, s.c_str());
    }
    return v.empty();
}

// Attaches a bus to a source. The bus outlives the source in every test here,
// so the transcript can still be read after closeDevice().
void attach(Rx888Source& src, FakeRx888Bus& bus) {
    src.setTransportForTest([&bus] { return bus.list(); },
                            [&bus](const std::string& path, std::string& error) {
                                return bus.open(path, error);
                            });
}

// --- the DSP, written a second time ---------------------------------------

// The brute force the fast structure in QuarterRotateHalfBand is checked
// against: rotate every sample by exp(-j*pi*n/2), convolve with the whole
// kernel including all the zeros, then keep every second output. Slow,
// obviously correct, and derived from the definition rather than from the
// code under test.
std::vector<std::complex<float>> bruteRotateHalfBand(const std::vector<float>& x,
                                                     const std::vector<float>& h) {
    std::vector<std::complex<float>> y(x.size());
    for (std::size_t n = 0; n < x.size(); ++n) {
        const float v = x[n];
        switch (n % 4) {
            case 0: y[n] = std::complex<float>(v, 0.0f); break;
            case 1: y[n] = std::complex<float>(0.0f, -v); break;
            case 2: y[n] = std::complex<float>(-v, 0.0f); break;
            default: y[n] = std::complex<float>(0.0f, v); break;
        }
    }
    std::vector<std::complex<float>> out;
    for (std::size_t n = 0; n < x.size(); n += 2) {
        std::complex<float> acc(0.0f, 0.0f);
        for (std::size_t k = 0; k < h.size(); ++k) {
            if (k > n) { break; }  // y[n < 0] = 0
            acc += h[k] * y[n - k];
        }
        out.push_back(acc);
    }
    return out;
}

// A deterministic pseudo-random real signal. Its own generator rather than
// std::mt19937 so the sequence cannot move under a standard-library update.
struct Lcg {
    std::uint64_t s = 0x2545F4914F6CDD1DULL;
    float next() {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<float>(static_cast<std::int32_t>(s >> 33)) / 2147483648.0f;
    }
};

// The amplitude of one exact frequency in a complex stream: correlate with
// exp(-j*2*pi*f*n). For a signal that IS A e^{j*2*pi*f*n} this returns exactly
// A, and for any OTHER exact bin of the same window length it returns exactly
// zero - which is why the tone frequencies below are chosen to be whole
// numbers of cycles across the analysis window.
std::complex<double> binOf(const std::complex<float>* z, std::size_t n, double cyclesPerSample) {
    constexpr double kTwoPi = 6.283185307179586476925286766559;
    double re = 0.0;
    double im = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double p = -kTwoPi * cyclesPerSample * static_cast<double>(i);
        const double c = std::cos(p);
        const double s = std::sin(p);
        re += static_cast<double>(z[i].real()) * c - static_cast<double>(z[i].imag()) * s;
        im += static_cast<double>(z[i].real()) * s + static_cast<double>(z[i].imag()) * c;
    }
    return {re / static_cast<double>(n), im / static_cast<double>(n)};
}

// A real tone as the ADC would deliver it: 16-bit counts.
std::vector<std::int16_t> realTone(std::size_t n, double freqHz, double rateHz, double amplitude) {
    constexpr double kTwoPi = 6.283185307179586476925286766559;
    std::vector<std::int16_t> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double v =
            amplitude * 32767.0 * std::cos(kTwoPi * freqHz * static_cast<double>(i) / rateHz);
        out[i] = static_cast<std::int16_t>(std::lround(v));
    }
    return out;
}

double dbOf(double ratio) { return 20.0 * std::log10(ratio > 0.0 ? ratio : 1e-30); }

}  // namespace

int main() {
    // =====================================================================
    // 1. ENUMERATION. Both identities are listed, a stranger is not, and a
    //    bootloader says what it is rather than pretending to be a radio.
    // =====================================================================
    {
        std::vector<cascade::usb::UsbDeviceInfo> devices;
        cascade::usb::UsbDeviceInfo run;
        run.vid = 0x04B4;
        run.pid = 0x00F1;
        run.serial = "SDDC0001";
        run.description = "RX888mk2";
        run.path = "\\\\?\\a";
        devices.push_back(run);

        cascade::usb::UsbDeviceInfo boot;
        boot.vid = 0x04B4;
        boot.pid = 0x00F3;
        boot.serial = "";
        boot.description = "WestBridge";
        boot.path = "\\\\?\\b";
        devices.push_back(boot);

        cascade::usb::UsbDeviceInfo other;
        other.vid = 0x0BDA;  // an RTL-SDR's vendor: not ours
        other.pid = 0x2838;
        other.path = "\\\\?\\c";
        devices.push_back(other);

        const std::vector<NativeDeviceInfo> found = cascade::source::rx888DevicesFrom(devices);
        CHECK(found.size() == 2);
        if (found.size() == 2) {
            CHECK(found[0].driver == "rx888");
            // The product string the SDDC firmware publishes
            // (SDDC_FX3/USBdescriptor.c:238-243) is what SetupAPI reports, so
            // it is what the row shows.
            CHECK(found[0].label == "RX888mk2 (serial SDDC0001)");
            CHECK(found[0].args == "serial=SDDC0001");
            CHECK(found[1].label == "RX888 (needs firmware, will load on open)");
            // No serial on the bootloader, so it is addressed by position.
            CHECK(found[1].args == "index=1");
        }

        // Both VID/PID pairs are asked of the transport: a driver that
        // enumerated only the running identity would never see a radio that
        // has just been plugged in, which is all of them.
        const std::vector<cascade::usb::UsbId> ids = cascade::source::rx888UsbIds();
        CHECK(ids.size() == 2);
        bool sawBoot = false;
        bool sawRun = false;
        for (const cascade::usb::UsbId& id : ids) {
            CHECK(id.vid == 0x04B4);
            if (id.pid == 0x00F3) { sawBoot = true; }
            if (id.pid == 0x00F1) { sawRun = true; }
        }
        CHECK(sawBoot);
        CHECK(sawRun);
    }

    // =====================================================================
    // 2. THE FX3 IMAGE FORMAT, against a synthesised image.
    //
    //    Cypress AN76405: 'C' 'Y', imageCTL, imageType 0xB0, then repeated
    //    {uint32 words, uint32 address, words*4 bytes}, terminated by a
    //    zero-length record whose address field is the entry point, then the
    //    checksum: the sum of every data word.
    // =====================================================================
    {
        const auto appendU32 = [](std::vector<std::uint8_t>& v, std::uint32_t x) {
            for (int b = 0; b < 4; ++b) { v.push_back(static_cast<std::uint8_t>(x >> (8 * b))); }
        };
        std::vector<std::uint8_t> img = {'C', 'Y', 0x1C, 0xB0};
        std::uint32_t sum = 0;
        // Section one: two words at 0x40000000.
        appendU32(img, 2);
        appendU32(img, 0x40000000);
        appendU32(img, 0x11223344);
        sum += 0x11223344;
        appendU32(img, 0xAABBCCDD);
        sum += 0xAABBCCDD;
        // Section two: one word at 0x40001000.
        appendU32(img, 1);
        appendU32(img, 0x40001000);
        appendU32(img, 0x00000001);
        sum += 0x00000001;
        // The terminator and the checksum.
        appendU32(img, 0);
        appendU32(img, 0x400012FC);
        appendU32(img, sum);

        const rx888::Fx3Image parsed = rx888::parseFx3Image(img.data(), img.size());
        CHECK(parsed.valid);
        if (!parsed.valid) { std::printf("     parse error: %s\n", parsed.error.c_str()); }
        CHECK(parsed.sections.size() == 2);
        if (parsed.sections.size() == 2) {
            CHECK(parsed.sections[0].address == 0x40000000);
            CHECK(parsed.sections[0].bytes == 8);
            CHECK(parsed.sections[1].address == 0x40001000);
            CHECK(parsed.sections[1].bytes == 4);
        }
        CHECK(parsed.entry == 0x400012FC);
        CHECK(parsed.totalBytes == 12);
        CHECK(parsed.storedChecksum == sum);
        CHECK(parsed.computedChecksum == sum);

        // Each way it can be wrong is wrong by NAME, because "the firmware
        // did not load" with no reason is a support conversation nobody can
        // finish.
        std::vector<std::uint8_t> bad = img;
        bad[1] = 'X';
        CHECK(!rx888::parseFx3Image(bad.data(), bad.size()).valid);
        CHECK(rx888::parseFx3Image(bad.data(), bad.size()).error.find("CY signature") !=
              std::string::npos);

        bad = img;
        bad[3] = 0xB2;  // a VID:PID image, which the bootloader treats differently
        CHECK(rx888::parseFx3Image(bad.data(), bad.size()).error.find("normal FW binary") !=
              std::string::npos);

        bad = img;
        bad[bad.size() - 1] ^= 0x01;  // the stored checksum
        CHECK(rx888::parseFx3Image(bad.data(), bad.size()).error.find("checksum") !=
              std::string::npos);

        // A length field that points past the end must not be believed: it is
        // the one field in the format that can turn a truncated file into an
        // out-of-bounds read of 4 GB.
        bad = img;
        bad[4] = 0xFF;
        bad[5] = 0xFF;
        bad[6] = 0xFF;
        bad[7] = 0x0F;
        const rx888::Fx3Image over = rx888::parseFx3Image(bad.data(), bad.size());
        CHECK(!over.valid);
        CHECK(over.error.find("past the end") != std::string::npos);

        CHECK(!rx888::parseFx3Image(img.data(), 6).valid);
        CHECK(!rx888::parseFx3Image(nullptr, 0).valid);
    }

    // =====================================================================
    // 3. THE IMAGE FoxSDR ACTUALLY SHIPS. Its identity is pinned: a
    //    regenerated array that is not SDDC_FX3.img fails here rather than
    //    reaching a radio.
    // =====================================================================
    {
        CHECK(rx888::sddcFirmwareImageSize() == 146268);
        const rx888::Fx3Image img =
            rx888::parseFx3Image(rx888::sddcFirmwareImage(), rx888::sddcFirmwareImageSize());
        CHECK(img.valid);
        if (!img.valid) { std::printf("     shipped image: %s\n", img.error.c_str()); }
        // Read out of the file itself. Four records: the first is 0x8E0
        // words at 0x00000100 - the FX3's I-TCM, where the vectors and the
        // early startup live - and begins with an ARM `push {r4, lr}`; the
        // next two are the bulk of the code in SYSMEM at 0x40003000 and
        // 0x40013000.
        CHECK(img.sections.size() == 4);
        if (img.sections.size() == 4) {
            CHECK(img.sections[0].address == 0x00000100);
            CHECK(img.sections[0].bytes == 0x8E0 * 4);
            CHECK(img.sections[0].data[0] == 0x10);
            CHECK(img.sections[0].data[1] == 0x40);
            CHECK(img.sections[0].data[2] == 0x2D);
            CHECK(img.sections[0].data[3] == 0xE9);
            CHECK(img.sections[1].address == 0x40003000);
            CHECK(img.sections[1].bytes == 0x4000 * 4);
            CHECK(img.sections[2].address == 0x40013000);
        }
        CHECK(img.totalBytes == 146220);
        CHECK(img.entry == 0x40012CFC);
        CHECK(img.storedChecksum == 0xE5B16830);
        CHECK(img.computedChecksum == 0xE5B16830);
    }

    // =====================================================================
    // 4. OPENING A RADIO THAT IS ALREADY RUNNING ITS FIRMWARE, byte for
    //    byte. The order is RadioHandler.cpp's: read the hardware
    //    information first (:97-100), then the ADC clock
    //    (RX888R2Radio.cpp:47-51), then the front end (:64-90).
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0001");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);

        const bool opened = src.open("");
        if (!opened) { std::printf("     the open failed: %s\n", src.lastError()); }
        CHECK(opened);
        CHECK(src.isOpen());
        CHECK(!src.firmwareWasUploaded());
        CHECK(src.model() == rx888::Model::Rx888mk2);
        CHECK(src.firmwareVersion() == 0x0202);
        CHECK(std::string(src.name()) == "RX888: RX888 mkII (serial SDDC0001)");

        const std::vector<Rx888ControlRecord> c = fake->controls();
        // SIX requests, and none of them a tuner request: HF is direct
        // sampling and the tuner is not touched until VHF is asked for.
        CHECK(c.size() == 6);
        CHECK(!sentRequest(c, 0xB8));
        CHECK(!sentRequest(c, 0xB4));
        CHECK(!sentRequest(c, 0xB5));
        CHECK(noViolations("open", *fake));
        // TESTFX3: IN, four bytes, value 0 (value 1 is the firmware's debug
        // mode - FX3handler.cpp:190-196 and USBhandler.c:504).
        CHECK(isControl("TESTFX3", at(c, 0), true, 0xAC, 0, 0));
        CHECK(sameBytes("TESTFX3", at(c, 0).data, {0x04, 0x02, 0x02, 0x00}));
        // The GPIO word, written whole and written FIRST: an SDDC device
        // keeps whatever the last application left it at.
        CHECK(isControl("GPIOFX3", at(c, 1), false, 0xAD, 0, 0));
        CHECK(sameBytes("GPIOFX3", at(c, 1).data, le32(0)));
        // STARTADC: the ADC clock in Hz. The firmware answers it at once and
        // THEN programs the clock chip and sleeps a second
        // (SDDC_FX3/USBhandler.c:264-273), so it is the request AFTER this
        // one that waits - block 21 holds that.
        CHECK(isControl("STARTADC", at(c, 2), false, 0xB2, 0, 0));
        CHECK(sameBytes("STARTADC", at(c, 2).data, le32(64000000)));
        // EVERY request of an open after the first is given the patient bound,
        // because any of them may be waiting behind the firmware finishing the
        // one before. The first has nothing before it and is asked twice
        // instead, two seconds each (block 23).
        CHECK(at(c, 0).timeoutMs == 2000);
        for (std::size_t i = 1; i < c.size(); ++i) { CHECK(c[i].timeoutMs == 3000); }
        // HF mode: the antenna switch, then the two HF gains
        // (RX888R2Radio.cpp:81-90). No TUNERSTDBY: this driver never started
        // the tuner, and a receiver sampling HF directly must not depend on it.
        CHECK(isControl("GPIOFX3 (HF)", at(c, 3), false, 0xAD, 0, 0));
        CHECK(sameBytes("GPIOFX3 (HF)", at(c, 3).data, le32(0)));
        // SETARGFX3: the value in wValue, the argument number in wIndex, one
        // zero byte of payload (FX3handler.cpp:171-185). DAT31_ATT is 10.
        CHECK(isControl("DAT31_ATT", at(c, 4), false, 0xB6, 0, 10));
        CHECK(sameBytes("DAT31_ATT", at(c, 4).data, {0x00}));
        // AD8340_VGA is 11, and 0 dB of IF gain is the nearest entry of the
        // reference's own low-gain curve, 20*log10(0.059*(i+1)): i = 16 gives
        // 0.026 dB, which is the closest of the 127. The code is i+1 with no
        // high-gain bit (RX888R2Radio.cpp:163-169).
        {
            int want = 0;
            double bestErr = -1.0;
            for (int i = 0; i < 127; ++i) {
                const double db = (i > 18) ? 20.0 * std::log10(0.409 * (i - 18 + 3))
                                           : 20.0 * std::log10(0.059 * (i + 1));
                const double err = std::fabs(db);
                if (bestErr < 0.0 || err < bestErr) {
                    bestErr = err;
                    want = i;
                }
            }
            CHECK(want == 16);
            CHECK(isControl("AD8340_VGA", at(c, 5), false, 0xB6, want + 1, 11));
            CHECK(sameBytes("AD8340_VGA", at(c, 5).data, {0x00}));
        }

        // The opened state, as the panel will read it.
        CHECK(src.driverKey() == std::string("rx888"));
        CHECK(src.adcRateHz() == 64000000);
        CHECK_NEAR(src.sampleRateHz(), 8.0e6, 1.0);
        CHECK_NEAR(src.centerFrequencyHz(), 10.0e6, 1.0);
        CHECK(!src.vhfMode());
        CHECK(src.antenna() == "HF");
        CHECK(!src.autoGainSupported());
        CHECK(!src.setAutoGain(true));
        double lo = 0.0;
        double hi = 0.0;
        CHECK(src.frequencyRangeHz(lo, hi));
        CHECK_NEAR(lo, 10.0e3, 1.0);
        CHECK_NEAR(hi, 1750.0e6, 1.0);
        const std::vector<double> rates = src.supportedSampleRatesHz();
        CHECK(rates.size() == 5);
        if (rates.size() == 5) {
            CHECK_NEAR(rates[0], 2.0e6, 1.0);
            CHECK_NEAR(rates[4], 32.0e6, 1.0);
        }
        src.closeDevice();
    }

    // =====================================================================
    // 5. AN SDDC DEVICE THAT IS NOT A mk2 IS REFUSED, not driven anyway.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0002");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->model = 0x05;  // RX999
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(!src.isOpen());
        CHECK(std::string(src.lastError()).find("RX999") != std::string::npos);
        // Nothing was programmed: the refusal happened before the first write.
        const std::vector<Rx888ControlRecord> c = fake->controls();
        CHECK(c.size() == 1);
        CHECK(isControl("TESTFX3 only", at(c, 0), true, 0xAC, 0, 0));
        src.closeDevice();
    }

    // =====================================================================
    // 6. THE FIRMWARE PATH: a bootloader, the image, the jump, and the radio
    //    coming back as a different USB device.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addBootloader("0000000000000000", "SDDC0003");
        std::shared_ptr<FakeRx888Usb> boot = bus.deviceFor(0x00F3);
        std::shared_ptr<FakeRx888Usb> run = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);

        // Before the upload the bus shows only the bootloader.
        CHECK(bus.list().size() == 1);
        CHECK(bus.list()[0].pid == 0x00F3);

        CHECK(src.open(""));
        CHECK(src.isOpen());
        CHECK(src.firmwareWasUploaded());
        CHECK(boot->jumped.load());
        // ... and afterwards only the radio.
        CHECK(bus.list().size() == 1);
        CHECK(bus.list()[0].pid == 0x00F1);

        const rx888::Fx3Image img =
            rx888::parseFx3Image(rx888::sddcFirmwareImage(), rx888::sddcFirmwareImageSize());
        CHECK(img.valid);
        CHECK(boot->jumpAddress.load() == img.entry);

        // EVERY BYTE OF THE IMAGE, AT THE RIGHT ADDRESS, IN CHUNKS THE
        // BOOTLOADER ACCEPTS. This is the block that would let a wrong chunk
        // size or a non-advancing address through if it only counted
        // transfers.
        const std::vector<FakeRx888Usb::BootWrite> writes = boot->bootWrites();
        CHECK(!writes.empty());
        std::size_t w = 0;
        bool layoutOk = true;
        std::size_t totalWritten = 0;
        for (const rx888::Fx3Section& s : img.sections) {
            std::uint32_t address = s.address;
            std::size_t left = s.bytes;
            while (left > 0 && w < writes.size()) {
                const FakeRx888Usb::BootWrite& bw = writes[w];
                const std::size_t expect = std::min<std::size_t>(left, 4096);
                if (bw.address != address || bw.data.size() != expect) {
                    if (layoutOk) {
                        std::printf(
                            "     boot write %zu: got address 0x%08x length %zu; want 0x%08x "
                            "length %zu\n",
                            w, static_cast<unsigned>(bw.address), bw.data.size(),
                            static_cast<unsigned>(address), expect);
                    }
                    layoutOk = false;
                    break;
                }
                if (std::memcmp(bw.data.data(), s.data + (s.bytes - left), expect) != 0) {
                    std::printf("     boot write %zu: the bytes are not the image's\n", w);
                    layoutOk = false;
                    break;
                }
                totalWritten += expect;
                address += static_cast<std::uint32_t>(expect);
                left -= expect;
                ++w;
            }
            if (!layoutOk) { break; }
        }
        CHECK(layoutOk);
        CHECK(w == writes.size());
        CHECK(totalWritten == img.totalBytes);
        for (const FakeRx888Usb::BootWrite& bw : writes) { CHECK(bw.data.size() <= 4096); }

        // The radio that came back was then opened and configured exactly as
        // one that had never needed the firmware.
        const std::vector<Rx888ControlRecord> c = run->controls();
        CHECK(c.size() == 6);
        CHECK(isControl("TESTFX3", at(c, 0), true, 0xAC, 0, 0));
        CHECK(isControl("STARTADC", at(c, 2), false, 0xB2, 0, 0));
        CHECK(noViolations("open after the firmware upload", *run));
        src.closeDevice();
    }

    // =====================================================================
    // 7. A BOOTLOADER THAT REFUSES THE IMAGE is a failure the user can act
    //    on, and NOT a device this driver has given up on: the usual cause
    //    is WinUSB bound to one identity and not the other, and the remedy
    //    is to run Zadig again and open it again.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addBootloader("0000000000000000", "SDDC0004");
        std::shared_ptr<FakeRx888Usb> boot = bus.deviceFor(0x00F3);
        boot->refuseWritesAtOrAbove.store(0x40000000);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(!src.isOpen());
        CHECK(!boot->jumped.load());
        CHECK(std::string(src.lastError()).find("Zadig") != std::string::npos);
        CHECK(!src.deviceDead());
        src.closeDevice();
    }

    // =====================================================================
    // 8. A RADIO THAT TAKES THE FIRMWARE AND NEVER COMES BACK. The wait is
    //    BOUNDED, and what it says names the thing the user has to fix.
    //
    //    An FX3 that has been jumped is gone from the bus whatever happens
    //    next, so "it never came back" is a bootloader with nothing behind
    //    it - which is exactly what an RX888 looks like when WinUSB is bound
    //    to 04B4:00F3 and not to 04B4:00F1.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addBootloaderWithNoRadioBehindIt("0000000000000000");
        std::shared_ptr<FakeRx888Usb> boot = bus.deviceFor(0x00F3);
        Rx888Source src;
        attach(src, bus);

        const auto began = std::chrono::steady_clock::now();
        CHECK(!src.open(""));
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - began)
                              .count();
        std::printf("     the re-enumeration wait gave up after %lld ms\n",
                    static_cast<long long>(took));
        CHECK(boot->jumped.load());
        CHECK(!src.isOpen());
        // It waited the budget out, and not longer.
        CHECK(took >= 4500);
        CHECK(took < 8000);
        CHECK(Rx888Source::kFirmwareReenumerateBudget == std::chrono::milliseconds(5000));
        CHECK(std::string(src.lastError()).find("04B4:00F1") != std::string::npos);
        CHECK(std::string(src.lastError()).find("Zadig") != std::string::npos);
        src.closeDevice();
    }

    // =====================================================================
    // 8b. THE SAVED RADIO AFTER A POWER CYCLE. A saved choice names the
    //     serial the RUNNING firmware reported; after the radio has lost
    //     power it is a bootloader again, with Cypress's serial, and the
    //     saved one is nowhere on the bus until the firmware is sent. The
    //     one bootloader stands in for it (field report, 0.99.121: "no RX888
    //     with serial ... is connected" for a radio that was plugged in).
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addBootloader("0000000004BE", "SDDC0050");
        std::shared_ptr<FakeRx888Usb> boot = bus.deviceFor(0x00F3);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open("serial=SDDC0050"));
        CHECK(src.isOpen());
        CHECK(src.firmwareWasUploaded());
        CHECK(boot->jumped.load());
        src.closeDevice();
    }
    {
        // ... with another RX888 already running beside it: that one is not
        // what was asked for and must not be taken just because it is listed
        // first.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0051");
        bus.addBootloader("0000000004BE", "SDDC0052");
        std::shared_ptr<FakeRx888Usb> other = bus.deviceWithSerial("SDDC0051");
        std::shared_ptr<FakeRx888Usb> wanted = bus.deviceWithSerial("SDDC0052");
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open("serial=SDDC0052"));
        CHECK(src.isOpen());
        CHECK(other->controls().empty());
        CHECK(!wanted->controls().empty());
        src.closeDevice();
    }
    {
        // ... and the bootloader turns out to be some OTHER radio: the answer
        // is the one there was before, and neither radio is opened.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0053");
        bus.addBootloader("0000000004BE", "SDDC0054");
        std::shared_ptr<FakeRx888Usb> running = bus.deviceWithSerial("SDDC0053");
        std::shared_ptr<FakeRx888Usb> became = bus.deviceWithSerial("SDDC0054");
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open("serial=SDDC0099"));
        CHECK(!src.isOpen());
        CHECK(std::string(src.lastError()) == "no RX888 with serial SDDC0099 is connected");
        CHECK(running->controls().empty());
        CHECK(became->controls().empty());
        src.closeDevice();
    }
    {
        // TWO BOOTLOADERS: nothing says which is wanted, so nothing is guessed.
        FakeRx888Bus bus;
        bus.addBootloader("0000000004BE", "SDDC0055");
        bus.addBootloader("0000000004BF", "SDDC0056");
        std::shared_ptr<FakeRx888Usb> first = bus.deviceWithSerial("0000000004BE");
        std::shared_ptr<FakeRx888Usb> second = bus.deviceWithSerial("0000000004BF");
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open("serial=SDDC0055"));
        CHECK(std::string(src.lastError()) == "no RX888 with serial SDDC0055 is connected");
        CHECK(!first->jumped.load());
        CHECK(!second->jumped.load());
        src.closeDevice();
    }

    // =====================================================================
    // 8c. WHICH OF THE TWO SENTENCES. A bootloader seen on the first look
    //     after the jump and gone afterwards did take the image: what is
    //     missing is the radio's second identity, not a replug.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addLingeringBootloaderWithNoRadioBehindIt("0000000000000000", 3);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        const std::string why = src.lastError();
        std::printf("     a bootloader that lingered and went says: %s\n", why.c_str());
        CHECK(why.find("04B4:00F1") != std::string::npos);
        CHECK(why.find("still in its bootloader") == std::string::npos);
        src.closeDevice();
    }
    {
        FakeRx888Bus bus;
        bus.addStuckBootloader("0000000000000000");
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(std::string(src.lastError()).find("still in its bootloader") != std::string::npos);
        src.closeDevice();
    }

    // =====================================================================
    // 9. THE GAINS. Every code is the reference's own arithmetic, recomputed
    //    here from its formulas rather than read off the implementation.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0006");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        fake->clearControls();

        // RX888R2Radio.cpp:24-37 builds hf_rf_steps[63 - i] = -0.5 * i and
        // :91-104 sends d = 63 - index, so the DAT-31 code IS the attenuation
        // in half-decibels. -10 dB is code 20.
        CHECK(src.setGainDb("HF ATT", -10.0));
        CHECK_NEAR(src.gainDb("HF ATT"), -10.0, 1e-9);
        CHECK(isControl("HF ATT -10", at(fake->controls(), 0), false, 0xB6, 20, 10));

        // Clamped, not refused (device_source.hpp's contract), at both ends.
        fake->clearControls();
        CHECK(src.setGainDb("HF ATT", -99.0));
        CHECK_NEAR(src.gainDb("HF ATT"), -31.5, 1e-9);
        CHECK(isControl("HF ATT clamp low", at(fake->controls(), 0), false, 0xB6, 63, 10));
        fake->clearControls();
        CHECK(src.setGainDb("HF ATT", +99.0));
        CHECK_NEAR(src.gainDb("HF ATT"), 0.0, 1e-9);
        CHECK(isControl("HF ATT clamp high", at(fake->controls(), 0), false, 0xB6, 0, 10));

        // The AD8340: the high-gain curve is 20*log10(0.409*(i-15)) with the
        // 0x80 bit set (RX888R2Radio.cpp:40-45 and :163-169). Ask for 20 dB
        // and check the driver picked the nearest entry AND sent that entry's
        // code.
        fake->clearControls();
        CHECK(src.setGainDb("HF IF", 20.0));
        {
            int want = 0;
            double bestErr = -1.0;
            for (int i = 0; i < 127; ++i) {
                const double db = (i > 18) ? 20.0 * std::log10(0.409 * (i - 18 + 3))
                                           : 20.0 * std::log10(0.059 * (i + 1));
                const double err = std::fabs(db - 20.0);
                if (bestErr < 0.0 || err < bestErr) {
                    bestErr = err;
                    want = i;
                }
            }
            const double wantDb = 20.0 * std::log10(0.409 * (want - 18 + 3));
            const int wantCode = 0x80 | (want - 18 + 3);
            CHECK(want > 18);
            CHECK_NEAR(src.gainDb("HF IF"), wantDb, 1e-6);
            CHECK(isControl("AD8340 20 dB", at(fake->controls(), 0), false, 0xB6, wantCode, 11));
        }

        // The VHF pair belongs to a front end that is not in circuit: the
        // value is REMEMBERED and nothing is sent to a tuner that is in
        // standby.
        fake->clearControls();
        CHECK(src.setGainDb("VHF RF", 20.7));
        CHECK_NEAR(src.gainDb("VHF RF"), 20.7, 1e-6);
        CHECK(src.setGainDb("VHF IF", 16.3));
        CHECK_NEAR(src.gainDb("VHF IF"), 16.3, 1e-6);
        CHECK(fake->controlCount() == 0);

        // An unknown gain is refused by name.
        CHECK(!src.setGainDb("LNA", 10.0));
        CHECK(std::string(src.lastError()).find("LNA") != std::string::npos);

        const std::vector<cascade::source::GainInfo> g = src.gains();
        CHECK(g.size() == 4);
        if (g.size() == 4) {
            CHECK(g[0].name == "HF ATT");
            CHECK_NEAR(g[0].minDb, -31.5, 1e-9);
            CHECK_NEAR(g[0].maxDb, 0.0, 1e-9);
            CHECK_NEAR(g[0].stepDb, 0.5, 1e-9);
            CHECK(g[1].name == "HF IF");
            CHECK(g[2].name == "VHF RF");
            CHECK_NEAR(g[2].minDb, 0.0, 1e-9);
            CHECK_NEAR(g[2].maxDb, 49.6, 1e-6);
            CHECK(g[3].name == "VHF IF");
            CHECK_NEAR(g[3].minDb, -4.7, 1e-6);
            CHECK_NEAR(g[3].maxDb, 40.8, 1e-6);
            // Every one of them is decibels: this radio publishes a dB value
            // for every step of every gain it has, unlike the Airspy R2.
            for (const cascade::source::GainInfo& gi : g) {
                CHECK(gi.unit == cascade::source::GainUnit::Decibels);
            }
        }
        src.closeDevice();
    }

    // =====================================================================
    // 10. THE GPIO CONTROLS. One word, written whole, every time.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0007");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        fake->clearControls();

        // Interface.h:70-104: DITH is bit 6, RAND bit 7, BIAS_HF bit 8,
        // BIAS_VHF bit 9, PGA_EN bit 16.
        CHECK(src.setDither(true));
        CHECK(src.dither());
        CHECK(sameBytes("DITH on", at(fake->controls(), 0).data, le32(1u << 6)));
        CHECK(src.setRandomiser(true));
        CHECK(src.randomiser());
        CHECK(sameBytes("RAND on", at(fake->controls(), 1).data, le32((1u << 6) | (1u << 7))));
        CHECK(src.setBiasT(true));
        CHECK(src.biasT());
        CHECK(sameBytes("BIAS_HF on", at(fake->controls(), 2).data,
                        le32((1u << 6) | (1u << 7) | (1u << 8))));
        CHECK(src.setVhfBiasT(true));
        CHECK(src.vhfBiasT());
        CHECK(src.setPga(true));
        CHECK(src.pga());
        CHECK(sameBytes("all on", at(fake->controls(), 4).data,
                        le32((1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 16))));
        // And each one clears only its own bit.
        CHECK(src.setDither(false));
        CHECK(!src.dither());
        CHECK(sameBytes("DITH off", at(fake->controls(), 5).data,
                        le32((1u << 7) | (1u << 8) | (1u << 9) | (1u << 16))));

        // Closing leaves both antenna ports unpowered and the front end shut
        // down (Core/RadioHardware.cpp:17-22), which is what the next
        // application inherits.
        fake->clearControls();
        src.closeDevice();
        const std::vector<Rx888ControlRecord> c = fake->controls();
        CHECK(!c.empty());
        if (!c.empty()) {
            CHECK(sameBytes("SHDWN", c.back().data, le32(1u << 5)));
            // On the way out the short bound is used: a teardown must fit the
            // shutdown budget (tests/test_shutdown_budget.cpp).
            CHECK(c.back().timeoutMs == 500);
        }
        // The tuner was never started in this session, so closing sends it
        // nothing: one request, the GPIO word.
        CHECK(c.size() == 1);
        CHECK(!sentRequest(c, 0xB8));
        CHECK(noViolations("GPIO controls and close", *fake));
    }

    // =====================================================================
    // 11. THE VHF FRONT END. RX888R2Radio.cpp:64-80 in its own order, and
    //     the tuner's 64-bit payload.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0008");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(src.setGainDb("VHF RF", 25.4));
        CHECK(src.setGainDb("VHF IF", 23.1));
        fake->clearControls();

        // 145.5 MHz is above the ADC's 32 MHz Nyquist, so the tuner takes over.
        CHECK(src.setCenterFrequencyHz(145.5e6));
        CHECK(src.vhfMode());
        CHECK(src.antenna() == "VHF");
        const std::vector<Rx888ControlRecord> c = fake->controls();
        CHECK(c.size() == 9);
        // The HF path is muted FIRST (code 63 = -31.5 dB), then the antenna
        // switch, then the AD8340 to the reference's "high gain, 0 dB", then
        // the tuner's reference clock.
        CHECK(isControl("mute HF", at(c, 0), false, 0xB6, 63, 10));
        CHECK(isControl("VHF_EN", at(c, 1), false, 0xAD, 0, 0));
        CHECK(sameBytes("VHF_EN", at(c, 1).data, le32(1u << 15)));
        CHECK(isControl("AD8340 0x83", at(c, 2), false, 0xB6, 0x83, 11));
        CHECK(isControl("TUNERINIT", at(c, 3), false, 0xB4, 0, 0));
        CHECK(sameBytes("TUNERINIT", at(c, 3).data, le32(16000000)));
        // THE FIRMWARE IS WAITED FOR after the tuner's start: a read-only
        // TESTFX3 (wValue 0, four bytes), on the patient bound. It is answered
        // only when the tuner's I2C work is done (block 28).
        CHECK(isControl("wait for the tuner's start", at(c, 4), true, 0xAC, 0, 0));
        CHECK(at(c, 4).timeoutMs == 3000);
        // Then the tuner's own two gains, from what the user asked for
        // earlier: R82XX_ATTENUATOR is 1 and R82XX_VGA is 2, and the index IS
        // the wire value (RX888R2Radio.cpp:15-22).
        CHECK(isControl("R82XX_ATT", at(c, 5), false, 0xB6, 14, 1));   // 25.4 dB is entry 14
        CHECK(isControl("R82XX_VGA", at(c, 6), false, 0xB6, 10, 2));   // 23.1 dB is entry 10
        // And finally the LO. TUNERTUNE carries a uint64
        // (SDDC_FX3/USBhandler.c:354-362) - and is waited for in the same way.
        CHECK(isControl("TUNERTUNE", at(c, 7), false, 0xB5, 0, 0));
        CHECK(sameBytes("TUNERTUNE", at(c, 7).data, le64(145500000)));
        CHECK(isControl("wait for the tune", at(c, 8), true, 0xAC, 0, 0));
        CHECK(at(c, 8).timeoutMs == 3000);

        // A retune INSIDE the VHF band is one TUNERTUNE, the wait for it, and
        // nothing else.
        fake->clearControls();
        CHECK(src.setCenterFrequencyHz(146.0e6));
        CHECK(fake->controlCount() == 2);
        CHECK(isControl("retune", at(fake->controls(), 0), false, 0xB5, 0, 0));
        CHECK(sameBytes("retune", at(fake->controls(), 0).data, le64(146000000)));
        CHECK(isControl("wait for the retune", at(fake->controls(), 1), true, 0xAC, 0, 0));

        // A rate wider than twice the 4.57 MHz IF is COERCED rather than
        // refused, because the widest band the tuner's IF allows is a real
        // answer to "give me as much as you have" - and the reason is said.
        CHECK_NEAR(src.sampleRateHz(), 8.0e6, 1.0);
        CHECK(src.setSampleRateHz(32.0e6));
        CHECK_NEAR(src.sampleRateHz(), 8.0e6, 1.0);
        CHECK(std::string(src.lastError()).find("IF") != std::string::npos);

        // Coming back down switches the front end back and restores the two
        // HF gains the VHF switch overwrote.
        fake->clearControls();
        CHECK(src.setCenterFrequencyHz(10.0e6));
        CHECK(!src.vhfMode());
        const std::vector<Rx888ControlRecord> back = fake->controls();
        CHECK(back.size() == 4);
        CHECK(isControl("TUNERSTDBY", at(back, 0), false, 0xB8, 0, 0));
        CHECK(isControl("VHF_EN off", at(back, 1), false, 0xAD, 0, 0));
        CHECK(sameBytes("VHF_EN off", at(back, 1).data, le32(0)));
        CHECK(isControl("HF ATT restored", at(back, 2), false, 0xB6, 0, 10));
        CHECK(isControl("HF IF restored", at(back, 3), false, 0xB6, 17, 11));

        // The antenna follows the tuning rather than the other way round.
        CHECK(src.setAntenna("HF"));
        CHECK(!src.setAntenna("VHF"));
        CHECK(std::string(src.lastError()).find("follows the centre frequency") !=
              std::string::npos);
        CHECK(!src.setAntenna("LOOP"));
        CHECK(noViolations("VHF and back", *fake));
        src.closeDevice();
    }

    // =====================================================================
    // 12. TUNING LIMITS. An HF band that would not fit inside what the ADC
    //     digitises is refused with the arithmetic in the message, not
    //     clamped somewhere the user did not ask for.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0009");
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(!src.setCenterFrequencyHz(1.0e3));
        CHECK(std::string(src.lastError()).find("outside") != std::string::npos);
        CHECK(!src.setCenterFrequencyHz(2.0e9));
        // At 8 MS/s a centre of 2 MHz would reach below zero.
        CHECK(!src.setCenterFrequencyHz(2.0e6));
        CHECK(std::string(src.lastError()).find("would not fit") != std::string::npos);
        // Narrow the rate and the same tune is fine.
        CHECK(src.setSampleRateHz(2.0e6));
        CHECK_NEAR(src.sampleRateHz(), 2.0e6, 1.0);
        CHECK(src.setCenterFrequencyHz(2.0e6));
        CHECK_NEAR(src.centerFrequencyHz(), 2.0e6, 1.0);
        // The widest rate has exactly one legal centre, and widening to it
        // moves the centre there rather than failing.
        CHECK(src.setSampleRateHz(32.0e6));
        CHECK_NEAR(src.sampleRateHz(), 32.0e6, 1.0);
        CHECK_NEAR(src.centerFrequencyHz(), 16.0e6, 1.0);
        // A rate between two of the five snaps to the nearer.
        CHECK(src.setSampleRateHz(5.0e6));
        CHECK_NEAR(src.sampleRateHz(), 4.0e6, 1.0);
        CHECK(!src.setSampleRateHz(-1.0));
        src.closeDevice();
    }

    // =====================================================================
    // 13. THE CONVERSION, STAGE 1: the fast structure against a brute-force
    //     rotate-filter-decimate written from the definition.
    // =====================================================================
    {
        std::vector<float> taps = rx888::halfBandTaps(49);
        // The half-band property, exactly: every even OFFSET from the centre
        // is zero, and the centre is a half.
        const std::size_t centre = 24;
        for (std::size_t i = 0; i < taps.size(); ++i) {
            const std::size_t off = (i > centre) ? i - centre : centre - i;
            if (off != 0 && off % 2 == 0) { CHECK(taps[i] == 0.0f); }
        }
        CHECK_NEAR(taps[centre], 0.5, 1e-6);
        double sum = 0.0;
        for (const float t : taps) { sum += t; }
        CHECK_NEAR(sum, 1.0, 1e-6);

        Lcg rng;
        std::vector<float> x(4096);
        for (float& v : x) { v = rng.next(); }

        rx888::QuarterRotateHalfBand fast(49);
        std::vector<std::complex<float>> got(fast.outputCapacity(x.size()));
        const std::size_t n = fast.process(x.data(), x.size(), got.data());
        const std::vector<std::complex<float>> want = bruteRotateHalfBand(x, taps);
        CHECK(n == want.size());
        double worst = 0.0;
        for (std::size_t i = 0; i < std::min(n, want.size()); ++i) {
            worst = std::max(worst, static_cast<double>(std::abs(got[i] - want[i])));
        }
        std::printf("     stage 1 vs brute force: worst |difference| %.3e\n", worst);
        CHECK(worst < 1e-6);

        // AND THE SAME ANSWER WHATEVER THE BLOCK BOUNDARIES ARE, which is the
        // property the reader thread depends on: a transfer is not a signal
        // boundary, and the rotation's four-phase pattern and the decimation
        // grid both have to survive one.
        rx888::QuarterRotateHalfBand split(49);
        std::vector<std::complex<float>> pieces;
        std::size_t pos = 0;
        const std::size_t sizes[] = {1, 2, 3, 7, 64, 511, 1000};
        int si = 0;
        while (pos < x.size()) {
            const std::size_t take = std::min(sizes[si++ % 7], x.size() - pos);
            std::vector<std::complex<float>> tmp(split.outputCapacity(take));
            const std::size_t m = split.process(x.data() + pos, take, tmp.data());
            pieces.insert(pieces.end(), tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(m));
            pos += take;
        }
        CHECK(pieces.size() == n);
        bool identical = pieces.size() == n;
        for (std::size_t i = 0; identical && i < pieces.size(); ++i) {
            identical = pieces[i] == got[i];
        }
        CHECK(identical);
    }

    // =====================================================================
    // 14. THE CONVERSION, END TO END: frequency, amplitude, image rejection.
    //
    //     The tone frequencies are chosen so that the wanted output and its
    //     image are both WHOLE NUMBERS OF CYCLES across the analysis window.
    //     A rectangular correlation then reads each one with no leakage from
    //     the other at all, which is the only way to measure a rejection
    //     deeper than the window's own sidelobes.
    // =====================================================================
    {
        constexpr double kAdc = 64.0e6;
        constexpr std::size_t kAnalyse = 65536;
        constexpr std::size_t kSkip = 4096;

        // --- the whole band, no decimation past stage 1 -------------------
        // 10.5 MHz of a 0-32 MHz band; stage 1 puts 16 MHz at DC, so the
        // wanted lands at -5.5 MHz of a 32 MS/s stream and its image - the
        // negative half of the real spectrum, which an ideal analytic
        // conversion would delete entirely - at +5.5 MHz.
        const double wantedCycles = -11264.0 / 65536.0;  // -5.5 MHz at 32 MS/s
        const double imageCycles = 11264.0 / 65536.0;
        const std::vector<std::int16_t> tone =
            realTone(2 * (kAnalyse + kSkip) + 4096, 10.5e6, kAdc, 0.5);

        rx888::RealToIq conv;
        rx888::RealToIq::Config cfg;
        cfg.adcRateHz = 64000000;
        cfg.outputRateHz = 32.0e6;
        cfg.centerHz = 16.0e6;
        conv.configure(cfg);
        CHECK_NEAR(conv.rateHz(), 32.0e6, 1.0);
        std::vector<std::complex<float>> out(conv.outputCapacity(tone.size()));
        const std::size_t n = conv.process(tone.data(), tone.size(), out.data());
        CHECK(n >= kSkip + kAnalyse);

        const std::complex<double> wanted = binOf(out.data() + kSkip, kAnalyse, wantedCycles);
        const std::complex<double> image = binOf(out.data() + kSkip, kAnalyse, imageCycles);
        const double rejection = dbOf(std::abs(image) / std::abs(wanted));
        std::printf("     32 MS/s: |wanted| %.6f, |image| %.3e, rejection %.1f dB\n",
                    std::abs(wanted), std::abs(image), rejection);
        // A full-scale real sine comes out with magnitude 1.0, so half scale
        // comes out at 0.5: the 1/32768 and the analytic doubling together.
        CHECK_NEAR(std::abs(wanted), 0.5, 0.005);
        // PINNED. This is what the 49-tap stage-1 half-band gives at this
        // offset; it is the number to watch if that length ever changes.
        CHECK(rejection < -80.0);
        // Nothing where nothing should be: the DC bin of a single off-centre
        // tone is the ADC's own offset, which a synthesised cosine does not
        // have.
        CHECK(std::abs(binOf(out.data() + kSkip, kAnalyse, 0.0)) < 0.002);

        // --- a decimated band, tuned off centre --------------------------
        // The same radio at 8 MS/s centred on 10 MHz: a 10.5 MHz tone must
        // land at +0.5 MHz, which is +4096/65536 cycles at 8 MS/s.
        rx888::RealToIq conv2;
        rx888::RealToIq::Config cfg2;
        cfg2.adcRateHz = 64000000;
        cfg2.outputRateHz = 8.0e6;
        cfg2.centerHz = 10.0e6;
        conv2.configure(cfg2);
        CHECK_NEAR(conv2.rateHz(), 8.0e6, 1.0);
        const std::vector<std::int16_t> tone2 =
            realTone(8 * (kAnalyse + kSkip) + 4096, 10.5e6, kAdc, 0.5);
        std::vector<std::complex<float>> out2(conv2.outputCapacity(tone2.size()));
        const std::size_t n2 = conv2.process(tone2.data(), tone2.size(), out2.data());
        CHECK(n2 >= kSkip + kAnalyse);
        const std::complex<double> w2 =
            binOf(out2.data() + kSkip, kAnalyse, 4096.0 / 65536.0);
        std::printf("     8 MS/s at 10 MHz: tone at +0.5 MHz reads %.6f\n", std::abs(w2));
        CHECK_NEAR(std::abs(w2), 0.5, 0.01);
        // ... and nowhere else. The mirror image of the tune offset is where
        // a quadrature error would put a ghost.
        CHECK(std::abs(binOf(out2.data() + kSkip, kAnalyse, -4096.0 / 65536.0)) < 5e-4);

        // --- the VHF spectrum inversion ----------------------------------
        // The R828D's IF is inverted (RadioHandler.cpp:266-270), so the same
        // input with invertSpectrum set must put the tone at MINUS the offset.
        rx888::RealToIq conv3;
        rx888::RealToIq::Config cfg3 = cfg2;
        cfg3.invertSpectrum = true;
        conv3.configure(cfg3);
        std::vector<std::complex<float>> out3(conv3.outputCapacity(tone2.size()));
        const std::size_t n3 = conv3.process(tone2.data(), tone2.size(), out3.data());
        CHECK(n3 == n2);
        CHECK_NEAR(std::abs(binOf(out3.data() + kSkip, kAnalyse, -4096.0 / 65536.0)), 0.5, 0.01);
        CHECK(std::abs(binOf(out3.data() + kSkip, kAnalyse, 4096.0 / 65536.0)) < 5e-4);

        // --- every rate the radio offers ---------------------------------
        // A tone 1/8 of the way up from the centre must read as a tone 1/8 of
        // the way up from the centre, at all five.
        for (const double rate : rx888::supportedRatesHz(64000000)) {
            const double centre = 16.0e6;
            const double offset = rate / 8.0;
            rx888::RealToIq c;
            rx888::RealToIq::Config cc;
            cc.adcRateHz = 64000000;
            cc.outputRateHz = rate;
            cc.centerHz = centre;
            c.configure(cc);
            const std::size_t need =
                static_cast<std::size_t>(64.0e6 / rate) * (8192 + 1024) + 4096;
            const std::vector<std::int16_t> t = realTone(need, centre + offset, kAdc, 0.25);
            std::vector<std::complex<float>> o(c.outputCapacity(t.size()));
            const std::size_t m = c.process(t.data(), t.size(), o.data());
            CHECK(m >= 1024 + 8192);
            if (m >= 1024 + 8192) {
                const double mag = std::abs(binOf(o.data() + 1024, 8192, 1024.0 / 8192.0));
                std::printf("     %.0f MS/s: tone at +fs/8 reads %.4f\n", rate / 1e6, mag);
                CHECK_NEAR(mag, 0.25, 0.01);
            }
        }

        // --- the ADC randomiser ------------------------------------------
        // fft_mt_r2iq.h:189-204: the LTC2208 inverts bits 15..1 of any sample
        // whose bit 0 is set. Randomise the input, tell the conversion, and
        // the output must be what the plain input gave.
        std::vector<std::int16_t> randomised = tone2;
        for (std::int16_t& v : randomised) {
            if ((v & 1) != 0) { v = static_cast<std::int16_t>(v ^ static_cast<std::int16_t>(0xFFFE)); }
        }
        rx888::RealToIq conv4;
        rx888::RealToIq::Config cfg4 = cfg2;
        cfg4.randomised = true;
        conv4.configure(cfg4);
        std::vector<std::complex<float>> out4(conv4.outputCapacity(randomised.size()));
        const std::size_t n4 = conv4.process(randomised.data(), randomised.size(), out4.data());
        CHECK(n4 == n2);
        bool same = n4 == n2;
        for (std::size_t i = 0; same && i < n4; ++i) { same = out4[i] == out2[i]; }
        CHECK(same);
    }

    // =====================================================================
    // 15. STREAMING: every sample, once, in order, and converted the same
    //     way a second RealToIq converts the same bytes.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0010");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));

        // Eight transfers of 4096 ADC samples each, filled with a ramp whose
        // every sample is distinguishable from every other.
        constexpr std::size_t kTransfers = 8;
        constexpr std::size_t kSamplesPer = 4096;
        std::vector<std::vector<std::int16_t>> blocks;
        for (std::size_t t = 0; t < kTransfers; ++t) {
            std::vector<std::int16_t> block(kSamplesPer);
            for (std::size_t i = 0; i < kSamplesPer; ++i) {
                const std::size_t k = t * kSamplesPer + i;
                block[i] = static_cast<std::int16_t>((k * 2654435761u) >> 17);
            }
            std::vector<std::uint8_t> raw(block.size() * 2);
            for (std::size_t i = 0; i < block.size(); ++i) {
                const std::uint16_t u = static_cast<std::uint16_t>(block[i]);
                raw[2 * i] = static_cast<std::uint8_t>(u & 0xFF);
                raw[2 * i + 1] = static_cast<std::uint8_t>(u >> 8);
            }
            fake->queueBulk(std::move(raw));
            blocks.push_back(std::move(block));
        }

        CHECK(src.start());
        CHECK(src.running());
        CHECK(src.selfPaced());
        // The transport was asked for exactly the ring this driver documents:
        // sixteen transfers of 131072 bytes on endpoint 0x81.
        CHECK(fake->lastBulkEndpoint() == 0x81);
        CHECK(fake->lastBulkBufferBytes() == 131072);
        CHECK(fake->lastBulkBufferCount() == 16);
        CHECK(fake->beginBulkCalls() == 1);

        // Drain everything the reader produced.
        std::vector<std::complex<float>> got;
        std::vector<std::complex<float>> chunk(4096);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        std::size_t idle = 0;
        while (std::chrono::steady_clock::now() < deadline && idle < 20) {
            const std::size_t m = src.read(chunk.data(), chunk.size());
            if (m == 0) {
                ++idle;
                continue;
            }
            idle = 0;
            got.insert(got.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(m));
        }

        // The same bytes through a second conversion configured the same way,
        // one call per transfer exactly as the reader does it.
        rx888::RealToIq ref;
        rx888::RealToIq::Config cfg;
        cfg.adcRateHz = 64000000;
        cfg.outputRateHz = 8.0e6;
        cfg.centerHz = 10.0e6;
        ref.configure(cfg);
        std::vector<std::complex<float>> want;
        std::vector<std::complex<float>> tmp(ref.outputCapacity(kSamplesPer));
        for (const std::vector<std::int16_t>& b : blocks) {
            const std::size_t m = ref.process(b.data(), b.size(), tmp.data());
            want.insert(want.end(), tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(m));
        }

        std::printf("     streamed %zu complex samples, expected %zu\n", got.size(), want.size());
        CHECK(got.size() == want.size());
        bool ordered = got.size() == want.size();
        std::size_t firstBad = 0;
        for (std::size_t i = 0; ordered && i < got.size(); ++i) {
            if (got[i] != want[i]) {
                ordered = false;
                firstBad = i;
            }
        }
        if (!ordered && got.size() == want.size()) {
            std::printf("     first difference at %zu: got (%g,%g) want (%g,%g)\n", firstBad,
                        got[firstBad].real(), got[firstBad].imag(), want[firstBad].real(),
                        want[firstBad].imag());
        }
        CHECK(ordered);
        CHECK(src.droppedTransfers() == 0);

        // STARTFX3 went out after the ring was queued, with the reference's
        // one-byte payload (Core/FX3Class.h:97, RadioHandler.h:149).
        bool sawStart = false;
        for (const Rx888ControlRecord& r : fake->controls()) {
            if (r.request == 0xAA) {
                sawStart = true;
                CHECK(sameBytes("STARTFX3", r.data, {0x00}));
                CHECK(r.timeoutMs == 3000);  // a start may wait behind the firmware
            }
        }
        CHECK(sawStart);

        // A HEALTHY STOP IS PROMPT. The reader is inside a bounded readBulk,
        // so it notices within one of those; anything approaching
        // kReaderJoinWait here would mean the signal is not reaching it.
        const auto began = std::chrono::steady_clock::now();
        src.stop();
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - began)
                              .count();
        std::printf("     stop() took %lld ms\n", static_cast<long long>(took));
        CHECK(took < 500);
        CHECK(!src.running());
        CHECK(fake->endBulkCalls() >= 1);
        CHECK(!fake->readBulkInFlight());
        bool sawStop = false;
        for (const Rx888ControlRecord& r : fake->controls()) {
            if (r.request == 0xAB) {
                sawStop = true;
                CHECK(sameBytes("STOPFX3", r.data, {0x00}));
                CHECK(r.timeoutMs == 500);  // a stop is on the teardown path
            }
        }
        CHECK(sawStop);
        CHECK(noViolations("streaming", *fake));
        src.closeDevice();
    }

    // =====================================================================
    // 16. A DEVICE THAT VANISHES MID-STREAM. The reader faults and LEAVES;
    //     it does not sit retrying a pipe that has failed while the source
    //     loop waits for samples that cannot come.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0011");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        fake->onExhausted.store(FakeRx888Usb::Exhausted::DeviceGone);
        CHECK(src.start());
        CHECK(waitFor([&src] { return src.faulted(); }, std::chrono::milliseconds(2000)));
        CHECK(src.deviceDead());
        CHECK(src.faultedWhile() == "reading samples");
        CHECK(std::string(src.lastError()).find("unplug it") != std::string::npos);
        std::complex<float> buf[16];
        CHECK(src.read(buf, 16) == 0);
        // Nothing further is sent to a dead device, whatever is asked of it.
        fake->clearControls();
        CHECK(!src.setCenterFrequencyHz(12.0e6));
        CHECK(!src.setGainDb("HF ATT", -6.0));
        CHECK(!src.setSampleRateHz(4.0e6));
        CHECK(!src.setDither(true));
        CHECK(!src.start());
        CHECK(fake->controlCount() == 0);
        src.stop();
        src.closeDevice();
    }

    // =====================================================================
    // 17. A READER THAT WILL NOT COME BACK. stop() must return on its own
    //     bound and ABANDON the thread - the whole reason the join is
    //     bounded. Elapsed time alone would still pass if the bound were
    //     deleted, so what is asserted is the abandonment COUNTER.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0012");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        const unsigned long long before = Rx888Source::readersAbandoned();
        {
            Rx888Source src;
            attach(src, bus);
            CHECK(src.open(""));
            fake->onExhausted.store(FakeRx888Usb::Exhausted::Block);
            CHECK(src.start());
            // Let the reader get inside the blocking read.
            CHECK(waitFor([&fake] { return fake->readBulkInFlight(); },
                          std::chrono::milliseconds(1000)));
            const auto began = std::chrono::steady_clock::now();
            src.stop();
            const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - began)
                                  .count();
            std::printf("     abandoning stop() took %lld ms\n", static_cast<long long>(took));
            CHECK(took >= 900);   // it really did wait for the bound
            CHECK(took < 2500);   // ... and not for the thread
            CHECK(Rx888Source::readersAbandoned() == before + 1);
            CHECK(src.faulted());
            CHECK(std::string(src.lastError()).find("did not return") != std::string::npos);
            src.closeDevice();
        }
        // Let the stranded thread out. It is holding a leaked handle onto a
        // device the bus still owns, which is exactly the shape the
        // abandonment path is built for.
        fake->releaseBlock.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // =====================================================================
    // 18. NO DEVICE, AND THE WRONG DEVICE.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStranger(0x0BDA, 0x2838);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(!src.isOpen());
        CHECK(std::string(src.lastError()).find("no RX888 found") != std::string::npos);
        // Everything is safe on a source that never opened.
        src.stop();
        std::complex<float> buf[4];
        CHECK(src.read(buf, 4) == 0);
        CHECK(!src.start());
        CHECK(!src.setSampleRateHz(8.0e6));
        CHECK(!src.setCenterFrequencyHz(10.0e6));
        CHECK(!src.setGainDb("HF ATT", 0.0));
        CHECK(!src.setBiasT(true));
        src.closeDevice();
    }
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0013");
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open("serial=ffffffff"));
        CHECK(std::string(src.lastError()).find("ffffffff") != std::string::npos);
        CHECK(!src.open("index=4"));
        CHECK(std::string(src.lastError()).find("index 4") != std::string::npos);
        // The tail of a serial is what a user reads off a listing.
        CHECK(src.open("serial=0013"));
        CHECK(src.isOpen());
        // A second open on the same object is refused rather than leaking the
        // first handle.
        CHECK(!src.open(""));
        CHECK(std::string(src.lastError()).find("already has a device open") != std::string::npos);
        src.closeDevice();
    }

    // =====================================================================
    // 19. A CONTROL TRANSFER THAT FAILS condemns the device.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0014");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        fake->failingRequests.push_back(0xB6);  // SETARGFX3
        CHECK(!src.setGainDb("HF ATT", -6.0));
        CHECK(src.faulted());
        CHECK(src.deviceDead());
        CHECK(src.faultedWhile() == "setting the HF attenuator");
        src.closeDevice();
    }
    {
        // An open that fails half way through leaves nothing behind.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0015");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->failingRequests.push_back(0xB2);  // STARTADC
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(!src.isOpen());
        CHECK(src.faulted());
        CHECK(src.faultedWhile() == "setting the ADC clock");
        src.closeDevice();
    }

    // =====================================================================
    // 20. THE STREAM-HEALTH LINE, in the shared format every source writes.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0016");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(src.streamHealthLine().empty());  // nothing read yet
        // The window is left at its full minute ON PURPOSE: the reader's own
        // reporting would otherwise flush the tally and reset it, and the
        // line this block is reading is the one the tally produces. (The
        // shortened window exists for a test that wants to watch the reader
        // report; this one wants the numbers.)
        std::vector<std::uint8_t> raw(8192, 0);
        for (int i = 0; i < 4; ++i) { fake->queueBulk(raw); }
        CHECK(src.start());
        std::vector<std::complex<float>> chunk(4096);
        CHECK(waitFor([&] { return src.read(chunk.data(), chunk.size()) > 0; },
                      std::chrono::milliseconds(2000)));
        src.stop();
        const std::string line = src.streamHealthLine();
        std::printf("     %s\n", line.c_str());
        CHECK(line.find("source: stream health - reads ") == 0);
        CHECK(line.find("with samples ") != std::string::npos);
        CHECK(line.find("overflows ") != std::string::npos);
        CHECK(line.find("longest gap ") != std::string::npos);
        src.closeDevice();
    }

    // =====================================================================
    // 21. THE FIRMWARE'S SECOND OF SILENCE AFTER STARTADC - the fault of the
    //     first RX888 mk2 in the field (0.99.113, 2026-11-24). The firmware
    //     answers STARTADC at once and then sleeps 1000 ms on the one thread
    //     that serves every request, so the NEXT request waits about a second.
    //     With a 500 ms bound on that next request no real radio could be
    //     opened: the user's log ends "transfer failed while stopping the VHF
    //     tuner: a control transfer did not answer within its timeout", 511 ms
    //     after the firmware was loaded.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0021");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        const bool opened = src.open("");
        if (!opened) { std::printf("     the open failed: %s\n", src.lastError()); }
        CHECK(opened);
        const std::vector<Rx888ControlRecord> c = fake->controls();
        std::size_t adc = c.size();
        for (std::size_t i = 0; i < c.size(); ++i) {
            if (c[i].request == 0xB2) { adc = i; }
        }
        CHECK(adc < c.size());
        // The request after STARTADC waited the firmware's sleep out and was
        // answered - it did not give up half way through it.
        const Rx888ControlRecord& next = at(c, adc + 1);
        std::printf("     the request after STARTADC (0x%02x) waited %u ms of its %u ms bound\n",
                    static_cast<unsigned>(next.request), next.waitedMs, next.timeoutMs);
        CHECK(next.waitedMs == 1000);
        CHECK(!next.timedOut);
        // No request of the open can be outlasted by that sleep, with room to
        // spare: twice the sleep at least.
        for (std::size_t i = 0; i < c.size(); ++i) {
            CHECK(!c[i].timedOut);
            if (i > 0) { CHECK(c[i].timeoutMs >= 2000); }
        }
        CHECK(fake->nowMs() >= 1000);
        // And the radio then streams and closes without a request timing out.
        CHECK(src.start());
        src.stop();
        src.closeDevice();
        for (const Rx888ControlRecord& r : fake->controls()) { CHECK(!r.timedOut); }
        CHECK(noViolations("a whole session", *fake));
    }

    // =====================================================================
    // 22. HF NEEDS NO TUNER. Whatever a TUNERSTDBY sent before any TUNERINIT
    //     does to a given unit (the first field report suspected it of
    //     stopping the firmware; the vendor's host sends it at every start),
    //     a session that stays below 32 MHz never sends the tuner anything.
    //     The stand-in here DOES stop for good on that request, and the
    //     session still opens, tunes, changes gain, streams and closes.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0022");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->standbyBeforeInitHangs.store(true);
        Rx888Source src;
        attach(src, bus);
        const bool opened = src.open("");
        if (!opened) { std::printf("     the open failed: %s\n", src.lastError()); }
        CHECK(opened);
        CHECK(src.setCenterFrequencyHz(7.1e6));
        CHECK(src.setGainDb("HF ATT", -10.0));
        CHECK(src.setGainDb("HF IF", 6.0));
        CHECK(src.setDither(true));
        CHECK(src.setSampleRateHz(2.0e6));
        CHECK(src.start());
        src.stop();
        src.closeDevice();
        CHECK(!src.deviceDead());
        const std::vector<Rx888ControlRecord> c = fake->controls();
        for (const Rx888ControlRecord& r : c) {
            CHECK(r.request != 0xB8);  // TUNERSTDBY
            CHECK(r.request != 0xB4);  // TUNERINIT
            CHECK(r.request != 0xB5);  // TUNERTUNE
            CHECK(!(r.request == 0xB6 && r.index >= 1 && r.index <= 4));  // the R82XX arguments
            CHECK(!r.timedOut);
        }
        CHECK(fake->standbyBeforeInitCount() == 0);
        CHECK(noViolations("an HF-only session", *fake));
    }

    // =====================================================================
    // 23. A SILENT RADIO. It is on the bus and answers nothing: what the same
    //     user's radio did three times before the power cycle, when another
    //     program's firmware was already running on it. It is asked twice;
    //     then the person is told the one thing that helps, in one plain
    //     sentence, and the report keeps which request it was and that it
    //     timed out.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0023");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->controlThreadDead.store(true);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(!src.isOpen());
        const std::string why = src.lastError();
        std::printf("     a stuck radio says: %s\n", why.c_str());
        CHECK(why.find("Unplug the RX888, wait ten seconds, plug it in again, then choose it") !=
              std::string::npos);
        // The precise cause is still there for the failure report.
        CHECK(why.find("reading the hardware information") != std::string::npos);
        CHECK(why.find("did not answer within its timeout") != std::string::npos);
        // ... and the old sentence that used to be written over it is gone.
        CHECK(why.find("did not answer its hardware id") == std::string::npos);
        CHECK(src.faultedWhile() == "reading the hardware information");
        // It was asked twice and nothing else was sent, two seconds each:
        // long enough that neither ask is given up on while a firmware that
        // is merely pausing (a second at most) could still have answered.
        const std::vector<Rx888ControlRecord> c = fake->controls();
        CHECK(c.size() == 2);
        CHECK(isControl("TESTFX3", at(c, 0), true, 0xAC, 0, 0));
        CHECK(isControl("TESTFX3 again", at(c, 1), true, 0xAC, 0, 0));
        CHECK(at(c, 0).timeoutMs == 2000);
        CHECK(at(c, 1).timeoutMs == 2000);
        CHECK(fake->nowMs() == 4000);
        // The failure report files it as a timeout.
        CHECK(cascade::core::health::classifyRadioOpen("rx888", why) ==
              cascade::core::health::RadioReason::Timeout);
        src.closeDevice();
        CHECK(fake->controlCount() == 2);  // and closing a radio that never opened sends nothing
    }
    {
        // The same after this driver's own firmware upload: the image went in,
        // the radio came back, and it answers nothing.
        FakeRx888Bus bus;
        bus.addBootloader("0000000000000000", "SDDC0023B");
        std::shared_ptr<FakeRx888Usb> run = bus.deviceFor(0x00F1);
        run->controlThreadDead.store(true);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        const std::string why = src.lastError();
        CHECK(why.find("Unplug the RX888, wait ten seconds, plug it in again, then choose it") !=
              std::string::npos);
        CHECK(why.find("reading the hardware information") != std::string::npos);
        src.closeDevice();
    }

    // =====================================================================
    // 24. THE PRECISE ERROR SURVIVES to the person and the failure report.
    //     0.99.113 wrote "the RX888 did not answer its hardware id" over every
    //     failure of the first request, so the report could not tell a
    //     timeout from a refusal from a short answer.
    // =====================================================================
    {
        // A first request that FAILS AT ONCE (not a timeout) keeps its own words.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0024");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->failingRequests.push_back(0xAC);  // TESTFX3
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        const std::string why = src.lastError();
        std::printf("     a refused first request says: %s\n", why.c_str());
        CHECK(why.find("reading the hardware information") != std::string::npos);
        CHECK(why.find("the device is gone") != std::string::npos);
        CHECK(why.find("did not answer its hardware id") == std::string::npos);
        src.closeDevice();
    }
    {
        // A SHORT ANSWER is said as one, with the count.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0024B");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->testFx3ReplyBytes.store(2);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        const std::string why = src.lastError();
        std::printf("     a short answer says: %s\n", why.c_str());
        CHECK(why.find("2 bytes instead of 4") != std::string::npos);
        CHECK(fake->controlCount() == 1);  // a short answer is an answer: not asked again
        src.closeDevice();
    }
    {
        // A radio that stops answering LATER in the open names the request it
        // stopped at, says it timed out, and gives the same instruction.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0024C");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->dieAfterRequest.store(0xB2);  // answers STARTADC, then nothing
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(!src.isOpen());
        const std::string why = src.lastError();
        std::printf("     a radio that stops after STARTADC says: %s\n", why.c_str());
        CHECK(why.find("switching to the HF antenna") != std::string::npos);
        CHECK(why.find("did not answer within its timeout") != std::string::npos);
        CHECK(why.find("Unplug the RX888, wait ten seconds, plug it in again, then choose it") !=
              std::string::npos);
        CHECK(src.faultedWhile() == "switching to the HF antenna");
        CHECK(cascade::core::health::classifyRadioOpen("rx888", why) ==
              cascade::core::health::RadioReason::Timeout);
        src.closeDevice();
    }

    // =====================================================================
    // 25. THE TUNER'S OWN SET-UP MAY BE SLOW. TUNERINIT and TUNERTUNE are
    //     answered at once like every request and their I2C work is done
    //     afterwards, so the request AFTER each one waits for it. How long a
    //     real R828D takes is not known here; a driver that allowed only
    //     half a second would fail the day it took longer.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0025");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->tunerInitWorkMs.store(800);
        fake->tunerTuneWorkMs.store(700);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        fake->clearControls();
        const bool tuned = src.setCenterFrequencyHz(145.5e6);
        if (!tuned) { std::printf("     the VHF tune failed: %s\n", src.lastError()); }
        CHECK(tuned);
        CHECK(src.vhfMode());
        CHECK(src.setCenterFrequencyHz(146.0e6));
        CHECK(src.setGainDb("VHF RF", 20.7));
        const std::vector<Rx888ControlRecord> c = fake->controls();
        bool sawInitWait = false;
        for (std::size_t i = 0; i < c.size(); ++i) {
            CHECK(!c[i].timedOut);
            if (i > 0 && c[i - 1].request == 0xB4) {
                sawInitWait = true;
                CHECK(c[i].waitedMs == 800);
            }
        }
        CHECK(sawInitWait);
        CHECK(!src.deviceDead());
        CHECK(noViolations("a slow tuner", *fake));

        // A STOP THAT IS THE FIRST HALF OF A RATE CHANGE IS NOT A SHUTDOWN: it
        // is sent on the patient bound. The tuner's 700 ms of work after the
        // retune is waited for by the retune itself (the TESTFX3 that follows
        // TUNERTUNE), so the STOPFX3 finds the firmware idle.
        CHECK(src.start());
        fake->clearControls();
        CHECK(src.setCenterFrequencyHz(146.5e6));
        const bool rated = src.setSampleRateHz(4.0e6);
        if (!rated) { std::printf("     the rate change failed: %s\n", src.lastError()); }
        CHECK(rated);
        CHECK(src.running());
        bool sawPatientStop = false;
        bool sawTuneWait = false;
        const std::vector<Rx888ControlRecord> rc = fake->controls();
        for (std::size_t i = 0; i < rc.size(); ++i) {
            const Rx888ControlRecord& r = rc[i];
            CHECK(!r.timedOut);
            if (r.request == 0xAC && i > 0 && rc[i - 1].request == 0xB5) {
                sawTuneWait = true;
                CHECK(r.waitedMs == 700);
                CHECK(r.timeoutMs == 3000);
            }
            if (r.request == 0xAB) {
                sawPatientStop = true;
                CHECK(r.waitedMs == 0);
                CHECK(r.timeoutMs == 3000);
            }
        }
        CHECK(sawTuneWait);
        CHECK(sawPatientStop);
        CHECK(!src.deviceDead());
        src.stop();
        CHECK(noViolations("a rate change after a slow tune", *fake));

        // CLOSING FROM VHF stops the tuner this session started, then shuts
        // the front end down; both on the short teardown bound.
        fake->clearControls();
        src.closeDevice();
        const std::vector<Rx888ControlRecord> end = fake->controls();
        CHECK(end.size() == 2);
        CHECK(isControl("TUNERSTDBY at close", at(end, 0), false, 0xB8, 0, 0));
        CHECK(at(end, 0).timeoutMs == 500);
        CHECK(isControl("SHDWN at close", at(end, 1), false, 0xAD, 0, 0));
        CHECK(sameBytes("SHDWN at close", at(end, 1).data, le32(1u << 5)));
        CHECK(at(end, 1).timeoutMs == 500);
        CHECK(fake->standbyBeforeInitCount() == 0);
    }
    {
        // VHF and back to HF: the tuner was stopped at the switch, so closing
        // does not stop it a second time.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0025B");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(src.setCenterFrequencyHz(145.5e6));
        CHECK(src.setCenterFrequencyHz(10.0e6));
        fake->clearControls();
        src.closeDevice();
        const std::vector<Rx888ControlRecord> end = fake->controls();
        CHECK(end.size() == 1);
        CHECK(!sentRequest(end, 0xB8));
        CHECK(noViolations("VHF, HF, close", *fake));
    }

    // =====================================================================
    // 26. THE FIRST REQUEST IS ASKED TWICE. A radio whose USB link had gone
    //     idle and lost the request that woke it (one candidate for the field
    //     radio's silence: it had been answering minutes before, and nothing
    //     had been sent to it since) answers the second one, and opens.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0026");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->deafToFirstRequests.store(1);
        Rx888Source src;
        attach(src, bus);
        const bool opened = src.open("");
        if (!opened) { std::printf("     the open failed: %s\n", src.lastError()); }
        CHECK(opened);
        CHECK(!src.deviceDead());
        CHECK(!src.faulted());
        CHECK(src.model() == rx888::Model::Rx888mk2);
        const std::vector<Rx888ControlRecord> c = fake->controls();
        CHECK(c.size() == 7);
        CHECK(isControl("TESTFX3, lost", at(c, 0), true, 0xAC, 0, 0));
        CHECK(at(c, 0).timedOut);
        CHECK(isControl("TESTFX3, answered", at(c, 1), true, 0xAC, 0, 0));
        CHECK(!at(c, 1).timedOut);
        CHECK(sameBytes("TESTFX3, answered", at(c, 1).data, {0x04, 0x02, 0x02, 0x00}));
        CHECK(noViolations("an open that had to ask twice", *fake));
        src.closeDevice();
    }
    {
        // Two lost requests are a silent radio: the instruction, not a third ask.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0026B");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->deafToFirstRequests.store(2);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(std::string(src.lastError())
                  .find("Unplug the RX888, wait ten seconds, plug it in again, then choose it") !=
              std::string::npos);
        CHECK(fake->controlCount() == 2);
        src.closeDevice();
    }

    // =====================================================================
    // 27. THE FIELD CHAIN OF 24 NOV 2026, 16:05 UTC, replayed FROM ITS OWN LOG
    //     LINES. A clean power cycle, the firmware loaded, then 0.99.113's own
    //     requests with its own bounds: three answered, TUNERSTDBY abandoned
    //     inside the firmware's sleep (17:05:07.380 local, 502 ms after
    //     "firmware loaded"). Nine seconds later an open of the same, still
    //     running radio failed in 18 ms: "transfer failed while reading the
    //     hardware information: a control transfer failed (Windows error 31)".
    //     NOT A SILENCE - A REFUSAL. (The site's event row says "did not
    //     answer its hardware id" and files it as a timeout, because 0.99.113
    //     wrote that sentence over every failure of the first request; the
    //     first reading of this evidence went by the row.) The requests of
    //     0.99.113 are sent here by hand, because this driver no longer sends
    //     them that way; the opens that follow are this driver's.
    // =====================================================================
    const auto replay099113 = [](FakeRx888Usb& fake) {
        std::uint8_t id[4] = {0, 0, 0, 0};
        const std::uint8_t word0[4] = {0, 0, 0, 0};
        const std::uint8_t clock[4] = {0x00, 0x90, 0xD0, 0x03};  // 64000000, little-endian
        const std::uint8_t zero = 0;
        CHECK(fake.controlIn(0xC0, 0xAC, 0, 0, id, 4, 500) == 4);        // TESTFX3
        CHECK(fake.controlOut(0x40, 0xAD, 0, 0, word0, 4, 500) == 4);    // the GPIO word
        CHECK(fake.controlOut(0x40, 0xB2, 0, 0, clock, 4, 3000) == 4);   // STARTADC
        CHECK(fake.controlOut(0x40, 0xB8, 0, 0, &zero, 1, 500) < 0);     // TUNERSTDBY: the first failure
        CHECK(fake.lastError() == std::string(cascade::test::rx888FakeTimeoutText()));
        CHECK(fake.nowMs() == 500);  // given up on half way through the firmware's second
    };
    {
        // The stand-in reproduces the field: 0.99.113's one ask, nine seconds
        // on, is refused at once with the field's own words.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0027");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        replay099113(*fake);
        fake->idle(9200);
        fake->clearControls();
        std::uint8_t id[4] = {0, 0, 0, 0};
        CHECK(fake->controlIn(0xC0, 0xAC, 0, 0, id, 4, 500) < 0);
        CHECK(fake->lastError() == std::string("a control transfer failed (Windows error 31)"));
        CHECK(at(fake->controls(), 0).refused);
        CHECK(at(fake->controls(), 0).waitedMs == 0);
        CHECK(!at(fake->controls(), 0).timedOut);
    }
    {
        // THIS DRIVER, nine seconds after the same abandoned request: the
        // first ask is refused at once, it asks again, and the radio opens.
        // The person does not have to unplug anything.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0027A");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        replay099113(*fake);
        fake->idle(9200);
        fake->clearControls();
        Rx888Source src;
        attach(src, bus);
        src.setClockForTest([fake] { return fake->nowMs(); });
        const bool opened = src.open("");
        if (!opened) { std::printf("     after a refused first request the open failed: %s\n", src.lastError()); }
        CHECK(opened);
        CHECK(!src.deviceDead());
        // The report line says the first ask was REFUSED, not unanswered.
        std::printf("     an open after a refused first request reports: %s\n",
                    src.openReport().c_str());
        CHECK(src.openReport().find("the radio was already running its firmware - TESTFX3 REFUSED "
                                    "after 0 ms, TESTFX3 0 ms, GPIOFX3 0 ms, STARTADC 0 ms, GPIOFX3 "
                                    "1000 ms") != std::string::npos);
        const std::vector<Rx888ControlRecord> c = fake->controls();
        CHECK(c.size() == 7);
        CHECK(isControl("TESTFX3, refused", at(c, 0), true, 0xAC, 0, 0));
        CHECK(at(c, 0).refused);
        CHECK(isControl("TESTFX3, answered", at(c, 1), true, 0xAC, 0, 0));
        CHECK(!at(c, 1).refused);
        CHECK(!at(c, 1).timedOut);
        for (const Rx888ControlRecord& r : c) { CHECK(!r.timedOut); }
        CHECK(fake->nowMs() == 9700 + 1000);  // the refusal cost nothing; the open's own second did
        CHECK(noViolations("an open after a refused first request", *fake));
        src.closeDevice();
    }
    {
        // The person clicks again AT ONCE instead (the firmware is still in
        // its sleep): the first ask waits for the firmware, is refused, and
        // the second is answered. No request is given up on.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0027B");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        replay099113(*fake);
        fake->clearControls();
        Rx888Source src;
        attach(src, bus);
        const bool opened = src.open("");
        if (!opened) { std::printf("     an immediate second open failed: %s\n", src.lastError()); }
        CHECK(opened);
        const std::vector<Rx888ControlRecord> c = fake->controls();
        CHECK(at(c, 0).refused);
        CHECK(at(c, 0).waitedMs == 600);  // the rest of the sleep, then the firmware's 100 ms look
        for (const Rx888ControlRecord& r : c) { CHECK(!r.timedOut); }
        src.closeDevice();
    }
    {
        // THE RIVAL: the refusal does not end with the next request. Both asks
        // are refused, in no time at all, and the person is told to replug -
        // with the transport's own words kept for the report.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0027C");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->afterAbandon.store(FakeRx888Usb::AfterAbandon::RefusesAlways);
        replay099113(*fake);
        fake->idle(9200);
        fake->clearControls();
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(!src.isOpen());
        const std::string why = src.lastError();
        std::printf("     a radio that refuses both asks says: %s\n", why.c_str());
        CHECK(why.find("reading the hardware information") != std::string::npos);
        CHECK(why.find("Windows error 31") != std::string::npos);
        CHECK(why.find("unplug it and plug it back in") != std::string::npos);
        CHECK(why.find("did not answer its hardware id") == std::string::npos);
        CHECK(fake->controlCount() == 2);
        CHECK(at(fake->controls(), 0).refused);
        CHECK(at(fake->controls(), 1).refused);
        CHECK(fake->nowMs() == 9700);  // it cost the person no waiting
        src.closeDevice();
        CHECK(fake->controlCount() == 2);
    }
    {
        // THE RIVAL: after an abandoned request the radio answers nothing at
        // all. Asked twice, two seconds each, then the instruction.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0027D");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->afterAbandon.store(FakeRx888Usb::AfterAbandon::Silent);
        replay099113(*fake);
        fake->idle(9200);
        fake->clearControls();
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        const std::string why = src.lastError();
        std::printf("     after an abandoned request a silent radio says: %s\n", why.c_str());
        CHECK(why.find("Unplug the RX888, wait ten seconds, plug it in again, then choose it") !=
              std::string::npos);
        CHECK(why.find("reading the hardware information") != std::string::npos);
        CHECK(fake->controlCount() == 2);
        CHECK(fake->nowMs() == 9700 + 4000);
        src.closeDevice();
    }
    {
        // THE RIVAL: the firmware gives up on the abandoned request by itself
        // and serves the next one. The open waits for it and succeeds.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0027E");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->afterAbandon.store(FakeRx888Usb::AfterAbandon::Recovers);
        replay099113(*fake);
        Rx888Source src;
        attach(src, bus);
        const bool opened = src.open("");
        if (!opened) { std::printf("     the open failed: %s\n", src.lastError()); }
        CHECK(opened);
        src.closeDevice();
    }

    // =====================================================================
    // 28. A STOP OR A CLOSE STRAIGHT AFTER TUNER WORK ABANDONS NOTHING. The
    //     tuner requests are answered at once and their I2C work is done
    //     afterwards, so a teardown request sent straight after one - on the
    //     short teardown bound - would arrive while the firmware is still
    //     busy: given up on, the radio marked dead, the closing GPIO word that
    //     unpowers both bias tees never sent. So every call that sends the
    //     tuner something waits for the firmware to be idle again before it
    //     returns (a read-only TESTFX3 on the patient bound), and the teardown
    //     that follows finds a firmware with nothing to finish.
    // =====================================================================
    {
        // A live retune, then stop() at once, then close.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0028");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->tunerInitWorkMs.store(800);
        fake->tunerTuneWorkMs.store(700);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(src.setCenterFrequencyHz(145.5e6));
        CHECK(src.setVhfBiasT(true));
        CHECK(src.start());
        CHECK(src.setCenterFrequencyHz(146.0e6));  // one TUNERTUNE: 700 ms of work behind it
        fake->clearControls();
        src.stop();
        const std::vector<Rx888ControlRecord> stopped = fake->controls();
        CHECK(stopped.size() == 1);
        CHECK(isControl("STOPFX3", at(stopped, 0), false, 0xAB, 0, 0));
        CHECK(at(stopped, 0).timeoutMs == 500);
        if (at(stopped, 0).timedOut) {
            std::printf("     STOPFX3 straight after a retune was given up on after %u ms\n",
                        at(stopped, 0).waitedMs);
        }
        CHECK(!at(stopped, 0).timedOut);
        CHECK(at(stopped, 0).waitedMs == 0);  // the firmware was idle when it arrived
        CHECK(!src.deviceDead());
        fake->clearControls();
        src.closeDevice();
        const std::vector<Rx888ControlRecord> end = fake->controls();
        CHECK(end.size() == 2);
        CHECK(isControl("TUNERSTDBY at close", at(end, 0), false, 0xB8, 0, 0));
        CHECK(isControl("SHDWN at close", at(end, 1), false, 0xAD, 0, 0));
        for (const Rx888ControlRecord& r : end) { CHECK(!r.timedOut); }
        // Both bias tees are unpowered: the word the radio is left with is SHDWN alone.
        CHECK(fake->gpioWord() == (1u << 5));
        CHECK(noViolations("a stop straight after a retune", *fake));
    }
    {
        // A retune, then CLOSE at once with no stream running: the tuner
        // standby is the teardown request that would have been given up on.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0028B");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->tunerTuneWorkMs.store(700);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(src.setCenterFrequencyHz(145.5e6));
        CHECK(src.setVhfBiasT(true));
        CHECK(src.setCenterFrequencyHz(146.0e6));
        fake->clearControls();
        src.closeDevice();
        const std::vector<Rx888ControlRecord> end = fake->controls();
        CHECK(end.size() == 2);
        for (const Rx888ControlRecord& r : end) { CHECK(!r.timedOut); }
        CHECK(fake->gpioWord() == (1u << 5));
    }
    {
        // A tuner GAIN, then close at once.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0028C");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(src.setCenterFrequencyHz(145.5e6));
        fake->tunerGainWorkMs.store(600);
        CHECK(src.setGainDb("VHF RF", 20.7));
        CHECK(src.setGainDb("VHF IF", 12.0));
        fake->clearControls();
        src.closeDevice();
        const std::vector<Rx888ControlRecord> end = fake->controls();
        CHECK(end.size() == 2);
        for (const Rx888ControlRecord& r : end) { CHECK(!r.timedOut); }
        CHECK(fake->gpioWord() == (1u << 5));
    }

    // =====================================================================
    // 29. THE RIVAL FIRMWARES. The stand-in above is a model of what the
    //     image's bytes say; a real radio may differ. Each block here makes it
    //     behave the OTHER way, and the driver must fail cleanly, in a stated
    //     time, with the instruction - or simply work.
    // =====================================================================
    {
        // THE FIRMWARE NEVER COMES BACK FROM ITS STARTADC HANDLER, on a radio
        // whose firmware this driver has just loaded. STARTADC is answered;
        // the request after it waits its whole patient bound, once; nothing
        // else is sent, and closing sends nothing either.
        FakeRx888Bus bus;
        bus.addBootloader("0000000000000000", "SDDC0029");
        std::shared_ptr<FakeRx888Usb> run = bus.deviceFor(0x00F1);
        run->dieAfterRequest.store(0xB2);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        CHECK(!src.isOpen());
        const std::string why = src.lastError();
        std::printf("     a firmware that never returns from STARTADC says: %s\n", why.c_str());
        CHECK(why.find("Unplug the RX888, wait ten seconds, plug it in again, then choose it") !=
              std::string::npos);
        CHECK(why.find("no answer while switching to the HF antenna") != std::string::npos);
        CHECK(cascade::core::health::classifyRadioOpen("rx888", why) ==
              cascade::core::health::RadioReason::Timeout);
        const std::vector<Rx888ControlRecord> c = run->controls();
        CHECK(c.size() == 4);
        CHECK(at(c, 3).request == 0xAD);
        CHECK(at(c, 3).timedOut);
        CHECK(at(c, 3).timeoutMs == 3000);
        CHECK(run->nowMs() == 3000);  // the whole cost of finding out
        src.closeDevice();
        CHECK(run->controlCount() == 4);
    }
    {
        // THE WORK-FIRST MODEL: the firmware finishes a handler's work before
        // the request completes. STARTADC itself takes the second, inside its
        // bound, and the radio opens just the same.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0029B");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->answersAfterWork.store(true);
        Rx888Source src;
        attach(src, bus);
        const bool opened = src.open("");
        if (!opened) { std::printf("     the work-first open failed: %s\n", src.lastError()); }
        CHECK(opened);
        const std::vector<Rx888ControlRecord> c = fake->controls();
        for (std::size_t i = 0; i < c.size(); ++i) {
            CHECK(!c[i].timedOut);
            if (c[i].request == 0xB2) {
                CHECK(c[i].waitedMs == 1000);
                CHECK(at(c, i + 1).waitedMs == 0);
            }
        }
        CHECK(fake->nowMs() == 1000);
        CHECK(src.start());
        src.stop();
        src.closeDevice();
        for (const Rx888ControlRecord& r : fake->controls()) { CHECK(!r.timedOut); }
        CHECK(noViolations("a work-first session", *fake));
    }
    {
        // The work-first model with a STARTADC handler that never returns:
        // STARTADC itself is the request that goes unanswered.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0029C");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->answersAfterWork.store(true);
        fake->hangInsideRequest.store(0xB2);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        const std::string why = src.lastError();
        std::printf("     a STARTADC that never completes says: %s\n", why.c_str());
        CHECK(why.find("Unplug the RX888, wait ten seconds, plug it in again, then choose it") !=
              std::string::npos);
        CHECK(why.find("no answer while setting the ADC clock") != std::string::npos);
        CHECK(fake->controlCount() == 3);
        CHECK(fake->nowMs() == 3000);
        src.closeDevice();
        CHECK(fake->controlCount() == 3);
    }
    {
        // SILENT FROM THE FIRST REQUEST, straight after this driver's own
        // firmware load: two asks, four seconds, the instruction.
        FakeRx888Bus bus;
        bus.addBootloader("0000000000000000", "SDDC0029D");
        std::shared_ptr<FakeRx888Usb> run = bus.deviceFor(0x00F1);
        run->controlThreadDead.store(true);
        Rx888Source src;
        attach(src, bus);
        CHECK(!src.open(""));
        const std::string why = src.lastError();
        CHECK(why.find("Unplug the RX888, wait ten seconds, plug it in again, then choose it") !=
              std::string::npos);
        CHECK(why.find("no answer while reading the hardware information") != std::string::npos);
        CHECK(run->controlCount() == 2);
        CHECK(run->nowMs() == 4000);
        src.closeDevice();
        CHECK(run->controlCount() == 2);
    }

    // =====================================================================
    // 30. A SILENT RADIO NEVER HOLDS A STOP, A CLOSE OR THE PROGRAM'S EXIT FOR
    //     LONGER THAN IS STATED HERE. The patient bound is spent ONCE, by the
    //     request that finds the radio silent; that request marks the radio
    //     dead, and from then on nothing is sent and nothing waits.
    // =====================================================================
    {
        // The radio goes silent while it is streaming; the next thing that
        // happens is a stop. One STOPFX3 on the short bound, and that is all.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0030");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(src.start());
        fake->controlThreadDead.store(true);
        fake->clearControls();
        const std::uint64_t before = fake->nowMs();
        const auto wall = std::chrono::steady_clock::now();
        src.stop();
        src.closeDevice();
        const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - wall)
                                .count();
        const std::vector<Rx888ControlRecord> c = fake->controls();
        CHECK(c.size() == 1);
        CHECK(isControl("STOPFX3", at(c, 0), false, 0xAB, 0, 0));
        CHECK(at(c, 0).timeoutMs == 500);
        CHECK(at(c, 0).timedOut);
        CHECK(fake->nowMs() - before == 500);
        // Real time: the reader's bounded join and nothing else.
        std::printf("     stop and close on a silent, streaming radio: 500 ms of control wait, "
                    "%lld ms of real time for the rest\n",
                    static_cast<long long>(wallMs));
        CHECK(wallMs < 1500);
    }
    {
        // The radio goes silent while idle; the next thing is a GAIN. That
        // one call waits the patient bound; every call after it returns at
        // once, and the stop, the close and the destructor send nothing.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0030B");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        {
            Rx888Source src;
            attach(src, bus);
            CHECK(src.open(""));
            CHECK(src.start());
            fake->controlThreadDead.store(true);
            fake->clearControls();
            const std::uint64_t before = fake->nowMs();
            CHECK(!src.setGainDb("HF ATT", -10.0));
            CHECK(fake->nowMs() - before == 3000);
            CHECK(src.deviceDead());
            CHECK(!src.setGainDb("HF IF", 6.0));
            CHECK(!src.setDither(true));
            CHECK(!src.setCenterFrequencyHz(7.1e6));
            src.stop();
            CHECK(fake->controlCount() == 1);
            CHECK(fake->nowMs() - before == 3000);
        }  // the destructor: the program's exit
        CHECK(fake->controlCount() == 1);
    }
    {
        // A STOP THAT ARRIVES WHILE ANOTHER THREAD'S REQUEST IS STILL WAITING
        // on a radio that has just gone silent. It waits behind that one
        // request - at most the patient bound - and then sends nothing. Here
        // a virtual second is 100 real milliseconds, so the 3000 ms bound is
        // 300 ms of real waiting.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0030C");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        CHECK(src.start());
        fake->controlThreadDead.store(true);
        fake->realMsPerVirtualSecond.store(100);
        fake->clearControls();
        const std::uint64_t before = fake->nowMs();
        std::atomic<bool> gainResult{true};
        std::thread tuner([&] { gainResult.store(src.setGainDb("HF ATT", -10.0)); });
        CHECK(waitFor([&] { return fake->controlCount() == 1; }, std::chrono::milliseconds(2000)));
        const auto wall = std::chrono::steady_clock::now();
        src.stop();
        const auto stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - wall)
                                .count();
        tuner.join();
        CHECK(!gainResult.load());
        std::printf("     a stop behind a request in flight on a silent radio returned in %lld ms "
                    "(the request's bound here is 300 ms)\n",
                    static_cast<long long>(stopMs));
        CHECK(stopMs < 1500);
        CHECK(fake->controlCount() == 1);            // the stop sent nothing
        CHECK(fake->nowMs() - before == 3000);       // one patient bound, and no more
        fake->realMsPerVirtualSecond.store(0);
        src.closeDevice();
        CHECK(fake->controlCount() == 1);
    }

    // =====================================================================
    // 31. THE OPEN'S REPORT LINE. One line per open, in the log and so in the
    //     failure report: loaded here or already running, every request by
    //     the firmware's own name with how long its answer took, how long the
    //     request after the ADC clock waited (the number the fix rests on),
    //     and whether the link is USB 3 or USB 2. The driver is given the
    //     stand-in's clock, so the figures are exact.
    // =====================================================================
    {
        FakeRx888Bus bus;
        bus.addBootloader("0000000000000000", "SDDC0031");
        std::shared_ptr<FakeRx888Usb> run = bus.deviceFor(0x00F1);
        run->endpointLayoutText = "interface 0 alt 0 (current): 0x81 bulk packet 1024";
        Rx888Source src;
        attach(src, bus);
        src.setClockForTest([run] { return run->nowMs(); });
        CHECK(src.openReport().empty());
        CHECK(src.open(""));
        const std::string line = src.openReport();
        std::printf("     a good open reports: %s\n", line.c_str());
        CHECK(line.find("rx888: open succeeded after 1000 ms, firmware loaded by this open - ") == 0);
        CHECK(line.find("TESTFX3 0 ms, GPIOFX3 0 ms, STARTADC 0 ms, GPIOFX3 1000 ms, SETARGFX3 0 ms, "
                        "SETARGFX3 0 ms") != std::string::npos);
        CHECK(line.find("; the request after the ADC clock waited 1000 ms") != std::string::npos);
        CHECK(line.find("; USB 3 link (1024-byte bulk packets); interface 0 alt 0 (current): 0x81 "
                        "bulk packet 1024") != std::string::npos);
        src.closeDevice();
    }
    {
        // A radio that was already running, on a USB 2 port, whose firmware
        // never comes back from STARTADC: the line names the request that got
        // no answer and how long it was given.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0031B");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->endpointLayoutText = "interface 0 alt 0 (current): 0x81 bulk packet 512";
        fake->dieAfterRequest.store(0xB2);
        Rx888Source src;
        attach(src, bus);
        src.setClockForTest([fake] { return fake->nowMs(); });
        CHECK(!src.open(""));
        const std::string line = src.openReport();
        std::printf("     a failed open reports: %s\n", line.c_str());
        CHECK(line.find("rx888: open FAILED after 3000 ms, the radio was already running its "
                        "firmware - ") == 0);
        CHECK(line.find("TESTFX3 0 ms, GPIOFX3 0 ms, STARTADC 0 ms, GPIOFX3 NO ANSWER in 3000 ms") !=
              std::string::npos);
        CHECK(line.find("USB 2 LINK (512-byte bulk packets)") != std::string::npos);
        src.closeDevice();
    }
    {
        // Silent from the first request: both asks are in the line.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0031C");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->controlThreadDead.store(true);
        Rx888Source src;
        attach(src, bus);
        src.setClockForTest([fake] { return fake->nowMs(); });
        CHECK(!src.open(""));
        const std::string line = src.openReport();
        std::printf("     a silent radio's open reports: %s\n", line.c_str());
        CHECK(line.find("rx888: open FAILED after 4000 ms, the radio was already running its "
                        "firmware - TESTFX3 NO ANSWER in 2000 ms, TESTFX3 NO ANSWER in 2000 ms; "
                        "USB layout not reported") == 0);
        src.closeDevice();
    }
    {
        // Asked twice, answered the second time, and the open goes on.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0031D");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->deafToFirstRequests.store(1);
        Rx888Source src;
        attach(src, bus);
        src.setClockForTest([fake] { return fake->nowMs(); });
        CHECK(src.open(""));
        const std::string line = src.openReport();
        CHECK(line.find("rx888: open succeeded after 3000 ms, the radio was already running its "
                        "firmware - TESTFX3 NO ANSWER in 2000 ms, TESTFX3 0 ms, GPIOFX3 0 ms, "
                        "STARTADC 0 ms, GPIOFX3 1000 ms") == 0);
        src.closeDevice();
    }
    {
        // A second open's line replaces the first's.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0031E");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        Rx888Source src;
        attach(src, bus);
        src.setClockForTest([fake] { return fake->nowMs(); });
        CHECK(src.open(""));
        src.closeDevice();
        fake->controlThreadDead.store(true);
        CHECK(!src.open(""));
        CHECK(src.openReport().find("rx888: open FAILED after 4000 ms") == 0);
        src.closeDevice();
    }
    {
        // THE RIVAL: a tuner whose start takes longer than the patient bound.
        // The wait for it is the request that runs out - once, three seconds,
        // named - and nothing is sent afterwards.
        FakeRx888Bus bus;
        bus.addStreamer("SDDC0031F");
        std::shared_ptr<FakeRx888Usb> fake = bus.deviceFor(0x00F1);
        fake->tunerInitWorkMs.store(4000);
        Rx888Source src;
        attach(src, bus);
        CHECK(src.open(""));
        const std::uint64_t before = fake->nowMs();
        fake->clearControls();
        CHECK(!src.setCenterFrequencyHz(145.5e6));
        const std::string why = src.lastError();
        std::printf("     a tuner slower than the bound says: %s\n", why.c_str());
        CHECK(why.find("waiting for the VHF tuner to start") != std::string::npos);
        CHECK(why.find("did not answer within its timeout") != std::string::npos);
        CHECK(why.find("unplug it and plug it back in") != std::string::npos);
        CHECK(src.deviceDead());
        CHECK(fake->nowMs() - before == 3000);
        const std::size_t sent = fake->controlCount();
        CHECK(sent == 5);  // the three switch requests, TUNERINIT, the wait that ran out
        src.stop();
        src.closeDevice();
        CHECK(fake->controlCount() == sent);
        CHECK(fake->nowMs() - before == 3000);
    }

    return testSummary("test_rx888_source");
}
