// CPU (GDI) video path: which part of the decoder's NV12 output is the
// picture, and its conversion to the top-down BGRA bitmap the presenter
// stretches into the window. No Win32 here, so a console test can run it.
//
// The viewer starts its CPU decoder at the default or negotiated size
// (3712x2088 when the host sends 0x0). The Media Foundation decoder then
// reports the stream's real size with MF_E_TRANSFORM_STREAM_CHANGE, and the
// presenter must follow that output type: size, stride, storage height and
// display aperture (1080 rows shown out of a 1088-row surface).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace jl {

struct Nv12Layout {
    uint32_t width = 0;          // picture shown, in pixels
    uint32_t height = 0;
    uint32_t stride = 0;         // bytes per Y row; the UV rows use the same stride
    uint32_t storageHeight = 0;  // Y rows in the buffer before the UV plane

    bool operator==(const Nv12Layout& o) const {
        return width == o.width && height == o.height && stride == o.stride &&
               storageHeight == o.storageHeight;
    }
    bool operator!=(const Nv12Layout& o) const { return !(*this == o); }
};

// Bytes an NV12 buffer with this layout holds: the Y plane, then the
// half-height interleaved UV plane (rounded up for an odd storage height).
inline size_t nv12BufferBytes(const Nv12Layout& l) {
    return static_cast<size_t>(l.stride) *
           (static_cast<size_t>(l.storageHeight) + (static_cast<size_t>(l.storageHeight) + 1) / 2);
}

// True when converting this layout reads only inside nv12BufferBytes():
// every shown row exists, and the UV pair of the last (even) column fits in
// the stride.
inline bool nv12LayoutUsable(const Nv12Layout& l) {
    if (l.width == 0 || l.height == 0 || l.stride == 0) return false;
    if (l.height > l.storageHeight) return false;
    const uint64_t evenWidth = (static_cast<uint64_t>(l.width) + 1) & ~uint64_t{1};
    return evenWidth <= l.stride;
}

// The layout for one decoder output type.
//   frameW x frameH        MF_MT_FRAME_SIZE (the surface, e.g. 1728x1088)
//   stride                 MF_MT_DEFAULT_STRIDE, 0 when the type has none
//   apertureW x apertureH  MF_MT_MINIMUM_DISPLAY_APERTURE (or the geometric /
//                          pan-scan one), 0x0 when the type has none
//   hintW x hintH          picture size from the stream's SPS after cropping,
//                          0x0 when not known
// The aperture wins when it fits in the surface. Without one, an SPS size
// that trims only the alignment tail (under 16 pixels each way) is used.
// Otherwise the whole surface is shown.
inline Nv12Layout cpuNv12Layout(uint32_t frameW, uint32_t frameH, uint32_t stride,
                                uint32_t apertureW, uint32_t apertureH,
                                uint32_t hintW, uint32_t hintH) {
    Nv12Layout l;
    l.stride = stride ? stride : frameW;
    l.storageHeight = frameH;
    l.width = frameW;
    l.height = frameH;
    auto inside = [&](uint32_t w, uint32_t h) {
        return w > 0 && h > 0 && w <= frameW && h <= frameH;
    };
    if (inside(apertureW, apertureH)) {
        l.width = apertureW;
        l.height = apertureH;
    } else if (inside(hintW, hintH) && frameW - hintW < 16 && frameH - hintH < 16) {
        l.width = hintW;
        l.height = hintH;
    }
    return l;
}

// NV12 -> top-down BGRA (BT.709, limited range), sized to the layout.
class Nv12ToBgra {
public:
    // Returns true when the picture size changed: the old pixels are gone
    // and nothing should be drawn until the next convert().
    bool setLayout(const Nv12Layout& l) {
        const bool resized = l.width != layout_.width || l.height != layout_.height;
        layout_ = l;
        if (resized) {
            bgra_.assign(static_cast<size_t>(l.width) * l.height * 4, 0);
            converted_ = false;
        }
        return resized;
    }

    const Nv12Layout& layout() const { return layout_; }
    uint32_t width() const { return layout_.width; }
    uint32_t height() const { return layout_.height; }
    bool hasPicture() const { return converted_; }
    const std::vector<uint8_t>& bgra() const { return bgra_; }

    // len: the valid bytes at nv12. Returns false and writes nothing when the
    // layout is not usable or the buffer is smaller than the layout needs.
    bool convert(const uint8_t* nv12, size_t len) {
        if (!nv12 || !nv12LayoutUsable(layout_) || len < nv12BufferBytes(layout_)) return false;
        const uint32_t w = layout_.width;
        const uint32_t h = layout_.height;
        const size_t stride = layout_.stride;
        const uint8_t* uvPlane = nv12 + stride * layout_.storageHeight;
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* yRow = nv12 + static_cast<size_t>(y) * stride;
            const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * stride;
            uint8_t* out = bgra_.data() + static_cast<size_t>(y) * w * 4;
            for (uint32_t x = 0; x < w; x += 2) {
                const int u = uvRow[x];
                const int v = uvRow[x + 1];
                writePixel(out + static_cast<size_t>(x) * 4, yRow[x], u, v);
                if (x + 1 < w) writePixel(out + static_cast<size_t>(x + 1) * 4, yRow[x + 1], u, v);
            }
        }
        converted_ = true;
        return true;
    }

private:
    static uint8_t clamp8(int v) {
        return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    }

    static void writePixel(uint8_t* dst, int y, int u, int v) {
        int c = y - 16;
        if (c < 0) c = 0;
        const int d = u - 128;
        const int e = v - 128;
        const int r = (298 * c + 459 * e + 128) >> 8;
        const int g = (298 * c - 55 * d - 136 * e + 128) >> 8;
        const int b = (298 * c + 541 * d + 128) >> 8;
        dst[0] = clamp8(b);
        dst[1] = clamp8(g);
        dst[2] = clamp8(r);
        dst[3] = 255;
    }

    Nv12Layout layout_;
    std::vector<uint8_t> bgra_;
    bool converted_ = false;
};

}  // namespace jl
