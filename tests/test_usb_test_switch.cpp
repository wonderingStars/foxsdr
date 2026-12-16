// test_usb_test_switch.cpp - the test-only switch that keeps a test or a drive away from this PC's radios (0.99.122).
#include <cstdlib>
#include <string>

#include "test_check.hpp"
#include "usb/test_usb_switch.hpp"
#include "usb/usb_device.hpp"

namespace {
void set(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    if (*value) { setenv(name, value, 1); } else { unsetenv(name); }
#endif
}
}  // namespace

int main() {
    using cascade::usb::TestUsb;
    using cascade::usb::testUsbFrom;
    // THE RULE: only together with the existing test variable. A person's PC can never have it on by accident.
    CHECK(testUsbFrom("none", "x") == TestUsb::None);
    CHECK(testUsbFrom("standin", "x") == TestUsb::StandIn);
    CHECK(testUsbFrom("none", nullptr) == TestUsb::Real);
    CHECK(testUsbFrom("none", "") == TestUsb::Real);
    CHECK(testUsbFrom(nullptr, "x") == TestUsb::Real);
    CHECK(testUsbFrom("", "x") == TestUsb::Real);
    CHECK(testUsbFrom("1", "x") == TestUsb::Real);

#if defined(_WIN32)
    const std::vector<cascade::usb::UsbId> rtl{{0x0bda, 0x2838}};
    const std::vector<cascade::usb::UsbId> other{{0x1d50, 0x6089}};
    set("CASCADE_CONFIG_TEST", "1");
    set("FOXSDR_TEST_USB", "none");
    CHECK(cascade::usb::enumerateWinUsb(rtl).empty());
    CHECK(cascade::usb::enumerateUnbound(rtl).empty());
    std::vector<cascade::usb::UsbId> present{{1, 2}};
    CHECK(cascade::usb::presentUsbIds(present));
    CHECK(present.empty());
    std::string error;
    CHECK(cascade::usb::openWinUsb("\\\\?\\usb#anything", error) == nullptr);
    CHECK(error.find("FOXSDR_TEST_USB") != std::string::npos);

    set("FOXSDR_TEST_USB", "standin");
    const auto listed = cascade::usb::enumerateWinUsb(rtl);
    CHECK(listed.size() == 1);
    // (opened only when it IS the stand-in: this test must never open a radio of the PC it runs on, even while it is failing)
    if (listed.size() == 1 && listed[0].path == "foxsdr-test-stand-in") {
        CHECK(listed[0].vid == 0x0bda && listed[0].pid == 0x2838);
        CHECK(listed[0].description.find("stand-in") != std::string::npos);
        error.clear();
        CHECK(cascade::usb::openWinUsb(listed[0].path, error) == nullptr);
        CHECK(error.find("FOXSDR_TEST_USB") != std::string::npos);
    }
    CHECK(cascade::usb::enumerateWinUsb(other).empty());
    CHECK(cascade::usb::enumerateUnbound(rtl).empty());
#endif
    return testSummary("test_usb_test_switch");
}
