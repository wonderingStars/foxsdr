// THE NATIVE RTL-SDR DRIVER, PROVED ON THE WIRE.
//
// WHAT THIS FILE IS FOR, and why it is not a set of "did it return true"
// tests. A tuner whose PLL registers are written in the wrong order locks to
// a plausible frequency and every call in the chain returns success. A
// resampler ratio computed with the crystal off by a factor reports a rate
// nobody can tell is wrong until they compare a known signal. A tuner write
// sent while the demodulator's I2C repeater is off goes nowhere AND REPORTS
// SUCCESS, because the RTL2832U acknowledges the block write whether or not
// anything on the far side heard it. None of those is visible from a return
// value; all of them are visible in the transcript of bytes the driver put on
// the wire.
//
// So: the driver is opened against usb::FakeUsbDevice, which records every
// control transfer, and each block below asserts the transcript against
// values DERIVED FROM THE BEHAVIOUR ORACLE'S OWN ARITHMETIC - each one named
// in the comment beside it, with the calculation written out so a reader can
// check it without the oracle in front of them. Everything after the
// transport is the shipping code path.
//
// MASKED WRITES ARE ASSERTED THROUGH THEIR MASK, and that is not a weakening.
// The R82xx cannot be read back by address, so a field write is a
// read-modify-write against a shadow whose other bits carry the whole history
// of the initialisation. The bits the operation under test is RESPONSIBLE FOR
// are exactly the bits inside its mask; asserting the rest would be asserting
// the init sequence over again in every block, and would go red for a change
// that altered nothing this test is about.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/diag_log.hpp"
#include "source/rtl2832u.hpp"
#include "source/rtlsdr_source.hpp"
#include "source/tuner_r82xx.hpp"
#include "test_check.hpp"
#include "usb/usb_fake.hpp"

using cascade::source::Rtl2832u;
using cascade::source::RtlBlock;
using cascade::source::RtlSdrSource;
using cascade::source::TunerR82xx;
using cascade::usb::FakeControl;
using cascade::usb::FakeUsbDevice;

namespace {

// --- reading the transcript --------------------------------------------------

// One OUT transfer, in the three shapes this driver produces.
//   demod write : wIndex < 0x100 (it is 0x10 | page), wValue = (addr << 8)|0x20
//   block write : wIndex = (block << 8) | 0x10,        wValue = address
// A tuner write is a block write to block 6 (I2C) whose payload is
// {register, value}.
bool isDemodWrite(const FakeControl& c) { return c.out && c.index < 0x100; }
bool isBlockWrite(const FakeControl& c, int block) {
    return c.out && c.index == ((block << 8) | 0x10);
}

std::string describe(const FakeControl& c) {
    char head[48];
    if (isDemodWrite(c)) {
        std::snprintf(head, sizeof(head), "D%u %02X=", c.index & 0x0f,
                      static_cast<unsigned>(c.value >> 8));
    } else {
        std::snprintf(head, sizeof(head), "B%u %04X=", c.index >> 8,
                      static_cast<unsigned>(c.value));
    }
    std::string s(head);
    for (std::size_t i = 0; i < c.data.size(); ++i) {
        char b[8];
        std::snprintf(b, sizeof(b), "%s%02X", i ? " " : "", c.data[i]);
        s += b;
    }
    return s;
}

void dump(const char* what, const std::vector<FakeControl>& v) {
    std::printf("--- %s (%zu writes) ---\n", what, v.size());
    for (const FakeControl& c : v) { std::printf("    %s\n", describe(c).c_str()); }
}

// Every tuner (I2C block 6) write in a transcript, as {register, value}.
struct TunerWrite {
    std::uint8_t reg;
    std::uint8_t value;
};
std::vector<TunerWrite> tunerWrites(const std::vector<FakeControl>& v, std::uint8_t slave) {
    std::vector<TunerWrite> out;
    for (const FakeControl& c : v) {
        if (!isBlockWrite(c, 6) || c.value != slave) { continue; }
        // A block write of N values starting at `reg` is N single writes.
        for (std::size_t i = 1; i < c.data.size(); ++i) {
            out.push_back({static_cast<std::uint8_t>(c.data[0] + (i - 1)), c.data[i]});
        }
    }
    return out;
}

// Every demod write, as {page, address, value}.
struct DemodWrite {
    std::uint8_t page;
    std::uint8_t addr;
    std::uint8_t value;
};
std::vector<DemodWrite> demodWrites(const std::vector<FakeControl>& v) {
    std::vector<DemodWrite> out;
    for (const FakeControl& c : v) {
        if (!isDemodWrite(c) || c.data.empty()) { continue; }
        out.push_back({static_cast<std::uint8_t>(c.index & 0x0f),
                       static_cast<std::uint8_t>(c.value >> 8), c.data[0]});
    }
    return out;
}

// What the operation under test was responsible for: a register, the bits it
// owns, and the value those bits must hold. mask 0xff is a whole-register
// write.
struct Expect {
    std::uint8_t reg;
    std::uint8_t value;
    std::uint8_t mask;
};

// Asserts that `writes` IS this sequence - same length, same order, same
// masked values. Prints both sides on a mismatch, because "expected 12 got
// 11" is useless and a wire trace is not.
void expectTunerSequence(const char* what, const std::vector<TunerWrite>& writes,
                         const std::vector<Expect>& want) {
    bool ok = writes.size() == want.size();
    for (std::size_t i = 0; ok && i < want.size(); ++i) {
        if (writes[i].reg != want[i].reg) { ok = false; }
        if ((writes[i].value & want[i].mask) != (want[i].value & want[i].mask)) { ok = false; }
    }
    if (!ok) {
        std::printf("*** %s: the tuner register sequence is not what the oracle's arithmetic\n"
                    "*** says it must be.\n*** expected %zu writes, saw %zu:\n",
                    what, want.size(), writes.size());
        const std::size_t n = writes.size() > want.size() ? writes.size() : want.size();
        for (std::size_t i = 0; i < n; ++i) {
            char lhs[40] = "        (none)";
            char rhs[40] = "(none)";
            if (i < want.size()) {
                std::snprintf(lhs, sizeof(lhs), "  want %02X = %02X & %02X", want[i].reg,
                              want[i].value & want[i].mask, want[i].mask);
            }
            if (i < writes.size()) {
                std::snprintf(rhs, sizeof(rhs), "saw %02X = %02X", writes[i].reg,
                              writes[i].value);
            }
            std::printf("%-30s %s\n", lhs, rhs);
        }
    }
    CHECK(ok);
}

// --- the fake, dressed as a dongle -------------------------------------------

// THE ANSWERS THE R82xx GIVES BACK, and every bit of them is load-bearing.
// The part can only be read from register 0 onwards and it BIT-REVERSES every
// byte it returns, so these are the RAW bus bytes and the driver's own
// reversal turns them into the fields below:
//
//   raw[0] 0x69 - the identity byte, compared raw (the oracle's probe does
//                 the same; 0x69 on the wire is 0x96 in the register)
//   raw[2] 0x02 - reversed to 0x40, which is the PLL's "locked" bit
//   raw[4] 0xA4 - reversed to 0x25: the low nibble (5) is the IF filter's
//                 calibration code, and bits 5:4 (binary 10 = 2) are the VCO
//                 autotune report the divider correction is judged against
const std::vector<std::uint8_t> kTunerAnswer = {0x69, 0x00, 0x02, 0x00, 0xA4};

// A string descriptor, as GET_DESCRIPTOR returns one: length, type 3, then
// UTF-16LE.
std::vector<std::uint8_t> stringDescriptor(const std::string& s) {
    std::vector<std::uint8_t> out;
    out.push_back(static_cast<std::uint8_t>(2 + 2 * s.size()));
    out.push_back(0x03);
    for (const char c : s) {
        out.push_back(static_cast<std::uint8_t>(c));
        out.push_back(0x00);
    }
    return out;
}

// A plain R820T dongle: tuner at 0x34, no interesting USB strings, an EEPROM
// whose first byte is not the RTL2832U magic (so the bias tee stays off).
void dressAsR820T(FakeUsbDevice& fake) {
    fake.answerIn(0, 0x0034, 0x0600, kTunerAnswer);
    fake.answerIn(0, 0x00a0, 0x0600, {0x00});
}

// An 18-byte device descriptor. The two fields this driver reads are
// iManufacturer (offset 14) and iProduct (offset 15), and they are ARGUMENTS
// here rather than 1 and 2 because on real hardware they are not 1 and 2: the
// RTL2838 on the bench reports iManufacturer 1 and iProduct FIVE.
std::vector<std::uint8_t> deviceDescriptor(std::uint8_t iManufacturer, std::uint8_t iProduct) {
    return {0x12, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0xDA,
            0x0B, 0x38, 0x28, 0x00, 0x01, iManufacturer, iProduct, 0x03, 0x01};
}

// String descriptor 0: the language-id list, US English.
const std::vector<std::uint8_t> kLangIdList = {0x04, 0x03, 0x09, 0x04};

// A plain R828D dongle that is NOT a Blog V4 - an Astrometa-style stick, the
// case the 16 MHz tuner crystal exists for. Strings present and ordinary.
void dressAsPlainR828D(FakeUsbDevice& fake) {
    fake.answerIn(0, 0x0074, 0x0600, kTunerAnswer);
    fake.answerIn(0, 0x00a0, 0x0600, {0x00});
    fake.answerIn(0x06, 0x0100, 0x0000, deviceDescriptor(1, 2));
    fake.answerIn(0x06, 0x0300, 0x0000, kLangIdList);
    fake.answerIn(0x06, 0x0301, 0x0409, stringDescriptor("Realtek"));
    fake.answerIn(0x06, 0x0302, 0x0409, stringDescriptor("RTL2832U"));
}

// An RTL-SDR Blog V4: an R828D at 0x74, and the two USB strings that are the
// ONLY thing distinguishing it from any other R828D dongle.
//
// THE PRODUCT STRING IS AT INDEX 5, deliberately, and the language list has
// to be asked for. Both are what a real dongle does and neither was modelled
// here before: the bench RTL2838 reports iProduct 5, so a driver that assumes
// "product is string 2" reads the wrong descriptor, and this fixture passed
// anyway because it put the string where the driver guessed. Together with
// the fake's 255-byte descriptor ceiling (usb_fake.hpp), this is the shape
// that catches a V4 going unrecognised - which cost a V4 owner every
// frequency they tuned to, because an unrecognised V4 has its PLL reference
// set to a plain R828D's 16 MHz.
void dressAsBlogV4(FakeUsbDevice& fake) {
    fake.answerIn(0, 0x0074, 0x0600, kTunerAnswer);
    fake.answerIn(0, 0x00a0, 0x0600, {0x00});
    fake.answerIn(0x06, 0x0100, 0x0000, deviceDescriptor(1, 5));
    fake.answerIn(0x06, 0x0300, 0x0000, kLangIdList);
    fake.answerIn(0x06, 0x0301, 0x0409, stringDescriptor("RTLSDRBlog"));
    fake.answerIn(0x06, 0x0305, 0x0409, stringDescriptor("Blog V4"));
}

// An RTL-SDR Blog V4L ("V4 Lite"): an up-converter like the V4's, but the tuner answers as an R820T (at 0x34) and the up-converter feeds CABLE 1, not cable 2.
void dressAsBlogV4L(FakeUsbDevice& fake) {
    fake.answerIn(0, 0x0034, 0x0600, kTunerAnswer);
    fake.answerIn(0, 0x00a0, 0x0600, {0x00});
    fake.answerIn(0x06, 0x0100, 0x0000, deviceDescriptor(1, 5));
    fake.answerIn(0x06, 0x0300, 0x0000, kLangIdList);
    fake.answerIn(0x06, 0x0301, 0x0409, stringDescriptor("RTLSDRBlog"));
    fake.answerIn(0x06, 0x0305, 0x0409, stringDescriptor("Blog V4L"));
}

// The last value written to the GPIO output register (GPO, system block 0x3001), or -1 when nothing wrote it. Bit 5 is the up-converter switch, bit 0 the bias tee.
int lastGpo(const std::vector<FakeControl>& v) {
    int out = -1;
    for (const FakeControl& c : v) {
        if (isBlockWrite(c, 2) && c.value == 0x3001 && !c.data.empty()) { out = c.data.back(); }
    }
    return out;
}
bool anyGpoSetsBiasTee(const std::vector<FakeControl>& v) {
    for (const FakeControl& c : v) {
        if (isBlockWrite(c, 2) && c.value == 0x3001 && !c.data.empty() && (c.data.back() & 0x01) != 0) { return true; }
    }
    return false;
}

}  // namespace

