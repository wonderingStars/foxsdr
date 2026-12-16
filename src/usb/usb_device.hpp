// usb_device.hpp - the transport every NATIVE radio driver talks through.
//
// WHY THIS EXISTS. Every crash FoxSDR has received from an RTL-SDR user in
// its first month lived inside libusb-1.0.dll, behind a SoapySDR vendor
// module loaded from somebody else's install: a lock freed and reused, a
// reader thread we did not create and could not guard, an enumeration probe
// that opened and reset the very dongle we were streaming from. None of that
// code is ours, so none of it could be fixed here. A native driver owns its
// USB traffic, its reader thread and its enumeration, and this header is the
// whole of what it may ask of Windows.
//
// THE CONTRACT, in three rules that the implementation and every driver keep:
//
//  1. ENUMERATION NEVER TOUCHES AN OPEN DEVICE. Devices are listed through
//     SetupAPI device-interface enumeration and device properties (bus
//     reported description, serial from the instance id). No handle is opened,
//     no control transfer is sent, to list a device. This is the rule the
//     vendor probe broke.
//  2. THE CALLER OWNS THE THREADS. The transport spawns nothing. Bulk
//     streaming is a ring of overlapped reads the caller pumps from its own
//     reader thread with readBulk(); control transfers are synchronous on
//     whichever thread calls them. A driver therefore knows every thread that
//     can be inside its device.
//  3. EVERY WAIT IS BOUNDED. Every call takes a timeout and honours it;
//     endBulkStream() cancels and waits for its own requests and returns
//     within a bounded time whatever the device does. A wedged device costs a
//     timeout, never a hung thread.
//
// Errors are returned, never thrown: a driver decides what an error means
// for the radio (retry, fault, dead) and says so through IqSource::faulted()
// and lastError(). The transport just reports what Windows said.
//
// The real implementation (src/usb/winusb_device.cpp) wraps WinUsb_* with
// FILE_FLAG_OVERLAPPED and RAW_IO on the bulk pipe. Tests implement this
// interface with a fake that scripts control answers and bulk payloads, so a
// driver can be proven byte-for-byte without a dongle.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "usb/usb_iso.hpp"

