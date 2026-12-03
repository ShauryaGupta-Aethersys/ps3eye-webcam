// PS3 Eye (OV534 bridge + OV7720 sensor) user-mode driver over WinUSB.
//
// Protocol and register tables follow the Linux gspca ov534 driver
// (GPL-2.0-or-later, USB protocol reverse engineered by Jim Paris et al.),
// so this file is distributed under GPL-2.0-or-later as well.
#pragma once

#include <windows.h>
#include <winusb.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace ps3eye {

struct Controls {
    bool autoGain = true;          // AGC + AEC
    bool autoWhiteBalance = true;
    uint8_t gain = 20;             // 0..63, used when autoGain is off
    uint8_t exposure = 120;        // 0..255, used when autoGain is off
    uint8_t brightness = 20;
    uint8_t contrast = 37;
    uint8_t hue = 143;
    uint8_t sharpness = 0;
    uint8_t redBalance = 128;      // used when autoWhiteBalance is off
    uint8_t greenBalance = 128;
    uint8_t blueBalance = 128;
    bool flipH = false;
    bool flipV = false;

    bool operator==(const Controls& o) const;
    bool operator!=(const Controls& o) const { return !(*this == o); }
};

// Called on the USB thread with one complete raw GRBG Bayer frame (width*height bytes).
using FrameCallback = std::function<void(const uint8_t* bayer, uint32_t width, uint32_t height)>;

class Device {
public:
    static constexpr uint16_t kVendorId = 0x1415;
    static constexpr uint16_t kProductId = 0x2000;

    // Device interface paths of every attached PS3 Eye bound to WinUSB.
    static std::vector<std::wstring> Enumerate();

    Device() = default;
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    HRESULT Open(const std::wstring& devicePath);
    HRESULT OpenFirst();
    void Close();
    bool IsOpen() const { return usb_ != nullptr; }

    // width x height must be 640x480 or 320x240. fps is rounded down to a supported rate.
    HRESULT Start(uint32_t width, uint32_t height, uint32_t fps, const Controls& controls, FrameCallback cb);
    void Stop();
    bool IsStreaming() const { return streaming_; }
    bool HasFailed() const { return failed_; }

    // Safe to call while streaming (from any one thread at a time).
    void ApplyControls(const Controls& c);

    uint16_t SensorId() const { return sensorId_; }
    uint32_t Fps() const { return fps_; }
    uint64_t FramesCompleted() const { return framesCompleted_; }
    uint64_t FramesDiscarded() const { return framesDiscarded_; }

    static uint32_t SupportedFps(uint32_t width, uint32_t requested);

private:
    bool RegWrite(uint8_t reg, uint8_t val);
    uint8_t RegRead(uint8_t reg);
    bool SccbWaitStatus();
    bool SccbWrite(uint8_t reg, uint8_t val);
    uint8_t SccbRead(uint8_t reg);
    void RegWriteArray(const uint8_t (*data)[2], size_t n);
    void SccbWriteArray(const uint8_t (*data)[2], size_t n);
    void SetLed(bool on);
    void SetFrameRate(uint32_t fps);
    HRESULT InitSensor();

    void StreamThread();
    void ParseTransfer(const uint8_t* data, size_t len);
    void ParsePayload(const uint8_t* p, size_t len);

    HANDLE file_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE usb_ = nullptr;
    UCHAR bulkIn_ = 0;
    uint16_t sensorId_ = 0;

    uint32_t width_ = 640, height_ = 480, fps_ = 30;
    Controls controls_;
    FrameCallback callback_;

    std::thread thread_;
    HANDLE threadDone_ = nullptr;
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> streaming_{false};
    std::atomic<bool> failed_{false};

    // frame assembly (USB thread only)
    std::vector<uint8_t> frame_;
    size_t fill_ = 0;
    bool inFrame_ = false;
    uint32_t lastPts_ = 0;
    uint8_t lastFid_ = 0;
    std::atomic<uint64_t> framesCompleted_{0};
    std::atomic<uint64_t> framesDiscarded_{0};
};

} // namespace ps3eye
