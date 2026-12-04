// JerisLink Windows host: DDA on a rotated output (#99).
//
// DXGI Desktop Duplication hands back the output's scan-out image, which on
// a rotated output (display settings "Portrait", a tablet turned) is not the
// picture on the desktop: DXGI_OUTDUPL_DESC.Rotation says how it turns.
// ScreenCapture reads that rotation on every open() and turns each frame to
// the desktop's orientation on the CPU while it reads the frame back, so the
// encoder, the viewer and the pointer mapping see the desktop as it is.
// Nothing is set by hand: a rotation change mid-session is a mode change,
// which loses the duplication (DXGI_ERROR_ACCESS_LOST); capture opens again,
// reads the rotation again, and the session loop follows the new size
// (StreamFollow: a new encoder and IDR, the pointer on the new rectangle).
// The viewer keeps its session.
//
// Rotation as DXGI means it (the DesktopDuplication sample's SetDirtyVert,
// and WebRTC's DxgiOutputDuplicator): ROTATE90 shows the scan-out image
// turned 90 degrees clockwise, ROTATE270 turned 90 degrees anticlockwise.
// No Windows headers here, so the tests run anywhere.
#pragma once

#include "host_protocol.hpp"  // DesktopRect

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace jlh {

enum class Rotation { R0, R90, R180, R270 };

inline int rotationDegrees(Rotation r) {
    switch (r) {
    case Rotation::R0: return 0;
    case Rotation::R90: return 90;
    case Rotation::R180: return 180;
    case Rotation::R270: return 270;
    }
    return 0;
}

// DXGI_MODE_ROTATION: 0 UNSPECIFIED, 1 IDENTITY, 2 ROTATE90, 3 ROTATE180,
// 4 ROTATE270. The duplication's own (DXGI_OUTDUPL_DESC.Rotation) wins; the
// output's (DXGI_OUTPUT_DESC.Rotation) only when that one is unspecified.
// False for a value DXGI does not define.
inline bool rotationFromDxgi(int duplication, int output, Rotation& r) {
    const int v = duplication != 0 ? duplication : output;
    switch (v) {
    case 0:
    case 1: r = Rotation::R0; return true;
    case 2: r = Rotation::R90; return true;
    case 3: r = Rotation::R180; return true;
    case 4: r = Rotation::R270; return true;
    }
    return false;
}

inline bool swapsAxes(Rotation r) { return r == Rotation::R90 || r == Rotation::R270; }

// The size of the scan-out image srcW x srcH once turned to the desktop.
inline void rotatedSize(Rotation r, int srcW, int srcH, int& outW, int& outH) {
    outW = swapsAxes(r) ? srcH : srcW;
    outH = swapsAxes(r) ? srcW : srcH;
}

// A pixel of the scan-out image (as AcquireNextFrame hands it back, srcW x
// srcH) -> the same pixel in the turned picture, i.e. on the desktop
// relative to the output's top-left. Where a DDA pointer position or dirty
// rectangle lands.
inline void sourceToDesktop(Rotation r, int srcW, int srcH, int sx, int sy, int& dx, int& dy) {
    switch (r) {
    case Rotation::R0: dx = sx; dy = sy; return;
    case Rotation::R90: dx = srcH - 1 - sy; dy = sx; return;
    case Rotation::R180: dx = srcW - 1 - sx; dy = srcH - 1 - sy; return;
    case Rotation::R270: dx = sy; dy = srcW - 1 - sx; return;
    }
}

// The other way: a picture (desktop) pixel -> the scan-out pixel it comes
// from.
inline void desktopToSource(Rotation r, int srcW, int srcH, int dx, int dy, int& sx, int& sy) {
    switch (r) {
    case Rotation::R0: sx = dx; sy = dy; return;
    case Rotation::R90: sx = dy; sy = srcH - 1 - dx; return;
    case Rotation::R180: sx = srcW - 1 - dx; sy = srcH - 1 - dy; return;
    case Rotation::R270: sx = srcW - 1 - dy; sy = dx; return;
    }
}

// Turns a BGRA scan-out image (srcW x srcH, srcStride bytes a row) into dst,
// rotatedSize() big, dstStride bytes a row. 90 and 270 go in 32 x 32 pixel
// tiles so the reads and the writes both stay in cache.
inline void rotateBgra(Rotation r, const uint8_t* src, int srcW, int srcH, size_t srcStride, uint8_t* dst,
                       size_t dstStride) {
    if (srcW <= 0 || srcH <= 0) return;
    if (r == Rotation::R0) {
        for (int y = 0; y < srcH; ++y)
            std::memcpy(dst + dstStride * size_t(y), src + srcStride * size_t(y), size_t(srcW) * 4);
        return;
    }
    if (r == Rotation::R180) {
        for (int y = 0; y < srcH; ++y) {
            const uint8_t* s = src + srcStride * size_t(srcH - 1 - y);
            uint8_t* d = dst + dstStride * size_t(y);
            for (int x = 0; x < srcW; ++x) std::memcpy(d + size_t(x) * 4, s + size_t(srcW - 1 - x) * 4, 4);
        }
        return;
    }
    int outW = 0, outH = 0;
    rotatedSize(r, srcW, srcH, outW, outH);
    // Picture pixel (dx, dy) comes from scan-out pixel (dy, srcH-1-dx) at 90
    // and (srcW-1-dy, dx) at 270 (desktopToSource): along a picture row the
    // source goes one row up (90) or down (270), at a fixed column. Each
    // source address is made from its own row (review of #100): a pointer
    // stepped on after the last pixel of a row would point before the
    // buffer (90) or past its end (270), which C++ leaves undefined.
    const bool r90 = r == Rotation::R90;
    constexpr int kTile = 32;
    for (int ty = 0; ty < outH; ty += kTile) {
        const int yEnd = ty + kTile < outH ? ty + kTile : outH;
        for (int tx = 0; tx < outW; tx += kTile) {
            const int xEnd = tx + kTile < outW ? tx + kTile : outW;
            for (int dy = ty; dy < yEnd; ++dy) {
                uint8_t* d = dst + dstStride * size_t(dy) + size_t(tx) * 4;
                const int sx = r90 ? dy : srcW - 1 - dy;
                const uint8_t* column = src + size_t(sx) * 4;
                for (int dx = tx; dx < xEnd; ++dx, d += 4) {
                    const int sy = r90 ? srcH - 1 - dx : dx;
                    std::memcpy(d, column + srcStride * size_t(sy), 4);
                }
            }
        }
    }
}

// What ScreenCapture knows of the duplicated output: its rotation, read on
// every open(), the scan-out size AcquireNextFrame hands back, and the
// turned picture it gives out. One per open().
class DdaGeometry {
public:
    enum class Frame {
        Same,         // the frame has the size capture holds
        Resized,      // the first frame of this open() differs from the mode: remake the staging copy
        ModeChanged,  // a later frame changed size: the mode changed, open again (rotation read again)
    };

    // modeW x modeH: DXGI_OUTDUPL_DESC.ModeDesc, the scan-out size as far as
    // the open goes; the first frame's texture has the last word.
    // desktop: DXGI_OUTPUT_DESC.DesktopCoordinates, already turned.
    void open(Rotation r, int modeW, int modeH, const DesktopRect& desktop) {
        rotation_ = r;
        srcW_ = modeW;
        srcH_ = modeH;
        left_ = desktop.left;
        top_ = desktop.top;
        outW_ = desktop.width;
        outH_ = desktop.height;
        framed_ = false;
    }

    // Each frame's texture size.
    Frame frame(int texW, int texH) {
        Frame f = Frame::Same;
        if (texW != srcW_ || texH != srcH_) {
            if (framed_) return Frame::ModeChanged;  // capture is lost: nothing here moves
            f = Frame::Resized;
            srcW_ = texW;
            srcH_ = texH;
        }
        if (!framed_) rotatedSize(rotation_, srcW_, srcH_, outW_, outH_);
        framed_ = true;
        return f;
    }

    Rotation rotation() const { return rotation_; }
    int sourceWidth() const { return srcW_; }
    int sourceHeight() const { return srcH_; }
    int width() const { return outW_; }   // the picture handed out
    int height() const { return outH_; }
    // Where the picture sits on the virtual desktop: the pointer mapping
    // (InputInjector::setDesktop, normToDesktop) uses it, so a viewer
    // pointer on the turned picture lands on the same desktop pixel.
    DesktopRect desktopRect() const { return DesktopRect{left_, top_, outW_, outH_}; }

private:
    Rotation rotation_ = Rotation::R0;
    int srcW_ = 0, srcH_ = 0;
    int outW_ = 0, outH_ = 0;
    int left_ = 0, top_ = 0;
    bool framed_ = false;
};

// The session loop's side (host_main): a frame of another size needs a new
// encoder (new SPS, an IDR first), and a new desktop rectangle moves the
// pointer mapping. Neither ends the viewer's session, so a rotation
// mid-session reaches the viewer as a new picture size in the stream.
class StreamFollow {
public:
    struct Change {
        bool size = false;     // reopen the encoder: the picture is another size
        bool desktop = false;  // InputInjector::setDesktop(rect)
    };

    Change take(int width, int height, const DesktopRect& r) {
        Change c;
        if (width != width_ || height != height_) {
            width_ = width;
            height_ = height;
            c.size = true;
        }
        if (r.left != desktop_.left || r.top != desktop_.top || r.width != desktop_.width ||
            r.height != desktop_.height) {
            desktop_ = r;
            c.desktop = true;
        }
        return c;
    }

    int width() const { return width_; }
    int height() const { return height_; }
    const DesktopRect& desktop() const { return desktop_; }

private:
    int width_ = 0, height_ = 0;
    DesktopRect desktop_{};
};

}  // namespace jlh