namespace cascade::usb {

// The words a driver uses for "the radio is present but this transport cannot
// reach it", so a "not found" message names the remedy for the platform it
// is shown on: on Windows the device has to be bound to WinUSB with Zadig; on
// Linux the device node has to be readable, which the udev rule in
// installer/linux/ grants. The Windows text is byte-for-byte what the
// drivers said before this constant existed.
#if defined(_WIN32)
constexpr const char* kBindHint = "bound to WinUSB";
#else
constexpr const char* kBindHint = "reachable through usbfs (see installer/linux/README.md)";
#endif

// The words both transports' open puts in `error` when the radio is refused
// because another process holds it (WinUSB's exclusive CreateFileW answering
// ERROR_ACCESS_DENIED or ERROR_SHARING_VIOLATION; usbfs answering EBUSY). One
// definition, so a caller that must tell "someone else has it" from every
// other failure - a live test that skips on contention, and only on
// contention - matches the transports' own text rather than a copy of it.
constexpr const char* kInUseError = "the radio is already in use by another program";

// The words a transport's lastError() starts with when the radio's own USB
// layout cannot be streamed by the endpoint a driver asked for (the endpoint
// does not exist, is isochronous, or points the wrong way): a fact about the
// device, not a cable fault. A driver that sees this prefix must NOT tell the
// user to unplug and replug the radio, and must not use words the radio-close
// classifier reads as "unplugged" (radio_events.cpp closeCauseFor).
constexpr const char* kLayoutErrorPrefix = "the radio's USB layout cannot be streamed by this driver: ";

// The tag a takeStreamNote() text starts with: a fallback to plain reads
// (RAW_IO refused) or a move to another alternate setting / interface with
// RAW_IO on. Drivers file them under different words.
constexpr const char* kStreamNoteFallback = "[rawiofallback] ";
constexpr const char* kStreamNoteMoved = "[altmoved] ";

inline bool errorIsLayoutProblem(const std::string& error) {
    return error.compare(0, std::char_traits<char>::length(kLayoutErrorPrefix),
                         kLayoutErrorPrefix) == 0;
}

inline bool errorSaysInUse(const std::string& error) {
    return error.find(kInUseError) != std::string::npos;
}

// One device as SetupAPI reports it. `path` is the device interface path
// openWinUsb() takes; `serial` is the last instance-id segment, which for
// most SDR dongles is the USB serial string ("00000001" on a stock RTL-SDR).
struct UsbDeviceInfo {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    std::string path;
    std::string serial;
    std::string description;  // the bus-reported device description, may be empty
    // WHERE THE DEVICE SITS ON THE BUS: the hub-and-port location of its USB device node (SetupAPI's location path, "PCIROOT(0)#PCI(1400)#USB(5)#USB(2)"),
    // or, when Windows gives none, the location information ("port:Port_#0003.Hub_#0002"), or, when it gives that none either, the parent's instance id with the
    // device's own address on it ("parent:<id>#port3"). Every form names the PORT, never only the hub (decision S11). Read-only queries, nothing is opened. Empty
    // when none could be read. Together with the interface path and the serial it is what lets a driver know it found the SAME radio again after it dropped off the
    // bus (two dongles can share a serial; they cannot share a port). Never printed, never reported.
    std::string location;
    // The instance id of that same USB device node (Windows; "" elsewhere): how a row of a driver's list is matched to the device another walk saw. It can hold the
    // serial number: in memory only, never printed, never reported.
    std::string deviceId;
};

// THE COMPOSITION OF A LOCATION from what SetupAPI can say about a device node, in order of preference (one place, so a test can feed it fake property values):
//   1. `locationPath`  - the first of the location paths ("PCIROOT(0)#PCI(1400)#USB(5)#USB(2)");
//   2. `locationInfo`  - the location information a USB device node carries ("Port_#0003.Hub_#0002"), written "port:" + it;
//   3. `parentInstanceId` plus `address` - the hub's instance id and the port the device's own address names ("parent:<id>#port3"); with no address the hub alone
//      ("parent:<id>"), which is the weakest form and the only one that does not name a port.
// `address` is negative when the device node has none. Empty when nothing is known.
inline std::string composeUsbLocation(const std::string& locationPath, const std::string& locationInfo, const std::string& parentInstanceId, long long address) {
    if (!locationPath.empty()) { return locationPath; }
    if (!locationInfo.empty()) { return "port:" + locationInfo; }
    if (!parentInstanceId.empty()) {
        return "parent:" + parentInstanceId + (address >= 0 ? "#port" + std::to_string(address) : std::string());
    }
    return std::string();
}

// Lists devices bound to WinUSB whose VID/PID appear in `ids`, in a stable
// order (by path). Never opens anything (rule 1). An unbound device (no
// driver, or the DVB-T driver) is NOT listed: it cannot be opened, and the
// Source section says what to do about that separately.
//
// ONE CORRECTION TO RULE 1 AS IT IS WORDED ABOVE, measured on the bench and
// true for both native drivers. The sketch says devices are found under
// GUID_DEVINTERFACE_USB_DEVICE; on a COMPOSITE dongle - which an RTL2832U
// is - that GUID finds only the usbccgp PARENT, which cannot be
// WinUsb_Initialize'd, while the WinUSB-bound interface child (MI_00)
// registers its path under whatever GUID its INF declared, and a
// Zadig/libwdi install generates that GUID per machine. So the walk matches
// DEVNODES by hardware id and service (WinUSB) and resolves each one's
// interface path from the GUIDs it actually registered. The rule itself is
// unchanged and kept in full: nothing is opened and no transfer is sent to
// produce this list. src/usb/winusb_device.cpp has the measurements.
//
// It also means `serial` and `description` come from the USB DEVICE node
// rather than the interface child: the child's instance id ends in a bus
// path ("7&38A180A5&0&0000") and its description is "Bulk-In, Interface",
// while its parent carries "00000001" and "RTL2838UHIDIR".
struct UsbId {
    std::uint16_t vid;
    std::uint16_t pid;
};
std::vector<UsbDeviceInfo> enumerateWinUsb(const std::vector<UsbId>& ids);

// THE LISTING CLOCK (diagnostic only, 2026-11-25): when this process last listed or scanned USB devices by ANY route (the SetupAPI walks, the radio-setup
// inventory, a SoapySDR scan). Every listing calls noteUsbListing() once; the RTL-SDR reader's "stream stopped" line reads msSinceUsbListing() to say how long
// before the drop the last scan was. Times only; one relaxed atomic; nothing about what was listed.
inline std::atomic<std::int64_t>& usbListingClockNs() {
    static std::atomic<std::int64_t> ns{0};
    return ns;
}
inline void noteUsbListing() {
    usbListingClockNs().store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 1,
                              std::memory_order_relaxed);
}
// Milliseconds since the last listing, or -1 when this process has never listed.
inline long long msSinceUsbListing() {
    const std::int64_t then = usbListingClockNs().load(std::memory_order_relaxed);
    if (then == 0) { return -1; }
    const std::int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return now > then ? static_cast<long long>((now - then) / 1000000) : 0;
}

