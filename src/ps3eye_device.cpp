// PS3 Eye (OV534 + OV7720) user-mode driver over WinUSB. GPL-2.0-or-later, see ps3eye_device.h.
#include "ps3eye_device.h"

#include <cfgmgr32.h>
#include <objbase.h>
#include <initguid.h>
#include <usbiodef.h>

#include <algorithm>
#include <cstring>

#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "ole32.lib")

namespace ps3eye {

namespace {

// OV534 bridge registers used to reach the sensor over SCCB (I2C-like bus)
constexpr uint8_t kRegSensorAddr = 0xf1;
constexpr uint8_t kRegSubAddr = 0xf2;
constexpr uint8_t kRegWrite = 0xf3;
constexpr uint8_t kRegRead = 0xf4;
constexpr uint8_t kRegOperation = 0xf5;
constexpr uint8_t kRegStatus = 0xf6;
constexpr uint8_t kOpWrite3 = 0x37;
constexpr uint8_t kOpWrite2 = 0x33;
constexpr uint8_t kOpRead2 = 0xf9;

// UVC-style payload header flags
constexpr uint8_t kHdrFid = 0x01;
constexpr uint8_t kHdrEof = 0x02;
constexpr uint8_t kHdrPts = 0x04;
constexpr uint8_t kHdrErr = 0x40;

constexpr size_t kPayloadSize = 2048;  // bridge payload size (0x0200 * 4)
constexpr size_t kHeaderSize = 12;
constexpr ULONG kTransferSize = 64 * 1024;
constexpr int kNumTransfers = 8;

const uint8_t kBridgeInit[][2] = {
    {0xe7, 0x3a},
    {kRegSensorAddr, 0x42},  // OV772x sensor
    {0x92, 0x01}, {0x93, 0x18}, {0x94, 0x10}, {0x95, 0x10}, {0xe2, 0x00}, {0xe7, 0x3e},
    {0x96, 0x00}, {0x97, 0x20}, {0x97, 0x20}, {0x97, 0x20}, {0x97, 0x0a}, {0x97, 0x3f},
    {0x97, 0x4a}, {0x97, 0x20}, {0x97, 0x15}, {0x97, 0x0b},
    {0x8e, 0x40}, {0x1f, 0x81}, {0xc0, 0x50}, {0xc1, 0x3c}, {0xc2, 0x01}, {0xc3, 0x01},
    {0x50, 0x89}, {0x88, 0x08}, {0x8d, 0x00}, {0x8e, 0x00},
    {0x1c, 0x00},                          // video data start (V_FMT)
    {0x1d, 0x00},                          // RAW8
    {0x1d, 0x02}, {0x1d, 0x00},            // payload size 0x0200 * 4 = 2048
    {0x1d, 0x01}, {0x1d, 0x2c}, {0x1d, 0x00},  // frame size 0x012c00 * 4 = 307200
    {0x1c, 0x0a},                          // V_CNTL0
    {0x1d, 0x08},                          // UVC header on
    {0x1d, 0x0e},
    {0x34, 0x05}, {0xe3, 0x04}, {0x89, 0x00}, {0x76, 0x00}, {0xe7, 0x2e}, {0x31, 0xf9},
    {0x25, 0x42}, {0x21, 0xf0}, {0xe5, 0x04},
};

const uint8_t kSensorInit[][2] = {
    {0x12, 0x80},  // reset
    {0x3d, 0x00},
    {0x12, 0x01},  // processed Bayer RAW 8-bit
    {0x11, 0x01}, {0x14, 0x40}, {0x15, 0x00}, {0x63, 0xaa}, {0x64, 0x87}, {0x66, 0x00},
    {0x67, 0x02}, {0x17, 0x26}, {0x18, 0xa0}, {0x19, 0x07}, {0x1a, 0xf0}, {0x29, 0xa0},
    {0x2a, 0x00}, {0x2c, 0xf0}, {0x20, 0x10}, {0x4e, 0x0f}, {0x3e, 0xf3}, {0x0d, 0x41},
    {0x32, 0x00}, {0x13, 0xf0}, {0x22, 0x7f}, {0x23, 0x03}, {0x24, 0x40}, {0x25, 0x30},
    {0x26, 0xa1}, {0x2a, 0x00}, {0x2b, 0x00}, {0x13, 0xf7}, {0x0c, 0xc0},
    {0x11, 0x00}, {0x0d, 0x41},
    {0x8e, 0x00},  // de-noise threshold
};

const uint8_t kBridgeStartVga[][2] = {
    {0x1c, 0x00}, {0x1d, 0x00}, {0x1d, 0x02}, {0x1d, 0x00},
    {0x1d, 0x01}, {0x1d, 0x2c}, {0x1d, 0x00},  // 640*480
    {0xc0, 0x50}, {0xc1, 0x3c},
};
const uint8_t kSensorStartVga[][2] = {
    {0x12, 0x01}, {0x17, 0x26}, {0x18, 0xa0}, {0x19, 0x07},
    {0x1a, 0xf0}, {0x29, 0xa0}, {0x2c, 0xf0}, {0x65, 0x20},
};
const uint8_t kBridgeStartQvga[][2] = {
    {0x1c, 0x00}, {0x1d, 0x00}, {0x1d, 0x02}, {0x1d, 0x00},
    {0x1d, 0x00}, {0x1d, 0x4b}, {0x1d, 0x00},  // 320*240
    {0xc0, 0x28}, {0xc1, 0x1e},
};
const uint8_t kSensorStartQvga[][2] = {
    {0x12, 0x41}, {0x17, 0x3f}, {0x18, 0x50}, {0x19, 0x03},
    {0x1a, 0x78}, {0x29, 0x50}, {0x2c, 0x78}, {0x65, 0x2f},
};

struct Rate { uint16_t fps; uint8_t r11, r0d, re5; };
// Highest first. Above 75 fps (VGA) / 187 fps (QVGA) the image is partly corrupt, so those are left out.
const Rate kRatesVga[] = {
    {75, 0x01, 0x81, 0x02}, {60, 0x00, 0x41, 0x04}, {50, 0x01, 0x41, 0x02},
    {40, 0x02, 0xc1, 0x04}, {30, 0x04, 0x81, 0x02}, {25, 0x00, 0x01, 0x02},
    {20, 0x04, 0x41, 0x02}, {15, 0x09, 0x81, 0x02}, {10, 0x09, 0x41, 0x02},
    {8, 0x02, 0x01, 0x02},  {5, 0x04, 0x01, 0x02},  {3, 0x06, 0x01, 0x02},
    {2, 0x09, 0x01, 0x02},
};
const Rate kRatesQvga[] = {
    {187, 0x01, 0x81, 0x02}, {150, 0x00, 0x41, 0x04}, {137, 0x02, 0xc1, 0x02},
    {125, 0x01, 0x41, 0x02}, {100, 0x02, 0xc1, 0x04}, {90, 0x03, 0x81, 0x02},
    {75, 0x04, 0x81, 0x02},  {60, 0x04, 0xc1, 0x04},  {50, 0x04, 0x41, 0x02},
    {40, 0x06, 0x81, 0x03},  {37, 0x00, 0x01, 0x04},  {30, 0x04, 0x41, 0x04},
    {17, 0x18, 0xc1, 0x02},  {15, 0x18, 0x81, 0x02},  {12, 0x02, 0x01, 0x04},
    {10, 0x18, 0x41, 0x02},  {7, 0x04, 0x01, 0x04},   {5, 0x06, 0x01, 0x04},
    {3, 0x09, 0x01, 0x04},   {2, 0x18, 0x01, 0x02},
};

const Rate& PickRate(uint32_t width, uint32_t fps) {
    const Rate* table = width == 640 ? kRatesVga : kRatesQvga;
    size_t n = width == 640 ? std::size(kRatesVga) : std::size(kRatesQvga);
    for (size_t i = 0; i < n; i++)
        if (fps >= table[i].fps) return table[i];
    return table[n - 1];
}

std::vector<std::wstring> MultiSz(const wchar_t* p) {
    std::vector<std::wstring> out;
    while (p && *p) {
        out.emplace_back(p);
        p += wcslen(p) + 1;
    }
    return out;
}

std::vector<std::wstring> InterfacesFor(const GUID& guid, const wchar_t* instanceId) {
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, const_cast<GUID*>(&guid), const_cast<wchar_t*>(instanceId),
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len <= 1)
        return {};
    std::vector<wchar_t> buf(len);
    if (CM_Get_Device_Interface_ListW(const_cast<GUID*>(&guid), const_cast<wchar_t*>(instanceId), buf.data(), len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return {};
    return MultiSz(buf.data());
}

}  // namespace

bool Controls::operator==(const Controls& o) const {
    return autoGain == o.autoGain && autoWhiteBalance == o.autoWhiteBalance && gain == o.gain &&
           exposure == o.exposure && brightness == o.brightness && contrast == o.contrast && hue == o.hue &&
           sharpness == o.sharpness && redBalance == o.redBalance && greenBalance == o.greenBalance &&
           blueBalance == o.blueBalance && flipH == o.flipH && flipV == o.flipV;
}

uint32_t Device::SupportedFps(uint32_t width, uint32_t requested) { return PickRate(width, requested).fps; }

std::vector<std::wstring> Device::Enumerate() {
    std::vector<std::wstring> result;

    ULONG len = 0;
    if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT) !=
        CR_SUCCESS)
        return result;
    std::vector<wchar_t> ids(len);
    if (CM_Get_Device_ID_ListW(L"USB", ids.data(), len, CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT) !=
        CR_SUCCESS)
        return result;

