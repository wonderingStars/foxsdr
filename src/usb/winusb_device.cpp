// The WinUSB transport behind usb_device.hpp: SetupAPI to list, WinUSB to
// talk, and not one line of libusb anywhere near a radio we own.
//
// WHAT THE BENCH SAID ABOUT ENUMERATION, and why this file does not do what
// the header's first sketch described. The header says devices are listed
// "through SetupAPI device-interface enumeration ... for
// GUID_DEVINTERFACE_USB_DEVICE". Measured against the RTL-SDR on this desk
// (RTL2838UHIDIR, serial 00000001, bound to WinUSB with Zadig), that GUID
// finds the WRONG NODE and would have made the driver unopenable:
//
//   GUID_DEVINTERFACE_USB_DEVICE -> USB\VID_0BDA&PID_2838\00000001
//                                   service usbccgp  (the composite parent)
//   {dee824ef-...} (WinUSB)      -> USB\VID_0BDA&PID_2838&MI_00\7&...&0000
//                                   service WinUSB   (the interface WE want)
//
// A DVB dongle enumerates as a USB COMPOSITE device, so the WinUSB driver is
// bound to the interface child (MI_00), not to the device. usbhub registers
// GUID_DEVINTERFACE_USB_DEVICE for the parent only; the child's interface
// path is registered under whatever GUID its INF declared - libwdi/Zadig
// writes its own into Device Parameters\DeviceInterfaceGUIDs, and winusb.sys
// additionally registers GUID_DEVINTERFACE_WINUSB. Opening the parent path
// succeeds and WinUsb_Initialize on it then fails, because usbccgp owns it.
//
// So the walk here is: find the DEVNODES whose hardware ids carry a VID/PID
// the caller asked for AND whose service is WinUSB, then resolve each one's
// interface PATH from the GUIDs it actually registered (its own
// DeviceInterfaceGUIDs first, then GUID_DEVINTERFACE_WINUSB, then
// GUID_DEVINTERFACE_USB_DEVICE for a non-composite device that genuinely has
// only that one). Rule 1 of the contract is kept exactly: nothing is opened
// and no transfer is sent to produce the list.
//
// THE SERIAL AND THE DESCRIPTION COME FROM THE PARENT for the same reason.
// The MI_00 child's instance id ends "7&38A180A5&0&0000" - a bus path, not a
// serial - and its bus-reported description is "Bulk-In, Interface". The
// parent carries both of the things a user would recognise: instance id
// USB\VID_0BDA&PID_2838\00000001 (serial "00000001") and bus description
// "RTL2838UHIDIR". So this walks up with CM_Get_Parent past any "&MI_"
// composite-interface node and reads them there.
//
// EVERY WAIT IS BOUNDED (rule 3). Control transfers are overlapped and
// waited on with the caller's timeout, then cancelled; bulk reads are a ring
// of overlapped WinUsb_ReadPipe requests with RAW_IO set, waited on one at a
// time; endBulkStream aborts the pipe, cancels every request and waits
// kAbortDrainWait (250 ms) TOTAL for the whole ring to drain. If a request
// still has not completed after that the ring is LEAKED rather than freed -
// the kernel may still write into those buffers, and a freed buffer under a
// live DMA write is a worse defect than a leak on a path that only happens
// when a device has already gone wrong. Same reasoning as SoapySource's
// abandoned-driver policy, one layer down. A control transfer whose
// cancellation does not land within the same bound is leaked the same way,
// and never held the caller's buffer or a stack OVERLAPPED to begin with.
// Leaked means handed to abandonRequest()'s process-lifetime store - NOT kept
// in the device, whose own member teardown would free it moments later
// (tests/test_winusb_abandon.cpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "usb/bounded_enumeration.hpp"
#include "usb/usb_device.hpp"
#include "usb/usb_host_place.hpp"
#include "usb/test_usb_switch.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>

#if defined(_WIN32)

// clang-format off
#include <windows.h>
// initguid.h must precede the headers that DECLARE the GUIDs, or they are
// only extern references and the link fails.
#include <initguid.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <usbiodef.h>
#include <winusb.h>
// CLSIDFromString, for the per-install interface GUIDs libwdi writes into
// Device Parameters as strings.
#include <objbase.h>

#include <thread>
#include <utility>
// clang-format on

#include <atomic>

#include "usb/winusb_device.hpp"

#endif  // _WIN32

namespace cascade::usb {

namespace {

#if defined(_WIN32)

// THE ONE BOUNDED WAIT THIS FILE PERFORMS. endBulkStream() aborts the pipe
// and cancels every queued read, then gives the whole ring this long - not
// this long EACH - to come back before it gives up and leaks it. Registered
// in tests/test_shutdown_budget.cpp.
constexpr std::chrono::milliseconds kAbortDrainWait{250};

// GUID_DEVINTERFACE_WINUSB. winusb.sys registers this for every interface it
// binds, whatever the INF's own DeviceInterfaceGUIDs said, so it is the one
// GUID that is always there - but it is declared in no public header, hence
// the literal (value from the WDK's winusbio/usb.h documentation, and
// confirmed present on this bench's dongle by direct enumeration).
const GUID kWinUsbInterfaceGuid = {
    0xdee824ef, 0x729b, 0x4a0e, {0x9c, 0x14, 0xb7, 0x11, 0x7d, 0x33, 0xa8, 0x17}};

std::string narrow(const wchar_t* w) {
    if (w == nullptr || *w == L'\0') { return std::string(); }
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) { return std::string(); }
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) { return std::wstring(); }
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1) { return std::wstring(); }
    std::wstring out(static_cast<std::size_t>(n - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), n);
    return out;
}

std::string lastErrorText(const char* what, DWORD err) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s failed (Windows error %lu)", what,
                  static_cast<unsigned long>(err));
    return std::string(buf);
}

// One string device property, empty when absent. REG_MULTI_SZ properties
// (hardware ids) come back as the first string plus embedded NULs, which is
// enough for a substring match on "VID_xxxx&PID_yyyy" only if we read the
// whole buffer - so the multi-sz case is joined with '\n'.
std::wstring deviceStringProperty(HDEVINFO set, SP_DEVINFO_DATA& info, const DEVPROPKEY& key) {
    DEVPROPTYPE type = 0;
    DWORD needed = 0;
    ::SetupDiGetDevicePropertyW(set, &info, &key, &type, nullptr, 0, &needed, 0);
    if (needed == 0) { return std::wstring(); }
    std::vector<BYTE> buf(needed + sizeof(wchar_t), 0);
    if (::SetupDiGetDevicePropertyW(set, &info, &key, &type, buf.data(), needed, &needed, 0) ==
        FALSE) {
        return std::wstring();
    }
    const auto* p = reinterpret_cast<const wchar_t*>(buf.data());
    if (type == DEVPROP_TYPE_STRING_LIST) {
        std::wstring joined;
        while (*p != L'\0') {
            if (!joined.empty()) { joined.push_back(L'\n'); }
            joined.append(p);
            p += std::wcslen(p) + 1;
        }
        return joined;
    }
    return std::wstring(p);
}

