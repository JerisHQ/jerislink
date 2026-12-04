// Windows viewer: where the remote picture sits in the window, and where a
// pointer on it lands. The CPU presenter draws the picture in fitPicture()'s
// rectangle and the pointer (MRM1, sendAbsolutePointer) maps through the same
// rectangle, so a click lands on the remote pixel drawn under it. No Win32
// here: the viewer's and the host's tests run it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace jl {

struct FitRect {
    int x = 0, y = 0, w = 0, h = 0;
};

// A picW x picH picture in a clientW x clientH window: the aspect ratio
// kept, centred, black bars on the other two sides. Sizes under 1 count as 1.
inline FitRect fitPicture(int clientW, int clientH, int picW, int picH) {
    const int cw = std::max(1, clientW), ch = std::max(1, clientH);
    const double srcAspect = static_cast<double>(std::max(1, picW)) / std::max(1, picH);
    FitRect r{0, 0, cw, ch};
    if (static_cast<double>(cw) / ch > srcAspect) {
        r.w = std::max(1, static_cast<int>(ch * srcAspect));
        r.x = (cw - r.w) / 2;
    } else {
        r.h = std::max(1, static_cast<int>(cw / srcAspect));
        r.y = (ch - r.h) / 2;
    }
    return r;
}

// A pointer at (px, py) in the window -> MRM1 0..65535 of the picture (0 the
// first pixel, 65535 the last). False when it is outside the picture or the
// picture size is not known yet (0).
inline bool pointerToPicture(int clientW, int clientH, uint32_t picW, uint32_t picH, int px, int py, uint16_t& qx,
                             uint16_t& qy) {
    if (picW == 0 || picH == 0) return false;
    const FitRect r = fitPicture(clientW, clientH, static_cast<int>(picW), static_cast<int>(picH));
    if (px < r.x || py < r.y || px >= r.x + r.w || py >= r.y + r.h) return false;
    const double nx = static_cast<double>(px - r.x) / std::max(1, r.w - 1);
    const double ny = static_cast<double>(py - r.y) / std::max(1, r.h - 1);
    qx = static_cast<uint16_t>(std::clamp<long>(std::lround(nx * 65535.0), 0, 65535));
    qy = static_cast<uint16_t>(std::clamp<long>(std::lround(ny * 65535.0), 0, 65535));
    return true;
}

}  // namespace jl
