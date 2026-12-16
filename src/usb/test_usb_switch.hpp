// test_usb_switch.hpp - FOR TESTS ONLY (0.99.122): keeps a test or a drive away from the radios plugged into the PC it runs on.
//   FOXSDR_TEST_USB=none      no USB radio is listed and none can be opened.
//   FOXSDR_TEST_USB=standin   one stand-in RTL-SDR is listed; opening it always fails.
// Read ONLY when CASCADE_CONFIG_TEST, the existing test variable, is set as well, so it cannot be on by accident on a person's PC.
// Windows listing and opening (usb/winusb_device.cpp), the Funcube's HID listing and the radio setup's bus walk; the Linux USB layer does not read it.
#ifndef CASCADE_USB_TEST_USB_SWITCH_HPP
#define CASCADE_USB_TEST_USB_SWITCH_HPP

#include <cstdlib>
#include <cstring>

namespace cascade::usb {

enum class TestUsb { Real, None, StandIn };

inline TestUsb testUsbFrom(const char* flag, const char* testVar) {
    if (flag == nullptr || testVar == nullptr || *testVar == '\0') { return TestUsb::Real; }
    if (std::strcmp(flag, "none") == 0) { return TestUsb::None; }
    if (std::strcmp(flag, "standin") == 0) { return TestUsb::StandIn; }
    return TestUsb::Real;
}

inline TestUsb testUsb() { return testUsbFrom(std::getenv("FOXSDR_TEST_USB"), std::getenv("CASCADE_CONFIG_TEST")); }

}  // namespace cascade::usb

#endif