std::wstring instanceIdOf(DEVINST inst) {
    wchar_t buf[MAX_DEVICE_ID_LEN + 1] = {0};
    if (::CM_Get_Device_IDW(inst, buf, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
        return std::wstring();
    }
    return std::wstring(buf);
}

// The last '\' separated segment of a device instance id. For a USB device
// node that is the serial string the device reported, or a bus-generated id
// (containing '&') when it reported none.
std::string lastInstanceSegment(const std::wstring& instanceId) {
    const std::size_t at = instanceId.find_last_of(L'\\');
    const std::wstring tail =
        (at == std::wstring::npos) ? instanceId : instanceId.substr(at + 1);
    // A bus-generated id is not a serial: "7&38A180A5&0&0000". Devices that
    // really do report a serial never have '&' in it.
    if (tail.find(L'&') != std::wstring::npos) { return std::string(); }
    return narrow(tail.c_str());
}

// Walks up past composite-interface nodes ("...&MI_00\...") to the USB device
// node that owns the serial and the recognisable description. Returns the
// devnode itself when it is not a composite child.
DEVINST usbDeviceNodeOf(DEVINST inst) {
    for (int hops = 0; hops < 4; ++hops) {
        const std::wstring id = instanceIdOf(inst);
        if (id.find(L"&MI_") == std::wstring::npos) { return inst; }
        DEVINST parent = 0;
        if (::CM_Get_Parent(&parent, inst, 0) != CR_SUCCESS) { return inst; }
        inst = parent;
    }
    return inst;
}

// WHERE A USB DEVICE NODE SITS, named down to the PORT (decision S11): its first SetupAPI location path (hub and port, from the root controller down); else its
// location information (SPDRP_LOCATION_INFORMATION, "Port_#0003.Hub_#0002"); else the instance id of its parent together with its own address (SPDRP_ADDRESS, the
// port number on that hub). All read-only queries on the configuration manager; nothing is opened and nothing needs elevation. The composition itself is
// composeUsbLocation (usb_device.hpp), which the tests feed fake values. Empty when nothing can be read.
std::string usbLocationOf(DEVINST devNode) {
    std::string path;
    DEVPROPTYPE type = 0;
    ULONG size = 0;
    if (::CM_Get_DevNode_PropertyW(devNode, &DEVPKEY_Device_LocationPaths, &type, nullptr, &size, 0) == CR_BUFFER_SMALL && size > 0) {
        std::vector<BYTE> buf(size + sizeof(wchar_t), 0);
        if (::CM_Get_DevNode_PropertyW(devNode, &DEVPKEY_Device_LocationPaths, &type, buf.data(), &size, 0) == CR_SUCCESS && type == DEVPROP_TYPE_STRING_LIST) {
            const auto* p = reinterpret_cast<const wchar_t*>(buf.data());
            if (*p != L'\0') { path = narrow(p); }
        }
    }
    if (!path.empty()) { return composeUsbLocation(path, std::string(), std::string(), -1); }
    std::string info;
    {
        ULONG len = 0;
        ULONG regType = 0;
        if (::CM_Get_DevNode_Registry_PropertyW(devNode, CM_DRP_LOCATION_INFORMATION, &regType, nullptr, &len, 0) == CR_BUFFER_SMALL && len > 0) {
            std::vector<BYTE> buf(len + sizeof(wchar_t), 0);
            if (::CM_Get_DevNode_Registry_PropertyW(devNode, CM_DRP_LOCATION_INFORMATION, &regType, buf.data(), &len, 0) == CR_SUCCESS && regType == REG_SZ) {
                info = narrow(reinterpret_cast<const wchar_t*>(buf.data()));
            }
        }
    }
    if (!info.empty()) { return composeUsbLocation(std::string(), info, std::string(), -1); }
    long long address = -1;
    {
        DWORD value = 0;
        ULONG len = sizeof(value);
        ULONG regType = 0;
        if (::CM_Get_DevNode_Registry_PropertyW(devNode, CM_DRP_ADDRESS, &regType, &value, &len, 0) == CR_SUCCESS && regType == REG_DWORD) { address = static_cast<long long>(value); }
    }
    std::string parentId;
    DEVINST parent = 0;
    if (::CM_Get_Parent(&parent, devNode, 0) == CR_SUCCESS) {
        const std::wstring id = instanceIdOf(parent);
        if (!id.empty()) { parentId = narrow(id.c_str()); }
    }
    return composeUsbLocation(std::string(), std::string(), parentId, address);
}

// THE FOUR NUMBERS OF usb_host_place.hpp for the device behind an interface path: its own port number and the instance ids above it, up to the PCI
// controller. Read-only queries on the configuration manager, at most sixteen steps up; nothing is opened. The ids are used here and kept nowhere.
UsbHostPlace usbHostPlaceOf(const std::wstring& interfacePath) {
    wchar_t id[MAX_DEVICE_ID_LEN + 1] = {};
    ULONG size = sizeof(id) - sizeof(wchar_t);
    DEVPROPTYPE type = 0;
    if (::CM_Get_Device_Interface_PropertyW(interfacePath.c_str(), &DEVPKEY_Device_InstanceId, &type, reinterpret_cast<PBYTE>(id), &size, 0) != CR_SUCCESS) {
        return UsbHostPlace{};
    }
    DEVINST node = 0;
    if (::CM_Locate_DevNodeW(&node, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) { return UsbHostPlace{}; }
    node = usbDeviceNodeOf(node);
    long long address = -1;
    {
        DWORD value = 0;
        ULONG len = sizeof(value);
        ULONG regType = 0;
        if (::CM_Get_DevNode_Registry_PropertyW(node, CM_DRP_ADDRESS, &regType, &value, &len, 0) == CR_SUCCESS && regType == REG_DWORD) { address = static_cast<long long>(value); }
    }
    std::vector<std::string> above;
    for (int step = 0; step < 16; ++step) {
        DEVINST parent = 0;
        if (::CM_Get_Parent(&parent, node, 0) != CR_SUCCESS) { break; }
        node = parent;
        above.push_back(narrow(instanceIdOf(node).c_str()));
        if (above.back().rfind("USB\\", 0) != 0) { break; }   // the controller, or something that is not one: the composition decides
    }
    return composeUsbHostPlace(above, address);
}

// The lookup, on a thread of its own (usb_host_place.hpp). A thread that cannot be started leaves the numbers unknown.
HostPlaceTicketPtr lookUpUsbHostPlace(const std::wstring& interfacePath) {
    try {
        auto ticket = std::make_shared<HostPlaceTicket>();
        std::thread([ticket, interfacePath] {
            try {
                ticket->answer(usbHostPlaceOf(interfacePath));
            } catch (...) {   // out of memory: the numbers stay unknown
            }
        }).detach();
        return ticket;
    } catch (...) {
        return nullptr;
    }
}

// The interface GUIDs this devnode's driver declared for itself, read from
// Device Parameters\DeviceInterfaceGUIDs (REG_MULTI_SZ). This is where
// libwdi/Zadig puts the GUID it generated for the device, and on this bench's
// dongle it is {E12D70D7-...} - a GUID no header knows.
std::vector<GUID> declaredInterfaceGuids(HDEVINFO set, SP_DEVINFO_DATA& info) {
    std::vector<GUID> out;
    const HKEY key = ::SetupDiOpenDevRegKey(set, &info, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (key == INVALID_HANDLE_VALUE) { return out; }
    DWORD type = 0;
    DWORD size = 0;
    if (::RegQueryValueExW(key, L"DeviceInterfaceGUIDs", nullptr, &type, nullptr, &size) ==
            ERROR_SUCCESS &&
        size > 0) {
        std::vector<BYTE> buf(size + 2 * sizeof(wchar_t), 0);
        if (::RegQueryValueExW(key, L"DeviceInterfaceGUIDs", nullptr, &type, buf.data(), &size) ==
            ERROR_SUCCESS) {
            const auto* p = reinterpret_cast<const wchar_t*>(buf.data());
            while (*p != L'\0') {
                GUID g{};
                if (::CLSIDFromString(p, &g) == NOERROR) { out.push_back(g); }
                p += std::wcslen(p) + 1;
            }
        }
    }
    ::RegCloseKey(key);
    return out;
}

// The interface path this devnode exposes under `guid`, or empty. Uses
// CM_Get_Device_Interface_List rather than a second SetupDi walk because it
// takes the instance id directly - no scanning, no chance of matching a
// different device with the same VID/PID.
std::string interfacePathFor(const GUID& guid, const std::wstring& instanceId) {
    GUID g = guid;
    ULONG len = 0;
    if (::CM_Get_Device_Interface_List_SizeW(&len, &g, const_cast<wchar_t*>(instanceId.c_str()),
                                             CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        len <= 1) {
        return std::string();
    }
    std::vector<wchar_t> buf(len, L'\0');
    if (::CM_Get_Device_Interface_ListW(&g, const_cast<wchar_t*>(instanceId.c_str()), buf.data(),
                                        len,
                                        CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
        return std::string();
    }
    if (buf[0] == L'\0') { return std::string(); }
    return narrow(buf.data());
}

// "VID_0BDA&PID_2838" as the hardware id spells it, upper case.
std::wstring hardwareIdFragment(std::uint16_t vid, std::uint16_t pid) {
    wchar_t buf[32];
    ::swprintf(buf, 32, L"VID_%04X&PID_%04X", static_cast<unsigned>(vid),
               static_cast<unsigned>(pid));
    return std::wstring(buf);
}

// ---------------------------------------------------------------------------
// The device itself.
// ---------------------------------------------------------------------------

// Request blocks alive in this process; see liveUsbRequestsForTest().
std::atomic<std::size_t> g_liveRequests{0};

// WINDOWS CANCELS A THREAD'S PENDING OVERLAPPED REQUESTS WHEN THAT THREAD ENDS, and the reader then sees ERROR_OPERATION_ABORTED (995)
// on a read nobody meant to cancel, from a radio with nothing wrong with it. A stream is begun by whichever thread called start() or
// changed the rate; its reads are collected by the reader. So each queued bulk read remembers its thread, and a 995 whose thread has
// ended is queued again by the thread that is reading (commit fd2a9050 met the same rule in the RTL-SDR driver; this answers it for
// every driver on this transport). A 995 whose thread is alive was cancelled by somebody and stays a failure.
// Alive exactly as long as the calling thread is.
std::weak_ptr<int> thisThreadLife() {
    static thread_local const std::shared_ptr<int> life = std::make_shared<int>(0);
    return life;
}

// One overlapped request: the buffer the kernel reads or writes, the
// OVERLAPPED it completes, and the event it signals. Both the bulk ring and
// the control path are made of these, and both hand one to the kernel for as
// long as it may still touch it - which, after a cancel that did not land,
// is longer than the device lives.
struct Request {
    Request() { g_liveRequests.fetch_add(1, std::memory_order_relaxed); }
    ~Request() {
        if (event != nullptr) { ::CloseHandle(event); }
        g_liveRequests.fetch_sub(1, std::memory_order_relaxed);
    }
    Request(const Request&) = delete;
    Request& operator=(const Request&) = delete;

    OVERLAPPED overlapped{};
    HANDLE event = nullptr;
    std::vector<std::uint8_t> buffer;
    bool pending = false;
    // The thread that last queued it (streaming bulk reads only): expired once that thread has ended.
    std::weak_ptr<int> queuedBy;
};

// THE LEAK, and where it lives. A request whose cancellation did not land
// within kAbortDrainWait may still be completed by the kernel - bytes into
// its buffer, status into its OVERLAPPED, a SetEvent on its event - at any
// later moment. So it is handed here, to a store that is never destroyed:
// not a member of the device (the device's own member teardown freed the
// "leaked" ring microseconds after the leak, which is what this replaced),
// and not a plain static (its destructor would run at exit while the kernel
// may still hold the requests). Heap-allocated on first use and never
// deleted, so "for the life of the process" is literally true. It is also
// what keeps them reachable for a debugger.
void abandonRequest(std::unique_ptr<Request> req) {
    if (req == nullptr) { return; }
    static std::mutex* const mutex = new std::mutex;
    static auto* const store = new std::vector<std::unique_ptr<Request>>;
    std::lock_guard<std::mutex> lk(*mutex);
    store->push_back(std::move(req));
}

// One isochronous stream's memory: the single buffer registered with
// WinUsb_RegisterIsochBuffer (every transfer is a region of it), and per
// transfer an overlapped request and its packet-descriptor table - all of
// which the kernel writes into until the transfer completes. Kept together
// so the leak path below can hand the whole thing over at once.
struct IsoRing {
    std::vector<std::uint8_t> buffer;
    WINUSB_ISOCH_BUFFER_HANDLE handle = nullptr;
    std::size_t slotBytes = 0;
    std::size_t packets = 0;
    std::vector<std::unique_ptr<Request>> requests;
    std::vector<std::vector<USBD_ISO_PACKET_DESCRIPTOR>> descriptors;
};

// The same process-lifetime store as abandonRequest(), for an iso ring whose
// cancellation did not land within kAbortDrainWait.
void abandonIsoRing(std::unique_ptr<IsoRing> ring) {
    if (ring == nullptr) { return; }
    static std::mutex* const mutex = new std::mutex;
    static auto* const store = new std::vector<std::unique_ptr<IsoRing>>;
    std::lock_guard<std::mutex> lk(*mutex);
    store->push_back(std::move(ring));
}

class WinUsbDevice final : public UsbDevice {
public:
    WinUsbDevice(const WinUsbApi& api, HANDLE file, WINUSB_INTERFACE_HANDLE winusb,
                 std::string path)
        : api_(&api), file_(file), winusb_(winusb), path_(std::move(path)),
          streamHandle_(winusb) {}

    ~WinUsbDevice() override {
        endBulkStream();
        endIsoStream();
        // Associated-interface handles (see probeHandles()) go before the first
        // interface's own, as WinUsb_GetAssociatedInterface documents.
        for (WINUSB_INTERFACE_HANDLE h : assoc_) { api_->winUsbFree(h); }
        assoc_.clear();
        if (winusb_ != nullptr) { api_->winUsbFree(winusb_); }
        if (file_ != INVALID_HANDLE_VALUE) { api_->closeFile(file_); }
        // Requests the drain gave up on are not ours any more: endBulkStream()
        // and control() hand them to abandonRequest(), so nothing this
        // object's member teardown frees can still be in the kernel's hands.
    }

    WinUsbDevice(const WinUsbDevice&) = delete;
    WinUsbDevice& operator=(const WinUsbDevice&) = delete;

    int controlOut(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                   std::uint16_t index, const std::uint8_t* data, std::size_t len,
                   unsigned timeoutMs) override {
        return control(requestType, request, value, index, data, nullptr, len, timeoutMs);
    }

    int controlIn(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                  std::uint16_t index, std::uint8_t* data, std::size_t len,
                  unsigned timeoutMs) override {
        return control(requestType, request, value, index, nullptr, data, len, timeoutMs);
    }

    bool beginBulkStream(std::uint8_t endpoint, std::size_t bufferBytes,
                         std::size_t bufferCount) override {
        if (streaming()) { return true; }
        if (winusb_ == nullptr) {
            setError("beginBulkStream() on a closed device");
            return false;
        }
        // RAW_IO's rule, enforced here rather than discovered as a failed
        // read: every transfer must be a whole number of maximum-size
        // packets. 512 is the high-speed bulk maximum and what every dongle
        // this transport serves actually reports.
        if (bufferBytes == 0 || (bufferBytes % kMaxPacketBytes) != 0) {
            setError("beginBulkStream() needs a buffer size that is a multiple of 512 bytes");
            return false;
        }
        if (bufferCount == 0 || bufferCount > kMaxRingSize) {
            setError("beginBulkStream() needs between 1 and 32 buffers");
            return false;
        }
        // RAW_IO: no buffering in winusb.sys, the transfer goes straight at
        // the pipe. This is what keeps a 2.4 MS/s stream from adding a copy
        // and a scheduling hop per buffer.
        //
        // A REFUSAL IS NOT THE END OF THE STREAM (field fault, 19-23 Nov 2026:
        // an Airspy HF+ and a Mirics MSi2500 closed on every start with
        // "WinUsb_SetPipePolicy(RAW_IO) failed (Windows error 87)" and never
        // delivered a sample). RAW_IO is a throughput option: Microsoft lists it
        // for Bulk IN and Interrupt IN pipes only, and documents error 87 for
        // a wrong ValueLength; a pipe id that is not in the interface the handle
        // belongs to is the other way this call is refused. So when it is
        // refused, recoverStreamPipe() looks at what the device actually
        // exposes: it moves to the interface / alternate setting that holds the
        // endpoint, falls back to plain overlapped reads when the endpoint is a
        // usable bulk or interrupt IN pipe, and refuses - in words that say
        // what is wrong - only when the endpoint cannot be streamed at all.
        // A route found earlier for this endpoint (a later interface) is kept,
        // so a second start neither re-discovers it nor re-reports it.
        if (!(routedEndpoint_ == endpoint && streamHandle_ != nullptr)) {
            streamHandle_ = winusb_;
        }
        rawIo_ = true;
        streamNote_.clear();
        // THE PIPE'S TYPE IS READ FIRST, from the descriptors WinUSB already holds (nothing goes on the bus), BEFORE any pipe policy or read names it
        // (review of 98aa57e2, finding B). An endpoint that exists only as ISOCHRONOUS (or only as an OUT pipe) cannot be streamed here whatever the
        // pipe policy answers: Microsoft documents a policy set on a pipe type it does not apply to as having "no effect", not as failing, so waiting for
        // RAW_IO to be refused could let the first read fail instead and be told as "stopped answering ... unplug it". A device whose table cannot be read,
        // or whose table does not list the endpoint, goes on exactly as before: the refusal path below says what is wrong.
        {
            const std::vector<PipeFact> facts = walkLayout();
            const PipeFact* hit = chooseCandidate(facts, endpoint);
            if (hit != nullptr && !isStreamable(*hit, endpoint)) {
                setError(std::string(kLayoutErrorPrefix) + notStreamableText(endpoint, *hit, 0) + layoutText(facts));
                return false;
            }
        }
        UCHAR raw = TRUE;
        if (api_->setPipePolicy(streamHandle_, endpoint, RAW_IO, sizeof(raw), &raw) == FALSE) {
            if (!recoverStreamPipe(endpoint, ::GetLastError())) { return false; }
        }

        // A STALLED PIPE SELF-CLEARS. Without this a single stall - which
        // some firmware produces after a mode change - fails one read and
        // then every read after it. Measured on the bench dongle: with the
        // endpoint deliberately halted (SET_FEATURE(ENDPOINT_HALT) on 0x81),
        // the first read returns Windows error 31 and the SECOND one
        // delivers 16384 bytes. Off, the stall is permanent.
        // THE RESULTS OF THE CALLS BELOW ARE KEPT (diagnosis 2026-11-23, defect D3): none of them is fatal, but a pipe that would not reset is the
        // one fact that tells a halted endpoint from a chip that is hung, and nothing recorded it. streamAccount() hands the line to the driver.
        streamAccount_.clear();
        auto account = [this](const char* what, BOOL ok, DWORD err) {
            if (!streamAccount_.empty()) { streamAccount_ += "; "; }
            streamAccount_ += what;
            streamAccount_ += ok != FALSE ? ": ok" : ": refused, Windows error " + std::to_string(static_cast<unsigned long>(err));
        };
        UCHAR on = TRUE;
        {
            const BOOL ok = api_->setPipePolicy(streamHandle_, endpoint, AUTO_CLEAR_STALL, sizeof(on), &on);
            account("auto-clear-stall", ok, ok == FALSE ? ::GetLastError() : 0);
        }

        // NO SELECTIVE SUSPEND WHILE A RADIO IS STREAMING. Whether WinUSB
        // idles this device at all comes from its INF, which on a
        // Zadig-installed dongle is not ours to predict; a receiver that is
        // asleep delivers nothing and reports no error.
        UCHAR off = FALSE;
        {
            const BOOL ok = api_->setPowerPolicy(winusb_, AUTO_SUSPEND, sizeof(off), &off);
            account("auto-suspend off", ok, ok == FALSE ? ::GetLastError() : 0);
        }

        // THE PIPE IS RESET BEFORE THE FIRST READ, and this is not
        // defensive tidiness - it is the difference between a dongle that
        // streams and one that silently never does.
        //
        // WinUsb_ResetPipe sends CLEAR_FEATURE(ENDPOINT_HALT) to the device
        // and resynchronises the data toggle at both ends. Whatever the
        // PREVIOUS owner of this dongle left behind - a halted endpoint, a
        // toggle out of step after a process was killed mid-stream - survives
        // a handle close, so the first program to open it inherits it. A
        // libusb application gets this for free from its interface claim; we
        // have to ask.
        //
        // Proven on the bench: with the endpoint deliberately halted, reads
        // without this line fail (Windows error 31) and reads with it deliver
        // immediately. It is also the best explanation for the state this
        // driver was first run against, in which every read on a correctly
        // configured dongle timed out with no error at all until an
        // unrelated libusb program had claimed and released the interface.
        {
            const BOOL ok = api_->resetPipe(streamHandle_, endpoint);
            account("pipe reset", ok, ok == FALSE ? ::GetLastError() : 0);
        }

        endpoint_ = endpoint;
        ring_.clear();
        ring_.resize(bufferCount);
        for (std::size_t i = 0; i < bufferCount; ++i) {
            ring_[i] = std::make_unique<Request>();
            ring_[i]->buffer.assign(bufferBytes, 0);
            ring_[i]->event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (ring_[i]->event == nullptr) {
                setError(lastErrorText("CreateEvent for a bulk buffer", ::GetLastError()));
                endBulkStream();
                return false;
            }
        }
        head_ = 0;
        streaming_ = true;
        for (std::size_t i = 0; i < ring_.size(); ++i) {
            if (!queue(*ring_[i])) {
                if (!rawIo_ && lastError_.find("(Windows error 87)") != std::string::npos) {
                    // Plain reads are refused too: the pipe id is not one this
                    // handle can read. Say so, with the layout, instead of
                    // leaving a bare error number.
                    char msg[96];
                    std::snprintf(msg, sizeof(msg),
                                  "endpoint 0x%02X refused plain reads as well (Windows error 87); ",
                                  static_cast<unsigned>(endpoint));
                    setError(std::string(kLayoutErrorPrefix) + msg + layoutText(walkLayout()));
                }
                endBulkStream();
                return false;
            }
        }
        return true;
    }

    std::string endpointLayout() override { return layoutText(walkLayout()); }

    // WinUsb_SetCurrentAlternateSetting on interface `interfaceIndex` (0 = the
    // interface WinUsb_Initialize opened, n = WinUsb_GetAssociatedInterface
    // index n-1). The setting is the descriptor's bAlternateSetting value.
    bool selectAlternateSetting(std::uint8_t interfaceIndex, std::uint8_t setting) override {
        if (winusb_ == nullptr || api_->setCurrentAlternateSetting == nullptr) {
            setError("selecting an alternate setting is not available on this transport");
            return false;
        }
        probeHandles();
        const WINUSB_INTERFACE_HANDLE h = handleOf(interfaceIndex);
        if (h == nullptr) {
            setError("this radio has no such USB interface to select an alternate setting on");
            return false;
        }
        if (api_->setCurrentAlternateSetting(h, setting) == FALSE) {
            setError(lastErrorText("WinUsb_SetCurrentAlternateSetting", ::GetLastError()));
            return false;
        }
        return true;
    }

    // If no setting of any interface currently carries `endpoint` as a bulk or
    // interrupt IN pipe but another setting does, select that one. True when a
    // streamable setting is in place afterwards. EVERY false answer sets its
    // own lastError() (review of 98aa57e2, finding C): the layout sentence for
    // an endpoint that is absent, isochronous or an OUT pipe (starts with
    // kLayoutErrorPrefix: a fact about the radio), "could not be read" when
    // the transport cannot look, and the Windows error of the select call that
    // actually failed, read where it failed.
    bool ensureStreamingSetting(std::uint8_t endpoint) override {
        const std::vector<PipeFact> facts = walkLayout();
        if (facts.empty()) {
            setError("this radio's USB layout could not be read, so its streaming alternate setting was not checked");
            return false;
        }
        const PipeFact* hit = chooseCandidate(facts, endpoint);
        if (hit == nullptr) {
            char head[160];
            std::snprintf(head, sizeof(head), "endpoint 0x%02X does not exist on this radio; ", static_cast<unsigned>(endpoint));
            setError(std::string(kLayoutErrorPrefix) + head + layoutText(facts));
            return false;
        }
        if (!isStreamable(*hit, endpoint)) {
            setError(std::string(kLayoutErrorPrefix) + notStreamableText(endpoint, *hit, 0) + layoutText(facts));
            return false;
        }
        if (hit->current) { return true; }
        const WINUSB_INTERFACE_HANDLE h = handleOf(hit->iface);
        if (h == nullptr) {
            setError("this radio has no such USB interface to select an alternate setting on");
            return false;
        }
        if (api_->setCurrentAlternateSetting == nullptr) {
            setError("selecting an alternate setting is not available on this transport");
            return false;
        }
        if (api_->setCurrentAlternateSetting(h, hit->alt) == FALSE) {
            setError(lastErrorText("WinUsb_SetCurrentAlternateSetting", ::GetLastError()));   // read at the call that failed, not later
            return false;
        }
        if (hit->iface != 0) {
            streamHandle_ = h;
            routedEndpoint_ = endpoint;
        }
        return true;
    }

    // The one-line account of the last stream end and start: "abort: ok; auto-clear-stall: ok; auto-suspend off: ok; pipe reset: refused, Windows
    // error 6". No serial, no path. Empty before the first start.
    std::string streamAccount() override {
        return abortAccount_.empty() ? streamAccount_ : (streamAccount_.empty() ? abortAccount_ : abortAccount_ + "; " + streamAccount_);
    }

    // THE BENCH SEAM: the handle "goes bad" the way a re-enumerated device's does, but nothing is freed under a thread that is inside it - the real handles
    // stay valid and are closed by the destructor as always. Every control transfer, bulk read and pipe reset from now on answers Windows error 6.
    bool invalidateForTest() override {
        poisoned_.store(true, std::memory_order_relaxed);
        return true;
    }

    std::string takeStreamNote() override {
        std::string out;
        out.swap(streamNote_);
        return out;
    }

    int readBulk(std::uint8_t* dst, std::size_t cap, unsigned timeoutMs) override {
        if (!streaming_) {
            setError("readBulk() with no stream");
            return -1;
        }
        if (poisoned_.load(std::memory_order_relaxed)) {
            setError(lastErrorText("a bulk read", ERROR_INVALID_HANDLE));
            return -1;
        }
        // Looping only past reads that the end of their queuing thread cancelled: at most one pass of the ring, each of them
        // already complete, before a read queued by this thread is waited on.
        for (;;) {
            Request& req = *ring_[head_];
            if (!req.pending) {
                // Re-queue a slot whose previous submit failed transiently.
                if (!queue(req)) { return -1; }
            }
            const DWORD waited = ::WaitForSingleObject(req.event, timeoutMs);
            if (waited == WAIT_TIMEOUT) { return 0; }
            if (waited != WAIT_OBJECT_0) {
                setError(lastErrorText("waiting for a bulk read", ::GetLastError()));
                return -1;
            }
            DWORD moved = 0;
            if (api_->getOverlappedResult(streamHandle_, &req.overlapped, &moved, FALSE) == FALSE) {
                const DWORD err = ::GetLastError();
                req.pending = false;
                if (err == ERROR_OPERATION_ABORTED && req.queuedBy.expired()) {
                    if (!queue(req)) { return -1; }
                    head_ = (head_ + 1) % ring_.size();
                    continue;
                }
                // A device that has gone (unplugged, or the driver torn from
                // under us) is a NEGATIVE return, never a hang and never a
                // silent zero: the driver above turns it into faulted().
                setError(lastErrorText("a bulk read", err));
                return -1;
            }
            req.pending = false;
            const std::size_t got = std::min<std::size_t>(moved, cap);
            if (got > 0) { std::memcpy(dst, req.buffer.data(), got); }
            head_ = (head_ + 1) % ring_.size();
            if (!queue(req)) { return -1; }
            return static_cast<int>(got);
        }
    }

    void endBulkStream() override {
        if (!streaming_ && ring_.empty()) { return; }
        streaming_ = false;
        if (winusb_ != nullptr && endpoint_ != 0) {
            // Both, in this order: AbortPipe tells the function driver to
            // fail everything queued on the pipe, CancelIoEx covers requests
            // the I/O manager has not handed down yet.
            const BOOL ok = api_->abortPipe(streamHandle_, endpoint_);
            abortAccount_ = ok != FALSE ? "abort: ok" : "abort: refused, Windows error " + std::to_string(static_cast<unsigned long>(::GetLastError()));
        }
        for (auto& slot : ring_) {
            if (slot && slot->pending && file_ != INVALID_HANDLE_VALUE) {
                api_->cancelIoEx(file_, &slot->overlapped);
            }
        }
        // ONE deadline for the whole ring, exactly as the header states.
        const auto deadline = std::chrono::steady_clock::now() + kAbortDrainWait;
        bool allDrained = true;
        for (auto& slot : ring_) {
            if (!slot || !slot->pending) { continue; }
            const auto now = std::chrono::steady_clock::now();
            DWORD budget = 0;
            if (now < deadline) {
                budget = static_cast<DWORD>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            }
            if (::WaitForSingleObject(slot->event, budget) == WAIT_OBJECT_0) {
                DWORD moved = 0;
                api_->getOverlappedResult(streamHandle_, &slot->overlapped, &moved, FALSE);
                slot->pending = false;
            } else {
                allDrained = false;
            }
        }
        if (allDrained) {
            ring_.clear();  // each Request closes its own event
        } else {
            // THE LEAK, on purpose. At least one request is still live in the
            // kernel with a pointer into slot->buffer; freeing it would hand
            // the DMA engine memory the allocator has given away. The whole
            // ring goes to abandonRequest(), which keeps every buffer and
            // event alive for the life of the process - past this device's
            // own destruction, which is the case that matters: a driver
            // resets its UsbDevice straight after the failure that got it
            // here - and leaves the next beginBulkStream() a clean slate.
            for (auto& slot : ring_) { abandonRequest(std::move(slot)); }
            ring_.clear();
            setError("a cancelled bulk read did not complete within the drain bound; its "
                     "buffer is deliberately leaked rather than freed under the device");
        }
        endpoint_ = 0;
        head_ = 0;
    }

    bool streaming() const override { return streaming_; }

    bool resetPipe(std::uint8_t endpoint) override {
        if (winusb_ == nullptr) { return false; }
        if (poisoned_.load(std::memory_order_relaxed)) {
            setError(lastErrorText("WinUsb_ResetPipe", ERROR_INVALID_HANDLE));
            return false;
        }
        // A pipe the stream was routed to another interface for (recoverStreamPipe)
        // is reset through THAT interface's handle.
        const WINUSB_INTERFACE_HANDLE h =
            (endpoint == routedEndpoint_ && streamHandle_ != nullptr) ? streamHandle_ : winusb_;
        if (api_->resetPipe(h, endpoint) == FALSE) {
            setError(lastErrorText("WinUsb_ResetPipe", ::GetLastError()));
            return false;
        }
        return true;
    }

    // --- bulk OUT -------------------------------------------------------------
    //
    // WinUsb_WritePipe, overlapped, on its own heap Request for exactly the
    // reason control() uses one: a write whose cancellation does not land
    // in time still belongs to the kernel after this returns.
    int writeBulk(std::uint8_t endpoint, const std::uint8_t* data, std::size_t len,
                  unsigned timeoutMs) override {
        if (winusb_ == nullptr) {
            setError("bulk write on a closed device");
            return -1;
        }
        if (api_->writePipe == nullptr) {
            setError("this WinUSB transport has no WinUsb_WritePipe");
            return -1;
        }
        if (len > 0x7FFFFFFFu) {
            setError("bulk write too long");
            return -1;
        }
        std::lock_guard<std::mutex> lk(bulkOutMutex_);
        if (bulkOut_ == nullptr) {
            auto fresh = std::make_unique<Request>();
            fresh->event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (fresh->event == nullptr) {
                setError(lastErrorText("CreateEvent for a bulk write", ::GetLastError()));
                return -1;
            }
            bulkOut_ = std::move(fresh);
        }
        Request& req = *bulkOut_;
        req.buffer.assign(data, data + len);
        std::memset(&req.overlapped, 0, sizeof(req.overlapped));
        ::ResetEvent(req.event);
        req.overlapped.hEvent = req.event;
        ULONG moved = 0;
        if (api_->writePipe(winusb_, endpoint, req.buffer.data(), static_cast<ULONG>(len), &moved,
                            &req.overlapped) != FALSE) {
            return static_cast<int>(std::min<std::size_t>(moved, len));
        }
        const DWORD err = ::GetLastError();
        if (err != ERROR_IO_PENDING) {
            setError(lastErrorText("a bulk write", err));
            return -1;
        }
        if (::WaitForSingleObject(req.event, timeoutMs) != WAIT_OBJECT_0) {
            api_->abortPipe(winusb_, endpoint);
            api_->cancelIoEx(file_, &req.overlapped);
            if (::WaitForSingleObject(req.event, static_cast<DWORD>(kAbortDrainWait.count())) !=
                WAIT_OBJECT_0) {
                abandonRequest(std::move(bulkOut_));
                setError("a bulk write did not complete within its timeout, and its cancellation "
                         "did not complete within the drain bound; its buffer is deliberately "
                         "leaked rather than freed under the device");
                return -1;
            }
            setError("a bulk write did not complete within its timeout");
            return -1;
        }
        if (api_->getOverlappedResult(winusb_, &req.overlapped, &moved, FALSE) == FALSE) {
            setError(lastErrorText("a bulk write", ::GetLastError()));
            return -1;
        }
        return static_cast<int>(std::min<std::size_t>(moved, len));
    }

    // --- bulk IN, one synchronous read ----------------------------------------
    //
    // WinUsb_ReadPipe, overlapped, on its own heap Request, exactly mirroring
    // writeBulk() above (added for the IC-R8600's CI-V acknowledgements, which
    // arrive on a different pipe than the I/Q ring). NOT RUN on any device: the
    // only thing it adds to writeBulk's proven shape is the direction.
    int readBulkOnce(std::uint8_t endpoint, std::uint8_t* dst, std::size_t cap,
                     unsigned timeoutMs) override {
        if (winusb_ == nullptr) {
            setError("bulk read on a closed device");
            return -1;
        }
        if (api_->readPipe == nullptr) {
            setError("this WinUSB transport has no WinUsb_ReadPipe");
            return -1;
        }
        if (dst == nullptr || cap == 0 || cap > 0x10000u) {
            setError("a single bulk read takes 1 to 65536 bytes");
            return -1;
        }
        std::lock_guard<std::mutex> lk(bulkInMutex_);
        if (bulkIn_ == nullptr) {
            auto fresh = std::make_unique<Request>();
            fresh->event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (fresh->event == nullptr) {
                setError(lastErrorText("CreateEvent for a bulk read", ::GetLastError()));
                return -1;
            }
            bulkIn_ = std::move(fresh);
        }
        Request& req = *bulkIn_;
        req.buffer.assign(cap, 0);
        std::memset(&req.overlapped, 0, sizeof(req.overlapped));
        ::ResetEvent(req.event);
        req.overlapped.hEvent = req.event;
        ULONG moved = 0;
        if (api_->readPipe(winusb_, endpoint, req.buffer.data(), static_cast<ULONG>(cap), &moved,
                           &req.overlapped) != FALSE) {
            const std::size_t n = std::min<std::size_t>(moved, cap);
            std::memcpy(dst, req.buffer.data(), n);
            return static_cast<int>(n);
        }
        const DWORD err = ::GetLastError();
        if (err != ERROR_IO_PENDING) {
            setError(lastErrorText("a bulk read", err));
            return -1;
        }
        if (::WaitForSingleObject(req.event, timeoutMs) != WAIT_OBJECT_0) {
            api_->abortPipe(winusb_, endpoint);
            api_->cancelIoEx(file_, &req.overlapped);
            if (::WaitForSingleObject(req.event, static_cast<DWORD>(kAbortDrainWait.count())) !=
                WAIT_OBJECT_0) {
                abandonRequest(std::move(bulkIn_));
                setError("a bulk read did not complete within its timeout, and its cancellation "
                         "did not complete within the drain bound; its buffer is deliberately "
                         "leaked rather than freed under the device");
                return -1;
            }
            return 0;  // nothing arrived in time: not an error
        }
        if (api_->getOverlappedResult(winusb_, &req.overlapped, &moved, FALSE) == FALSE) {
            setError(lastErrorText("a bulk read", ::GetLastError()));
            return -1;
        }
        const std::size_t n = std::min<std::size_t>(moved, cap);
        std::memcpy(dst, req.buffer.data(), n);
        return static_cast<int>(n);
    }

    // --- isochronous IN (Windows 8.1 and later) -------------------------------
    //
    // Microsoft's documented shape (WinUSB isochronous transfers): register
    // ONE buffer for the pipe with WinUsb_RegisterIsochBuffer, submit each
    // transfer as a region of it with WinUsb_ReadIsochPipeAsap and an array
    // of USBD_ISO_PACKET_DESCRIPTOR the call fills in on completion, collect
    // it with WinUsb_GetOverlappedResult, and WinUsb_UnregisterIsochBuffer
    // once nothing is outstanding. ContinueStream is FALSE for the first
    // transfer and TRUE for every one after it, so the controller schedules
    // them back to back.
    //
    // NOT COMPILED WITH MSVC AND NOT RUN, on any device: written against the
    // documented signatures only. The packet descriptors' Offset is taken as
    // relative to the start of the transfer's region, and bounds-checked by
    // concatIsoPackets() whatever it turns out to be.
    bool beginIsoStream(std::uint8_t endpoint, std::size_t packetBytes,
                        std::size_t packetsPerTransfer, std::size_t transferCount) override {
        if (iso_ != nullptr) { return true; }
        if (winusb_ == nullptr) {
            setError("beginIsoStream() on a closed device");
            return false;
        }
        if (api_->registerIsochBuffer == nullptr || api_->readIsochPipeAsap == nullptr ||
            api_->unregisterIsochBuffer == nullptr) {
            setError("isochronous streaming through WinUSB needs Windows 8.1 or later");
            return false;
        }
        if (packetsPerTransfer == 0 || packetsPerTransfer > 1024 || (packetsPerTransfer % 8) != 0) {
            // High speed: a whole number of 125 us microframes per 1 ms frame.
            setError("beginIsoStream() needs a multiple of 8 packets per transfer, at most 1024");
            return false;
        }
        if (transferCount == 0 || transferCount > kMaxRingSize) {
            setError("beginIsoStream() needs between 1 and 32 transfers");
            return false;
        }
        // The slot size from the pipe itself (MaximumBytesPerInterval), found
        // by walking alternate setting 0's pipes for this endpoint.
        std::size_t slot = 0;
        if (api_->queryInterfaceSettings != nullptr && api_->queryPipeEx != nullptr) {
            USB_INTERFACE_DESCRIPTOR ifd{};
            if (api_->queryInterfaceSettings(winusb_, 0, &ifd) != FALSE) {
                for (UCHAR i = 0; i < ifd.bNumEndpoints; ++i) {
                    WINUSB_PIPE_INFORMATION_EX info{};
                    if (api_->queryPipeEx(winusb_, 0, i, &info) == FALSE) { continue; }
                    if (info.PipeId == endpoint) {
                        if (info.PipeType != UsbdPipeTypeIsochronous) {
                            char msg[128];
                            std::snprintf(msg, sizeof(msg),
                                          "endpoint 0x%02X is not an isochronous endpoint",
                                          static_cast<unsigned>(endpoint));
                            setError(msg);
                            return false;
                        }
                        slot = info.MaximumBytesPerInterval;
                    }
                }
            }
        }
        if (slot == 0) { slot = packetBytes; }
        if (slot == 0) {
            setError("beginIsoStream() needs a packet size");
            return false;
        }
        auto ring = std::make_unique<IsoRing>();
        ring->slotBytes = slot;
        ring->packets = packetsPerTransfer;
        const std::size_t transferBytes = slot * packetsPerTransfer;
        ring->buffer.assign(transferBytes * transferCount, 0);
        if (api_->registerIsochBuffer(winusb_, endpoint, ring->buffer.data(),
                                      static_cast<ULONG>(ring->buffer.size()),
                                      &ring->handle) == FALSE) {
            setError(lastErrorText("WinUsb_RegisterIsochBuffer", ::GetLastError()));
            return false;
        }
        ring->requests.resize(transferCount);
        ring->descriptors.resize(transferCount);
        for (std::size_t i = 0; i < transferCount; ++i) {
            ring->requests[i] = std::make_unique<Request>();
            ring->requests[i]->event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            ring->descriptors[i].assign(packetsPerTransfer, USBD_ISO_PACKET_DESCRIPTOR{});
            if (ring->requests[i]->event == nullptr) {
                setError(lastErrorText("CreateEvent for an isochronous transfer", ::GetLastError()));
                api_->unregisterIsochBuffer(ring->handle);
                return false;
            }
        }
        iso_ = std::move(ring);
        isoEndpoint_ = endpoint;
        isoHead_ = 0;
        isoContinue_ = false;
        for (std::size_t i = 0; i < transferCount; ++i) {
            if (!queueIso(i)) {
                endIsoStream();
                return false;
            }
        }
        return true;
    }

    IsoRead readIso(std::uint8_t* dst, std::size_t cap, unsigned timeoutMs,
                    IsoTransferStats& stats) override {
        stats = IsoTransferStats{};
        if (iso_ == nullptr) {
            setError("readIso() with no stream");
            return IsoRead::Failed;
        }
        Request& req = *iso_->requests[isoHead_];
        if (!req.pending) {
            if (!queueIso(isoHead_)) { return IsoRead::Failed; }
        }
        const DWORD waited = ::WaitForSingleObject(req.event, timeoutMs);
        if (waited == WAIT_TIMEOUT) { return IsoRead::Timeout; }
        if (waited != WAIT_OBJECT_0) {
            setError(lastErrorText("waiting for an isochronous read", ::GetLastError()));
            return IsoRead::Failed;
        }
        DWORD moved = 0;
        req.pending = false;
        if (api_->getOverlappedResult(winusb_, &req.overlapped, &moved, FALSE) == FALSE) {
            setError(lastErrorText("an isochronous read", ::GetLastError()));
            return IsoRead::Failed;
        }
        const std::size_t transferBytes = iso_->slotBytes * iso_->packets;
        const std::uint8_t* region = iso_->buffer.data() + isoHead_ * transferBytes;
        std::vector<IsoPacket> packets(iso_->packets);
        for (std::size_t k = 0; k < iso_->packets; ++k) {
            const USBD_ISO_PACKET_DESCRIPTOR& d = iso_->descriptors[isoHead_][k];
            packets[k].offset = d.Offset;
            packets[k].length = d.Length;
            packets[k].status = USBD_SUCCESS(d.Status) ? 0 : 1;
        }
        concatIsoPackets(region, transferBytes, packets.data(), packets.size(), iso_->slotBytes,
                         dst, cap, stats);
        const std::size_t done = isoHead_;
        isoHead_ = (isoHead_ + 1) % iso_->requests.size();
        if (!queueIso(done)) { return IsoRead::Failed; }
        return IsoRead::Completed;
    }

    void endIsoStream() override {
        if (iso_ == nullptr) { return; }
        if (winusb_ != nullptr && isoEndpoint_ != 0) { api_->abortPipe(winusb_, isoEndpoint_); }
        for (auto& r : iso_->requests) {
            if (r && r->pending && file_ != INVALID_HANDLE_VALUE) {
                api_->cancelIoEx(file_, &r->overlapped);
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + kAbortDrainWait;
        bool allDrained = true;
        for (auto& r : iso_->requests) {
            if (!r || !r->pending) { continue; }
            const auto now = std::chrono::steady_clock::now();
            DWORD budget = 0;
            if (now < deadline) {
                budget = static_cast<DWORD>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            }
            if (::WaitForSingleObject(r->event, budget) == WAIT_OBJECT_0) {
                DWORD moved = 0;
                api_->getOverlappedResult(winusb_, &r->overlapped, &moved, FALSE);
                r->pending = false;
            } else {
                allDrained = false;
            }
        }
        if (allDrained) {
            api_->unregisterIsochBuffer(iso_->handle);
            iso_.reset();
        } else {
            // THE LEAK, as endBulkStream(): the registered buffer, the
            // descriptors and the events go to a store that is never freed,
            // and the buffer is deliberately left registered because a
            // transfer still in the kernel's hands is using it.
            abandonIsoRing(std::move(iso_));
            setError("a cancelled isochronous read did not complete within the drain bound; its "
                     "buffer is deliberately leaked rather than freed under the device");
        }
        isoEndpoint_ = 0;
        isoHead_ = 0;
    }

    bool isoStreaming() const override { return iso_ != nullptr; }
    std::size_t isoPacketBytes() const override { return iso_ ? iso_->slotBytes : 0; }
    std::size_t isoTransferBytes() const override {
        return iso_ ? iso_->slotBytes * iso_->packets : 0;
    }

    const std::string& path() const override { return path_; }
    const std::string& lastError() const override { return lastError_; }

private:
    static constexpr std::size_t kMaxPacketBytes = 512;
    static constexpr std::size_t kMaxRingSize = 32;

    void setError(std::string msg) { lastError_ = std::move(msg); }

    // --- the endpoint layout (RAW_IO field fault) ---------------------------
    //
    // One endpoint as WinUSB reports it. `iface` is 0 for the first interface
    // (the handle WinUsb_Initialize returned) and n for the handle
    // WinUsb_GetAssociatedInterface gave for index n-1.
    struct PipeFact {
        int iface = 0;
        UCHAR interfaceNumber = 0;
        UCHAR alt = 0;
        bool current = false;  // `alt` is the interface's current alternate setting
        UCHAR id = 0;
        int type = 0;  // USBD_PIPE_TYPE: 0 control, 1 isochronous, 2 bulk, 3 interrupt
        USHORT maxPacket = 0;
        bool noEndpoints = false;  // a row for a setting that has none (id/type unused)
    };

    static bool isStreamable(const PipeFact& f, UCHAR endpoint) {
        return !f.noEndpoints && (endpoint & 0x80) != 0 && (f.type == 2 || f.type == 3);
    }

    // Which fact describes `endpoint`: a bulk or interrupt IN pipe in the
    // current setting, else one in any setting (an isochronous 0x81 in an
    // earlier setting must not hide a bulk 0x81 in a later one), else one in
    // the current setting, else the first.
    static const PipeFact* chooseCandidate(const std::vector<PipeFact>& facts, UCHAR endpoint) {
        const PipeFact* anyStreamable = nullptr;
        const PipeFact* current = nullptr;
        const PipeFact* first = nullptr;
        for (const PipeFact& f : facts) {
            if (f.noEndpoints || f.id != endpoint) { continue; }
            if (first == nullptr) { first = &f; }
            if (f.current && current == nullptr) { current = &f; }
            if (isStreamable(f, endpoint)) {
                if (f.current) { return &f; }
                if (anyStreamable == nullptr) { anyStreamable = &f; }
            }
        }
        if (anyStreamable != nullptr) { return anyStreamable; }
        return current != nullptr ? current : first;
    }

    // Windows' words for a device that left the bus or failed outright; a
    // failure with one of these is not a fact about the layout. NOT 31 (ERROR_GEN_FAILURE): a device that refuses SET_INTERFACE by stalling is most
    // likely reported as 31, and that firmware refusal is a fact about the layout ("only in alternate setting N, which could not be selected"), not a
    // radio that left the bus (review of 98aa57e2, finding F; the first review had asked for 31, which this takes back).
    static bool isGoneCode(DWORD e) { return e == 1167 || e == 433 || e == 22; }

    // What is wrong with a pipe that exists but cannot be streamed, in words that say so: "the radio's Windows driver setting" is the setting the user can
    // change (Zadig / the driver chosen for the radio). `err` is the Windows error of a refused call, 0 when nothing was called yet.
    static std::string notStreamableText(UCHAR endpoint, const PipeFact& hit, DWORD err) {
        char head[240];
        char errText[40] = "";
        if (err != 0) { std::snprintf(errText, sizeof(errText), " (Windows error %lu)", static_cast<unsigned long>(err)); }
        if (hit.type == 1) {
            std::snprintf(head, sizeof(head),
                          "endpoint 0x%02X is isochronous: this radio's Windows driver setting offers only an isochronous stream, which FoxSDR cannot read%s; ",
                          static_cast<unsigned>(endpoint), errText);
        } else {
            const bool in = (endpoint & 0x80) != 0;
            std::snprintf(head, sizeof(head),
                          "endpoint 0x%02X is %s%s and cannot be read as a bulk or interrupt stream%s; ",
                          static_cast<unsigned>(endpoint), in ? "" : "an OUT endpoint, ", pipeTypeName(hit.type), errText);
        }
        return std::string(head);
    }

    static const char* pipeTypeName(int t) {
        switch (t) {
            case 0: return "control";
            case 1: return "isochronous";
            case 2: return "bulk";
            case 3: return "interrupt";
            default: return "unknown-type";
        }
    }

    WINUSB_INTERFACE_HANDLE handleOf(int iface) const {
        if (iface == 0) { return winusb_; }
        const std::size_t i = static_cast<std::size_t>(iface - 1);
        return i < assoc_.size() ? assoc_[i] : nullptr;
    }

    // The handles of the interfaces after the first. Asked once; a device with
    // a single interface answers "no more items" at once.
    void probeHandles() {
        if (assocProbed_) { return; }
        assocProbed_ = true;
        if (api_->getAssociatedInterface == nullptr) { return; }
        for (UCHAR i = 0; i < 8; ++i) {
            WINUSB_INTERFACE_HANDLE h = nullptr;
            if (api_->getAssociatedInterface(winusb_, i, &h) == FALSE || h == nullptr) { break; }
            assoc_.push_back(h);
        }
    }

    // Every endpoint of every alternate setting of every interface WinUSB will
    // describe. Descriptor queries are answered from WinUSB's own copy of the
    // configuration: nothing goes on the bus. Empty when the table cannot look.
    std::vector<PipeFact> walkLayout() {
        std::vector<PipeFact> out;
        if (winusb_ == nullptr || api_->queryInterfaceSettings == nullptr ||
            api_->queryPipe == nullptr) {
            return out;
        }
        probeHandles();
        for (int iface = 0; iface <= static_cast<int>(assoc_.size()); ++iface) {
            const WINUSB_INTERFACE_HANDLE h = handleOf(iface);
            UCHAR cur = 0;
            const bool haveCur = api_->getCurrentAlternateSetting != nullptr &&
                                 api_->getCurrentAlternateSetting(h, &cur) != FALSE;
            // `idx` is WinUSB's INDEX of a setting; the setting's own number is
            // the descriptor's bAlternateSetting, and that is what is compared
            // with the current setting, printed and passed to the setter.
            for (UCHAR idx = 0; idx < 16; ++idx) {
                USB_INTERFACE_DESCRIPTOR d{};
                if (api_->queryInterfaceSettings(h, idx, &d) == FALSE) { break; }
                const bool isCurrent =
                    haveCur ? (d.bAlternateSetting == cur) : (idx == 0);
                if (d.bNumEndpoints == 0) {
                    PipeFact f;
                    f.iface = iface;
                    f.interfaceNumber = d.bInterfaceNumber;
                    f.alt = d.bAlternateSetting;
                    f.current = isCurrent;
                    f.noEndpoints = true;
                    out.push_back(f);
                }
                for (UCHAR p = 0; p < d.bNumEndpoints; ++p) {
                    WINUSB_PIPE_INFORMATION pi{};
                    // WinUsb_QueryPipe's PipeIndex is a zero-based pipe index (Microsoft); its AlternateInterfaceNumber is documented only as "the alternate interface", and `idx` (an index, like WinUsb_QueryInterfaceSettings takes) is what is passed: UNVERIFIED whether WinUSB means an index or a bAlternateSetting here (review finding D).
                    if (api_->queryPipe(h, idx, p, &pi) == FALSE) { continue; }
                    PipeFact f;
                    f.iface = iface;
                    f.interfaceNumber = d.bInterfaceNumber;
                    f.alt = d.bAlternateSetting;
                    f.current = isCurrent;
                    f.id = pi.PipeId;
                    f.type = static_cast<int>(pi.PipeType);
                    f.maxPacket = pi.MaximumPacketSize;
                    out.push_back(f);
                }
            }
        }
        return out;
    }

    // "interface 0 alt 0 (current): 0x81 bulk packet 512; interface 0 alt 1: ...".
    // No serial number and nothing else that identifies a person.
    static std::string layoutText(const std::vector<PipeFact>& facts) {
        if (facts.empty()) { return "USB layout unavailable"; }
        std::string out;
        int lastIface = -1;
        int lastAlt = -1;
        for (const PipeFact& f : facts) {
            char buf[160];
            if (f.iface != lastIface || f.alt != lastAlt) {
                if (!out.empty()) { out += "; "; }
                std::snprintf(buf, sizeof(buf), "interface %u alt %u%s:",
                              static_cast<unsigned>(f.interfaceNumber),
                              static_cast<unsigned>(f.alt), f.current ? " (current)" : "");
                out += buf;
                lastIface = f.iface;
                lastAlt = f.alt;
            } else {
                out += ",";
            }
            if (f.noEndpoints) {
                out += " no endpoints";
                continue;
            }
            std::snprintf(buf, sizeof(buf), " 0x%02X %s packet %u", static_cast<unsigned>(f.id),
                          pipeTypeName(f.type), static_cast<unsigned>(f.maxPacket));
            out += buf;
        }
        return out;
    }

    bool trySetRawIo(WINUSB_INTERFACE_HANDLE h, UCHAR endpoint) {
        UCHAR raw = TRUE;
        return api_->setPipePolicy(h, endpoint, RAW_IO, sizeof(raw), &raw) != FALSE;
    }

    // WinUsb_SetPipePolicy(RAW_IO) was refused with `err`. Settle what to do
    // and either return true with streamHandle_ / rawIo_ / streamNote_ set, or
    // false with a lastError() that says what is wrong with the endpoint.
    bool recoverStreamPipe(UCHAR endpoint, DWORD err) {
        const std::vector<PipeFact> facts = walkLayout();
        const std::string layout = layoutText(facts);
        char head[200];
        const PipeFact* hit = chooseCandidate(facts, endpoint);
        if (!facts.empty()) {
            if (hit == nullptr) {
                std::snprintf(head, sizeof(head),
                              "endpoint 0x%02X does not exist on this radio (Windows error %lu); ",
                              static_cast<unsigned>(endpoint), static_cast<unsigned long>(err));
                setError(std::string(kLayoutErrorPrefix) + head + layout);
                return false;
            }
            if (!isStreamable(*hit, endpoint)) {
                setError(std::string(kLayoutErrorPrefix) + notStreamableText(endpoint, *hit, err) + layout);
                return false;
            }
            // The endpoint exists and is a bulk/interrupt IN pipe, but not
            // necessarily where the handle in use looks: move to its interface
            // (a pipe on a later interface needs that interface's own handle,
            // Microsoft's WinUsb_SetPipePolicy documentation) and select the
            // alternate setting that carries it.
            const WINUSB_INTERFACE_HANDLE h = handleOf(hit->iface);
            if (h != nullptr && (hit->iface != 0 || !hit->current)) {
                if (!hit->current) {
                    if (api_->setCurrentAlternateSetting == nullptr ||
                        api_->setCurrentAlternateSetting(h, hit->alt) == FALSE) {
                        const DWORD e2 = ::GetLastError();
                        if (isGoneCode(e2)) {
                            // The radio left the bus or failed outright: that is
                            // not a fact about its layout, and must keep the
                            // words (and the "unplug" advice) of a transfer fault.
                            setError(lastErrorText("WinUsb_SetCurrentAlternateSetting", e2));
                            return false;
                        }
                        std::snprintf(head, sizeof(head),
                                      "endpoint 0x%02X is only in alternate setting %u, which "
                                      "could not be selected (Windows error %lu); ",
                                      static_cast<unsigned>(endpoint),
                                      static_cast<unsigned>(hit->alt),
                                      static_cast<unsigned long>(e2));
                        setError(std::string(kLayoutErrorPrefix) + head + layout);
                        return false;
                    }
                }
                streamHandle_ = h;
                routedEndpoint_ = endpoint;
                if (trySetRawIo(h, endpoint)) {
                    // RAW_IO is ON: this is a move, not a fallback.
                    std::snprintf(head, sizeof(head),
                                  "pipe 0x%02X is in interface %u alt %u; selected it after the "
                                  "first pipe call failed (Windows error %lu); RAW_IO on: ",
                                  static_cast<unsigned>(endpoint),
                                  static_cast<unsigned>(hit->interfaceNumber),
                                  static_cast<unsigned>(hit->alt), static_cast<unsigned long>(err));
                    streamNote_ = std::string(kStreamNoteMoved) + head + layout;
                    return true;
                }
            }
        }
        // PLAIN OVERLAPPED READS. The pipe exists (or the table could not say),
        // RAW_IO is only an optimisation, and several queued reads work without
        // it. The buffers are whole multiples of the packet size either way.
        rawIo_ = false;
        if (hit != nullptr) {
            std::snprintf(head, sizeof(head),
                          "RAW_IO refused on pipe 0x%02X (Windows error %lu); plain reads: "
                          "interface %u alt %u %s packet %u; ",
                          static_cast<unsigned>(endpoint), static_cast<unsigned long>(err),
                          static_cast<unsigned>(hit->interfaceNumber),
                          static_cast<unsigned>(hit->alt), pipeTypeName(hit->type),
                          static_cast<unsigned>(hit->maxPacket));
        } else {
            std::snprintf(head, sizeof(head),
                          "RAW_IO refused on pipe 0x%02X (Windows error %lu); plain reads: ",
                          static_cast<unsigned>(endpoint), static_cast<unsigned long>(err));
        }
        streamNote_ = std::string(kStreamNoteFallback) + head + layout;
        return true;
    }

    bool queueIso(std::size_t index) {
        Request& req = *iso_->requests[index];
        std::memset(&req.overlapped, 0, sizeof(req.overlapped));
        ::ResetEvent(req.event);
        req.overlapped.hEvent = req.event;
        const std::size_t transferBytes = iso_->slotBytes * iso_->packets;
        if (api_->readIsochPipeAsap(iso_->handle, static_cast<ULONG>(index * transferBytes),
                                    static_cast<ULONG>(transferBytes), isoContinue_ ? TRUE : FALSE,
                                    static_cast<ULONG>(iso_->packets),
                                    iso_->descriptors[index].data(), &req.overlapped) != FALSE) {
            req.pending = true;
            isoContinue_ = true;
            return true;
        }
        const DWORD err = ::GetLastError();
        if (err == ERROR_IO_PENDING) {
            req.pending = true;
            isoContinue_ = true;
            return true;
        }
        req.pending = false;
        setError(lastErrorText("WinUsb_ReadIsochPipeAsap", err));
        return false;
    }

    bool queue(Request& req) {
        std::memset(&req.overlapped, 0, sizeof(req.overlapped));
        ::ResetEvent(req.event);
        req.overlapped.hEvent = req.event;
        req.queuedBy = thisThreadLife();
        ULONG moved = 0;
        if (api_->readPipe(streamHandle_, endpoint_, req.buffer.data(),
                              static_cast<ULONG>(req.buffer.size()), &moved,
                              &req.overlapped) != FALSE) {
            // Completed synchronously; the event is signalled either way, so
            // the read path needs no special case.
            req.pending = true;
            return true;
        }
        const DWORD err = ::GetLastError();
        if (err == ERROR_IO_PENDING) {
            req.pending = true;
            return true;
        }
        req.pending = false;
        setError(lastErrorText("queueing a bulk read", err));
        return false;
    }

    // `out` is the caller's bytes for an OUT transfer and `in` the caller's
    // buffer for an IN one; the other is null (both are when len is 0).
    int control(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                std::uint16_t index, const std::uint8_t* out, std::uint8_t* in, std::size_t len,
                unsigned timeoutMs) {
        if (winusb_ == nullptr) {
            setError("control transfer on a closed device");
            return -1;
        }
        if (poisoned_.load(std::memory_order_relaxed)) {
            setError(lastErrorText("a control transfer", ERROR_INVALID_HANDLE));
            return -1;
        }
        if (len > 0xFFFF) {
            setError("control transfer longer than a USB setup packet can describe");
            return -1;
        }
        // One control request per device, so two threads may not be in here
        // at once. The drivers serialise their own control calls anyway; this
        // is the belt to that braces.
        std::lock_guard<std::mutex> lk(controlMutex_);

        // THE KERNEL NEVER HOLDS THE CALLER'S MEMORY, OR THIS FRAME'S. The
        // transfer runs on a heap Request - its own OVERLAPPED, its own event,
        // its own copy of the data - because a transfer whose cancellation
        // does not land in time is still the kernel's when this function
        // returns, and a late completion then writes its status and bytes
        // into whatever that memory has become. With a stack OVERLAPPED and
        // the caller's `data` that was a dead stack frame and a buffer the
        // caller had long since reused; and with one event shared by every
        // transfer, the stale completion also woke the NEXT transfer early.
        // A request that has to be abandoned is handed to abandonRequest()
        // and the next transfer gets a fresh one, event and all.
        if (control_ == nullptr) {
            auto fresh = std::make_unique<Request>();
            fresh->event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (fresh->event == nullptr) {
                setError(lastErrorText("CreateEvent for a control transfer", ::GetLastError()));
                return -1;
            }
            control_ = std::move(fresh);
        }
        Request& req = *control_;
        req.buffer.resize(len);
        if (out != nullptr && len > 0) { std::memcpy(req.buffer.data(), out, len); }

        WINUSB_SETUP_PACKET setup{};
        setup.RequestType = requestType;
        setup.Request = request;
        setup.Value = value;
        setup.Index = index;
        setup.Length = static_cast<USHORT>(len);

        std::memset(&req.overlapped, 0, sizeof(req.overlapped));
        ::ResetEvent(req.event);
        req.overlapped.hEvent = req.event;
        ULONG moved = 0;
        if (api_->controlTransfer(winusb_, setup, len > 0 ? req.buffer.data() : nullptr,
                                  static_cast<ULONG>(len), &moved, &req.overlapped) != FALSE) {
            return finishControl(req, in, moved);
        }
        const DWORD err = ::GetLastError();
        if (err != ERROR_IO_PENDING) {
            setError(lastErrorText("a control transfer", err));
            return -1;
        }
        const DWORD waited = ::WaitForSingleObject(req.event, timeoutMs);
        if (waited != WAIT_OBJECT_0) {
            // Bounded, and then abandoned properly rather than left in
            // flight: cancel, and wait - bounded again - for the cancellation
            // itself, which on a healthy bus the I/O manager completes
            // promptly.
            api_->cancelIoEx(file_, &req.overlapped);
            if (::WaitForSingleObject(req.event, static_cast<DWORD>(kAbortDrainWait.count())) !=
                WAIT_OBJECT_0) {
                // THE CANCEL DID NOT LAND: the kernel still holds this request.
                // Leaked on purpose, exactly as endBulkStream() leaks a ring
                // that will not drain; the caller's buffer was never in it.
                abandonRequest(std::move(control_));
                setError("a control transfer did not answer within its timeout, and its "
                         "cancellation did not complete within the drain bound; its buffer is "
                         "deliberately leaked rather than freed under the device");
                return -1;
            }
            setError("a control transfer did not answer within its timeout");
            return -1;
        }
        if (api_->getOverlappedResult(winusb_, &req.overlapped, &moved, FALSE) == FALSE) {
            setError(lastErrorText("a control transfer", ::GetLastError()));
            return -1;
        }
        return finishControl(req, in, moved);
    }

    // The count the transfer really moved (never more than was asked for),
    // with an IN transfer's bytes copied out to the caller.
    static int finishControl(const Request& req, std::uint8_t* in, ULONG moved) {
        const std::size_t got = std::min<std::size_t>(moved, req.buffer.size());
        if (in != nullptr && got > 0) { std::memcpy(in, req.buffer.data(), got); }
        return static_cast<int>(got);
    }

    const WinUsbApi* api_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb_ = nullptr;
    std::string path_;
    std::string lastError_;

    // The interface handle the bulk ring reads through: winusb_ unless
    // recoverStreamPipe() found the endpoint on a later interface.
    WINUSB_INTERFACE_HANDLE streamHandle_ = nullptr;
    std::uint8_t routedEndpoint_ = 0;
    bool rawIo_ = true;
    std::string streamNote_;
    std::string streamAccount_;
    std::string abortAccount_;
    std::atomic<bool> poisoned_{false};
    std::vector<WINUSB_INTERFACE_HANDLE> assoc_;
    bool assocProbed_ = false;

    std::mutex controlMutex_;
    std::unique_ptr<Request> control_;  // created on first use; see control()

    std::uint8_t endpoint_ = 0;
    bool streaming_ = false;
    std::size_t head_ = 0;
    std::vector<std::unique_ptr<Request>> ring_;

    std::mutex bulkOutMutex_;
    std::unique_ptr<Request> bulkOut_;  // created on first use; see writeBulk()
    std::mutex bulkInMutex_;
    std::unique_ptr<Request> bulkIn_;  // created on first use; see readBulkOnce()

    std::unique_ptr<IsoRing> iso_;
    std::uint8_t isoEndpoint_ = 0;
    std::size_t isoHead_ = 0;
    bool isoContinue_ = false;
};

#endif  // _WIN32

}  // namespace

bool usbIdFromHardwareId(const std::string& hardwareId, UsbId& out) {
    const auto upper = [](char c) {
        return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
    };
    std::string s;
    s.reserve(hardwareId.size());
    for (char c : hardwareId) { s.push_back(upper(c)); }
    const auto hex4 = [&s](std::size_t at, std::uint16_t& v) {
        if (at + 4 > s.size()) { return false; }
        unsigned acc = 0;
        for (std::size_t i = at; i < at + 4; ++i) {
            const char c = s[i];
            unsigned d = 0;
            if (c >= '0' && c <= '9') {
                d = static_cast<unsigned>(c - '0');
            } else if (c >= 'A' && c <= 'F') {
                d = static_cast<unsigned>(c - 'A' + 10);
            } else {
                return false;
            }
            acc = acc * 16u + d;
        }
        v = static_cast<std::uint16_t>(acc);
        return true;
    };
    const std::size_t vidAt = s.find("VID_");
    if (vidAt == std::string::npos) { return false; }
    const std::size_t pidAt = s.find("PID_", vidAt + 4);
    if (pidAt == std::string::npos || pidAt != vidAt + 9 || s[vidAt + 8] != '&') { return false; }
    UsbId id{0, 0};
    if (!hex4(vidAt + 4, id.vid) || !hex4(pidAt + 4, id.pid)) { return false; }
    out = id;
    return true;
}

// THE CLASSIFICATION, and the two rules in it that a bench with one correctly
// bound dongle can never exercise.
//
//  1. A DEVICE IS BOUND IF ANY OF ITS DEVNODES IS. An RTL2832U is composite:
//     the USB device node runs usbccgp and the interface child MI_00 is what
//     Zadig binds to WinUSB. Asking the DEVICE node what service it runs
//     therefore answers "usbccgp" on a perfectly working dongle, and a rule
//     written that way would report every RTL-SDR on the machine as needing
//     Zadig - including the one currently streaming.
//  2. ONE ENTRY PER PHYSICAL DEVICE. The hardware-id fragment "VID_0BDA&PID_2838"
//     is a substring of the child's "VID_0BDA&PID_2838&MI_00" as well as the
//     parent's own id, so the walk sees the same dongle two or three times.
//     The device node is the one that carries the serial and the model name,
//     so it is the one reported.
//
// `path` is left empty on every entry - see the header: an unbound device has
// no interface to open, so there is nothing to put there.
std::vector<UsbDeviceInfo> unboundFrom(const std::vector<UsbNode>& nodes) {
    // Windows service names are case-insensitive and are reported with
    // whatever casing the INF used; "winusb", "WinUSB" and "WINUSB" are one
    // driver. ASCII-only on purpose - a service name is never anything else,
    // and locale-aware folding here would be a way to be wrong in Turkish.
    const auto sameService = [](const std::string& a, const char* b) {
        std::size_t i = 0;
        for (; i < a.size() && b[i] != '\0'; ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return i == a.size() && b[i] == '\0';
    };
    std::vector<std::string> bound;
    for (const UsbNode& n : nodes) {
        if (sameService(n.service, "WinUSB")) { bound.push_back(n.deviceId); }
    }
    std::vector<UsbDeviceInfo> out;
    std::vector<std::string> seen;
    for (const UsbNode& n : nodes) {
        if (!n.isDeviceNode) { continue; }
        if (std::find(bound.begin(), bound.end(), n.deviceId) != bound.end()) { continue; }
        if (std::find(seen.begin(), seen.end(), n.deviceId) != seen.end()) { continue; }
        seen.push_back(n.deviceId);
        UsbDeviceInfo entry;
        entry.vid = n.vid;
        entry.pid = n.pid;
        entry.serial = n.serial;
        entry.description = n.description;
        out.push_back(std::move(entry));
    }
    // Stable order for the same reason enumerateWinUsb sorts: the sentence
    // the Source section builds from this must not reshuffle between frames.
    std::sort(out.begin(), out.end(), [](const UsbDeviceInfo& a, const UsbDeviceInfo& b) {
        if (a.serial != b.serial) { return a.serial < b.serial; }
        return a.description < b.description;
    });
    return out;
}

#if defined(_WIN32)

namespace {

// WHICH WALK, for the bounded look (bounded_enumeration.hpp): the kind and the ids it asks for.
std::string enumerationKey(char kind, const std::vector<UsbId>& ids) {
    std::string key(1, kind);
    char buf[16];
    for (const UsbId& id : ids) {
        std::snprintf(buf, sizeof(buf), ":%04x%04x", static_cast<unsigned>(id.vid), static_cast<unsigned>(id.pid));
        key += buf;
    }
    return key;
}

std::vector<UsbDeviceInfo> enumerateWinUsbWalk(const std::vector<UsbId>& ids);
std::vector<UsbDeviceInfo> enumerateUnboundWalk(const std::vector<UsbId>& ids);

}  // namespace

// THE ENGINE'S CONTROL THREAD LOOKS THROUGH A BOUND (0.99.121; bounded_enumeration.hpp): any other thread walks as it always did.
std::vector<UsbDeviceInfo> enumerateWinUsb(const std::vector<UsbId>& ids) {
    if (const TestUsb t = testUsb(); t != TestUsb::Real) {   // test_usb_switch.hpp: no radio of this PC is looked at
        std::vector<UsbDeviceInfo> standIn;
        for (const UsbId& id : ids) {
            if (t == TestUsb::StandIn && id.vid == 0x0bda && id.pid == 0x2838) {
                standIn.push_back({id.vid, id.pid, "foxsdr-test-stand-in", "TESTSTANDIN", "RTL-SDR (test stand-in)", std::string()});
                break;
            }
        }
        return standIn;
    }
    return boundedEnumeration(enumerationKey('b', ids), [ids] { return enumerateWinUsbWalk(ids); });
}

std::vector<UsbDeviceInfo> enumerateUnbound(const std::vector<UsbId>& ids) {
    if (testUsb() != TestUsb::Real) { return std::vector<UsbDeviceInfo>(); }
    return boundedEnumeration(enumerationKey('u', ids), [ids] { return enumerateUnboundWalk(ids); });
}

namespace {

std::vector<UsbDeviceInfo> enumerateWinUsbWalk(const std::vector<UsbId>& ids) {
    noteUsbListing();   // the listing clock (usb_device.hpp): a diagnostic timestamp, nothing about what is listed
    std::vector<UsbDeviceInfo> out;
    if (ids.empty()) { return out; }

    std::vector<std::wstring> wanted;
    wanted.reserve(ids.size());
    for (const UsbId& id : ids) { wanted.push_back(hardwareIdFragment(id.vid, id.pid)); }

    // Every PRESENT devnode, of every class. The alternative - one walk per
    // interface GUID - cannot work here, because the GUID a Zadig-bound
    // device registers is generated per install and appears in no header.
    const HDEVINFO set = ::SetupDiGetClassDevsW(nullptr, nullptr, nullptr,
                                                DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) { return out; }

    SP_DEVINFO_DATA info{};
    info.cbSize = sizeof(info);
    for (DWORD i = 0; ::SetupDiEnumDeviceInfo(set, i, &info) != FALSE; ++i) {
        const std::wstring hw = deviceStringProperty(set, info, DEVPKEY_Device_HardwareIds);
        if (hw.empty()) { continue; }
        std::size_t matched = wanted.size();
        for (std::size_t k = 0; k < wanted.size(); ++k) {
            if (hw.find(wanted[k]) != std::wstring::npos) {
                matched = k;
                break;
            }
        }
        if (matched == wanted.size()) { continue; }

        // BOUND TO WINUSB, or it cannot be opened and must not be listed
        // (the header's rule: an unbound device is not an entry here).
        const std::wstring service = deviceStringProperty(set, info, DEVPKEY_Device_Service);
        if (::_wcsicmp(service.c_str(), L"WinUSB") != 0) { continue; }

        const std::wstring instanceId = instanceIdOf(info.DevInst);
        if (instanceId.empty()) { continue; }

        // The path, from whatever GUID this node actually registered.
        std::string path;
        for (const GUID& g : declaredInterfaceGuids(set, info)) {
            path = interfacePathFor(g, instanceId);
            if (!path.empty()) { break; }
        }
        if (path.empty()) { path = interfacePathFor(kWinUsbInterfaceGuid, instanceId); }
        if (path.empty()) { path = interfacePathFor(GUID_DEVINTERFACE_USB_DEVICE, instanceId); }
        if (path.empty()) { continue; }

        UsbDeviceInfo entry;
        entry.vid = ids[matched].vid;
        entry.pid = ids[matched].pid;
        entry.path = std::move(path);

        // Serial and description from the USB DEVICE node (see the header
        // comment): on a composite dongle this devnode is the MI_xx child,
        // whose id is a bus path and whose description is "Bulk-In,
        // Interface".
        const DEVINST devNode = usbDeviceNodeOf(info.DevInst);
        entry.serial = lastInstanceSegment(instanceIdOf(devNode));
        entry.location = usbLocationOf(devNode);
        entry.deviceId = narrow(instanceIdOf(devNode).c_str());
        if (devNode == info.DevInst) {
            entry.description =
                narrow(deviceStringProperty(set, info, DEVPKEY_Device_BusReportedDeviceDesc)
                           .c_str());
        } else {
            // A second, tiny SetupDi set for the parent - the properties of a
            // devnode we did not enumerate are not reachable through `info`.
            const std::wstring parentId = instanceIdOf(devNode);
            const HDEVINFO pset = ::SetupDiCreateDeviceInfoList(nullptr, nullptr);
            if (pset != INVALID_HANDLE_VALUE) {
                SP_DEVINFO_DATA pinfo{};
                pinfo.cbSize = sizeof(pinfo);
                if (::SetupDiOpenDeviceInfoW(pset, parentId.c_str(), nullptr, 0, &pinfo) != FALSE) {
                    entry.description = narrow(
                        deviceStringProperty(pset, pinfo, DEVPKEY_Device_BusReportedDeviceDesc)
                            .c_str());
                }
                ::SetupDiDestroyDeviceInfoList(pset);
            }
        }
        out.push_back(std::move(entry));
    }
    ::SetupDiDestroyDeviceInfoList(set);

    // Stable order, as the header promises, so "index=0" means the same
    // dongle from one run to the next.
    std::sort(out.begin(), out.end(),
              [](const UsbDeviceInfo& a, const UsbDeviceInfo& b) { return a.path < b.path; });
    return out;
}

std::vector<UsbDeviceInfo> enumerateUnboundWalk(const std::vector<UsbId>& ids) {
    noteUsbListing();
    // The same walk enumerateWinUsb does, gathered rather than filtered: every
    // devnode carrying one of these hardware ids, with what each one is bound
    // to, handed to unboundFrom() to decide. Nothing is opened (rule 1).
    std::vector<UsbNode> nodes;
    if (ids.empty()) { return std::vector<UsbDeviceInfo>(); }

    std::vector<std::wstring> wanted;
    wanted.reserve(ids.size());
    for (const UsbId& id : ids) { wanted.push_back(hardwareIdFragment(id.vid, id.pid)); }

    const HDEVINFO set = ::SetupDiGetClassDevsW(nullptr, nullptr, nullptr,
                                                DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) { return std::vector<UsbDeviceInfo>(); }

    SP_DEVINFO_DATA info{};
    info.cbSize = sizeof(info);
    for (DWORD i = 0; ::SetupDiEnumDeviceInfo(set, i, &info) != FALSE; ++i) {
        const std::wstring hw = deviceStringProperty(set, info, DEVPKEY_Device_HardwareIds);
        if (hw.empty()) { continue; }
        std::size_t matched = wanted.size();
        for (std::size_t k = 0; k < wanted.size(); ++k) {
            if (hw.find(wanted[k]) != std::wstring::npos) {
                matched = k;
                break;
            }
        }
        if (matched == wanted.size()) { continue; }

        const std::wstring instanceId = instanceIdOf(info.DevInst);
        if (instanceId.empty()) { continue; }
        const DEVINST devNode = usbDeviceNodeOf(info.DevInst);
        const std::wstring deviceId = instanceIdOf(devNode);
        if (deviceId.empty()) { continue; }

        UsbNode node;
        node.vid = ids[matched].vid;
        node.pid = ids[matched].pid;
        node.deviceId = narrow(deviceId.c_str());
        node.isDeviceNode = (devNode == info.DevInst);
        node.service = narrow(deviceStringProperty(set, info, DEVPKEY_Device_Service).c_str());
        if (node.isDeviceNode) {
            node.serial = lastInstanceSegment(instanceId);
            node.description = narrow(
                deviceStringProperty(set, info, DEVPKEY_Device_BusReportedDeviceDesc).c_str());
        }
        nodes.push_back(std::move(node));
    }
    ::SetupDiDestroyDeviceInfoList(set);
    return unboundFrom(nodes);
}

}  // namespace

bool presentUsbIds(std::vector<UsbId>& out) {
    noteUsbListing();
    out.clear();
    if (testUsb() != TestUsb::Real) { return true; }   // listed, and nothing there
    // Every PRESENT devnode the USB bus driver enumerated, of every class -
    // the same walk as above, narrowed to the "USB" enumerator, reading one
    // property each. Nothing is opened (rule 1).
    const HDEVINFO set =
        ::SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) { return false; }
    SP_DEVINFO_DATA info{};
    info.cbSize = sizeof(info);
    for (DWORD i = 0; ::SetupDiEnumDeviceInfo(set, i, &info) != FALSE; ++i) {
        const std::wstring hw = deviceStringProperty(set, info, DEVPKEY_Device_HardwareIds);
        UsbId id{0, 0};
        if (!usbIdFromHardwareId(narrow(hw.c_str()), id)) { continue; }
        bool seen = false;
        for (const UsbId& o : out) {
            if (o.vid == id.vid && o.pid == id.pid) { seen = true; }
        }
        if (!seen) { out.push_back(id); }
    }
    ::SetupDiDestroyDeviceInfoList(set);
    return true;
}

std::unique_ptr<UsbDevice> openWinUsb(const std::string& path, std::string& error) {
    error.clear();
    if (testUsb() != TestUsb::Real) {
        error = "test switch FOXSDR_TEST_USB: no USB radio is opened in this run";
        return nullptr;
    }
    const std::wstring wpath = widen(path);
    if (wpath.empty()) {
        error = "openWinUsb() needs a device interface path";
        return nullptr;
    }
    // EXCLUSIVE, deliberately - share mode 0, not the FILE_SHARE_READ |
    // FILE_SHARE_WRITE a libusb application uses. A radio is not a file: two
    // programs holding one dongle both program its registers and both pull
    // its bulk endpoint, and what each of them gets is the other's settings
    // and half of the other's samples. libusb's sharing is why "close the
    // other SDR program" is folklore advice; here the SECOND opener is told
    // in words that the radio is in use, which is a fact rather than a
    // symptom. FILE_FLAG_OVERLAPPED is not optional: WinUsb_Initialize
    // refuses a synchronous handle (measured: ERROR_INVALID_HANDLE).
    const HANDLE file = ::CreateFileW(wpath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION) {
            error = kInUseError;
        } else if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            error = "the radio is no longer present";
        } else {
            error = lastErrorText("opening the radio", err);
        }
        return nullptr;
    }
    WINUSB_INTERFACE_HANDLE winusb = nullptr;
    if (::WinUsb_Initialize(file, &winusb) == FALSE) {
        error = lastErrorText("WinUsb_Initialize (is the device bound to WinUSB?)",
                              ::GetLastError());
        ::CloseHandle(file);
        return nullptr;
    }
    noteOpenedPlace(lookUpUsbHostPlace(wpath));   // not waited for: the report row reads it if it has answered
    return std::make_unique<WinUsbDevice>(realWinUsbApi(), file, winusb, path);
}

// --- the test seam (usb/winusb_device.hpp) ----------------------------------

const WinUsbApi& realWinUsbApi() {
    static const WinUsbApi api = []() {
        WinUsbApi a = {
            &::WinUsb_ControlTransfer, &::WinUsb_ReadPipe,       &::WinUsb_GetOverlappedResult,
            &::WinUsb_AbortPipe,       &::WinUsb_ResetPipe,      &::WinUsb_SetPipePolicy,
            &::WinUsb_SetPowerPolicy,  &::WinUsb_Free,           &::CancelIoEx,
            &::CloseHandle,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr,
        };
        a.writePipe = &::WinUsb_WritePipe;
        a.queryInterfaceSettings = &::WinUsb_QueryInterfaceSettings;
        a.queryPipe = &::WinUsb_QueryPipe;
        a.getAssociatedInterface = &::WinUsb_GetAssociatedInterface;
        a.setCurrentAlternateSetting = &::WinUsb_SetCurrentAlternateSetting;
        a.getCurrentAlternateSetting = &::WinUsb_GetCurrentAlternateSetting;
        // Windows 8.1 and later only: looked up, not imported (see the table
        // in winusb_device.hpp). winusb.dll is already loaded - the static
        // imports above put it there.
        const HMODULE winusbDll = ::GetModuleHandleW(L"winusb.dll");
        if (winusbDll != nullptr) {
            a.queryPipeEx = reinterpret_cast<decltype(a.queryPipeEx)>(
                reinterpret_cast<void*>(::GetProcAddress(winusbDll, "WinUsb_QueryPipeEx")));
            a.registerIsochBuffer = reinterpret_cast<decltype(a.registerIsochBuffer)>(
                reinterpret_cast<void*>(::GetProcAddress(winusbDll, "WinUsb_RegisterIsochBuffer")));
            a.unregisterIsochBuffer = reinterpret_cast<decltype(a.unregisterIsochBuffer)>(
                reinterpret_cast<void*>(
                    ::GetProcAddress(winusbDll, "WinUsb_UnregisterIsochBuffer")));
            a.readIsochPipeAsap = reinterpret_cast<decltype(a.readIsochPipeAsap)>(
                reinterpret_cast<void*>(::GetProcAddress(winusbDll, "WinUsb_ReadIsochPipeAsap")));
        }
        return a;
    }();
    return api;
}

std::unique_ptr<UsbDevice> makeWinUsbDeviceForTest(const WinUsbApi& api, HANDLE file,
                                                   WINUSB_INTERFACE_HANDLE winusb,
                                                   std::string path) {
    return std::make_unique<WinUsbDevice>(api, file, winusb, std::move(path));
}

std::size_t liveUsbRequestsForTest() { return g_liveRequests.load(std::memory_order_relaxed); }

#elif defined(__linux__)  // !_WIN32 && __linux__

// Nothing here: src/usb/usbfs_device.cpp (compiled only on Linux - see its
// CMakeLists.txt guard) defines enumerateWinUsb(), enumerateUnbound() and
// openWinUsb() for this platform, straight onto usbfs. This file still
// supplies unboundFrom() above (portable, and exercised by
// tests/test_usb_winusb.cpp on every platform) and the real WinUSB
// implementation under _WIN32; it supplies nothing else here so that Linux
// gets exactly one definition of each function rather than two.

#else  // !_WIN32 && !__linux__

// The transport is WinUSB-or-usbfs by design (see usb_device.hpp and
// src/usb/usbfs_device.cpp): the native drivers exist because the
// alternative was somebody else's libusb. On a platform that is neither -
// macOS, *BSD - the tree still COMPILES, and says why, so the rest of the
// product builds and its tests run against the fake.
std::vector<UsbDeviceInfo> enumerateWinUsb(const std::vector<UsbId>&) {
    return std::vector<UsbDeviceInfo>();
}

std::vector<UsbDeviceInfo> enumerateUnbound(const std::vector<UsbId>&) {
    // Nothing is bound to WinUSB here, and nothing is unbound from it
    // either: the question does not arise. unboundFrom() above is still built
    // and still tested here, because the decision it makes is portable even
    // though the walk that feeds it is not.
    return std::vector<UsbDeviceInfo>();
}

std::unique_ptr<UsbDevice> openWinUsb(const std::string&, std::string& error) {
    error = "native USB radio support needs WinUSB (Windows) or usbfs (Linux) in this build";
    return nullptr;
}

bool presentUsbIds(std::vector<UsbId>& out) {
    // No listing on this platform: absence is unknown, not "nothing here".
    out.clear();
    return false;
}

#endif  // _WIN32 / __linux__ / other

}  // namespace cascade::usb