    for (const auto& id : MultiSz(ids.data())) {
        // Either the whole device is on WinUSB, or (keeping the microphone array on Windows' audio
        // driver) only the video interface, MI_00, of the composite device is.
        if (_wcsnicmp(id.c_str(), L"USB\\VID_1415&PID_2000\\", 22) != 0 &&
            _wcsnicmp(id.c_str(), L"USB\\VID_1415&PID_2000&MI_00\\", 28) != 0)
            continue;

        // Only devnodes actually driven by WinUSB (not, say, the usbccgp parent of an interface binding).
        DEVINST inst;
        if (CM_Locate_DevNodeW(&inst, const_cast<wchar_t*>(id.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
            continue;
        wchar_t service[64] = {};
        ULONG serviceLen = sizeof(service);
        if (CM_Get_DevNode_Registry_PropertyW(inst, CM_DRP_SERVICE, nullptr, service, &serviceLen, 0) != CR_SUCCESS ||
            _wcsicmp(service, L"WinUSB") != 0)
            continue;

        // Zadig/libwdi gives every install a random interface GUID, so read it from the device's registry key.
        std::vector<GUID> guids;
        {
            HKEY key;
            if (CM_Open_DevNode_Key(inst, KEY_READ, 0, RegDisposition_OpenExisting, &key, CM_REGISTRY_HARDWARE) ==
                CR_SUCCESS) {
                for (const wchar_t* name : {L"DeviceInterfaceGUIDs", L"DeviceInterfaceGUID"}) {
                    wchar_t val[1024] = {};
                    DWORD size = sizeof(val) - sizeof(wchar_t) * 2, type = 0;
                    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(val), &size) != ERROR_SUCCESS)
                        continue;
                    for (const auto& s : MultiSz(val)) {
                        GUID g;
                        if (SUCCEEDED(CLSIDFromString(s.c_str(), &g))) guids.push_back(g);
                    }
                }
                RegCloseKey(key);
            }
        }
        guids.push_back(GUID_DEVINTERFACE_USB_DEVICE);

        for (const auto& g : guids) {
            auto paths = InterfacesFor(g, id.c_str());
            if (!paths.empty()) {
                result.push_back(paths[0]);
                break;
            }
        }
    }
    return result;
}

Device::~Device() { Close(); }

HRESULT Device::OpenFirst() {
    auto devices = Enumerate();
    if (devices.empty()) return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    return Open(devices[0]);
}

HRESULT Device::Open(const std::wstring& devicePath) {
    Close();
    file_ = CreateFileW(devicePath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());

    if (!WinUsb_Initialize(file_, &usb_)) {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        usb_ = nullptr;
        Close();
        return hr;
    }

    USB_INTERFACE_DESCRIPTOR ifd{};
    if (WinUsb_QueryInterfaceSettings(usb_, 0, &ifd)) {
        for (UCHAR i = 0; i < ifd.bNumEndpoints; i++) {
            WINUSB_PIPE_INFORMATION pipe{};
            if (WinUsb_QueryPipe(usb_, 0, i, &pipe) && pipe.PipeType == UsbdPipeTypeBulk &&
                USB_ENDPOINT_DIRECTION_IN(pipe.PipeId) && pipe.MaximumPacketSize != 0) {
                bulkIn_ = pipe.PipeId;
                break;
            }
        }
    }
    if (!bulkIn_) {
        Close();
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    }

    ULONG timeout = 500;
    WinUsb_SetPipePolicy(usb_, 0, PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout);
    UCHAR raw = TRUE;
    WinUsb_SetPipePolicy(usb_, bulkIn_, RAW_IO, sizeof(raw), &raw);
    return S_OK;
}

void Device::Close() {
    Stop();
    if (usb_) {
        WinUsb_Free(usb_);
        usb_ = nullptr;
    }
    if (file_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }
    bulkIn_ = 0;
}

// ---- register access -------------------------------------------------------------------------

bool Device::RegWrite(uint8_t reg, uint8_t val) {
    WINUSB_SETUP_PACKET sp{};
    sp.RequestType = 0x40;  // host-to-device, vendor, device
    sp.Request = 0x01;
    sp.Value = 0;
    sp.Index = reg;
    sp.Length = 1;
    UCHAR b = val;
    ULONG done = 0;
    return WinUsb_ControlTransfer(usb_, sp, &b, 1, &done, nullptr) != FALSE;
}

uint8_t Device::RegRead(uint8_t reg) {
    WINUSB_SETUP_PACKET sp{};
    sp.RequestType = 0xc0;  // device-to-host, vendor, device
    sp.Request = 0x01;
    sp.Value = 0;
    sp.Index = reg;
    sp.Length = 1;
    UCHAR b = 0;
    ULONG done = 0;
    WinUsb_ControlTransfer(usb_, sp, &b, 1, &done, nullptr);
    return b;
}

bool Device::SccbWaitStatus() {
    for (int i = 0; i < 5; i++) {
        switch (RegRead(kRegStatus)) {
            case 0x00: return true;
            case 0x04: return false;
            default: break;  // 0x03 = busy
        }
    }
    return false;
}

bool Device::SccbWrite(uint8_t reg, uint8_t val) {
    RegWrite(kRegSubAddr, reg);
    RegWrite(kRegWrite, val);
    RegWrite(kRegOperation, kOpWrite3);
    return SccbWaitStatus();
}

uint8_t Device::SccbRead(uint8_t reg) {
    RegWrite(kRegSubAddr, reg);
    RegWrite(kRegOperation, kOpWrite2);
    SccbWaitStatus();
    RegWrite(kRegOperation, kOpRead2);
    SccbWaitStatus();
    return RegRead(kRegRead);
}

void Device::RegWriteArray(const uint8_t (*data)[2], size_t n) {
    for (size_t i = 0; i < n; i++) RegWrite(data[i][0], data[i][1]);
}

void Device::SccbWriteArray(const uint8_t (*data)[2], size_t n) {
    for (size_t i = 0; i < n; i++) SccbWrite(data[i][0], data[i][1]);
}

void Device::SetLed(bool on) {
    RegWrite(0x21, RegRead(0x21) | 0x80);
    uint8_t v = RegRead(0x23);
    RegWrite(0x23, on ? (v | 0x80) : (v & ~0x80));
    if (!on) RegWrite(0x21, RegRead(0x21) & ~0x80);
}

void Device::SetFrameRate(uint32_t fps) {
    const Rate& r = PickRate(width_, fps);
    SccbWrite(0x11, r.r11);
    SccbWrite(0x0d, r.r0d);
    RegWrite(0xe5, r.re5);
    fps_ = r.fps;
}

void Device::ApplyControls(const Controls& c) {
    if (!usb_) return;
    controls_ = c;

    if (c.autoGain) {
        SccbWrite(0x13, 0xf7);  // AGC, AEC, AWB on
        SccbWrite(0x64, SccbRead(0x64) | 0x03);
    } else {
        SccbWrite(0x13, 0xf0);
        SccbWrite(0x64, SccbRead(0x64) & 0xfc);
        uint8_t g = c.gain & 0x0f;
        switch (c.gain & 0x30) {
            case 0x10: g |= 0x30; break;
            case 0x20: g |= 0x70; break;
            case 0x30: g |= 0xf0; break;
        }
        SccbWrite(0x00, g);
        SccbWrite(0x08, c.exposure >> 7);
        SccbWrite(0x10, static_cast<uint8_t>(c.exposure << 1));
    }

    SccbWrite(0x63, c.autoWhiteBalance ? 0xe0 : 0xaa);
    if (!c.autoWhiteBalance) {
        SccbWrite(0x43, c.redBalance);
        SccbWrite(0x42, c.blueBalance);
        SccbWrite(0x44, c.greenBalance);
    }
    SccbWrite(0x01, c.hue);
    SccbWrite(0x9b, c.brightness);
    SccbWrite(0x9c, c.contrast);
    SccbWrite(0x91, c.sharpness);
    SccbWrite(0x8e, c.sharpness);

    uint8_t v = SccbRead(0x0c) & ~0xc0;
    if (!c.flipH) v |= 0x40;
    if (!c.flipV) v |= 0x80;
    SccbWrite(0x0c, v);
}

HRESULT Device::InitSensor() {
    if (!RegWrite(0xe7, 0x3a)) return HRESULT_FROM_WIN32(GetLastError());  // reset bridge
    RegWrite(0xe0, 0x08);
    Sleep(100);

    RegWrite(kRegSensorAddr, 0x42);
    SccbWrite(0x12, 0x80);  // reset sensor
    Sleep(10);

    SccbRead(0x0a);
    uint16_t id = static_cast<uint16_t>(SccbRead(0x0a) << 8);
    SccbRead(0x0b);
    id |= SccbRead(0x0b);
    sensorId_ = id;

    RegWriteArray(kBridgeInit, std::size(kBridgeInit));
    SetLed(true);
    SccbWriteArray(kSensorInit, std::size(kSensorInit));
    RegWrite(0xe0, 0x09);
    SetLed(false);
    return S_OK;
}

// ---- streaming -------------------------------------------------------------------------------

HRESULT Device::Start(uint32_t width, uint32_t height, uint32_t fps, const Controls& controls, FrameCallback cb) {
    if (!usb_) return E_UNEXPECTED;
    Stop();

    if (width == 320 && height == 240) {
        width_ = 320;
        height_ = 240;
    } else if (width == 640 && height == 480) {
        width_ = 640;
        height_ = 480;
    } else {
        return E_INVALIDARG;
    }

    HRESULT hr = InitSensor();
    if (FAILED(hr)) return hr;

    if (width_ == 320) {
        RegWriteArray(kBridgeStartQvga, std::size(kBridgeStartQvga));
        SccbWriteArray(kSensorStartQvga, std::size(kSensorStartQvga));
    } else {
        RegWriteArray(kBridgeStartVga, std::size(kBridgeStartVga));
        SccbWriteArray(kSensorStartVga, std::size(kSensorStartVga));
    }
    SetFrameRate(fps);
    ApplyControls(controls);

    callback_ = std::move(cb);
    frame_.assign(static_cast<size_t>(width_) * height_, 0);
    fill_ = 0;
    inFrame_ = false;
    lastPts_ = 0;
    lastFid_ = 0;
    framesCompleted_ = 0;
    framesDiscarded_ = 0;
    failed_ = false;
    stopRequested_ = false;

    WinUsb_ResetPipe(usb_, bulkIn_);
    threadDone_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    streaming_ = true;
    thread_ = std::thread(&Device::StreamThread, this);

    SetLed(true);
    RegWrite(0xe0, 0x00);  // start stream
    return S_OK;
}

void Device::Stop() {
    if (!thread_.joinable()) return;

    stopRequested_ = true;
    // Abort until the thread has drained: a read submitted just after one abort is caught by the next.
    while (WaitForSingleObject(threadDone_, 20) == WAIT_TIMEOUT) WinUsb_AbortPipe(usb_, bulkIn_);
    thread_.join();
    CloseHandle(threadDone_);
    threadDone_ = nullptr;
    streaming_ = false;

    RegWrite(0xe0, 0x09);  // stop stream
    SetLed(false);
}

void Device::StreamThread() {
    SetThreadDescription(GetCurrentThread(), L"PS3 Eye USB");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    std::vector<uint8_t> buffers(static_cast<size_t>(kTransferSize) * kNumTransfers);
    OVERLAPPED ov[kNumTransfers] = {};
    bool pending[kNumTransfers] = {};
    for (auto& o : ov) o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    auto submit = [&](int i) {
        if (stopRequested_) return;
        ResetEvent(ov[i].hEvent);
        if (WinUsb_ReadPipe(usb_, bulkIn_, buffers.data() + static_cast<size_t>(i) * kTransferSize, kTransferSize,
                            nullptr, &ov[i]) ||
            GetLastError() == ERROR_IO_PENDING) {
            pending[i] = true;
        }
    };

    for (int i = 0; i < kNumTransfers; i++) submit(i);

    int consecutiveErrors = 0;
    for (int i = 0;; i = (i + 1) % kNumTransfers) {
        bool any = false;
        for (bool p : pending) any |= p;
        if (!any) break;
        if (!pending[i]) continue;

        ULONG got = 0;
        BOOL ok = WinUsb_GetOverlappedResult(usb_, &ov[i], &got, TRUE);
        pending[i] = false;
        if (ok) {
            consecutiveErrors = 0;
            if (!stopRequested_) ParseTransfer(buffers.data() + static_cast<size_t>(i) * kTransferSize, got);
        } else if (!stopRequested_) {
            // Unplugged or the pipe stalled. Retry a few times, then give up.
            if (++consecutiveErrors > kNumTransfers * 4) {
                failed_ = true;
                stopRequested_ = true;
            } else if (GetLastError() == ERROR_GEN_FAILURE) {
                WinUsb_ResetPipe(usb_, bulkIn_);
            }
        }
        submit(i);
    }

    for (auto& o : ov) CloseHandle(o.hEvent);
    SetEvent(threadDone_);
}

void Device::ParseTransfer(const uint8_t* data, size_t len) {
    while (len > 0) {
        size_t n = std::min(len, kPayloadSize);
        ParsePayload(data, n);
        data += n;
        len -= n;
    }
}

// Payloads carry a 12-byte UVC-style header. A frame starts when the PTS or FID changes and ends at
// a payload with EOF set, once exactly width*height bytes have arrived.
void Device::ParsePayload(const uint8_t* p, size_t len) {
    auto discard = [&] {
        if (inFrame_) framesDiscarded_++;
        inFrame_ = false;
        fill_ = 0;
    };

    if (len < kHeaderSize || p[0] != kHeaderSize || (p[1] & kHdrErr) || !(p[1] & kHdrPts)) {
        discard();
        return;
    }
    const uint32_t pts = p[2] | (p[3] << 8) | (p[4] << 16) | (static_cast<uint32_t>(p[5]) << 24);
    const uint8_t fid = p[1] & kHdrFid;
    const uint8_t* payload = p + kHeaderSize;
    const size_t n = len - kHeaderSize;

    if (pts != lastPts_ || fid != lastFid_) {
        if (inFrame_) framesDiscarded_++;  // previous frame never got its EOF
        lastPts_ = pts;
        lastFid_ = fid;
        inFrame_ = true;
        fill_ = 0;
    } else if (!inFrame_) {
        return;  // waiting for the start of a frame
    }

    if (fill_ + n > frame_.size()) {
        discard();
        return;
    }
    memcpy(frame_.data() + fill_, payload, n);
    fill_ += n;

    if (p[1] & kHdrEof) {
        lastPts_ = 0;
        if (fill_ == frame_.size()) {
            framesCompleted_++;
            if (callback_) callback_(frame_.data(), width_, height_);
            inFrame_ = false;
            fill_ = 0;
        } else {
            discard();
        }
    }
}

}  // namespace ps3eye
