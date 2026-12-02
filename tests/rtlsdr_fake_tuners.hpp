// rtlsdr_fake_tuners.hpp - fake RTL-SDR dongles that differ by the tuner chip on their I2C bus, for the tuner-identification and E4000 tests.
//
// WHAT IS MODELLED, and from where.
//   * A tuner that is NOT on the dongle does not acknowledge: every I2C write to its address fails, which is how the driver's register read then fails.
//     (usb::FakeUsbDevice answers an unscripted read with zeroes, which no real bus does, so the absent addresses are refused here.)
//   * The R820T answers 0x69 at register 0 (the bytes the existing driver tests use).
//   * The E4000 is a register file, from Elonics "E4000 Datasheet 4v0" (S-E4000-DS001): 7-bit address 0x64 (0xC8 as the 8-bit write address), register 0x02
//     reads 0x40 (the "Elonics identifier"), a one-byte write selects a register, a longer one writes from it, and register 0x07 bit 0 is "PLL locked".
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

#include "usb/usb_fake.hpp"

namespace faketuners {

using cascade::usb::FakeControl;
using cascade::usb::FakeUsbDevice;

constexpr std::uint16_t kI2cWriteIndex = 0x0610;   // the demodulator's I2C block, a write
constexpr std::uint16_t kI2cReadIndex = 0x0600;
constexpr std::uint16_t kEeprom = 0x00a0;
constexpr std::uint16_t kR820t = 0x0034;
constexpr std::uint16_t kR828d = 0x0074;
constexpr std::uint16_t kE4000 = 0x00c8;

// The chip's state, shared with the fake so a test can read it after the source has taken the transport (or destroyed it).
struct E4000Chip {
    std::array<std::uint8_t, 256> reg{};
    std::uint8_t pointer = 0;
    bool locks = true;
    std::vector<std::pair<std::uint8_t, std::uint8_t>> writes;   // {register, value}, in wire order
    E4000Chip() {
        reg[0x02] = 0x40;
        reg[0x03] = 0x00;
        reg[0x04] = 0x03;
    }
    std::uint8_t read() const {
        std::uint8_t v = reg[pointer];
        if (pointer == 0x07) { v = static_cast<std::uint8_t>((v & ~0x01) | (locks ? 0x01 : 0x00)); }
        return v;
    }
    // The last value written to `r`, or -1.
    int lastWrite(std::uint8_t r) const {
        for (std::size_t i = writes.size(); i-- > 0;) {
            if (writes[i].first == r) { return writes[i].second; }
        }
        return -1;
    }
};

// Only the addresses in `present` acknowledge a write; the configuration EEPROM always does.
inline void onlyAnswer(FakeUsbDevice& fake, std::set<std::uint16_t> present) {
    present.insert(kEeprom);
    fake.refuseControlOut = [present](const FakeControl& c) { return c.index == kI2cWriteIndex && present.count(c.value) == 0; };
    fake.answerIn(0, kEeprom, kI2cReadIndex, {0x00});
}

inline std::unique_ptr<FakeUsbDevice> e4000Dongle(const std::shared_ptr<E4000Chip>& chip) {
    auto fake = std::make_unique<FakeUsbDevice>();
    onlyAnswer(*fake, {kE4000});
    FakeUsbDevice* raw = fake.get();
    fake->onControlOut = [chip, raw](const FakeControl& c) {
        if (c.index != kI2cWriteIndex || c.value != kE4000 || c.data.empty()) { return; }
        chip->pointer = c.data[0];
        for (std::size_t i = 1; i < c.data.size(); ++i) {
            const std::uint8_t r = static_cast<std::uint8_t>(c.data[0] + (i - 1));
            chip->reg[r] = c.data[i];
            chip->writes.emplace_back(r, c.data[i]);
        }
        raw->answerIn(0, kE4000, kI2cReadIndex, {chip->read()});
    };
    return fake;
}

inline std::unique_ptr<FakeUsbDevice> r820tDongle() {
    auto fake = std::make_unique<FakeUsbDevice>();
    onlyAnswer(*fake, {kR820t});
    fake->answerIn(0, kR820t, kI2cReadIndex, {0x69, 0x00, 0x02, 0x00, 0xA4});
    return fake;
}

inline std::unique_ptr<FakeUsbDevice> r828dDongle() {
    auto fake = std::make_unique<FakeUsbDevice>();
    onlyAnswer(*fake, {kR828d});
    fake->answerIn(0, kR828d, kI2cReadIndex, {0x69, 0x00, 0x02, 0x00, 0xA4});
    return fake;
}

// A dongle whose tuner is on none of the addresses the driver asks.
inline std::unique_ptr<FakeUsbDevice> strangerDongle() {
    auto fake = std::make_unique<FakeUsbDevice>();
    onlyAnswer(*fake, {});
    return fake;
}

// The I2C addresses written to, in order, without repeats of the same address in a row (a refused write is retried).
inline std::vector<std::uint16_t> i2cAddressOrder(const std::vector<FakeControl>& controls) {
    std::vector<std::uint16_t> out;
    for (const FakeControl& c : controls) {
        if (!c.out || c.index != kI2cWriteIndex || c.value == kEeprom) { continue; }
        if (out.empty() || out.back() != c.value) { out.push_back(c.value); }
    }
    return out;
}

}  // namespace faketuners