// THE DONGLES THAT ARE PLUGGED IN AND CANNOT BE OPENED, which is a different
// question from the one above and needs its own answer.
//
// enumerateWinUsb() lists what a native driver can reach. Everything else is
// invisible to it by design - and "invisible" is exactly what an RTL-SDR
// still running the DVB-T television driver looks like, which is how every
// dongle arrives. For several releases the whole of what such a user was told
// was that their receiver was not in the list: indistinguishable from the
// application not supporting their hardware, and shown to people whose only
// mistake was not having run Zadig yet.
//
// So this lists them separately: devices whose VID/PID is one of `ids`, which
// are PRESENT on the bus, and which have no WinUSB-bound interface. One entry
// per physical device, not per interface - a composite dongle has several
// devnodes carrying its hardware id and they are one radio.
//
// `path` IS ALWAYS EMPTY in these entries, and that is the point rather than
// an omission: there is no interface to open, so there is no path to give,
// and an entry from this list can never be mistaken for one that openWinUsb()
// would take. The Source section offers no row for them - an open that cannot
// succeed is not a choice - and says what to do instead.
//
// Rule 1 holds here too: nothing is opened and no transfer is sent.
std::vector<UsbDeviceInfo> enumerateUnbound(const std::vector<UsbId>& ids);

// --- the classification, separated so it can be proven ----------------------
//
// One devnode as the SetupAPI walk found it. Pulled out of enumerateUnbound()
// because the decision it makes - which of a machine's devnodes add up to "a
// dongle that is here and unreachable" - is the part that can be wrong, and
// it cannot be exercised on a bench where the one dongle present is correctly
// bound. unboundFrom() is pure, and tests/test_usb_winusb.cpp drives it with
// the shapes a real machine produces: a composite dongle whose MI_00 child is
// on WinUSB, one whose child is on nothing at all, a non-composite one on the
// DVB-T driver, and two dongles where only one is bound.
struct UsbNode {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    // The instance id of the USB DEVICE node this devnode belongs to - the
    // devnode itself when it is the device node, its parent when it is an
    // interface child. What makes "one entry per physical device" decidable.
    std::string deviceId;
    // True when this devnode IS that device node rather than a child of it.
    bool isDeviceNode = false;
    std::string service;  // the driver bound to THIS devnode; empty = none
    std::string serial;
    std::string description;
};

