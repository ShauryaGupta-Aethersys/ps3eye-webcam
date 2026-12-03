#include "convert.h"

#include <cstring>

namespace ps3eye {

namespace {

struct Rgb { int r, g, b; };

inline uint8_t Clamp(int v) { return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v)); }
inline uint8_t Y601(const Rgb& c) { return Clamp(((66 * c.r + 129 * c.g + 25 * c.b + 128) >> 8) + 16); }

// Walks the image in 2x2 blocks. Sensor layout (GRBG):
//   G R G R
//   B G B G
// `p` points at the block's top-left G inside a buffer padded by one mirrored pixel on every side.
template <typename Sink>
void Demosaic(const uint8_t* padded, uint32_t stride, uint32_t width, uint32_t height, Sink&& sink) {
    const int s = static_cast<int>(stride);
    for (uint32_t y = 0; y < height; y += 2) {
        const uint8_t* p = padded + (y + 1) * stride + 1;
        for (uint32_t x = 0; x < width; x += 2, p += 2) {
            auto P = [&](int dx, int dy) { return static_cast<int>(p[dy * s + dx]); };
            Rgb g0{(P(-1, 0) + P(1, 0) + 1) >> 1, P(0, 0), (P(0, -1) + P(0, 1) + 1) >> 1};
            Rgb r{P(1, 0), (P(0, 0) + P(2, 0) + P(1, -1) + P(1, 1) + 2) >> 2,
                  (P(0, -1) + P(2, -1) + P(0, 1) + P(2, 1) + 2) >> 2};
            Rgb b{(P(-1, 0) + P(1, 0) + P(-1, 2) + P(1, 2) + 2) >> 2,
                  (P(-1, 1) + P(1, 1) + P(0, 0) + P(0, 2) + 2) >> 2, P(0, 1)};
            Rgb g1{(P(1, 0) + P(1, 2) + 1) >> 1, P(1, 1), (P(0, 1) + P(2, 1) + 1) >> 1};
            sink(x, y, g0, r, b, g1);
        }
    }
}

}  // namespace

const uint8_t* BayerConverter::Pad(const uint8_t* bayer, uint32_t width, uint32_t height) {
    // Mirror about the edge pixel (-1 -> 1, w -> w-2) so the Bayer phase is preserved.
    paddedStride_ = width + 2;
    padded_.resize(static_cast<size_t>(paddedStride_) * (height + 2));
    for (uint32_t y = 0; y < height; y++) {
        uint8_t* row = padded_.data() + (y + 1) * paddedStride_;
        const uint8_t* src = bayer + static_cast<size_t>(y) * width;
        memcpy(row + 1, src, width);
        row[0] = src[1];
        row[width + 1] = src[width - 2];
    }
    memcpy(padded_.data(), padded_.data() + 2 * paddedStride_, paddedStride_);
    memcpy(padded_.data() + (height + 1) * paddedStride_, padded_.data() + (height - 1) * paddedStride_, paddedStride_);
    return padded_.data();
}

void BayerConverter::ToNV12(const uint8_t* bayer, uint32_t width, uint32_t height, uint8_t* yPlane, int yPitch,
                            uint8_t* uvPlane, int uvPitch) {
    const uint8_t* padded = Pad(bayer, width, height);
    Demosaic(padded, paddedStride_, width, height,
             [&](uint32_t x, uint32_t y, const Rgb& g0, const Rgb& r, const Rgb& b, const Rgb& g1) {
                 uint8_t* y0 = yPlane + static_cast<ptrdiff_t>(y) * yPitch + x;
                 uint8_t* y1 = y0 + yPitch;
                 y0[0] = Y601(g0);
                 y0[1] = Y601(r);
                 y1[0] = Y601(b);
                 y1[1] = Y601(g1);
                 const int R = g0.r + r.r + b.r + g1.r, G = g0.g + r.g + b.g + g1.g, B = g0.b + r.b + b.b + g1.b;
                 uint8_t* uv = uvPlane + static_cast<ptrdiff_t>(y / 2) * uvPitch + x;
                 uv[0] = Clamp(((-38 * R - 74 * G + 112 * B + 512) >> 10) + 128);
                 uv[1] = Clamp(((112 * R - 94 * G - 18 * B + 512) >> 10) + 128);
             });
}

void BayerConverter::ToBGRA(const uint8_t* bayer, uint32_t width, uint32_t height, uint8_t* dst, int pitch) {
    const uint8_t* padded = Pad(bayer, width, height);
    Demosaic(padded, paddedStride_, width, height,
             [&](uint32_t x, uint32_t y, const Rgb& g0, const Rgb& r, const Rgb& b, const Rgb& g1) {
                 auto put = [&](uint32_t px, uint32_t py, const Rgb& c) {
                     uint8_t* d = dst + static_cast<ptrdiff_t>(py) * pitch + px * 4;
                     d[0] = static_cast<uint8_t>(c.b);
                     d[1] = static_cast<uint8_t>(c.g);
                     d[2] = static_cast<uint8_t>(c.r);
                     d[3] = 255;
                 };
                 put(x, y, g0);
                 put(x + 1, y, r);
                 put(x, y + 1, b);
                 put(x + 1, y + 1, g1);
             });
}

}  // namespace ps3eye
