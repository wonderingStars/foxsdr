// WHICH USB CONTROLLER A RADIO HANGS FROM, as four numbers: the host controller's PCI vendor and device, the number of hubs between it and the radio, and
// the port the radio is in. It goes into the `radio_open` report row (docs/radio-reports-contract.md 3.3), so that a fault seen only behind one maker's
// controller can be grouped. NUMBERS ONLY: no device name, no path, no instance id and no serial is kept here.
//
// THE LOOKUP NEVER RUNS ON THE CALLER'S THREAD and nobody waits for it: the transport's open starts it (some opens run on the window thread) and the answer
// is read when the report row is built. One that has not answered by then, or could not, leaves the numbers out.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace cascade::usb {

struct UsbHostPlace {
    int vendor = -1;   // the controller's PCI vendor number (0x1022 AMD, 0x1B21 ASMedia, 0x8086 Intel)
    int device = -1;   // the controller's PCI device number
    int hubs = -1;     // hubs between the controller's own root hub and the radio
    int port = -1;     // the port of the hub (or root hub) the radio is plugged into
    bool known() const { return vendor >= 0 && device >= 0 && hubs >= 0; }
};

// "1022:43ee", the shape `usbId` has. Empty when the controller is not known.
inline std::string hostIdText(const UsbHostPlace& p) {
    if (!p.known()) { return std::string(); }
    char out[16];
    std::snprintf(out, sizeof(out), "%04x:%04x", static_cast<unsigned>(p.vendor) & 0xFFFFu, static_cast<unsigned>(p.device) & 0xFFFFu);
    return out;
}

// THE COMPOSITION from what Windows says about the device's ancestors (one place, so a test can feed it made-up ids). `ancestorIds` are the instance ids
// above the radio's own device node, nearest first: hubs ("USB\VID_..."), the root hub ("USB\ROOT_HUB30\..."), then the controller
// ("PCI\VEN_1022&DEV_43EE&..."). `address` is the radio's own SPDRP_ADDRESS, its port number; out of 1..255 it is left out. A chain that reaches anything
// else before a PCI controller (a virtual or non-PCI controller) gives nothing at all.
inline UsbHostPlace composeUsbHostPlace(const std::vector<std::string>& ancestorIds, long long address) {
    const auto upper = [](const std::string& s) {
        std::string u = s;
        for (char& c : u) { if (c >= 'a' && c <= 'z') { c = static_cast<char>(c - 'a' + 'A'); } }
        return u;
    };
    const auto hexAfter = [](const std::string& s, const char* tag) {
        const std::size_t at = s.find(tag);
        const std::size_t from = at == std::string::npos ? s.size() : at + std::string(tag).size();
        if (from + 4 > s.size()) { return -1; }
        int v = 0;
        for (std::size_t i = from; i < from + 4; ++i) {
            const char c = s[i];
            const int digit = c >= '0' && c <= '9' ? c - '0' : (c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1);
            if (digit < 0) { return -1; }
            v = v * 16 + digit;
        }
        return v;
    };
    int hubs = 0;
    for (const std::string& raw : ancestorIds) {
        const std::string id = upper(raw);
        if (id.rfind("USB\\ROOT_HUB", 0) == 0) { continue; }
        if (id.rfind("USB\\", 0) == 0) {
            ++hubs;
            continue;
        }
        if (id.rfind("PCI\\", 0) != 0) { break; }
        UsbHostPlace p;
        p.vendor = hexAfter(id, "VEN_");
        p.device = hexAfter(id, "DEV_");
        p.hubs = hubs;
        if (!p.known() || hubs > 15) { break; }
        if (address >= 1 && address <= 255) { p.port = static_cast<int>(address); }
        return p;
    }
    return UsbHostPlace{};
}

// The answer of one lookup, filled in by its own thread.
class HostPlaceTicket {
public:
    void answer(const UsbHostPlace& p) {
        std::lock_guard<std::mutex> lk(mutex_);
        place_ = p;
    }
    UsbHostPlace read() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return place_;
    }

private:
    mutable std::mutex mutex_;
    UsbHostPlace place_;
};

using HostPlaceTicketPtr = std::shared_ptr<HostPlaceTicket>;

// FROM THE TRANSPORT'S OPEN TO THE ENGINE, on the one thread that does both: the open leaves its ticket here, and whoever asked for the radio takes it as
// soon as the driver's open returns and gives it to that radio. (Every driver of this application opens its transport on the thread its open() is called on.)
inline HostPlaceTicketPtr& openedPlaceSlot() {
    thread_local HostPlaceTicketPtr slot;
    return slot;
}
inline void noteOpenedPlace(HostPlaceTicketPtr ticket) { openedPlaceSlot() = std::move(ticket); }
inline HostPlaceTicketPtr takeOpenedPlace() { return std::exchange(openedPlaceSlot(), HostPlaceTicketPtr{}); }

}  // namespace cascade::usb