std::vector<UsbDeviceInfo> unboundFrom(const std::vector<UsbNode>& nodes);

// EVERY USB DEVICE PRESENT, as VID/PID pairs, whatever it is and whatever it
// is bound to - so a caller can ask "is there any hardware of this family on
// the bus at all" before letting a vendor module walk it (2026-09-25: UHD's
// probe, which the SoapySDR scan now skips on a machine with no USRP - see
// core/device_scan_plan.hpp, soapyDriversWithNoHardware). Rule 1 holds: the
// same SetupAPI / sysfs property reads as the lists above, nothing opened.
// Each pair at most once, in the order found.
//
// Returns false when the listing itself could not be taken (SetupAPI refused,
// or a platform with no transport): the caller must then treat absence as
// UNKNOWN, never as "nothing here".
bool presentUsbIds(std::vector<UsbId>& out);

// The VID/PID in a Windows hardware id ("USB\VID_2500&PID_0020&REV_0001",
// either case). Portable and pure so it is tested on every platform; false
// when the id carries no complete pair.
bool usbIdFromHardwareId(const std::string& hardwareId, UsbId& out);

// Standard request-type bits, so drivers do not spell 0x40 and 0xC0.
constexpr std::uint8_t kRequestTypeVendorOut = 0x40;  // host to device
constexpr std::uint8_t kRequestTypeVendorIn = 0xC0;   // device to host

class UsbDevice {
public:
    virtual ~UsbDevice() = default;

    // Control transfers. Return the byte count moved (0 is a valid answer for
    // an OUT with no data), or a negative value on failure, after which
    // lastError() names it. `timeoutMs` bounds the whole transfer. THE COUNT
    // IS THE ACTUAL COUNT, never the requested length: a HackRF answers its
    // version-string request with however many bytes the string has and no
    // terminator, so a short read reported as a full one reads as garbage.
    virtual int controlOut(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                           std::uint16_t index, const std::uint8_t* data, std::size_t len,
                           unsigned timeoutMs) = 0;
    virtual int controlIn(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                          std::uint16_t index, std::uint8_t* data, std::size_t len,
                          unsigned timeoutMs) = 0;

    // Bulk IN streaming (rule 2). beginBulkStream queues `bufferCount`
    // overlapped reads of `bufferBytes` each on `endpoint` (0x81 on an
    // RTL-SDR and a HackRF). readBulk copies the next completed buffer into
    // dst (cap >= bufferBytes) and re-queues it: returns the bytes copied,
    // 0 when nothing completed within timeoutMs, negative when the pipe has
    // failed (device gone, pipe error) - after which the driver must
    // endBulkStream() and decide. endBulkStream cancels every queued read,
    // waits for them to drain, frees the ring and returns (rule 3);
    // idempotent. ORDERING IS THE DRIVER'S OBLIGATION: no thread may be
    // inside readBulk when endBulkStream runs, because the ring it is
    // reading from is what endBulkStream frees. A driver joins its reader
    // first; a driver that could not join it within its bound leaks the
    // device instead of calling this.
    virtual bool beginBulkStream(std::uint8_t endpoint, std::size_t bufferBytes,
                                 std::size_t bufferCount) = 0;
    virtual int readBulk(std::uint8_t* dst, std::size_t cap, unsigned timeoutMs) = 0;
    virtual void endBulkStream() = 0;
    virtual bool streaming() const = 0;

