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

// How the CPU presenter scales the picture into fitPicture()'s rectangle.
// Nearest: each window pixel copies one picture pixel. Cheap, and exact when
// the picture is drawn at its own size or larger. Drawn smaller, it skips
// whole picture columns and rows (1920 columns in 1793 skip one in about 14),
// and a 1-pixel stroke on a skipped column is gone: the upright of a '+' in a
// revealed password field vanished and the '+' read as '-'. Average: each
// window pixel averages the picture pixels it covers, so a thin stroke stays
// (fainter) at any size.
enum class PictureScale { Nearest, Average };

inline PictureScale pictureScale(const FitRect& r, int picW, int picH) {
    return (r.w < picW || r.h < picH) ? PictureScale::Average : PictureScale::Nearest;
}

inline const char* pictureScaleName(PictureScale s) {
    return s == PictureScale::Average ? "average" : "nearest";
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

// What the viewer does with a new button down or a wheel notch at window
// point (px, py) (#115 review r2, items 1 and 2). The host presses or
// scrolls at the last position the viewer sent it, so:
//  Drop: no picture coordinate there (a black bar, or the picture size is
//        not known yet). Nothing goes out; it would land at the last
//        position on the picture instead.
//  Move: on the picture, somewhere other than `lastSent` (the channel's
//        last noted position, 1 << 32 | nx << 16 | ny, 0 when none): the
//        move to (qx, qy) goes first.
//  Send: on the picture at `lastSent`: the event goes as it is.
// The up of a button already held is not gated: it always goes.
enum class PointerGate { Drop, Move, Send };

inline PointerGate pointerGate(int clientW, int clientH, uint32_t picW, uint32_t picH, int px, int py,
                               uint64_t lastSent, uint16_t& qx, uint16_t& qy) {
    if (!pointerToPicture(clientW, clientH, picW, picH, px, py, qx, qy)) return PointerGate::Drop;
    const uint64_t here = (uint64_t(1) << 32) | (uint64_t(qx) << 16) | uint64_t(qy);
    return here == lastSent ? PointerGate::Send : PointerGate::Move;
}

inline const char* pointerGateName(PointerGate g) {
    return g == PointerGate::Drop ? "drop" : g == PointerGate::Move ? "move" : "send";
}

}  // namespace jl
