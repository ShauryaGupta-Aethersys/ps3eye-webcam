// Bilinear demosaic of the PS3 Eye's GRBG Bayer output.
#pragma once
#include <cstdint>
#include <vector>

namespace ps3eye {

class BayerConverter {
public:
    // NV12, BT.601 limited range. uvPlane may be anywhere (pass yPlane + yPitch*height for a contiguous buffer).
    void ToNV12(const uint8_t* bayer, uint32_t width, uint32_t height, uint8_t* yPlane, int yPitch, uint8_t* uvPlane,
                int uvPitch);
    // 32-bit BGRA (alpha = 255), top-down.
    void ToBGRA(const uint8_t* bayer, uint32_t width, uint32_t height, uint8_t* dst, int pitch);

private:
    const uint8_t* Pad(const uint8_t* bayer, uint32_t width, uint32_t height);
    std::vector<uint8_t> padded_;
    uint32_t paddedStride_ = 0;
};

}  // namespace ps3eye