    // --- what the transport knows about the stream's endpoint (NOT PURE) --------
    //
    // ADDED FOR THE RAW_IO FIELD FAULT (Airspy HF+ and Mirics MSi2500 closed with
    // "WinUsb_SetPipePolicy(RAW_IO) failed (Windows error 87)" on every start,
    // 19-23 Nov 2026): a transport that can describe the device's endpoints
    // does, so one log line settles which interface, alternate setting,
    // transfer type and packet size a driver streams from. Defaults say nothing.
    //
    // endpointLayout(): one line, "interface N alt M: 0x81 bulk-in packet 512;
    // ...", no serial number, empty when the transport cannot look.
    virtual std::string endpointLayout() { return std::string(); }
    // takeStreamNote(): set by a beginBulkStream() that SUCCEEDED by taking a
    // fallback (plain overlapped reads because the pipe refused RAW_IO). Returned
    // once and cleared; the driver logs it and counts it in the radio report.
    virtual std::string takeStreamNote() { return std::string(); }
    // streamAccount(): one line saying how each call of the last stream end and start went ("abort: ok; auto-clear-stall: ok; auto-suspend off: ok;
    // pipe reset: refused, Windows error 6"), for the line a driver writes when a restart fails. Not cleared by reading. No serial number, no path.
    virtual std::string streamAccount() { return std::string(); }
    // TEST SEAM (the re-open's bench tool): from now on every call on this transport fails as one on a handle that a re-enumeration invalidated does
    // ("Windows error 6"), WITHOUT freeing anything a thread may be inside. False when the transport cannot.
    virtual bool invalidateForTest() { return false; }

    // Selects alternate setting `setting` (the descriptor's bAlternateSetting
    // value) of interface `interfaceIndex` (0 = the interface the transport
    // opened). A radio whose streaming pipe exists only in a non-default
    // setting (the Airspy HF+: libairspyhf selects setting 1 of interface 0 at
    // open) must have it selected BEFORE it is programmed. NOT PURE: the default
    // refuses (false, empty lastError(): "this transport cannot say"). THE usbfs
    // (LINUX) IMPLEMENTATION OF THIS HAS NEVER BEEN COMPILED OR RUN: it was written
    // on a Windows-only tree.
    virtual bool selectAlternateSetting(std::uint8_t interfaceIndex, std::uint8_t setting) {
        (void)interfaceIndex;
        (void)setting;
        return false;
    }

    // If the current setting does not carry `endpoint` as a bulk or interrupt IN
    // pipe but another does, selects that one. True when a streamable setting is
    // in place afterwards; false (nothing changed) for an absent or
    // isochronous-only endpoint, and for a transport that cannot look. The WinUSB
    // transport sets its own lastError() on EVERY false answer (the layout
    // sentence, starting with kLayoutErrorPrefix, when the radio's layout is
    // the reason); the default here and usbfs say nothing (empty lastError()),
    // and usbfs has never been compiled or run (see selectAlternateSetting).
    virtual bool ensureStreamingSetting(std::uint8_t endpoint) {
        (void)endpoint;
        return false;
    }

    // Clears a halted pipe (WinUsb_ResetPipe). Some firmware stalls the bulk
    // endpoint after a mode change; the driver knows when.
    virtual bool resetPipe(std::uint8_t endpoint) = 0;

    // --- bulk OUT and isochronous IN (added for the AOR digital-I/Q driver) --
    //
    // NOT PURE, deliberately: every existing driver and every test fake that
    // implements this interface predates them and needs neither, so the
    // defaults refuse (a negative count, a false, Failed) and a transport
    // that can do better overrides them. A driver that gets a refusal with an
    // empty lastError() is talking to a transport without the capability,
    // and says so in its own words.

    // One synchronous bulk OUT write of `len` bytes to `endpoint`, bounded by
    // `timeoutMs` (rule 3). Returns the bytes the device accepted, or
    // negative on failure. For short commands (the AOR START/STOP words are
    // six bytes), not for streaming.
    virtual int writeBulk(std::uint8_t endpoint, const std::uint8_t* data, std::size_t len,
                          unsigned timeoutMs) {
        (void)endpoint;
        (void)data;
        (void)len;
        (void)timeoutMs;
        return -1;
    }