int main() {
    // =======================================================================
    // 1. THE RESAMPLER'S ARITHMETIC.
    //
    // Oracle: rtlsdr_set_sample_rate() in librtlsdr.c.
    //   ratio = (xtal * 2^22) / rate, then ratio &= 0x0ffffffc
    //   real  = ratio | ((ratio & 0x08000000) << 1)
    //   exact = (xtal * 2^22) / real
    // and the two halves are written to demod page 1 registers 0x9f and 0xa1
    // as TWO-BYTE BIG-ENDIAN values - which is the opposite endianness to a
    // two-byte READ on the same chip, and getting it backwards programmes a
    // plausible wrong rate.
    // =======================================================================
    {
        FakeUsbDevice fake;
        Rtl2832u rtl(fake, 100);

        // 2.4 MS/s: 28,800,000 * 4,194,304 = 120,795,955,200,000
        //           / 2,400,000            =      50,331,648 = 0x03000000
        //           & 0x0ffffffc           =      0x03000000 (already aligned)
        //           bit 27 clear, so real == ratio and the rate is EXACT.
        double actual = 0.0;
        CHECK(rtl.setSampleRate(2400000, actual));
        CHECK_NEAR(actual, 2400000.0, 0.001);
        const std::vector<DemodWrite> d = demodWrites(fake.writes());
        // 0x9f takes the high half (0x0300), 0xa1 the low (0x0000); each is
        // ONE two-byte transfer, so the bytes are checked on the transfer.
        CHECK(d.size() >= 4);
        CHECK(d[0].page == 1 && d[0].addr == 0x9f);
        CHECK(d[1].page == 1 && d[1].addr == 0xa1);
        std::vector<FakeControl> w = fake.writes();
        CHECK(w[0].data.size() == 2 && w[0].data[0] == 0x03 && w[0].data[1] == 0x00);
        CHECK(w[1].data.size() == 2 && w[1].data[0] == 0x00 && w[1].data[1] == 0x00);

        // 1.0 MS/s: 120,795,955,200,000 / 1,000,000 = 120,795,955.2 -> the
        //           uint32 truncation gives 0x07333333, masked to 0x07333330
        //           = 120,795,952, and the achieved rate is therefore
        //           120,795,955,200,000 / 120,795,952 = 1,000,000.0265 Hz.
        //           This is exactly the number librtlsdr prints as "Exact
        //           sample rate is".
        fake.clear();
        actual = 0.0;
        CHECK(rtl.setSampleRate(1000000, actual));
        CHECK_NEAR(actual, 1000000.0265, 0.002);
        w = fake.writes();
        CHECK(w[0].data.size() == 2 && w[0].data[0] == 0x07 && w[0].data[1] == 0x33);
        CHECK(w[1].data.size() == 2 && w[1].data[0] == 0x33 && w[1].data[1] == 0x30);
        std::printf("rate 1.0 MS/s -> ratio bytes %02X %02X %02X %02X, exact %.4f Hz\n",
                    w[0].data[0], w[0].data[1], w[1].data[0], w[1].data[1], actual);

        // THE TWO WINDOWS. The resampler cannot express 300 k - 900 k and the
        // endpoint cannot carry more than 3.2 MS/s, so both are REFUSED
        // rather than programmed and silently not delivered.
        CHECK(!Rtl2832u::rateSupported(500000));
        CHECK(!Rtl2832u::rateSupported(4000000));
        CHECK(!Rtl2832u::rateSupported(225000));
        CHECK(Rtl2832u::rateSupported(250000));
        CHECK(Rtl2832u::rateSupported(3200000));
        double refused = -1.0;
        CHECK(!rtl.setSampleRate(500000, refused));
        CHECK(refused == -1.0);  // untouched on a refusal
    }

    // =======================================================================
    // 2. THE DOWN-CONVERTER AND THE PPM TRIM.
    //
    // Oracle: rtlsdr_set_if_freq() - if_freq = -((freq * 2^22) / xtal),
    // written top six bits first to page 1 registers 0x19, 0x1a, 0x1b.
    //   3,570,000 * 4,194,304 / 28,800,000 = 519,918.24 -> 519,918
    //   negated  = -519,918 = 0xFFF81112
    //   0x19 = (x >> 16) & 0x3f = 0xF8 & 0x3f = 0x38
    //   0x1a = (x >>  8) & 0xff = 0x11
    //   0x1b =  x        & 0xff = 0x12
    // =======================================================================
    {
        FakeUsbDevice fake;
        Rtl2832u rtl(fake, 100);
        CHECK(rtl.setIfFreqHz(3570000));
        const std::vector<DemodWrite> d = demodWrites(fake.writes());
        CHECK(d.size() == 3);
        CHECK(d[0].page == 1 && d[0].addr == 0x19 && d[0].value == 0x38);
        CHECK(d[1].page == 1 && d[1].addr == 0x1a && d[1].value == 0x11);
        CHECK(d[2].page == 1 && d[2].addr == 0x1b && d[2].value == 0x12);

        // Oracle: rtlsdr_set_sample_freq_correction() -
        //   offs = -ppm * 2^24 / 1e6; 0x3f takes the low byte, 0x3e the top
        //   six bits. -10 ppm -> -167.77 -> -167 = 0xFF59, so 0x3f = 0x59 and
        //   0x3e = 0xFF & 0x3f = 0x3f.
        fake.clear();
        CHECK(rtl.setFreqCorrectionPpm(10));
        const std::vector<DemodWrite> p = demodWrites(fake.writes());
        CHECK(p.size() == 2);
        CHECK(p[0].addr == 0x3f && p[0].value == 0x59);
        CHECK(p[1].addr == 0x3e && p[1].value == 0x3f);
        // ...and the corrected crystal the tuner's PLL will use.
        CHECK(rtl.correctedXtalHz() == 28800288u);
    }

    // =======================================================================
    // 3. THE I2C REPEATER, which is the difference between a tuner write that
    //    happens and one that is acknowledged and thrown away.
    //
    // Oracle: rtlsdr_set_i2c_repeater() - demod page 1 register 0x01, 0x18 on
    // and 0x10 off. The same register is the soft reset, which is why "off"
    // is 0x10 rather than 0.
    // =======================================================================
    {
        FakeUsbDevice fake;
        Rtl2832u rtl(fake, 100);
        CHECK(rtl.setI2cRepeater(true));
        CHECK(rtl.setI2cRepeater(false));
        const std::vector<DemodWrite> d = demodWrites(fake.writes());
        CHECK(d.size() == 2);
        CHECK(d[0].page == 1 && d[0].addr == 0x01 && d[0].value == 0x18);
        CHECK(d[1].page == 1 && d[1].addr == 0x01 && d[1].value == 0x10);

        // AND THE DUMMY READ AFTER EVERY DEMOD WRITE. The chip needs the
        // extra bus cycle; without it writes are dropped at random, which
        // presents as a dongle that tunes to the wrong place once in a while.
        // Oracle: the rtlsdr_demod_read_reg(dev, 0x0a, 0x01, 1) at the foot
        // of rtlsdr_demod_write_reg().
        int dummies = 0;
        for (const FakeControl& c : fake.controls) {
            if (!c.out && c.index == 0x0a && c.value == ((0x01 << 8) | 0x20)) { ++dummies; }
        }
        CHECK(dummies == 2);
    }

    // =======================================================================
    // 4. THE BASEBAND INITIALISATION, and in particular the FIR.
    //
    // Oracle: rtlsdr_init_baseband() and rtlsdr_set_fir(). The 16 DAB/FM
    // coefficients are packed as eight signed bytes followed by eight signed
    // 12-bit values three bytes to a pair, and written to page 1 registers
    // 0x1c..0x2f. Worked through for the last pair:
    //   404 -> 0x19, then (404 << 4) | ((421 >> 8) & 0x0f) = 0x41, then
    //   421 & 0xff = 0xA5.
    // =======================================================================
    {
        FakeUsbDevice fake;
        Rtl2832u rtl(fake, 100);
        CHECK(rtl.initBaseband());
        const std::vector<DemodWrite> d = demodWrites(fake.writes());

        static const std::uint8_t kFir[20] = {0xCA, 0xDC, 0xD7, 0xD8, 0xE0, 0xF2, 0x0E,
                                              0x35, 0x06, 0x50, 0x9C, 0x0D, 0x71, 0x11,
                                              0x14, 0x71, 0x74, 0x19, 0x41, 0xA5};
        int firSeen = 0;
        for (const DemodWrite& w : d) {
            if (w.page == 1 && w.addr >= 0x1c && w.addr <= 0x2f) {
                const int i = w.addr - 0x1c;
                CHECK(w.value == kFir[i]);
                ++firSeen;
            }
        }
        std::printf("FIR: %d of 20 coefficient registers written\n", firSeen);
        CHECK(firSeen == 20);

        // The three writes that turn a television receiver into an ADC: SDR
        // mode, PID filtering off, and the demodulator's digital AGC off.
        bool sdrMode = false;
        for (const DemodWrite& w : d) {
            if (w.page == 0 && w.addr == 0x19 && w.value == 0x05) { sdrMode = true; }
        }
        CHECK(sdrMode);

        // The USB block's own setup, as BLOCK writes rather than demod ones.
        const std::vector<FakeControl> w = fake.writes();
        CHECK(isBlockWrite(w[0], 1) && w[0].value == 0x2000 && w[0].data[0] == 0x09);
        CHECK(isBlockWrite(w[1], 1) && w[1].value == 0x2158);
        CHECK(isBlockWrite(w[2], 1) && w[2].value == 0x2148 && w[2].data[0] == 0x10 &&
              w[2].data[1] == 0x02);
        // Power: the demodulator supply then the ADC and PLL block.
        CHECK(isBlockWrite(w[3], 2) && w[3].value == 0x300b && w[3].data[0] == 0x22);
        CHECK(isBlockWrite(w[4], 2) && w[4].value == 0x3000 && w[4].data[0] == 0xe8);
    }

    // =======================================================================
    // 5. OPENING A DONGLE, END TO END, THROUGH THE SHIPPING PATH.
    // =======================================================================
    FakeUsbDevice* live = nullptr;  // borrowed; the source owns the transport
    RtlSdrSource src;
    {
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        live = fake.get();
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        CHECK(src.isOpen());
        CHECK(std::string(src.driverKey()) == "rtlsdr");
        CHECK(src.tunerName() == std::string("R820T"));
        std::printf("opened: %s, tuner %s, %.4f MS/s, %.4f MHz\n", src.name(),
                    src.tunerName().c_str(), src.sampleRateHz() / 1e6,
                    src.centerFrequencyHz() / 1e6);
        CHECK_NEAR(src.sampleRateHz(), 2400000.0, 1.0);
        CHECK_NEAR(src.centerFrequencyHz(), 100000000.0, 1.0);

        // The advertised range is the R82xx's own, and a tune outside it is
        // refused with a sentence rather than accepted and ignored.
        double lo = 0.0;
        double hi = 0.0;
        CHECK(src.frequencyRangeHz(lo, hi));
        CHECK_NEAR(lo, 24000000.0, 1.0);
        CHECK_NEAR(hi, 1766000000.0, 1.0);
        CHECK(!src.setCenterFrequencyHz(2000000000.0));
        CHECK(std::string(src.lastError()).find("outside") != std::string::npos);

        // ONE ANTENNA on a plain dongle, and it accepts its own name.
        CHECK(src.antennas().size() == 1);
        CHECK(src.antenna() == "RX");
        CHECK(src.setAntenna("RX"));
        CHECK(!src.setAntenna("HF"));

        // THE BIAS TEE IS OFF. This fake's EEPROM does not carry the
        // RTL2832U magic, so the force-on bit is not believed - which is the
        // guard that stops 4.5 V appearing on a stranger's coax because a
        // dongle had no EEPROM at all.
        CHECK(!src.biasT());
        CHECK(!src.eepromValid());
        CHECK(!src.biasTForcedByEeprom());
    }

    // =======================================================================
    // 6. TUNING TO 100 MHz, BYTE BY BYTE.
    //
    // The IF is 1,815,000 Hz, not the nominal 3,570,000: the bandwidth was
    // set to the 2.4 MS/s sample rate at open, and the oracle's
    // r82xx_set_bandwidth() moves the intermediate frequency as it assembles
    // the filter from a low-pass corner and two high-pass sections -
    //   2,300,000 + 380,000 + 350,000 - (1,700,000+380,000+350,000)/2
    //   = 3,030,000 - 1,215,000 = 1,815,000.
    // So the local oscillator is 100,000,000 + 1,815,000 = 101,815,000.
    //
    // Oracle: r82xx_set_freq() -> r82xx_set_mux(), r82xx_set_vga_gain(),
    // r82xx_set_pll().
    //
    // r82xx_set_mux at 101 MHz picks the "100 MHz and up" row of the band
    // table: open_d 0x00, rf_mux_ploy 0x02, tf_c 0x34.
    //
    // r82xx_set_pll for 101,815,000 Hz against a 28.8 MHz reference:
    //   mix_div    = 32          (101,815 kHz * 32 = 3,258,080 kHz, inside
    //                             the VCO's 1,770,000 - 3,540,000 kHz window)
    //   div_num    = 4           (log2(32) - 1), unchanged because the part's
    //                             autotune report (2) equals the R820T's
    //                             reference (2), so register 0x10 bits 7:5
    //                             take 4 << 5 = 0x80
    //   vco        = 3,258,080,000 Hz; nint = vco / (2*28.8M) = 56
    //   ni, si     = (56-13)/4 = 10, 56-40-13 = 3
    //   register 0x14 = ni + (si << 6) = 10 + 192 = 0xCA
    //   vco_fra    = 32,480 kHz, so the sigma-delta is powered UP
    //                (register 0x12 bit 3 clear)
    //   sdm        = 32768 + 4096 + 64 + 16 + 8 + 2 = 36,954 = 0x905A
    //                -> register 0x16 = 0x90, register 0x15 = 0x5A
    // =======================================================================
    {
        live->clear();
        CHECK(src.setCenterFrequencyHz(100000000.0));
        const std::vector<FakeControl> w = live->writes();
        dump("tune to 100 MHz", w);

        const std::vector<Expect> want = {
            {0x17, 0x00, 0x08},  // set_mux: open drain, 100 MHz row
            {0x1a, 0x02, 0xc3},  // set_mux: tracking filter, low band
            {0x1b, 0x34, 0xff},  // set_mux: tracking-filter band code
            {0x10, 0x00, 0x0b},  // set_mux: crystal loading, high-cap 0 pF
            {0x08, 0x00, 0x3f},  // set_mux: image-rejection calibration, unused
            {0x09, 0x00, 0x3f},  // set_mux: image-rejection calibration, unused
            {0x0c, 0x08, 0x9f},  // set_vga_gain: index 8 (16.3 dB)
            {0x10, 0x00, 0x10},  // set_pll: reference divider /1
            {0x1a, 0x00, 0x0c},  // set_pll: autotune window 128 kHz
            {0x12, 0x06, 0xff},  // set_pll: VCO current at maximum
            {0x10, 0x80, 0xe0},  // set_pll: divider number 4
            {0x14, 0xCA, 0xff},  // set_pll: integer divider, ni=10 si=3
            {0x12, 0x00, 0x08},  // set_pll: sigma-delta powered up
            {0x16, 0x90, 0xff},  // set_pll: sigma-delta high byte
            {0x15, 0x5A, 0xff},  // set_pll: sigma-delta low byte
            {0x1a, 0x08, 0x08},  // set_pll: autotune narrowed after lock
        };
        expectTunerSequence("tune to 100 MHz", tunerWrites(w, 0x34), want);

        // THE REPEATER BRACKETS THE WHOLE THING, and this is the assertion
        // that catches the failure mode nothing else can: a tuner write with
        // the repeater off is acknowledged by the RTL2832U and heard by
        // nobody.
        const std::vector<DemodWrite> d = demodWrites(w);
        CHECK(d.size() >= 2);
        CHECK(d.front().page == 1 && d.front().addr == 0x01 && d.front().value == 0x18);
        CHECK(d.back().page == 1 && d.back().addr == 0x01 && d.back().value == 0x10);
        CHECK_NEAR(src.centerFrequencyHz(), 100000000.0, 1.0);
    }

    // =======================================================================
    // 7. TUNING TO 1090 MHz (the frequency this product's ADS-B users live
    //    at), which exercises a different band row and a different divider.
    //
    // LO = 1,090,000,000 + 1,815,000 = 1,091,815,000.
    //   mix_div = 2 (1,091,815 kHz * 2 = 2,183,630 kHz, in the VCO window)
    //   div_num = 0, unchanged -> register 0x10 bits 7:5 = 0x00
    //   nint    = 2,183,630,000 / 57,600,000 = 37; ni = 6, si = 0
    //   0x14    = 6
    //   vco_fra = 52,430 kHz
    //   sdm     = 32768+16384+8192+2048+256+4+2 = 59,654 = 0xE906
    //   band row: 650 MHz and up - rf_mux_ploy 0x40 (tracking filter
    //   bypassed), tf_c 0x00.
    // =======================================================================
    {
        live->clear();
        CHECK(src.setCenterFrequencyHz(1090000000.0));
        const std::vector<FakeControl> w = live->writes();
        dump("tune to 1090 MHz", w);
        const std::vector<Expect> want = {
            {0x17, 0x00, 0x08}, {0x1a, 0x40, 0xc3}, {0x1b, 0x00, 0xff},
            {0x10, 0x00, 0x0b}, {0x08, 0x00, 0x3f}, {0x09, 0x00, 0x3f},
            {0x0c, 0x08, 0x9f}, {0x10, 0x00, 0x10}, {0x1a, 0x00, 0x0c},
            {0x12, 0x06, 0xff}, {0x10, 0x00, 0xe0}, {0x14, 0x06, 0xff},
            {0x12, 0x00, 0x08}, {0x16, 0xE9, 0xff}, {0x15, 0x06, 0xff},
            {0x1a, 0x08, 0x08},
        };
        expectTunerSequence("tune to 1090 MHz", tunerWrites(w, 0x34), want);
    }

    // =======================================================================
    // 8. GAIN.
    //
    // Oracle: r82xx_set_gain() and the three measured step tables. The
    // aggregate walks the LNA and mixer up alternately:
    //   24.0 dB -> the walk passes 22.9 dB at LNA 7 and stops at 25.4 dB
    //              once the mixer reaches 7 (this is the 254 entry in
    //              librtlsdr's own gain list)
    //   49.6 dB -> the top of the ladder: LNA 15 and mixer 14. Mixer step 15
    //              is NEGATIVE, so 15/15 is QUIETER - 48.8 dB - which is why
    //              the advertised maximum is the peak of the walk and not its
    //              end.
    //    0.0 dB -> LNA 0, mixer 0, and the walk stops before its first step.
    // =======================================================================
    {
        const std::vector<cascade::source::GainInfo> g = src.gains();
        CHECK(g.size() == 4);
        CHECK(g[0].name == "TUNER");
        CHECK_NEAR(g[0].minDb, 0.0, 0.001);
        CHECK_NEAR(g[0].maxDb, 49.6, 0.001);
        CHECK(g[1].name == "LNA");
        CHECK_NEAR(g[1].maxDb, 33.5, 0.001);
        CHECK(g[2].name == "MIXER");
        CHECK_NEAR(g[2].maxDb, 16.1, 0.001);
        CHECK(g[3].name == "VGA");
        CHECK_NEAR(g[3].minDb, -4.7, 0.001);
        CHECK_NEAR(g[3].maxDb, 40.8, 0.001);
        // EVERY ONE OF THEM IN DECIBELS. This driver walks the R820T's own
        // gain ladder and reports the tenths it lands on, so unlike the
        // Airspy R2/Mini - whose five are register indices - these figures
        // are measurements and the panel is right to letter them "dB".
        for (const cascade::source::GainInfo& one : g) {
            CHECK(one.unit == cascade::source::GainUnit::Decibels);
        }

        live->clear();
        CHECK(src.setGainDb("TUNER", 24.0));
        std::vector<FakeControl> w = live->writes();
        dump("gain 24.0 dB", w);
        expectTunerSequence("gain 24.0 dB", tunerWrites(w, 0x34),
                            {
                                {0x05, 0x10, 0x10},  // LNA off its own loop
                                {0x07, 0x00, 0x10},  // mixer off its own loop
                                {0x0c, 0x08, 0x9f},  // VGA index 8
                                {0x05, 0x07, 0x0f},  // LNA index 7
                                {0x07, 0x07, 0x0f},  // mixer index 7
                            });
        CHECK_NEAR(src.gainDb("TUNER"), 25.4, 0.001);
        CHECK_NEAR(src.gainDb("LNA"), 16.6, 0.001);
        CHECK_NEAR(src.gainDb("MIXER"), 8.8, 0.001);

        live->clear();
        CHECK(src.setGainDb("TUNER", 49.6));
        w = live->writes();
        expectTunerSequence("gain 49.6 dB", tunerWrites(w, 0x34),
                            {
                                {0x05, 0x10, 0x10},
                                {0x07, 0x00, 0x10},
                                {0x0c, 0x08, 0x9f},
                                {0x05, 0x0f, 0x0f},  // LNA 15
                                {0x07, 0x0e, 0x0f},  // mixer 14, not 15
                            });
        CHECK_NEAR(src.gainDb("TUNER"), 49.6, 0.001);

        live->clear();
        CHECK(src.setGainDb("TUNER", 0.0));
        expectTunerSequence("gain 0.0 dB", tunerWrites(live->writes(), 0x34),
                            {
                                {0x05, 0x10, 0x10},
                                {0x07, 0x00, 0x10},
                                {0x0c, 0x08, 0x9f},
                                {0x05, 0x00, 0x0f},
                                {0x07, 0x00, 0x0f},
                            });
        CHECK_NEAR(src.gainDb("TUNER"), 0.0, 0.001);

        // OUT OF RANGE IS CLAMPED, not refused - the DeviceSource contract -
        // and gainDb() reports what was actually set.
        CHECK(src.setGainDb("TUNER", 500.0));
        CHECK_NEAR(src.gainDb("TUNER"), 49.6, 0.001);
        CHECK(!src.setGainDb("NOSUCH", 10.0));

        // A named stage on its own.
        live->clear();
        CHECK(src.setGainDb("VGA", 16.3));
        expectTunerSequence("VGA to 16.3 dB", tunerWrites(live->writes(), 0x34),
                            {{0x0c, 0x08, 0x9f}});
        CHECK_NEAR(src.gainDb("VGA"), 16.3, 0.001);

        // AGC on: both loops handed back to the part, the VGA parked at
        // 26.5 dB (index 11), and the demodulator's own digital AGC brought
        // in step so the two cannot fight over the same signal.
        live->clear();
        CHECK(src.setAutoGain(true));
        CHECK(src.autoGain());
        w = live->writes();
        dump("AGC on", w);
        expectTunerSequence("AGC on", tunerWrites(w, 0x34),
                            {
                                {0x05, 0x00, 0x10},  // LNA loop on
                                {0x07, 0x10, 0x10},  // mixer loop on
                                {0x0c, 0x0b, 0x9f},  // VGA parked at index 11
                            });
        bool demodAgcOn = false;
        for (const DemodWrite& dw : demodWrites(w)) {
            if (dw.page == 0 && dw.addr == 0x19 && dw.value == 0x25) { demodAgcOn = true; }
        }
        CHECK(demodAgcOn);

        live->clear();
        CHECK(src.setAutoGain(false));
        CHECK(!src.autoGain());
        w = live->writes();
        expectTunerSequence("AGC off", tunerWrites(w, 0x34),
                            {
                                {0x05, 0x10, 0x10},
                                {0x07, 0x00, 0x10},
                                {0x0c, 0x08, 0x9f},
                                {0x05, 0x0f, 0x0f},  // the manual indices restored
                                {0x07, 0x0e, 0x0f},
                            });
        bool demodAgcOff = false;
        for (const DemodWrite& dw : demodWrites(w)) {
            if (dw.page == 0 && dw.addr == 0x19 && dw.value == 0x05) { demodAgcOff = true; }
        }
        CHECK(demodAgcOff);

        // USER BUG A (2026-11-23): A GAIN WRITTEN BY HAND LEAVES AUTOMATIC GAIN, through every setter. A named stage used to write its index with both loops still on the part, so
        // under automatic gain the write did nothing and the driver kept saying "automatic".
        live->clear();
        CHECK(src.setAutoGain(true));
        CHECK(src.autoGain());
        live->clear();
        CHECK(src.setGainDb("LNA", 0.0));
        w = live->writes();
        CHECK(!src.autoGain());   // the driver's flag
        expectTunerSequence("LNA by hand under automatic gain", tunerWrites(w, 0x34),
                            {
                                {0x05, 0x10, 0x10},  // the tuner's own AGC off: LNA off its loop
                                {0x07, 0x00, 0x10},  // mixer off its loop
                                {0x0c, 0x08, 0x9f},  // the VGA back at its manual index
                                {0x05, 0x0f, 0x0f},  // the manual indices put back
                                {0x07, 0x0e, 0x0f},
                                {0x05, 0x00, 0x0f},  // then the LNA index asked for
                            });
        bool stageDemodAgcOff = false;
        for (const DemodWrite& dw : demodWrites(w)) {
            if (dw.page == 0 && dw.addr == 0x19 && dw.value == 0x05) { stageDemodAgcOff = true; }   // the demodulator's AGC bit
        }
        CHECK(stageDemodAgcOff);
        CHECK_NEAR(src.gainDb("LNA"), 0.0, 0.001);
        // already manual: the next stage write is that write and nothing else (no AGC bit, no loop release)
        live->clear();
        CHECK(src.setGainDb("MIXER", 0.0));
        expectTunerSequence("MIXER by hand, already manual", tunerWrites(live->writes(), 0x34), {{0x07, 0x00, 0x0f}});
        for (const DemodWrite& dw : demodWrites(live->writes())) { CHECK(!(dw.page == 0 && dw.addr == 0x19)); }   // (the repeater's own switching is a demodulator write too: it is the AGC bit that must stay untouched)
        // the overall gain does the same: automatic gain on, a TUNER write, the driver and the demodulator both manual
        live->clear();
        CHECK(src.setAutoGain(true));
        live->clear();
        CHECK(src.setGainDb("TUNER", 24.0));
        w = live->writes();
        CHECK(!src.autoGain());
        bool aggDemodAgcOff = false;
        for (const DemodWrite& dw : demodWrites(w)) {
            if (dw.page == 0 && dw.addr == 0x19 && dw.value == 0x05) { aggDemodAgcOff = true; }
        }
        CHECK(aggDemodAgcOff);
    }

    // =======================================================================
    // 9. A SAMPLE-RATE CHANGE IS MADE ON A QUIET STREAM.
    // =======================================================================
    {
        CHECK(src.start());
        CHECK(src.running());
        const int startsBefore = live->streamStarts;
        const int stopsBefore = live->streamStops;
        live->clear();
        CHECK(src.setSampleRateHz(1024000.0));
        CHECK_NEAR(src.sampleRateHz(), 1024000.0, 20.0);
        // The stream really was taken down and put back, not reprogrammed
        // underneath itself.
        std::printf("rate change while streaming: %d stop(s), %d start(s)\n",
                    live->streamStops - stopsBefore, live->streamStarts - startsBefore);
        CHECK(live->streamStops == stopsBefore + 1);
        CHECK(live->streamStarts == startsBefore + 1);

        // 2 MS/s IS ON THE MENU (field data 2026-11-19: every RTL-SDR open asked for the 2 MS/s default, was snapped to 2.048 and journalled
        // "out of range" - 12 of 12 opens - though the chip makes 2 MS/s: its resampler ratio gives 2000000.03 S/s). It lands where asked.
        CHECK(src.setSampleRateHz(2000000.0));
        CHECK_NEAR(src.sampleRateHz(), 2000000.0, 2.0);
        // A rate that is not on the menu is COERCED to the nearest one, not refused: 2.1 MS/s is nearer 2.048 than 2.16.
        CHECK(src.setSampleRateHz(2100000.0));
        CHECK_NEAR(src.sampleRateHz(), 2048000.0, 20.0);
        src.stop();
        CHECK(!src.running());
    }

    // =======================================================================
    // 10. SAMPLES: the byte pair to complex<float> conversion, and the
    //     reader thread that carries it.
    // =======================================================================
    {
        // A buffer whose bytes are known, delivered through the whole reader
        // path. 0x00 is the bottom of the scale, 0x80 is the middle, 0xFF the
        // top; the map is (b - 127.5) / 128, so those are -0.996, +0.004 and
        // +0.996 - inside [-1, 1) as the pipeline requires.
        std::vector<std::uint8_t> payload(1024);
        for (std::size_t i = 0; i < payload.size(); i += 4) {
            payload[i] = 0x00;
            payload[i + 1] = 0xFF;
            payload[i + 2] = 0x80;
            payload[i + 3] = 0x80;
        }
        live->bulkQueue.push_back(payload);
        CHECK(src.start());
        std::vector<std::complex<float>> got(1024);
        std::size_t total = 0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (total < 512 && std::chrono::steady_clock::now() < until) {
            total += src.read(got.data() + total, 512 - total);
        }
        std::printf("reader delivered %zu samples; first pair (%.4f, %.4f) (%.4f, %.4f)\n",
                    total, got[0].real(), got[0].imag(), got[1].real(), got[1].imag());
        CHECK(total == 512);
        CHECK_NEAR(got[0].real(), -0.99609375, 1e-6);
        CHECK_NEAR(got[0].imag(), 0.99609375, 1e-6);
        CHECK_NEAR(got[1].real(), 0.00390625, 1e-6);
        CHECK_NEAR(got[1].imag(), 0.00390625, 1e-6);
        CHECK(!src.faulted());

        // The health line, in the same words the Soapy path writes, so one
        // log reads the same whichever way a radio was opened.
        const std::string health = src.streamHealthLine();
        std::printf("%s\n", health.c_str());
        CHECK(health.find("source: stream health - reads ") == 0);
        CHECK(health.find("512 samples in") != std::string::npos);
        src.stop();
    }

    // =======================================================================
    // 11. A DEVICE THAT GOES AWAY MID-STREAM.
    //
    // The whole point of owning the reader thread: a negative read faults the
    // source, the thread LEAVES, and stop() returns promptly rather than
    // waiting for a dead device. A driver that retried forever here is
    // exactly what made a pulled RTL-SDR look like a frozen application.
    // =======================================================================
    {
        live->failBulkAfter = 0;  // the very next read fails
        CHECK(src.start());
        const auto t0 = std::chrono::steady_clock::now();
        bool faulted = false;
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
            if (src.faulted()) {
                faulted = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const double faultMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        std::printf("a lost device faulted the source after %.0f ms: %s\n", faultMs,
                    src.lastError());
        CHECK(faulted);
        CHECK(src.deviceDead());
        CHECK(src.faultedWhile() == "reading samples");

        // AND THE THREAD ACTUALLY LEFT, which is a different claim from "the
        // fault was recorded" and the one that matters. A reader that records
        // the fault and keeps looping hammers a dead device at full speed
        // until stop() - a whole core burned to produce nothing, which is
        // exactly the shape of the frozen-spectrum reports this driver
        // exists to end. stop() still returns promptly in that state, so
        // timing alone cannot see it: the evidence has to be that NO FURTHER
        // READ WAS ATTEMPTED.
        const int readsAtFault = live->bulkReads;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        std::printf("reads at the fault: %d; 250 ms later: %d\n", readsAtFault,
                    live->bulkReads);
        CHECK(live->bulkReads == readsAtFault);

        const auto t1 = std::chrono::steady_clock::now();
        src.stop();
        const double stopMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1)
                .count();
        std::printf("stop() after the fault returned in %.0f ms\n", stopMs);
        CHECK(stopMs < 500.0);
        CHECK(!src.running());
        // A condemned radio refuses to start again rather than pretending.
        CHECK(!src.start());
    }

    // =======================================================================
    // 12. AN RTL-SDR BLOG V4 AT 7 MHz - the upconverter path.
    //
    // Sixteen of this product's users have a V4, and without this path a V4
    // hears NOTHING below 24 MHz.
    //
    // Oracle: r82xx_set_freq() in the rtlsdrblog fork, the is_rtlsdr_blog_v4
    // branch. The tuner is asked for 7,000,000 + 28,800,000 = 35,800,000, so
    // the LO is 35,800,000 + 1,815,000 = 37,615,000.
    //   mix_div = 64 (37,615 kHz * 64 = 2,407,360 kHz, in the VCO window)
    //   div_num = 5, then MINUS ONE: this is an R828D, whose VCO power
    //             reference is 1, and the part's autotune reports 2 - so
    //             register 0x10 bits 7:5 take 4 << 5 = 0x80
    //   nint    = 2,407,360,000 / 57,600,000 = 41; ni = 7, si = 0 -> 0x14 = 7
    //   vco_fra = 45,760 kHz
    //   sdm     = 32768+16384+2048+512+256+64+32 = 52,064 = 0xCB60
    //   band row: 0 MHz - open_d 0x08, rf_mux_ploy 0x02, tf_c 0xDF
    // then the V4's own work: the notch filters stay ON (7 MHz is outside all
    // three notch bands), the tracking filter is BYPASSED for HF, and the
    // input switch moves to cable 2 with GPIO 5 driving the upconverter.
    // =======================================================================
    {
        RtlSdrSource v4;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsBlogV4(*fake);
        FakeUsbDevice* f = fake.get();
        CHECK(v4.openWithTransport(std::move(fake), "fake Blog V4"));
        CHECK(v4.tunerName() == std::string("R828D (RTL-SDR Blog V4)"));

        // The range that makes a V4 a V4.
        double lo = 0.0;
        double hi = 0.0;
        CHECK(v4.frequencyRangeHz(lo, hi));
        CHECK_NEAR(lo, 500000.0, 1.0);
        CHECK(v4.antennas().size() == 2);

        f->clear();
        CHECK(v4.setCenterFrequencyHz(7000000.0));
        const std::vector<FakeControl> w = f->writes();
        dump("V4 tune to 7 MHz", w);
        expectTunerSequence("V4 tune to 7 MHz", tunerWrites(w, 0x74),
                            {
                                {0x17, 0x08, 0x08},  // set_mux: 0 MHz row, open drain low
                                {0x1a, 0x02, 0xc3},  // set_mux: tracking filter, low band
                                {0x1b, 0xDF, 0xff},  // set_mux: band code
                                {0x10, 0x00, 0x0b},
                                {0x08, 0x00, 0x3f},
                                {0x09, 0x00, 0x3f},
                                {0x0c, 0x08, 0x9f},
                                {0x10, 0x00, 0x10},
                                {0x1a, 0x00, 0x0c},
                                {0x12, 0x06, 0xff},
                                {0x10, 0x80, 0xe0},  // divider 4 after the -1 correction
                                {0x14, 0x07, 0xff},  // ni = 7, si = 0
                                {0x12, 0x00, 0x08},
                                {0x16, 0xCB, 0xff},  // sigma-delta high byte
                                {0x15, 0x60, 0xff},  // sigma-delta low byte
                                {0x1a, 0x08, 0x08},
                                {0x17, 0x08, 0x08},  // notches ON (7 MHz is outside them)
                                {0x1a, 0x40, 0xc3},  // tracking filter BYPASSED for HF
                                {0x1b, 0x00, 0xff},  // ...and its band code cleared
                                {0x06, 0x08, 0x08},  // cable 2 in: the HF input
                                {0x05, 0x00, 0x40},  // cable 1 (VHF) out
                                {0x05, 0x20, 0x20},  // air in (UHF) out
                            });

        // THE UPCONVERTER SWITCH, which lives on the DONGLE and not on the
        // tuner: GPIO 5 driven low for the HF path. It reaches the wire as
        // system-block writes to GPD, GPOE and GPO.
        bool sawGpo = false;
        for (const FakeControl& c : w) {
            if (isBlockWrite(c, 2) && c.value == 0x3001) { sawGpo = true; }
        }
        CHECK(sawGpo);
        CHECK(v4.antenna() == "HF");

        // ...and above 28.8 MHz the same dongle reports the ordinary path.
        CHECK(v4.setCenterFrequencyHz(100000000.0));
        CHECK(v4.antenna() == "RX");
        // The notch filters come OFF inside the broadcast FM band, which is
        // the opposite of what the name suggests and is the whole point:
        // 100 MHz is inside the 85-112 MHz notch.
        f->clear();
        CHECK(v4.setCenterFrequencyHz(95000000.0));
        const std::vector<TunerWrite> nw = tunerWrites(f->writes(), 0x74);
        bool notchOpened = false;
        for (std::size_t i = 6; i < nw.size(); ++i) {
            if (nw[i].reg == 0x17 && (nw[i].value & 0x08) == 0x00) { notchOpened = true; }
        }
        CHECK(notchOpened);
        v4.closeDevice();
    }

    // =======================================================================
    // 13. AN OPEN THAT FAILS LEAVES NOTHING HALF BUILT.
    // =======================================================================
    {
        RtlSdrSource bad;
        auto fake = std::make_unique<FakeUsbDevice>();
        // Nothing dressed: no tuner answers at either address.
        CHECK(!bad.openWithTransport(std::move(fake), "a dongle with no tuner"));
        CHECK(!bad.isOpen());
        CHECK(std::string(bad.lastError()).find("tuner") != std::string::npos);
        CHECK(bad.gains().size() == 4);  // the list is static; it does not crash
        CHECK(!bad.start());

        RtlSdrSource silent;
        auto mute = std::make_unique<FakeUsbDevice>();
        mute->failControlAfter = 0;  // the very first register write fails
        CHECK(!silent.openWithTransport(std::move(mute), "a dongle that does not answer"));
        CHECK(std::string(silent.lastError()).find("did not answer") != std::string::npos);

        RtlSdrSource none;
        CHECK(!none.openWithTransport(nullptr, "nothing at all"));
    }

    // =======================================================================
    // 13b. A FIRST REGISTER WRITE THAT IS NOT TAKEN IS TRIED ONCE MORE (0.99.122).
    //
    // The maker's driver does not end an open on its first write: it resets the
    // device and goes on (rtlsdr_open, "perform a dummy write, if it fails,
    // reset the device"). On Windows that reset is the bulk pipe's. This driver
    // gave up on the one refusal (77 field reports, 17 installs, say "the radio
    // did not answer its first register write").
    // =======================================================================
    {
        // The check and the bring-up write the same register with the same value; a healthy open makes exactly those two.
        const auto isUsbSysCtl = [](const FakeControl& c) { return isBlockWrite(c, 1) && c.value == 0x2000; };

        // A: refused once. The pipe is reset, the write is made again and the open goes through.
        {
            RtlSdrSource s;
            auto fake = std::make_unique<FakeUsbDevice>();
            dressAsR820T(*fake);
            FakeUsbDevice* raw = fake.get();
            auto writes = std::make_shared<int>(0);
            fake->refuseControlOut = [writes, isUsbSysCtl](const FakeControl& c) { return isUsbSysCtl(c) && ++*writes == 1; };
            const bool ok = s.openWithTransport(std::move(fake), "a dongle that refuses once");
            std::printf("  13b A, one refusal: open %d, writes %d, error: %s\n", ok ? 1 : 0, *writes, s.lastError());
            CHECK(ok);
            CHECK(*writes == 3);   // the refused one, the second try, and the bring-up's own
            if (ok) { CHECK(raw->pipeResets == 1); }
        }

        // B: it takes the whole control timeout to fail, once. A transfer that ran its bound latches the chip object, so the second try needs a new operation.
        {
            RtlSdrSource s;
            auto fake = std::make_unique<FakeUsbDevice>();
            dressAsR820T(*fake);
            auto writes = std::make_shared<int>(0);
            fake->refuseControlOut = [writes, isUsbSysCtl](const FakeControl& c) {
                if (!isUsbSysCtl(c) || ++*writes != 1) { return false; }
                std::this_thread::sleep_for(std::chrono::milliseconds(520));
                return true;
            };
            const bool ok = s.openWithTransport(std::move(fake), "a dongle that is slow to answer once");
            std::printf("  13b B, one timeout: open %d, writes %d, error: %s\n", ok ? 1 : 0, *writes, s.lastError());
            CHECK(ok);
            CHECK(*writes == 3);
        }

        // C: refused both times. The same words as before, after exactly two writes and one pipe reset; all that follows is the teardown's power-down.
        {
            RtlSdrSource s;
            auto fake = std::make_unique<FakeUsbDevice>();
            dressAsR820T(*fake);
            FakeUsbDevice* raw = fake.get();
            auto writes = std::make_shared<int>(0);
            auto other = std::make_shared<int>(0);
            auto resetsAtSecond = std::make_shared<int>(-1);
            fake->refuseControlOut = [raw, writes, other, resetsAtSecond, isUsbSysCtl](const FakeControl& c) {
                if (!isUsbSysCtl(c)) {
                    if (!(isBlockWrite(c, 2) && c.value == 0x3000 && c.data == std::vector<std::uint8_t>{0x20})) { ++*other; }
                    return false;
                }
                if (++*writes == 2) { *resetsAtSecond = raw->pipeResets; }
                return true;
            };
            CHECK(!s.openWithTransport(std::move(fake), "a dongle that refuses twice"));
            std::printf("  13b C, two refusals: writes %d, other writes %d, resets before the second %d, error: %s\n", *writes, *other, *resetsAtSecond, s.lastError());
            CHECK(std::string(s.lastError()).find("did not answer its first register write") != std::string::npos);
            CHECK(*writes == 2);
            CHECK(*other == 0);
            CHECK(*resetsAtSecond == 1);
        }

        // D: a dongle that answers sees what it always did: two writes of this register, no pipe reset. All four shapes this driver tells apart.
        for (const auto dress : {&dressAsR820T, &dressAsPlainR828D, &dressAsBlogV4, &dressAsBlogV4L}) {
            RtlSdrSource s;
            auto fake = std::make_unique<FakeUsbDevice>();
            dress(*fake);
            FakeUsbDevice* raw = fake.get();
            auto writes = std::make_shared<int>(0);
            fake->refuseControlOut = [writes, isUsbSysCtl](const FakeControl& c) {
                if (isUsbSysCtl(c)) { ++*writes; }
                return false;
            };
            const bool ok = s.openWithTransport(std::move(fake), "a healthy dongle");
            CHECK(ok);
            CHECK(*writes == 2);
            if (ok) { CHECK(raw->pipeResets == 0); }
        }
    }

    // =======================================================================
    // 14. WHICH DONGLE THIS IS, AND THEREFORE WHAT CLOCKS ITS TUNER.
    //
    // This is the block that would have caught the field report of 2026-09-15:
    // a Blog V4 on Windows 11 that logged "the tuner did not lock" at every
    // frequency its owner tuned to - 100, 1090, 131.525, 145.65 MHz - while
    // samples flowed normally.
    //
    // The chain is short and every link of it was already here except the
    // first. A V4 is an R828D that keeps the demodulator's 28.8 MHz crystal
    // as its PLL reference, where every other R828D has its own 16 MHz one
    // (librtlsdr.c rtlsdr_open: "If NOT an RTL-SDR Blog V4, set typical R828D
    // 16 MHz freq. Otherwise, keep at 28.8 MHz"). The ONLY thing that tells
    // them apart is the USB manufacturer and product strings. Read the wrong
    // reference and the PLL is programmed 1.8x away from where it was asked
    // to go: it still locks during the 56 MHz filter calibration, because
    // 1.8 x 1792 MHz lands inside the VCO's 1770-3540 MHz window by luck, so
    // the dongle opens and streams - and then fails to lock at essentially
    // everything else.
    //
    // Two things stopped the old fixture from noticing. It put the product
    // string at index 2, which is a convention and not a rule - the bench
    // RTL2838 reports iProduct FIVE - and it answered a 256-byte descriptor
    // request in full, where real hardware answers it with zero bytes and no
    // error (measured through WinUsb_ControlTransfer and WinUsb_GetDescriptor
    // alike; 255 works, 256 does not). Both are modelled now.
    //
    // The assertion is the PLL's integer-divider register at one frequency,
    // because that is where the reference actually shows up. At 100 MHz, with
    // the 1,815,000 Hz IF the driver runs at after its default bandwidth
    // (block 12 uses the same one), the LO is 101,815,000 Hz and mix_div is
    // 32, so the VCO is 3,258,080,000 Hz:
    //   28.8 MHz reference: nint = 3,258,080,000 / 57,600,000 =  56
    //                       ni = (56-13)/4 = 10, si = 3    -> 0x14 = 0xCA
    //   16.0 MHz reference: nint = 3,258,080,000 / 32,000,000 = 101
    //                       ni = (101-13)/4 = 22, si = 0   -> 0x14 = 0x16
    // A V4 that writes 0x16 is the defect, in one byte.
    // =======================================================================
    {
        auto dividerByteAt100MHz = [](void (*dress)(FakeUsbDevice&), RtlSdrSource& src,
                                      const char* what) {
            auto fake = std::make_unique<FakeUsbDevice>();
            dress(*fake);
            FakeUsbDevice* f = fake.get();
            CHECK(src.openWithTransport(std::move(fake), what));
            f->clear();
            CHECK(src.setCenterFrequencyHz(100000000.0));
            int value = -1;
            for (const TunerWrite& t : tunerWrites(f->writes(), 0x74)) {
                if (t.reg == 0x14) { value = t.value; }
            }
            return value;
        };

        RtlSdrSource v4;
        const int v4Divider = dividerByteAt100MHz(dressAsBlogV4, v4, "fake Blog V4");
        // Recognised at all - which needs the strings to have been read from
        // the index the DEVICE DESCRIPTOR names, with a request the device
        // will actually answer.
        CHECK(v4.tunerName() == std::string("R828D (RTL-SDR Blog V4)"));
        CHECK(v4Divider == 0xCA);
        v4.closeDevice();

        // ...and the same assertion the other way round, so this proves the
        // driver picks the right reference rather than merely preferring
        // 28.8 MHz. A plain R828D must still get its own 16 MHz crystal.
        RtlSdrSource plain;
        const int plainDivider = dividerByteAt100MHz(dressAsPlainR828D, plain, "fake R828D");
        CHECK(plain.tunerName() == std::string("R828D"));
        CHECK(plainDivider == 0x16);
        CHECK(plainDivider != v4Divider);
        plain.closeDevice();
    }

    // =======================================================================
    // 15. A DESCRIPTOR REQUEST THIS DRIVER MAKES MUST BE ONE A DEVICE ANSWERS.
    //
    // The rule, stated where it can go red: every GET_DESCRIPTOR this driver
    // sends asks for at most 255 bytes. A descriptor's bLength is one byte,
    // so 256 is one past every legal answer, and the RTL2832U's control
    // endpoint answers it with nothing at all - successfully, which is what
    // made it invisible. The transcript is the evidence: no standard
    // GET_DESCRIPTOR (request type 0x80, request 0x06) may carry a length
    // above 255.
    // =======================================================================
    {
        RtlSdrSource v4;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsBlogV4(*fake);
        FakeUsbDevice* f = fake.get();
        CHECK(v4.openWithTransport(std::move(fake), "fake Blog V4"));
        int descriptorReads = 0;
        int overlong = 0;
        for (const FakeControl& c : f->controls) {
            if (c.out || c.requestType != 0x80 || c.request != 0x06) { continue; }
            ++descriptorReads;
            // A read the fake refused comes back empty; a read it answered
            // carries the descriptor. Either way an over-long request is the
            // thing being ruled out, and the fake's own ceiling is what an
            // over-long one produces - so the check is that every descriptor
            // read got SOMETHING back.
            if (c.data.empty()) { ++overlong; }
        }
        // The device descriptor, the language list and two strings.
        CHECK(descriptorReads >= 4);
        CHECK(overlong == 0);
        v4.closeDevice();
    }

    // =======================================================================
    // 16. A TUNER THAT WILL NOT LOCK SAYS SO ONCE, AND THEN COUNTS.
    //
    // A PLL driven from the wrong reference does not fail once: it fails on
    // EVERY retune, for as long as the radio is open. The field report that
    // found the defect above carried one identical warning line per frequency
    // and no total, so it said "this happened" over and over and never said
    // "this happened four times" - and a reader cannot tell a radio that
    // stumbled once at the edge of its range from one that is deaf
    // everywhere.
    //
    // So the contract is: the first failure in an open carries the whole
    // explanation, including the two facts that separate those two causes
    // (which tuner, and what reference), and every later one only increments
    // a counter that close() states. Staged by letting the tuner report lock
    // during the filter calibration - the open has to succeed for there to be
    // anything to retune - and then taking the lock bit away.
    // =======================================================================
    {
        cascade::core::DiagLog::instance().resetForTest();
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsBlogV4(*fake);
        FakeUsbDevice* f = fake.get();
        CHECK(src.openWithTransport(std::move(fake), "fake Blog V4"));

        // raw[2] 0x02 reversed is 0x40, the lock bit. Clearing it is a tuner
        // whose PLL never locks.
        f->answerIn(0, 0x0074, 0x0600, {0x69, 0x00, 0x00, 0x00, 0xA4});
        CHECK(src.setCenterFrequencyHz(100000000.0));
        CHECK(src.setCenterFrequencyHz(131525000.0));
        CHECK(src.setCenterFrequencyHz(145650000.0));
        CHECK(src.setCenterFrequencyHz(1090000000.0));

        int warnings = 0;
        bool namedTheReference = false;
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (line.find("did not lock at") == std::string::npos) { continue; }
            ++warnings;
            // WHERE it failed is the frequency the user tuned to, and no
            // report may carry it (0.99.33: this line said "at 100.0000 MHz").
            CHECK(line.find("100.0000") == std::string::npos);
            CHECK(line.find("100000000") == std::string::npos);
            if (line.find("28.8000 MHz reference") != std::string::npos &&
                line.find("RTL-SDR Blog V4") != std::string::npos) {
                namedTheReference = true;
            }
        }
        // Four failed tunes, ONE warning.
        CHECK(warnings == 1);
        CHECK(namedTheReference);

        src.closeDevice();
        int totals = 0;
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (line.find("failed to lock on 4 tunes") != std::string::npos) { ++totals; }
        }
        CHECK(totals == 1);

        // ...and a fresh open starts the count again rather than staying
        // silent because a previous radio had already complained.
        cascade::core::DiagLog::instance().resetForTest();
        RtlSdrSource again;
        auto fake2 = std::make_unique<FakeUsbDevice>();
        dressAsBlogV4(*fake2);
        FakeUsbDevice* f2 = fake2.get();
        CHECK(again.openWithTransport(std::move(fake2), "fake Blog V4"));
        f2->answerIn(0, 0x0074, 0x0600, {0x69, 0x00, 0x00, 0x00, 0xA4});
        CHECK(again.setCenterFrequencyHz(100000000.0));
        int warnedAgain = 0;
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (line.find("did not lock at") != std::string::npos) { ++warnedAgain; }
        }
        CHECK(warnedAgain == 1);
        again.closeDevice();
    }

    // =======================================================================
    // 17. A BLOG V4 AT EXACTLY 28.8 MHz - where the input switch and the PLL
    //     must agree about which path the signal is on.
    //
    // Two decisions move together on a V4: which physical input is wired in
    // (register 0x06 bit 3 plus GPIO 5 - the upconverter-fed HF input, or the
    // direct one), and what frequency the tuner is asked for on that path
    // (rf + 28.8 MHz behind the upconverter, rf itself otherwise). Before
    // this block the switch said "HF" at exactly 28,800,000 Hz (<=) while the
    // PLL was programmed for the raw path (<), so a V4 parked on its own
    // crystal frequency listened to the upconverter's output tuned as if it
    // were the antenna - and heard nothing.
    //
    // The boundary belongs to the HF side, as antenna() has always reported
    // it. The PLL bytes are the evidence, worked by the oracle's arithmetic
    // with the 1,815,000 Hz IF block 12 uses:
    //
    //   28,800,000 on the HF path: LO = 28.8 + 28.8 + 1.815 = 59,415,000
    //     mix_div = 32 (59,415 kHz * 32 = 1,901,280 kHz, in the VCO window)
    //     div_num = 4, MINUS ONE for the R828D's reference -> bits 7:5 = 0x60
    //     nint    = 1,901,280,000 / 57,600,000 = 33; ni = 5, si = 0 -> 0x05
    //     vco_fra = 480 kHz -> sdm = 512 + 32 + 2 = 546 = 0x0222
    //   28,800,001 on the direct path: LO = 30,615,001
    //     mix_div = 64, div_num 5 - 1 = 4 -> bits 7:5 = 0x80
    //     nint    = 1,959,360,064 / 57,600,000 = 34; ni = 5, si = 1 -> 0x45
    // The defect wrote 0x80 / 0x45 at 28,800,000 with the switch on HF.
    // =======================================================================
    {
        struct PllBytes {
            int divider = -1;  // register 0x10 bits 7:5, as written before 0x14
            int integer = -1;  // register 0x14
            int sdmHi = -1;    // register 0x16
            int sdmLo = -1;    // register 0x15
            int cable2 = -1;   // register 0x06 bit 3, if the switch moved
        };
        auto pllOf = [](const std::vector<TunerWrite>& t) {
            PllBytes p;
            int last10 = -1;
            for (const TunerWrite& x : t) {
                if (x.reg == 0x10) { last10 = x.value; }
                if (x.reg == 0x14) {
                    p.integer = x.value;
                    p.divider = last10 < 0 ? -1 : (last10 & 0xe0);
                }
                if (x.reg == 0x16) { p.sdmHi = x.value; }
                if (x.reg == 0x15) { p.sdmLo = x.value; }
                if (x.reg == 0x06) { p.cable2 = x.value & 0x08; }
            }
            return p;
        };

        RtlSdrSource v4;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsBlogV4(*fake);
        FakeUsbDevice* f = fake.get();
        CHECK(v4.openWithTransport(std::move(fake), "fake Blog V4"));

        f->clear();
        CHECK(v4.setCenterFrequencyHz(28800000.0));
        const PllBytes at = pllOf(tunerWrites(f->writes(), 0x74));
        std::printf("V4 at 28,800,000 Hz: divider %02X, 0x14 %02X, sdm %02X%02X, cable2 %d\n",
                    at.divider, at.integer, at.sdmHi, at.sdmLo, at.cable2);
        CHECK(at.cable2 == 0x08);          // the switch: HF, the upconverter's output
        CHECK(v4.antenna() == "HF");       // ...and the readout agrees with it
        CHECK(at.divider == 0x60);         // the PLL: the UPCONVERTED frequency
        CHECK(at.integer == 0x05);
        CHECK(at.sdmHi == 0x02);
        CHECK(at.sdmLo == 0x22);

        // One hertz above, both decisions flip together.
        f->clear();
        CHECK(v4.setCenterFrequencyHz(28800001.0));
        const PllBytes above = pllOf(tunerWrites(f->writes(), 0x74));
        std::printf("V4 at 28,800,001 Hz: divider %02X, 0x14 %02X, cable2 %d\n", above.divider,
                    above.integer, above.cable2);
        CHECK(above.cable2 == 0x00);
        CHECK(v4.antenna() == "RX");
        CHECK(above.divider == 0x80);
        CHECK(above.integer == 0x45);
        v4.closeDevice();
    }

    // =======================================================================
    // 18. A STREAM THAT WILL NOT COME BACK AFTER A RATE CHANGE FAULTS THE
    //     SOURCE.
    //
    // A rate change is made on a quiet stream (block 9): the pipe is closed,
    // the resampler reprogrammed, the pipe reopened. If the reopen fails, the
    // reader thread wakes to a closed pipe and leaves - and before this block
    // it left WITHOUT a fault, so the source said running() and not
    // faulted() while delivering nothing, forever. faulted() is the one
    // thing the pipeline's source loop polls; a dead source that never sets
    // it is a frozen spectrum under a lit RECEIVING. Staged
    // deterministically: the fake refuses the second beginBulkStream(), and
    // everything asserted is decided inside setSampleRateHz() itself.
    // =======================================================================
    {
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        FakeUsbDevice* f = fake.get();
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        CHECK(src.start());
        CHECK(src.running());
        f->failBeginBulkAfter = f->beginBulkCalls;  // the restart is refused

        CHECK(!src.setSampleRateHz(1024000.0));
        std::printf("rate change with a refused restart: faulted %d, dead %d, while '%s': %s\n",
                    src.faulted() ? 1 : 0, src.deviceDead() ? 1 : 0,
                    src.faultedWhile().c_str(), src.lastError());
        CHECK(src.faulted());
        CHECK(src.deviceDead());
        CHECK(src.faultedWhile() == "restarting the stream after a rate change");
        CHECK(std::string(src.lastError()).find("would not start") != std::string::npos);

        // And the rest of the contract a faulted source keeps: stop() is
        // prompt, and a condemned radio will not pretend to start again.
        const auto t0 = std::chrono::steady_clock::now();
        src.stop();
        const double stopMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        CHECK(stopMs < 500.0);
        CHECK(!src.running());
        CHECK(!src.start());
        src.closeDevice();
    }

    // =======================================================================
    // 19. THE DIVIDER CORRECTION CANNOT WRAP BELOW ZERO.
    //
    // Above 885 MHz the divider search lands on mix_div 2, div_num 0. The
    // correction then moves div_num one step against the VCO autotune
    // report, and on an R820T (reference 2) a report of 3 asks for one step
    // DOWN - from 0, which in a uint8_t is 255, and register 0x10 bits 7:5
    // took 255 << 5 = 0xE0: divider field 7, a divider the search never
    // chose. There is no divider below 0, so the correction stops there.
    //
    // The report is raw[4]: 0xAC reversed is 0x35, bits 5:4 = 3, and the
    // calibration nibble stays 5. Set after the open, so only the tune under
    // test sees it. Everything else is block 7's 1090 MHz sequence, byte for
    // byte, including the divider at 0x00.
    // =======================================================================
    {
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        FakeUsbDevice* f = fake.get();
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        f->answerIn(0, 0x0034, 0x0600, {0x69, 0x00, 0x02, 0x00, 0xAC});
        f->clear();
        CHECK(src.setCenterFrequencyHz(1090000000.0));
        const std::vector<FakeControl> w = f->writes();
        dump("tune to 1090 MHz with a VCO report of 3", w);
        expectTunerSequence("tune to 1090 MHz with a VCO report of 3", tunerWrites(w, 0x34),
                            {
                                {0x17, 0x00, 0x08}, {0x1a, 0x40, 0xc3}, {0x1b, 0x00, 0xff},
                                {0x10, 0x00, 0x0b}, {0x08, 0x00, 0x3f}, {0x09, 0x00, 0x3f},
                                {0x0c, 0x08, 0x9f}, {0x10, 0x00, 0x10}, {0x1a, 0x00, 0x0c},
                                {0x12, 0x06, 0xff},
                                {0x10, 0x00, 0xe0},  // divider 0, NOT 7
                                {0x14, 0x06, 0xff}, {0x12, 0x00, 0x08}, {0x16, 0xE9, 0xff},
                                {0x15, 0x06, 0xff}, {0x1a, 0x08, 0x08},
                            });
        src.closeDevice();
    }

    // =======================================================================
    // 20. ONE REFUSED TUNER WRITE IS RETRIED, NOT FATAL.
    //
    // Found by test_rtlsdr_live on 2026-09-30: with every CPU on the machine
    // busy, the RTL2832U intermittently refuses a single tuner I2C write
    // (Windows error 31), and the same write is accepted once the I2C
    // repeater has been switched back on. Demodulator writes on the same USB
    // pipe never failed, so the refusal is on the tuner's side of the chip.
    // Before this block the driver treated that one refusal as the end: a
    // retune to 1090 MHz returned false and the readback stayed at 100 MHz,
    // and an open failed with "the tuner stopped answering on the I2C bus".
    // A refusal is retried a bounded number of times, the repeater switched
    // on before each retry; a transfer that fails as SLOWLY as a timeout (a
    // dongle that has stopped answering) is not, so a dead radio still fails
    // in one control timeout.
    // =======================================================================
    const auto refusingI2c = [](FakeUsbDevice& fake, std::shared_ptr<int> i2cWrites,
                                std::shared_ptr<std::vector<int>> refuse) {
        fake.refuseControlOut = [i2cWrites, refuse](const FakeControl& c) {
            if (!isBlockWrite(c, 6)) { return false; }
            const int n = ++*i2cWrites;
            for (const int r : *refuse) {
                if (r == n) { return true; }
            }
            return false;
        };
    };
    {
        // (a) THE OPEN survives refused writes inside the tuner's init.
        auto i2cWrites = std::make_shared<int>(0);
        auto refuse = std::make_shared<std::vector<int>>(std::vector<int>{3, 4});
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        refusingI2c(*fake, i2cWrites, refuse);
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        std::printf("open with I2C writes 3 and 4 refused: open %d, %s\n", src.isOpen() ? 1 : 0,
                    src.lastError());
        CHECK(src.isOpen());
        CHECK(!src.faulted());
        refuse->clear();
        src.closeDevice();
    }
    {
        auto i2cWrites = std::make_shared<int>(0);
        auto refuse = std::make_shared<std::vector<int>>();  // I2C write numbers to refuse
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        FakeUsbDevice* f = fake.get();
        refusingI2c(*fake, i2cWrites, refuse);
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        CHECK(src.setCenterFrequencyHz(100000000.0));

        // (b) THE FIELD SYMPTOM: a retune whose first two tuner writes are
        // refused still lands, and reads back where it was asked to go -
        // not at the 100 MHz it was tuned to before.
        *refuse = {*i2cWrites + 1, *i2cWrites + 2};
        f->clear();
        const bool tuned = src.setCenterFrequencyHz(1090000000.0);
        std::printf("retune with two refused tuner writes: %d, reads back %.4f MHz (%s)\n",
                    tuned ? 1 : 0, src.centerFrequencyHz() / 1e6, src.lastError());
        CHECK(tuned);
        CHECK_NEAR(src.centerFrequencyHz(), 1090000000.0, 1.0);
        CHECK(!src.faulted());
        // Each retry is preceded by the repeater switched on (demod page 1
        // register 0x01 = 0x18), and repeats the refused write byte for byte.
        {
            const std::vector<FakeControl> w = f->writes();
            std::vector<std::size_t> i2c;
            for (std::size_t i = 0; i < w.size(); ++i) {
                if (isBlockWrite(w[i], 6)) { i2c.push_back(i); }
            }
            CHECK(i2c.size() >= 3);
            if (i2c.size() >= 3) {
                for (int k = 0; k < 2; ++k) {
                    const std::size_t a = i2c[static_cast<std::size_t>(k)];
                    const std::size_t b = i2c[static_cast<std::size_t>(k) + 1];
                    CHECK(w[a].data == w[b].data);
                    bool repeaterOn = false;
                    for (std::size_t j = a + 1; j < b; ++j) {
                        if (isDemodWrite(w[j]) && w[j].value == 0x0120 && w[j].index == 0x11 &&
                            w[j].data == std::vector<std::uint8_t>{0x18}) {
                            repeaterOn = true;
                        }
                    }
                    std::printf("retry %d: repeater switched on before it: %d\n", k + 1,
                                repeaterOn ? 1 : 0);
                    CHECK(repeaterOn);
                }
            }
        }

        // (c) A TUNER THAT NEVER ANSWERS AGAIN: bounded attempts, then the
        // retune is refused and the readback does not move.
        refuse->clear();
        for (int i = 1; i <= 64; ++i) { refuse->push_back(*i2cWrites + i); }
        f->clear();
        CHECK(!src.setCenterFrequencyHz(433920000.0));
        CHECK_NEAR(src.centerFrequencyHz(), 1090000000.0, 1.0);
        int attempts = 0;
        for (const FakeControl& c : f->writes()) {
            if (isBlockWrite(c, 6)) { ++attempts; }
        }
        std::printf("a tuner that never answers: %d attempts at its first write (%s)\n", attempts,
                    src.lastError());
        CHECK(attempts == 5);  // one, and four retries
        CHECK(std::string(src.lastError()).find("I2C") != std::string::npos);
        refuse->clear();
        src.closeDevice();
    }
    {
        // (d) A SLOW FAILURE IS NOT RETRIED. 450 ms is past the 400 ms retry
        // window; a real timeout is 500 ms, and five of those would be a
        // retune that holds the device lock for two and a half seconds.
        auto slow = std::make_shared<bool>(false);
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        FakeUsbDevice* f = fake.get();
        f->refuseControlOut = [slow](const FakeControl& c) {
            if (!*slow || !isBlockWrite(c, 6)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(450));
            return true;
        };
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        *slow = true;
        f->clear();
        CHECK(!src.setCenterFrequencyHz(1090000000.0));
        int attempts = 0;
        for (const FakeControl& c : f->writes()) {
            if (isBlockWrite(c, 6)) { ++attempts; }
        }
        std::printf("a tuner write that fails slowly: %d attempt(s)\n", attempts);
        CHECK(attempts == 1);
        *slow = false;
        src.closeDevice();
    }

    // =======================================================================
    // 21. A RATE CHANGE DISCARDS THE SAMPLES MADE AT THE OLD RATE.
    //
    // setSampleRateHz() already stops the stream around the change so that
    // no buffer is half one rate and half the other (block 9). The ring was
    // the gap in that promise: whatever the consumer had not yet read was
    // still there after the change, and was delivered as if it were at the
    // new rate. Found by test_rtlsdr_live under full CPU load (2026-09-30):
    // with the consumer ~50 ms behind, the 1.024 MS/s stream counted 2.1 to
    // 2.8 per cent too many samples - the 2.4 MS/s ones left in the ring -
    // while the two streams together added up exactly. Staged here with the
    // consumer not reading at all: 2048 samples at the old rate sit in the
    // ring when the rate changes, and 512 arrive after the restart.
    // =======================================================================
    {
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        FakeUsbDevice* f = fake.get();
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        CHECK(src.setSampleRateHz(2400000.0));
        // Old rate: 0xFF bytes, +0.996. New rate: 0x80 bytes, +0.004.
        for (int i = 0; i < 4; ++i) {
            f->bulkQueue.push_back(std::vector<std::uint8_t>(1024, 0xFF));
        }
        const int restartAt = f->beginBulkCalls + 2;  // the start, then the restart
        f->onBeginBulk = [restartAt](FakeUsbDevice& d) {
            if (d.beginBulkCalls == restartAt) {
                d.bulkQueue.push_back(std::vector<std::uint8_t>(1024, 0x80));
            }
        };
        CHECK(src.start());
        // Every sample the reader has put in the ring, from the health tally
        // - which starts afresh each time it is read, so the lines are summed.
        unsigned long long inRing = 0;
        const auto filled = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (inRing < 2048 && std::chrono::steady_clock::now() < filled) {
            const std::string line = src.streamHealthLine();
            const std::size_t at = line.rfind(", ");
            unsigned long long n = 0;
            if (at != std::string::npos &&
                std::sscanf(line.c_str() + at, ", %llu samples in", &n) == 1) {
                inRing += n;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::printf("before the rate change: %llu samples in the ring\n", inRing);
        CHECK(inRing == 2048);

        const bool rateSet = src.setSampleRateHz(1024000.0);
        if (!rateSet) { std::printf("the rate change was refused: %s\n", src.lastError()); }
        CHECK(rateSet);
        CHECK(src.running());
        std::vector<std::complex<float>> got(4096);
        std::size_t oldRate = 0;
        std::size_t newRate = 0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (newRate < 512 && std::chrono::steady_clock::now() < until) {
            const std::size_t n = src.read(got.data(), got.size());
            for (std::size_t i = 0; i < n; ++i) {
                if (got[i].real() > 0.5f) {
                    ++oldRate;
                } else if (std::fabs(got[i].real()) < 0.1f) {
                    ++newRate;
                }
            }
        }
        std::printf("after a rate change: %zu samples from the old rate, %zu from the new\n",
                    oldRate, newRate);
        CHECK(oldRate == 0);
        CHECK(newRate == 512);
        src.stop();
        src.closeDevice();
    }

    // =======================================================================
    // 22. A CONTROL CALL IS NOT STARVED BY A STREAMING READER.
    //
    // The reader holds the device lock for each bulk read and takes it
    // straight back after converting, and std::timed_mutex promises no
    // fairness: a retune waiting its 750 ms could lose every hand-off and be
    // refused with "the radio is busy; try again" - a retune that does not
    // take, on a radio that is working. Found as a 1-in-30 failure of block
    // 21's rate change (2026-09-30); here the fake's empty reads (a 5 ms nap
    // inside the lock, as a real read with nothing to deliver waits inside
    // it) make the reader as greedy as it can be, and 200 retunes must all
    // land.
    // =======================================================================
    {
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        CHECK(src.start());
        int refused = 0;
        double slowestMs = 0.0;
        std::string firstError;
        for (int i = 0; i < 200; ++i) {
            // Each retune arrives while the READER is the thread cycling the
            // lock - the case a user's click is - not straight after the last
            // retune, which would hand this thread the lock while hot.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const auto t0 = std::chrono::steady_clock::now();
            if (!src.setCenterFrequencyHz((i % 2) ? 101000000.0 : 100000000.0)) {
                if (refused++ == 0) { firstError = src.lastError(); }
            }
            const double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                    .count();
            if (ms > slowestMs) { slowestMs = ms; }
        }
        std::printf("200 retunes on a streaming radio: %d refused, slowest %.1f ms%s%s\n",
                    refused, slowestMs, refused ? " - first: " : "", firstError.c_str());
        CHECK(refused == 0);
        // One bulk read's hold (the fake's 5 ms) and a scheduler tick, not the
        // 750 ms a starved call waits before giving up.
        CHECK(slowestMs < 250.0);
        CHECK(src.running());
        src.stop();
        src.closeDevice();
    }

    // =======================================================================
    // 23. FIELD FIX A (2026-11-19, the 42958e install's journal): ONE FAILED READ MUST NOT CONDEMN A RADIO FOR GOOD, AND A FAULT'S OWN WORDS MUST
    // SURVIVE.
    //
    // The journal showed an RTL-SDR streaming perfectly (full rate, no drops) and then "reading samples: the radio stopped delivering samples", five
    // times in one afternoon on one dongle, each needing the user to pick the radio again. The reader thread turned the FIRST negative read into a
    // permanent fault; the transport's own measurement (winusb_device.cpp, beginBulkStream: Windows error 31 on one read, the next one delivers
    // 16384 bytes) says a single failed read on a live dongle happens. A read that fails is tried again a few times; a radio that goes on failing
    // is faulted exactly as before, and the fault says what the transport said (the Windows error number was thrown away) and keeps saying it when
    // a later control call on the dead radio is refused (that refusal overwrote it with "this radio has faulted; reopen it" in the field).
    // =======================================================================
    {
        // (a) two failed reads in a row, then data: the stream goes on
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        FakeUsbDevice* live = fake.get();
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        for (int i = 0; i < 40; ++i) { live->bulkQueue.push_back(std::vector<std::uint8_t>(1024, 0x80)); }
        live->failBulkTransientFrom = 3;
        live->failBulkTransientCount = 2;
        CHECK(src.start());
        std::vector<std::complex<float>> got(512);
        std::size_t total = 0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (total < 512 * 10 && std::chrono::steady_clock::now() < until) {
            const std::size_t n = src.read(got.data(), got.size());
            total += n;
            if (n == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
        }
        std::printf("two failed reads in a row: %zu samples delivered, faulted %d, reads %d\n", total, src.faulted() ? 1 : 0, live->bulkReads);
        CHECK(!src.faulted());
        CHECK(!src.deviceDead());
        CHECK(total >= 512 * 10);
        src.stop();
        src.closeDevice();
    }
    {
        // (b) a radio that goes on failing is faulted, after a bounded number of tries, with the transport's words
        RtlSdrSource src;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        FakeUsbDevice* live = fake.get();
        CHECK(src.openWithTransport(std::move(fake), "fake R820T dongle"));
        live->failBulkAfter = 0;
        // MERGE OF FIELD FIXES A AND F: the two lanes repaired this reader two ways and the merge keeps lane F's (the stream is re-armed, at most three
        // times; an error that says the device is GONE is fatal at once, tests/test_rtlsdr_stream_recovery.cpp case C). The fake's default words for
        // failBulkAfter say "gone", so this case names the stall the field saw instead: a radio that goes on failing with Windows error 31.
        live->failBulkAfterText = "a bulk read failed (Windows error 31)";
        CHECK(src.start());
        const auto t0 = std::chrono::steady_clock::now();
        while (!src.faulted() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(src.faulted());
        CHECK(src.deviceDead());
        CHECK(src.faultedWhile() == "reading samples");
        const int readsAtFault = live->bulkReads;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::printf("a radio that keeps failing: %d reads before the fault, %d 200 ms later: %s\n", readsAtFault, live->bulkReads, src.lastError());
        CHECK(readsAtFault >= 2);   // it was tried again, not condemned on the first failure
        CHECK(readsAtFault <= 8);   // ... but not for ever
        CHECK(live->bulkReads == readsAtFault);
        // the transport's own words are in the fault (the Windows error number is the only evidence of WHY)
        CHECK(std::string(src.lastError()).find("Windows error 31") != std::string::npos);
        CHECK(std::string(src.lastError()).find("stopped delivering samples") != std::string::npos);
        // a later control call on the dead radio is refused WITHOUT replacing what the fault said
        const std::string said = src.lastError();
        src.stop();
        CHECK(!src.start());
        CHECK(!src.setSampleRateHz(1024000.0));
        CHECK(std::string(src.lastError()) == said);
        src.stop();
        src.closeDevice();
    }

    // =======================================================================
    // THE RTL-SDR BLOG V4L. A real one (15 Dec 2026) was taken for a plain R820T: nothing below 24 MHz, so no AM and no short wave at all.
    // Facts (not code) from the maker's driver, rtlsdrblog/rtl-sdr-blog tuner_r82xx.c r82xx_set_freq: up to and including 28.8 MHz the tuner is asked for rf + 28.8 MHz;
    // HF is cable 1 (register 0x05 bit 6 on, air-in bit 5 off = 0x20) with GPIO 5 low, above is air-in with GPIO 5 high; the tracking filter is bypassed on every HF
    // tune; no notch switching; the VCO power reference is 1 as for an R828D; 28.8 MHz crystal; no direct sampling.
    // The PLL bytes at 7 MHz are therefore the V4's own, worked in the V4 block above.
    // =======================================================================
    {
        cascade::core::DiagLog::instance().resetForTest();
        RtlSdrSource v4l;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsBlogV4L(*fake);
        FakeUsbDevice* f = fake.get();
        CHECK(v4l.openWithTransport(std::move(fake), "fake Blog V4L"));
        CHECK(v4l.tunerName() == std::string("R828S (RTL-SDR Blog V4L)"));
        double lo = 0.0;
        double hi = 0.0;
        CHECK(v4l.frequencyRangeHz(lo, hi));
        CHECK_NEAR(lo, 500000.0, 1.0);
        CHECK(v4l.antennas().size() == 2);
        CHECK(!v4l.directSamplingSupported());
        CHECK(!v4l.setDirectSamplingChoice(2));

        f->clear();
        CHECK(v4l.setCenterFrequencyHz(7000000.0));
        std::vector<FakeControl> w = f->writes();
        dump("V4L tune to 7 MHz", w);
        expectTunerSequence("V4L tune to 7 MHz", tunerWrites(w, 0x34),
                            {
                                {0x17, 0x08, 0x08},
                                {0x1a, 0x02, 0xc3},
                                {0x1b, 0xDF, 0xff},
                                {0x10, 0x00, 0x0b},
                                {0x08, 0x00, 0x3f},
                                {0x09, 0x00, 0x3f},
                                {0x0c, 0x08, 0x9f},
                                {0x10, 0x00, 0x10},
                                {0x1a, 0x00, 0x0c},
                                {0x12, 0x06, 0xff},
                                {0x10, 0x80, 0xe0},  // divider 4: the VCO power reference is 1, not an R820T's 2
                                {0x14, 0x07, 0xff},  // LO = 7 + 28.8 + IF
                                {0x12, 0x00, 0x08},
                                {0x16, 0xCB, 0xff},
                                {0x15, 0x60, 0xff},
                                {0x1a, 0x08, 0x08},
                                {0x1a, 0x40, 0xc3},  // tracking filter bypassed for HF
                                {0x1b, 0x00, 0xff},
                                {0x05, 0x40, 0x40},  // cable 1 in: the HF input on this board
                                {0x05, 0x20, 0x20},  // air in off
                            });
        CHECK(lastGpo(w) >= 0 && (lastGpo(w) & 0x20) == 0);   // the up-converter switch: low for HF
        CHECK(!anyGpoSetsBiasTee(w));                          // the bias tee is never touched
        CHECK(v4l.antenna() == "HF");

        // Above the up-converter: air-in, GPIO 5 high, no offset, and still no notch writes and no cable 2.
        f->clear();
        CHECK(v4l.setCenterFrequencyHz(100000000.0));
        w = f->writes();
        int reg05 = -1;
        bool touched06 = false;
        for (const TunerWrite& t : tunerWrites(w, 0x34)) {
            if (t.reg == 0x05) { reg05 = t.value; }
            if (t.reg == 0x06) { touched06 = true; }
        }
        CHECK(reg05 >= 0 && (reg05 & 0x40) == 0 && (reg05 & 0x20) == 0);
        CHECK(!touched06);
        CHECK(lastGpo(w) >= 0 && (lastGpo(w) & 0x20) != 0);
        CHECK(!anyGpoSetsBiasTee(w));
        CHECK(v4l.antenna() == "RX");

        // ...and at exactly 28.8 MHz it is still the HF side.
        f->clear();
        CHECK(v4l.setCenterFrequencyHz(28800000.0));
        CHECK(v4l.antenna() == "HF");
        CHECK(lastGpo(f->writes()) >= 0 && (lastGpo(f->writes()) & 0x20) == 0);

        // The crystal is the demodulator's 28.8 MHz, said in the log with the model's name.
        bool named = false;
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (line.find("an RTL-SDR Blog V4L") != std::string::npos && line.find("28.8000 MHz") != std::string::npos) { named = true; }
        }
        CHECK(named);
        v4l.closeDevice();
    }

    // A plain R820T is as it was: nothing below 24 MHz of its own, direct sampling offered, no up-converter.
    {
        RtlSdrSource plain;
        auto fake = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fake);
        CHECK(plain.openWithTransport(std::move(fake), "fake R820T"));
        double lo = 0.0;
        double hi = 0.0;
        CHECK(plain.frequencyRangeHz(lo, hi));
        CHECK_NEAR(lo, 24000000.0, 1.0);
        CHECK(plain.directSamplingSupported());
        CHECK(plain.antennas().size() == 1);
        plain.closeDevice();
    }

    return testSummary("test_rtlsdr_source");
}