    // One synchronous bulk IN read of up to `cap` bytes from `endpoint`, bounded by
    // `timeoutMs` (rule 3): the answer to a short command on a pipe that is NOT the
    // streaming ring's (the IC-R8600's CI-V acknowledgements arrive on 0x88 while I/Q
    // streams on 0x86). Returns the bytes read, 0 when nothing arrived in time, or a
    // negative value on failure. NOT PURE, like writeBulk: a transport without it
    // refuses (negative, empty lastError()). Must not be used on the endpoint the bulk
    // ring is reading.
    virtual int readBulkOnce(std::uint8_t endpoint, std::uint8_t* dst, std::size_t cap,
                             unsigned timeoutMs) {
        (void)endpoint;
        (void)dst;
        (void)cap;
        (void)timeoutMs;
        return -1;
    }

    // Isochronous IN streaming, shaped like the bulk ring above and bound by
    // the same three rules. beginIsoStream queues `transferCount` transfers
    // of `packetsPerTransfer` packet slots each on `endpoint`. `packetBytes`
    // is the slot size the caller would like; the transport reads the
    // endpoint's own maximum bytes per interval from the device and uses
    // THAT when it can (a slot smaller than what the device may send is an
    // error on every full packet) - isoPacketBytes() says what was used, and
    // isoTransferBytes() the most one transfer can deliver, which is the
    // capacity readIso() needs.
    //
    // readIso waits at most timeoutMs for the next transfer in submission
    // order to complete, concatenates the payloads of its packets into dst
    // honouring each packet's ACTUAL length (usb_iso.hpp's
    // concatIsoPackets - a short or empty packet is not lost data), fills
    // `stats`, re-queues the transfer and answers Completed. Timeout means
    // nothing completed in time; Failed means the pipe has failed and the
    // driver must endIsoStream() and decide. A Completed transfer can carry
    // zero bytes (every microframe idle) - that is still a completed
    // transfer, which is why the answer is not a byte count.
    //
    // endIsoStream cancels every queued transfer, waits a bounded time for
    // them to drain (kAbortDrainWait), frees the ring - or leaks it, as
    // endBulkStream does, if the kernel still holds a transfer - and returns.
    // Idempotent. THE SAME ORDERING OBLIGATION as endBulkStream: no thread may
    // be inside readIso when it runs.
    enum class IsoRead { Completed, Timeout, Failed };
    virtual bool beginIsoStream(std::uint8_t endpoint, std::size_t packetBytes,
                                std::size_t packetsPerTransfer, std::size_t transferCount) {
        (void)endpoint;
        (void)packetBytes;
        (void)packetsPerTransfer;
        (void)transferCount;
        return false;
    }
    virtual IsoRead readIso(std::uint8_t* dst, std::size_t cap, unsigned timeoutMs,
                            IsoTransferStats& stats) {
        (void)dst;
        (void)cap;
        (void)timeoutMs;
        stats = IsoTransferStats{};
        return IsoRead::Failed;
    }
    virtual void endIsoStream() {}
    virtual bool isoStreaming() const { return false; }
    virtual std::size_t isoPacketBytes() const { return 0; }
    virtual std::size_t isoTransferBytes() const { return 0; }

    virtual const std::string& path() const = 0;
    virtual const std::string& lastError() const = 0;

    // Whether this device object has already filed its "altmoved" note, and marks it filed: the answer is false exactly once. A device object lives from one
    // open of a radio to its close, so "altmoved" is filed once per radio OPEN, not once per process (review of 98aa57e2, finding E): with several
    // radios open the second one's move is reported too, and a radio re-opened after an unplug reports its own.
    bool takeAltMovedFiled() { return altMovedFiled_.exchange(true); }

private:
    std::atomic<bool> altMovedFiled_{false};
};

// Opens a WinUSB device by the path enumerateWinUsb() gave. Null with
// `error` set on failure (in use by another process, unplugged since the
// listing, not bound to WinUSB after all).
std::unique_ptr<UsbDevice> openWinUsb(const std::string& path, std::string& error);

}  // namespace cascade::usb
