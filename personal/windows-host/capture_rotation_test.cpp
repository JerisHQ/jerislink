// JerisLink Windows host: tests for DDA on a rotated output (#99).
//
// Portable (Linux and Windows): capture_rotation.hpp against a fake
// display. A "desktop" picture is put on a fake scan-out the way DXGI
// defines each rotation (written out here from the DXGI definition, not
// with the header's own mapping), and the host's side has to give the
// desktop back:
//  - rotationFromDxgi: every DXGI_MODE_ROTATION value, the output's own when
//    the duplication's is unspecified, an unknown value refused;
//  - pixels: rotateBgra in all four orientations on non-square sizes, odd
//    sizes, tile edges and padded rows, against a per-pixel reference;
//  - the pointer: a marker drawn at a desktop pixel is found in the turned
//    picture, and a viewer pointer on it (MRM1 0..65535 of the picture) maps
//    through normToDesktop with the capture's desktop rectangle back to that
//    same desktop pixel, in all four orientations and on a second monitor;
//  - a rotation mid-session: frames, then DXGI_ERROR_ACCESS_LOST, the reopen
//    wait (ReopenBackoff), a reopen that reads the new rotation, the
//    swapped size and the new desktop rectangle (StreamFollow: one encoder
//    reopen, the pointer mapping moved), through 0 -> 90 -> 180 -> 270 -> 0;
//    a mode change that comes without ACCESS_LOST (a frame of another size)
//    loses capture instead of stretching the old one;
//  - the viewer on the same connection (review of #100, item 5): one set of
//    viewer objects, made once, through landscape -> portrait -> portrait
//    the other way -> landscape: the host's pictures go through NV12 to the
//    viewer's CPU picture (cpu_frame.hpp, as viewer.cpp's decoder and
//    CpuPresenter call it), which takes each new size and shows the turned
//    desktop the right way up; a click on a desktop pixel drawn in the
//    window maps through picture_fit.hpp (what the viewer draws and points
//    with) and the host's normToDesktop back to that desktop pixel;
//  - Auto capture after a rotation (review of #100, item 4): a first DDA
//    reopen that fails is retried on DDA, not swapped for GDI for good;
//  - the output a stream keeps to (review of #100 r2, point 1), with the
//    real OutputChoice and autoFallback(): on two monitors whose DXGI order
//    swaps with a rotation the reopen takes the same monitor; while it is
//    not listed capture waits, never another monitor; when DDA's retries run
//    out GDI captures that monitor, at its place, not the primary screen;
//    the pin is per stream (newStream()), --capture-output's for good;
//  - GDI on that output (review of #100 r3, point 1): the rectangle comes
//    from GDI's own read of the output, taken only when it is the place,
//    size and monitors of the entry the pin matched (gdiOpenCheck()); a
//    move, a turn or a same-name device on another monitor between the two
//    reads fails the open, and one after it drops the frame
//    (gdiFrameCheck()), so the reopen checks again before the next frame;
//    and (r4) while a read cannot say which monitors (the display paths not
//    read, or none from the device) GDI gives no frame from it, and frames
//    come again once a read says the same monitors;
//  - a pin made while the monitors were not read (review of #100 r5): it
//    holds no monitor, so after a loss neither DDA nor GDI opens on the
//    same device name (it may be on another monitor now), and no frame
//    comes until the next stream; a pin's targets must all match on reopen;
//  - a takeover (point 2): a new session on a stream that is still
//    running starts the default output pin again (planSession()), so the
//    new viewer is not left waiting for the old viewer's monitor; the pin
//    of --capture-output stays;
//  - a timing line: one turn of a 1920 x 1200 portrait panel and others.
// Exit 0 when every check passes.

#include "capture_rotation.hpp"
#include "capture_output.hpp"  // ReopenBackoff, DdaRecovery, OutputChoice, autoFallback
#include "color_convert.hpp"   // bgraToNv12: what the host encodes
#include "host_protocol.hpp"   // DesktopRect, normToDesktop
#include "../windows-client/cpu_frame.hpp"    // the viewer's CPU picture
#include "../windows-client/picture_fit.hpp"  // where the viewer draws it and points on it

#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace jlh;

static int gChecks = 0, gFailures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++gChecks;                                                                    \
        if (!(cond)) {                                                                \
            ++gFailures;                                                              \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
        }                                                                             \
    } while (0)

static const char* name(Rotation r) {
    switch (r) {
    case Rotation::R0: return "0";
    case Rotation::R90: return "90";
    case Rotation::R180: return "180";
    case Rotation::R270: return "270";
    }
    return "?";
}

static const Rotation kAll[] = {Rotation::R0, Rotation::R90, Rotation::R180, Rotation::R270};

// DXGI_MODE_ROTATION values (dxgitype.h).
enum { kUnspecified = 0, kIdentity = 1, kRotate90 = 2, kRotate180 = 3, kRotate270 = 4 };

// ---------------------------------------------------------------------------
// The DXGI definition, written out on its own: where a desktop pixel (dx, dy)
// of a desktop deskW x deskH is in the scan-out image. ROTATE90: the
// scan-out image is shown turned 90 degrees clockwise (the DesktopDuplication
// sample's SetDirtyVert: desktop.left = width - scan.bottom, desktop.top =
// scan.left), so the scan-out is the desktop turned 90 degrees
// anticlockwise, deskH x deskW.
static void scanOutOf(int dxgi, int deskW, int deskH, int dx, int dy, int& sx, int& sy, int& scanW, int& scanH) {
    switch (dxgi) {
    case kRotate90:
        scanW = deskH, scanH = deskW;
        sx = dy, sy = deskW - 1 - dx;
        return;
    case kRotate180:
        scanW = deskW, scanH = deskH;
        sx = deskW - 1 - dx, sy = deskH - 1 - dy;
        return;
    case kRotate270:
        scanW = deskH, scanH = deskW;
        sx = deskH - 1 - dy, sy = dx;
        return;
    default:
        scanW = deskW, scanH = deskH;
        sx = dx, sy = dy;
        return;
    }
}

static int dxgiOf(Rotation r) {
    switch (r) {
    case Rotation::R0: return kIdentity;
    case Rotation::R90: return kRotate90;
    case Rotation::R180: return kRotate180;
    case Rotation::R270: return kRotate270;
    }
    return kIdentity;
}

// A desktop pixel's colour: every pixel a different value.
static uint32_t desktopPixel(int x, int y) { return 0xFF000000u | (uint32_t(y & 0xFFF) << 12) | uint32_t(x & 0xFFF); }

static uint32_t load(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
static void store(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

// A fake display: the desktop as the user sees it, deskW x deskH at
// (left, top), and its scan-out as DDA hands it back (padded rows, as a
// mapped staging texture has).
struct FakeDisplay {
    // The desktop's pixels; desktopPixel() when null.
    uint32_t (*paint)(int x, int y, int w, int h) = nullptr;
    int dxgi = kIdentity;
    int left = 0, top = 0, deskW = 0, deskH = 0;
    int scanW = 0, scanH = 0;
    size_t pitch = 0;
    std::vector<uint8_t> scan;

    void show(int rotation, int l, int t, int w, int h, int markerX = -1, int markerY = -1) {
        dxgi = rotation;
        left = l, top = t, deskW = w, deskH = h;
        int sx = 0, sy = 0;
        scanOutOf(dxgi, deskW, deskH, 0, 0, sx, sy, scanW, scanH);
        pitch = (size_t(scanW) * 4 + 255) / 256 * 256 + 64;  // RowPitch is wider than the row
        scan.assign(pitch * size_t(scanH), 0xAB);
        for (int y = 0; y < deskH; ++y)
            for (int x = 0; x < deskW; ++x) {
                scanOutOf(dxgi, deskW, deskH, x, y, sx, sy, scanW, scanH);
                const bool marker = x == markerX && y == markerY;
                const uint32_t v = marker ? 0xFFFF00FFu : paint ? paint(x, y, deskW, deskH) : desktopPixel(x, y);
                store(scan.data() + pitch * size_t(sy) + size_t(sx) * 4, v);
            }
    }
    DesktopRect desktopCoordinates() const { return DesktopRect{left, top, deskW, deskH}; }
};

// What ScreenCapture does with a DDA frame: geometry from open(), the
// frame's size, then the turn in repeat().
struct FakeCapture {
    DdaGeometry geo;
    std::vector<uint8_t> turned;
    bool lost = false;

    bool open(const FakeDisplay& d, std::string& error) {
        Rotation r = Rotation::R0;
        // DXGI_OUTDUPL_DESC.Rotation and DXGI_OUTPUT_DESC.Rotation: the same
        // here, as on a real output.
        if (!rotationFromDxgi(d.dxgi, d.dxgi, r)) {
            error = "dda.rotation_unknown";
            return false;
        }
        geo.open(r, d.scanW, d.scanH, d.desktopCoordinates());  // ModeDesc: the scan-out size
        lost = false;
        return true;
    }
    // 1: a frame in `out`; -1: capture is lost (call open() again).
    int acquire(const FakeDisplay& d, const uint8_t*& out, int& w, int& h, size_t& stride) {
        if (lost) return -1;
        if (geo.frame(d.scanW, d.scanH) == DdaGeometry::Frame::ModeChanged) return -1;
        w = geo.width(), h = geo.height();
        if (geo.rotation() == Rotation::R0) {
            out = d.scan.data();
            stride = d.pitch;
            return 1;
        }
        stride = size_t(w) * 4;
        turned.assign(stride * size_t(h), 0);
        rotateBgra(geo.rotation(), d.scan.data(), geo.sourceWidth(), geo.sourceHeight(), d.pitch, turned.data(),
                   stride);
        out = turned.data();
        return 1;
    }
};

// Where a viewer pointer at picture pixel (x, y) of a w x h picture lands
// on the host: MRM1 sends 0..65535 of the picture (0 the first pixel, 65535
// the last), the host maps it with the capture's desktop rectangle.
static void viewerPointer(int x, int y, int w, int h, const DesktopRect& r, int& px, int& py) {
    const int nx = w > 1 ? int((int64_t(x) * 65535 + (w - 1) / 2) / (w - 1)) : 0;
    const int ny = h > 1 ? int((int64_t(y) * 65535 + (h - 1) / 2) / (h - 1)) : 0;
    normToDesktop(nx, ny, r, px, py);
}

// ---------------------------------------------------------------------------

static void testRotationFromDxgi() {
    Rotation r = Rotation::R90;
    CHECK(rotationFromDxgi(kIdentity, kIdentity, r) && r == Rotation::R0);
    CHECK(rotationFromDxgi(kUnspecified, kUnspecified, r) && r == Rotation::R0);
    CHECK(rotationFromDxgi(kRotate90, kIdentity, r) && r == Rotation::R90);
    CHECK(rotationFromDxgi(kRotate180, kIdentity, r) && r == Rotation::R180);
    CHECK(rotationFromDxgi(kRotate270, kIdentity, r) && r == Rotation::R270);
    // The duplication's value wins; the output's when that one is unspecified.
    CHECK(rotationFromDxgi(kIdentity, kRotate90, r) && r == Rotation::R0);
    CHECK(rotationFromDxgi(kUnspecified, kRotate90, r) && r == Rotation::R90);
    CHECK(rotationFromDxgi(kUnspecified, kRotate180, r) && r == Rotation::R180);
    CHECK(rotationFromDxgi(kUnspecified, kRotate270, r) && r == Rotation::R270);
    r = Rotation::R180;
    CHECK(!rotationFromDxgi(5, kIdentity, r) && r == Rotation::R180);
    CHECK(!rotationFromDxgi(kUnspecified, 7, r));
    CHECK(!rotationFromDxgi(-1, kIdentity, r));
    CHECK(rotationDegrees(Rotation::R0) == 0 && rotationDegrees(Rotation::R90) == 90 &&
          rotationDegrees(Rotation::R180) == 180 && rotationDegrees(Rotation::R270) == 270);
}

// The four corners of a 1200 x 1920 portrait desktop on a 1920 x 1200 panel
// (the scan-out) and its three other orientations, from the DXGI definition.
static void testCorners() {
    struct Case {
        Rotation r;
        int srcW, srcH;
        int deskTL[2], deskTR[2], deskBL[2], deskBR[2];  // scan-out pixel shown at each desktop corner
    };
    const Case cases[] = {
        {Rotation::R0, 1920, 1200, {0, 0}, {1919, 0}, {0, 1199}, {1919, 1199}},
        // 90 clockwise: the scan-out's bottom-left is the desktop's top-left.
        {Rotation::R90, 1920, 1200, {0, 1199}, {0, 0}, {1919, 1199}, {1919, 0}},
        {Rotation::R180, 1920, 1200, {1919, 1199}, {0, 1199}, {1919, 0}, {0, 0}},
        // 270 (90 anticlockwise): the scan-out's top-right is the desktop's top-left.
        {Rotation::R270, 1920, 1200, {1919, 0}, {1919, 1199}, {0, 0}, {0, 1199}},
    };
    for (const Case& c : cases) {
        int w = 0, h = 0;
        rotatedSize(c.r, c.srcW, c.srcH, w, h);
        CHECK(w == (swapsAxes(c.r) ? c.srcH : c.srcW) && h == (swapsAxes(c.r) ? c.srcW : c.srcH));
        const int corners[4][2] = {{0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1}};
        const int* want[4] = {c.deskTL, c.deskTR, c.deskBL, c.deskBR};
        for (int i = 0; i < 4; ++i) {
            int sx = -1, sy = -1;
            desktopToSource(c.r, c.srcW, c.srcH, corners[i][0], corners[i][1], sx, sy);
            CHECK(sx == want[i][0] && sy == want[i][1]);
            int dx = -1, dy = -1;
            sourceToDesktop(c.r, c.srcW, c.srcH, sx, sy, dx, dy);
            CHECK(dx == corners[i][0] && dy == corners[i][1]);
        }
    }
    CHECK(!swapsAxes(Rotation::R0) && swapsAxes(Rotation::R90) && !swapsAxes(Rotation::R180) &&
          swapsAxes(Rotation::R270));
}

// Every pixel: the fake scan-out turned back has to be the desktop, for
// sizes around the 32-pixel tile and padded rows.
static void testPixels() {
    const int sizes[][2] = {{1, 1}, {1, 7}, {7, 1}, {2, 3}, {31, 33}, {32, 32}, {33, 70}, {65, 31}, {100, 64}, {257, 129}};
    for (Rotation r : kAll) {
        for (const auto& s : sizes) {
            FakeDisplay d;
            d.show(dxgiOf(r), 0, 0, s[0], s[1]);
            int w = 0, h = 0;
            rotatedSize(r, d.scanW, d.scanH, w, h);
            CHECK(w == s[0] && h == s[1]);
            // Rows of the turned picture wider than the picture too.
            const size_t stride = size_t(w) * 4 + 16;
            std::vector<uint8_t> out(stride * size_t(h), 0xCD);
            rotateBgra(r, d.scan.data(), d.scanW, d.scanH, d.pitch, out.data(), stride);
            int bad = 0;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                    if (load(out.data() + stride * size_t(y) + size_t(x) * 4) != desktopPixel(x, y)) ++bad;
            // The padding after each row is left alone.
            int padTouched = 0;
            for (int y = 0; y < h; ++y)
                for (size_t b = size_t(w) * 4; b < stride; ++b)
                    if (out[stride * size_t(y) + b] != 0xCD) ++padTouched;
            if (bad || padTouched)
                std::printf("  rotation %s desktop %dx%d: %d pixels wrong, %d padding bytes written\n", name(r), s[0],
                            s[1], bad, padTouched);
            CHECK(bad == 0);
            CHECK(padTouched == 0);
        }
    }
}

// The pointer: a marker at a desktop pixel, through the fake scan-out and
// the capture, found in the picture, clicked by the viewer, lands on that
// desktop pixel. Second monitor at (1920, -300) so the rectangle's origin
// counts too.
static void testPointer() {
    for (Rotation r : kAll) {
        for (int monitor = 0; monitor < 2; ++monitor) {
            const int left = monitor ? 1920 : 0, top = monitor ? -300 : 0;
            const int deskW = swapsAxes(r) ? 120 : 192, deskH = swapsAxes(r) ? 192 : 120;
            const int markers[][2] = {{0, 0}, {deskW - 1, 0}, {0, deskH - 1}, {deskW - 1, deskH - 1}, {37, 101},
                                      {deskW / 2, deskH / 3}};
            for (const auto& mk : markers) {
                FakeDisplay d;
                d.show(dxgiOf(r), left, top, deskW, deskH, mk[0], mk[1]);
                FakeCapture cap;
                std::string err;
                CHECK(cap.open(d, err));
                const uint8_t* pic = nullptr;
                int w = 0, h = 0;
                size_t stride = 0;
                CHECK(cap.acquire(d, pic, w, h, stride) == 1);
                CHECK(w == deskW && h == deskH);
                int foundX = -1, foundY = -1, found = 0;
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x)
                        if (load(pic + stride * size_t(y) + size_t(x) * 4) == 0xFFFF00FFu) {
                            foundX = x, foundY = y;
                            ++found;
                        }
                CHECK(found == 1);
                CHECK(foundX == mk[0] && foundY == mk[1]);
                const DesktopRect rect = cap.geo.desktopRect();
                CHECK(rect.left == left && rect.top == top && rect.width == deskW && rect.height == deskH);
                int px = 0, py = 0;
                viewerPointer(foundX, foundY, w, h, rect, px, py);
                if (px != left + mk[0] || py != top + mk[1])
                    std::printf("  rotation %s marker %d,%d: pointer lands on %d,%d, want %d,%d\n", name(r), mk[0],
                                mk[1], px, py, left + mk[0], top + mk[1]);
                CHECK(px == left + mk[0] && py == top + mk[1]);
            }
        }
    }
}

// A rotation mid-session, as the session loop runs it: frames, ACCESS_LOST,
// the wait before the reopen, a reopen that reads the rotation again, the
// new size and desktop rectangle followed. (The viewer's side of the same
// connection: testSameConnection.)
static void testMidSession() {
    FakeDisplay d;
    FakeCapture cap;
    ReopenBackoff reopen;
    StreamFollow follow;
    std::string err;
    int encoderOpens = 0, desktopMoves = 0, keyframesOwed = 0;
    int lastW = 0, lastH = 0;
    DesktopRect lastDesktop{};

    // One pass of the session loop: grab, follow the size and the desktop.
    auto step = [&]() -> int {
        const uint8_t* pic = nullptr;
        int w = 0, h = 0;
        size_t stride = 0;
        const int r = cap.acquire(d, pic, w, h, stride);
        if (r != 1) return r;
        reopen.succeeded();
        const StreamFollow::Change c = follow.take(w, h, cap.geo.desktopRect());
        if (c.desktop) {
            ++desktopMoves;
            lastDesktop = cap.geo.desktopRect();
        }
        if (c.size) {
            ++encoderOpens;    // enc.close(); the next pass opens it at the new size
            ++keyframesOwed;   // needKey: the new encoder starts with SPS and an IDR
        }
        lastW = w, lastH = h;
        // The picture is the desktop, whatever the rotation.
        CHECK(load(pic) == desktopPixel(0, 0));
        CHECK(load(pic + stride * size_t(h - 1) + size_t(w - 1) * 4) == desktopPixel(w - 1, h - 1));
        return 1;
    };

    // Landscape 1920 x 1200 at the start (scaled down: 192 x 120).
    d.show(kIdentity, 0, 0, 192, 120);
    CHECK(cap.open(d, err));
    CHECK(step() == 1 && step() == 1);
    CHECK(lastW == 192 && lastH == 120 && encoderOpens == 1 && desktopMoves == 1);

    // The user turns the display, every way round and back.
    const struct {
        int dxgi, w, h;
    } turns[] = {{kRotate90, 120, 192}, {kRotate180, 192, 120}, {kRotate270, 120, 192}, {kIdentity, 192, 120}};
    int expectOpens = 1;
    for (const auto& t : turns) {
        // Windows: a mode change; DDA's next AcquireNextFrame fails with
        // DXGI_ERROR_ACCESS_LOST.
        d.show(t.dxgi, 0, 0, t.w, t.h);
        cap.lost = true;
        CHECK(step() == -1);
        const auto wait = reopen.failed("dda.acquire DXGI_ERROR_ACCESS_LOST");
        CHECK(wait == ReopenBackoff::kFirst);  // reopened 100 ms later, not after a reconnect
        CHECK(cap.open(d, err));
        Rotation r = Rotation::R0;
        CHECK(rotationFromDxgi(t.dxgi, t.dxgi, r) && cap.geo.rotation() == r);
        CHECK(step() == 1);
        CHECK(lastW == t.w && lastH == t.h);  // width and height swapped (or back)
        CHECK(lastDesktop.width == t.w && lastDesktop.height == t.h);
        CHECK(encoderOpens == expectOpens + 1);  // a new encoder at the new size, an IDR first
        expectOpens = encoderOpens;
        CHECK(step() == 1);
        CHECK(encoderOpens == expectOpens);  // the size is followed once, not per frame
    }
    // 0 -> 90 -> 180 -> 270 -> 0: the size changes at every turn (landscape,
    // portrait, landscape, portrait, landscape), so five encoder opens.
    CHECK(encoderOpens == 5);
    CHECK(keyframesOwed == 5);
    CHECK(desktopMoves == 5);

    // 0 -> 180 keeps 192 x 120: the picture turns, the encoder stays.
    d.show(kRotate180, 0, 0, 192, 120);
    cap.lost = true;
    CHECK(step() == -1);
    reopen.failed("dda.acquire DXGI_ERROR_ACCESS_LOST");
    CHECK(cap.open(d, err));
    CHECK(step() == 1);
    CHECK(cap.geo.rotation() == Rotation::R180);
    CHECK(encoderOpens == 5 && desktopMoves == 5);

    // The scan-out keeps the panel's size whatever the rotation (192 x 120
    // here at 0, 90, 180 and 270): a frame cannot tell a rotation, only
    // DXGI_ERROR_ACCESS_LOST does, which Windows gives on every mode change.
    {
        FakeDisplay a, b;
        a.show(kRotate180, 0, 0, 192, 120);
        b.show(kRotate90, 0, 0, 120, 192);
        CHECK(a.scanW == b.scanW && a.scanH == b.scanH);
    }

    // A mode change that shows only in the frame size (a frame of another
    // size after the first, here a new resolution): capture is lost like on
    // ACCESS_LOST (no stretched or cut picture), the reopen reads the new
    // mode and rotation.
    d.show(kRotate90, 0, 0, 100, 160);
    CHECK(step() == -1);
    CHECK(cap.geo.width() == 192 && cap.geo.height() == 120);  // nothing moved
    CHECK(cap.open(d, err));
    CHECK(step() == 1);
    CHECK(lastW == 100 && lastH == 160 && cap.geo.rotation() == Rotation::R90);
    CHECK(lastDesktop.width == 100 && lastDesktop.height == 160);
    CHECK(encoderOpens == 6);

    // A value DXGI does not define: the open fails, nothing is guessed.
    d.dxgi = 9;
    CHECK(!cap.open(d, err) && err == "dda.rotation_unknown");
}

// A smooth desktop (blue across, green down) that survives NV12's 2 x 2
// chroma; which way up the viewer shows it is plain at the corners.
static uint32_t gradientPixel(int x, int y, int w, int h) {
    const uint32_t b = uint32_t(w > 1 ? x * 255 / (w - 1) : 0);
    const uint32_t g = uint32_t(h > 1 ? y * 255 / (h - 1) : 0);
    return 0xFF000000u | (96u << 16) | (g << 8) | b;
}

static bool near(uint32_t a, uint32_t b, int tolerance) {
    for (int shift = 0; shift < 24; shift += 8) {
        const int ca = int((a >> shift) & 0xFF), cb = int((b >> shift) & 0xFF);
        if (ca - cb > tolerance || cb - ca > tolerance) return false;
    }
    return true;
}

// The viewer's side of one connection, made once and fed every frame, as
// viewer.cpp runs its CPU path: an MF H.264 decoder hands back NV12 on a
// surface rounded up to 16 pixels with the picture in its minimum display
// aperture, a new stream size first as MF_E_TRANSFORM_STREAM_CHANGE; the
// decoder's applyLayout() gives CpuPresenter::setLayout() the
// cpuNv12Layout() of that output type (frame_ is a jl::Nv12ToBgra);
// reportActiveSize(pictureWidth(), pictureHeight()) hands the main thread
// gRemoteWidth/Height once per change, which the pointer maps with; the
// window keeps its size. The codec and the network are not here: the host's
// NV12 is put on the decoder surface as is.
struct ViewerSide {
    jl::Nv12ToBgra picture;               // CpuPresenter::frame_
    uint32_t decodedW = 0, decodedH = 0;  // the stream size of the decoder's output type
    uint32_t remoteW = 0, remoteH = 0;    // gRemoteWidth/Height
    int clientW = 1600, clientH = 900;
    int streamChanges = 0, sizeReports = 0;

    bool decode(const std::vector<uint8_t>& nv12, int w, int h) {
        const uint32_t surfW = (uint32_t(w) + 15) & ~15u, surfH = (uint32_t(h) + 15) & ~15u;
        if (uint32_t(w) != decodedW || uint32_t(h) != decodedH) {
            decodedW = uint32_t(w), decodedH = uint32_t(h);
            ++streamChanges;
            jl::Nv12Area area;
            area.present = true;
            area.w = w, area.h = h;
            picture.setLayout(jl::cpuNv12Layout(surfW, surfH, surfW, area, uint32_t(w), uint32_t(h)));
        }
        std::vector<uint8_t> surface(size_t(surfW) * surfH * 3 / 2, 0x10);
        for (int y = 0; y < h; ++y)
            std::memcpy(surface.data() + size_t(surfW) * size_t(y), nv12.data() + size_t(w) * size_t(y), size_t(w));
        for (int y = 0; y < h / 2; ++y)
            std::memcpy(surface.data() + size_t(surfW) * surfH + size_t(surfW) * size_t(y),
                        nv12.data() + size_t(w) * size_t(h) + size_t(w) * size_t(y), size_t(w));
        if (!picture.convert(surface.data(), surface.size())) return false;
        if (picture.width() != remoteW || picture.height() != remoteH) {
            remoteW = picture.width(), remoteH = picture.height();
            ++sizeReports;
        }
        return true;
    }

    uint32_t pixel(int x, int y) const { return load(picture.bgra().data() + (size_t(y) * picture.width() + size_t(x)) * 4); }

    // The window point in the middle of where picture pixel (x, y) is drawn
    // (StretchDIBits into fitPicture()'s rectangle).
    void windowPointOf(int x, int y, int& wx, int& wy) const {
        const int pw = int(picture.width()), ph = int(picture.height());
        const jl::FitRect r = jl::fitPicture(clientW, clientH, pw, ph);
        wx = r.x + int((2 * int64_t(x) + 1) * r.w / (2 * int64_t(pw)));
        wy = r.y + int((2 * int64_t(y) + 1) * r.h / (2 * int64_t(ph)));
    }
};

// Review of #100, item 5: the host turns its display mid-session and the
// viewer, on the same connection (its objects made once, before the first
// frame, never again), shows the new size the right way up and its clicks
// land where they should. Landscape 1920 x 1200 scaled down to 192 x 120,
// on a second monitor at (1920, -300).
static void testSameConnection() {
    FakeDisplay d;
    d.paint = gradientPixel;
    FakeCapture cap;
    ReopenBackoff reopen;
    StreamFollow follow;
    DesktopRect hostDesktop{};  // InputInjector::setDesktop
    ViewerSide viewer;          // the one connection
    int encoderOpens = 0;
    std::string err;

    // One frame end to end: the host grabs, follows the size and the
    // desktop, encodes; the viewer decodes and shows it.
    auto frame = [&]() -> bool {
        const uint8_t* pic = nullptr;
        int w = 0, h = 0;
        size_t stride = 0;
        if (cap.acquire(d, pic, w, h, stride) != 1) return false;
        reopen.succeeded();
        const StreamFollow::Change c = follow.take(w, h, cap.geo.desktopRect());
        if (c.desktop) hostDesktop = cap.geo.desktopRect();
        if (c.size) ++encoderOpens;
        std::vector<uint8_t> nv12(size_t(w) * size_t(h) * 3 / 2);
        bgraToNv12(pic, w, h, stride, nv12.data(), w, h);
        return viewer.decode(nv12, w, h);
    };

    // What the viewer shows and where its clicks land, for desktop deskW x deskH.
    auto checkViewer = [&](int deskW, int deskH, const char* what) {
        CHECK(viewer.picture.width() == uint32_t(deskW) && viewer.picture.height() == uint32_t(deskH));
        CHECK(viewer.remoteW == uint32_t(deskW) && viewer.remoteH == uint32_t(deskH));
        CHECK(viewer.picture.hasPicture());
        const int pts[][2] = {{0, 0}, {deskW - 1, 0}, {0, deskH - 1}, {deskW - 1, deskH - 1}, {deskW / 2, deskH / 3},
                              {17, deskH - 9}};
        int wrongPixels = 0, wrongClicks = 0;
        for (const auto& p : pts) {
            // The desktop the right way up: the viewer's pixel is the desktop's.
            if (viewer.picture.width() == uint32_t(deskW) && viewer.picture.height() == uint32_t(deskH) &&
                !near(viewer.pixel(p[0], p[1]), gradientPixel(p[0], p[1], deskW, deskH), 12))
                ++wrongPixels;
            // A click on that pixel in the window lands on that desktop pixel.
            int wx = 0, wy = 0, hx = 0, hy = 0;
            viewer.windowPointOf(p[0], p[1], wx, wy);
            uint16_t qx = 0, qy = 0;
            if (!jl::pointerToPicture(viewer.clientW, viewer.clientH, viewer.remoteW, viewer.remoteH, wx, wy, qx, qy)) {
                ++wrongClicks;
                continue;
            }
            normToDesktop(qx, qy, hostDesktop, hx, hy);
            if (hx != d.left + p[0] || hy != d.top + p[1]) {
                std::printf("  %s: click on picture %d,%d (window %d,%d) lands on %d,%d, want %d,%d\n", what, p[0], p[1],
                            wx, wy, hx, hy, d.left + p[0], d.top + p[1]);
                ++wrongClicks;
            }
        }
        if (wrongPixels) std::printf("  %s: %d sampled pixels not the desktop's\n", what, wrongPixels);
        CHECK(wrongPixels == 0);
        CHECK(wrongClicks == 0);
    };

    d.show(kIdentity, 1920, -300, 192, 120);
    CHECK(cap.open(d, err));
    CHECK(frame() && frame());
    checkViewer(192, 120, "landscape");
    CHECK(viewer.streamChanges == 1 && viewer.sizeReports == 1 && encoderOpens == 1);

    const struct {
        int dxgi, w, h;
        const char* what;
        bool newSize;
    } turns[] = {{kRotate90, 120, 192, "portrait (90)", true},
                 {kRotate270, 120, 192, "portrait (270)", false},  // the same size, the picture turned over
                 {kIdentity, 192, 120, "landscape again", true}};
    int changes = 1;
    for (const auto& t : turns) {
        d.show(t.dxgi, 1920, -300, t.w, t.h);
        cap.lost = true;  // DXGI_ERROR_ACCESS_LOST
        CHECK(!frame());
        reopen.failed("dda.acquire DXGI_ERROR_ACCESS_LOST");
        CHECK(cap.open(d, err));
        CHECK(frame() && frame());
        if (t.newSize) ++changes;
        CHECK(viewer.streamChanges == changes && viewer.sizeReports == changes && encoderOpens == changes);
        checkViewer(t.w, t.h, t.what);
    }
}

// What ScreenCapture::open(CaptureMode::Auto) chooses, with the real
// OutputChoice, DdaRecovery and autoFallback() called as capture.cpp calls
// them: OutputChoice::pick() on the outputs as DXGI lists them; when
// DuplicateOutput works on that output, opened() and ddaOpened(); else
// autoFallback(): a failed open that the caller retries, GDI on the output
// the stream had (that output's place on the desktop), GDI on the primary
// screen, or a failed open while that output is not there (review of #100
// r2). acquire() on GDI fails once the DDA probe is due. GDI on the output
// (review of #100 r3) reads that device again after the list and opens only
// as gdiOpenCheck() allows, at the rectangle of that read; each GDI frame
// reads it again after the copy and is dropped as gdiFrameCheck() says.
// Only what Windows does is faked: the outputs DXGI lists (`outs`, the
// desktop as it is: GDI reads it too), whether the monitors could be read,
// whether DuplicateOutput works, and a change to the desktop between
// DXGI's list and GDI's read (betweenReads).
struct FakeAutoCapture {
    OutputChoice choice;
    DdaRecovery recovery;
    std::vector<OutputEntry> outs = {OutputEntry{"Fake adapter", "\\\\.\\DISPLAY1", true, 0, 0, 1920, 1080, 0x5a5a,
                                                 {DisplayTarget{0x5a5a, 1, "\\\\?\\DISPLAY#FAK0001#4&0&UID1"}}}};
    std::string displayConfigError;  // the monitors could not be read
    std::string backend = "none";
    std::string device;   // the output open; "primary": GDI on the primary screen
    DesktopRect rect{};   // desktopRect(), and where the GDI copy reads
    GdiOutputState gdiState;  // GDI on an output: as open() checked it
    int duplicateFailures = 0;  // DuplicateOutput fails this many more times
    std::function<void()> betweenReads;  // once: the desktop changes after DXGI's list, before GDI's read
    std::chrono::steady_clock::time_point now{};
    int ddaOpens = 0, gdiOpens = 0, failedOpens = 0, primaryOpens = 0;
    // GDI on an output: frames handed out (and the rectangle each was copied
    // from) and frames dropped because the output changed under the copy.
    std::vector<DesktopRect> gdiFrames;
    int droppedFrames = 0;
    int ddaFrames = 0;  // frames DDA handed out

    static DesktopRect rectOf(const OutputEntry& e) { return DesktopRect{e.left, e.top, e.width, e.height}; }

    // What capture.cpp's readGdiOutput() reads for `dev` now: its mode
    // (portrait: orientation 1, as DMDO_90) and its monitors, from `outs`.
    GdiOutputState gdiRead(const std::string& dev) const {
        GdiOutputState g;
        for (const OutputEntry& e : outs) {
            if (upperAscii(e.device) != upperAscii(dev)) continue;
            g.present = true;
            g.left = e.left;
            g.top = e.top;
            g.width = e.width;
            g.height = e.height;
            g.orientation = e.height > e.width ? 1 : 0;
            if (displayConfigError.empty()) g.targets = e.targets;
            g.targetsError = displayConfigError;
        }
        return g;
    }
    // DXGI's list: the targets only when the monitors could be read.
    std::vector<OutputEntry> listed() const {
        std::vector<OutputEntry> l = outs;
        if (!displayConfigError.empty())
            for (OutputEntry& e : l) e.targets.clear();
        return l;
    }

    bool open(std::string& error) {
        const std::vector<OutputEntry> outs = listed();  // what DXGI lists now
        const std::string listError = displayConfigError;  // and whether its monitors were read
        const int pick = choice.pick(outs);
        if (pick >= 0) {
            if (duplicateFailures == 0) {
                const OutputEntry& e = outs[size_t(pick)];
                backend = "dda";
                device = e.device;
                rect = rectOf(e);
                choice.opened(e);
                recovery.ddaOpened();
                ++ddaOpens;
                return true;
            }
            --duplicateFailures;
        }
        const std::string ddaError = pick < 0 ? choice.missing(outs) : "dda.duplicate E_ACCESSDENIED";
        backend = "none";
        device.clear();
        rect = DesktopRect{};
        const AutoFallback fb = autoFallback(recovery, true, choice, outs);
        switch (fb.kind) {
        case AutoFallback::Kind::RetryDda:
            error = ddaError + " dda.retry=" + std::to_string(recovery.failures());
            ++failedOpens;
            return false;
        case AutoFallback::Kind::NoOutput:
            error = ddaError + "; " + gdiNoOutput(choice);
            ++failedOpens;
            return false;
        case AutoFallback::Kind::GdiOutput: {
            const OutputEntry& e = outs[size_t(fb.index)];
            if (betweenReads) {
                auto change = std::move(betweenReads);
                betweenReads = nullptr;
                change();
            }
            GdiOutputState g = gdiRead(e.device);
            const std::string why = gdiOpenCheck(e, listError, g);
            if (!why.empty()) {
                error = ddaError + "; " + why;
                ++failedOpens;
                return false;
            }
            device = e.device;
            rect = DesktopRect{g.left, g.top, g.width, g.height};
            gdiState = std::move(g);
            break;
        }
        case AutoFallback::Kind::GdiPrimary:
            device = "primary";
            for (const OutputEntry& e : outs)
                if (e.left == 0 && e.top == 0) rect = DesktopRect{0, 0, e.width, e.height};
            ++primaryOpens;
            break;
        }
        backend = "gdi";
        recovery.gdiOpened(now);
        ++gdiOpens;
        return true;
    }
    // 1: a frame; -1: lost (the caller opens again), or nothing open.
    int acquire(std::string& error) {
        if (backend == "none") {
            error = "capture.closed";
            return -1;
        }
        if (backend == "dda") {
            ++ddaFrames;
            return 1;
        }
        if (backend == "gdi" && recovery.probeDue(now)) {
            error = "gdi.dda_probe";
            return -1;
        }
        if (backend == "gdi" && device != "primary") {
            // The copy reads `rect`; then the output is read again.
            const std::string why = gdiFrameCheck(device, gdiState, gdiRead(device));
            if (!why.empty()) {
                error = why;
                ++droppedFrames;
                return -1;
            }
            gdiFrames.push_back(rect);
        }
        return 1;
    }
};

static bool sameRect(const DesktopRect& a, const DesktopRect& b) {
    return a.left == b.left && a.top == b.top && a.width == b.width && a.height == b.height;
}

// Two monitors on one adapter for the tests of review of #100 r2. A is the
// one the stream starts on: DXGI lists it first, but it is not the primary
// screen (B, at 0,0), so GDI on the primary screen is another monitor.
namespace twoMonitors {
const uint64_t kLuid = 0x5a5a;
const std::string kGuid = "#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
const DisplayTarget mA{kLuid, 4352, "\\\\?\\DISPLAY#DEL41A2#5&1a2b&0&UID4352" + kGuid};
const DisplayTarget mB{kLuid, 4353, "\\\\?\\DISPLAY#GSM5B7F#5&1a2b&0&UID4353" + kGuid};
const DisplayTarget mOther{kLuid, 4352, "\\\\?\\DISPLAY#AUS27A1#5&1a2b&0&UID4352" + kGuid};  // A's connector
const std::string kA = "\\\\.\\DISPLAY2", kB = "\\\\.\\DISPLAY1";
// A landscape and portrait (a rotation swaps its desktop size; DXGI's
// DesktopCoordinates are as the user sees it), B the primary screen.
inline OutputEntry a(int w = 1920, int h = 1200) { return OutputEntry{"GPU", kA, true, 1920, 0, w, h, kLuid, {mA}}; }
inline OutputEntry aPortrait() { return a(1200, 1920); }
inline OutputEntry b() { return OutputEntry{"GPU", kB, true, 0, 0, 1920, 1080, kLuid, {mB}}; }
}  // namespace twoMonitors

// Review of #100, item 4: after a rotation the first DDA reopen fails for
// a moment; Auto must open DDA again, not move to GDI on the primary screen
// for good. Driven the way the session loop drives capture: a lost grab,
// the ReopenBackoff wait, an open that may fail, the wait, the next open.
static void testDdaRetry() {
    using namespace std::chrono;
    // Before DDA ever opened (a VM, a session with no duplication): GDI at
    // once and no probes, as before.
    {
        FakeAutoCapture cap;
        cap.duplicateFailures = 1000;
        std::string err;
        CHECK(cap.open(err) && cap.backend == "gdi" && cap.failedOpens == 0);
        cap.now += hours(1);
        CHECK(cap.acquire(err) == 1);
        CHECK(!cap.recovery.worked() && cap.recovery.probeWait().count() == 0);
    }

    // The first reopen after the rotation fails, the second works: DDA again,
    // GDI never opened.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        CHECK(cap.open(err) && cap.backend == "dda");
        CHECK(cap.acquire(err) == 1);
        reopen.succeeded();
        // Rotation: ACCESS_LOST; DuplicateOutput fails once right after.
        cap.duplicateFailures = 1;
        auto wait = reopen.failed("dda.acquire DXGI_ERROR_ACCESS_LOST");
        cap.now += wait;
        CHECK(!cap.open(err));  // the old code opened GDI here
        CHECK(err.find("dda.retry=1") != std::string::npos);
        CHECK(cap.backend == "none" && cap.gdiOpens == 0);
        wait = reopen.failed(err);
        CHECK(wait == milliseconds(200));
        cap.now += wait;
        CHECK(cap.open(err) && cap.backend == "dda");  // the second reopen: DDA, the original output
        CHECK(cap.acquire(err) == 1);
        reopen.succeeded();
        CHECK(cap.ddaOpens == 2 && cap.failedOpens == 1 && cap.gdiOpens == 0);
        CHECK(cap.recovery.failures() == 0);
        // The next rotation gets the whole retry budget again.
        cap.duplicateFailures = DdaRecovery::kRetries;
        for (int i = 0; i < DdaRecovery::kRetries; ++i) CHECK(!cap.open(err));
        CHECK(cap.open(err) && cap.backend == "dda" && cap.gdiOpens == 0);
    }

    // DDA stays away longer than the retries: GDI, then DDA probes at 2, 4,
    // 8... s; once DuplicateOutput works again a probe brings DDA back.
    {
        FakeAutoCapture cap;
        // A monitor Windows lists for the output: GDI on it needs one to
        // tell it is the same (review of #100 r4, testGdiOutputUnverified()).
        cap.outs[0].targets = {DisplayTarget{0x5a5a, 1, "\\\\?\\DISPLAY#FAK0001#1&1&0&UID1#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"}};
        ReopenBackoff reopen;
        std::string err;
        CHECK(cap.open(err) && cap.backend == "dda");
        const auto lostAt = cap.now;
        cap.duplicateFailures = DdaRecovery::kRetries + 3;  // the retries, then GDI, then two failed probes
        int opens = 0;
        bool open = false;
        while (!open && opens < 100) {
            cap.now += reopen.failed(err.empty() ? "dda.acquire DXGI_ERROR_ACCESS_LOST" : err);
            open = cap.open(err);
            ++opens;
        }
        CHECK(open && cap.backend == "gdi" && cap.failedOpens == DdaRecovery::kRetries);
        CHECK(cap.now - lostAt == milliseconds(100 + 200 + 400 + 800 + 1000 + 1000));  // ~3.5 s of frozen picture at most
        CHECK(cap.recovery.probeWait() == DdaRecovery::kFirstProbe);
        reopen.succeeded();
        // GDI frames until the probe is due.
        int frames = 0;
        while (cap.acquire(err) == 1 && frames < 1000) {
            ++frames;
            cap.now += milliseconds(16);
        }
        CHECK(err == "gdi.dda_probe");
        CHECK(frames == (2000 + 15) / 16);  // a frame every 16 ms from the GDI open until 2 s later
        // Probe 1: DuplicateOutput still fails: GDI again at once (no more
        // retries), the next probe twice as late.
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "gdi");
        CHECK(cap.recovery.probeWait() == milliseconds(4000));
        reopen.succeeded();
        cap.now += milliseconds(3999);
        CHECK(cap.acquire(err) == 1);
        cap.now += milliseconds(1);
        CHECK(cap.acquire(err) == -1);
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "gdi");  // probe 2 fails too
        CHECK(cap.recovery.probeWait() == milliseconds(8000));
        reopen.succeeded();
        cap.now += milliseconds(8000);
        CHECK(cap.acquire(err) == -1);
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "dda");  // probe 3: DDA is back
        CHECK(cap.recovery.failures() == 0 && cap.recovery.probeWait().count() == 0);
        cap.now += hours(1);
        CHECK(cap.acquire(err) == 1);  // and no probe on DDA
        CHECK(cap.gdiOpens == 3 && cap.ddaOpens == 2);
    }

    // The probe wait stops doubling at kMaxProbe.
    {
        DdaRecovery r;
        r.ddaOpened();
        const auto t = std::chrono::steady_clock::time_point{};
        for (int i = 0; i < 10; ++i) r.gdiOpened(t);
        CHECK(r.probeWait() == DdaRecovery::kMaxProbe);
        CHECK(!r.probeDue(t + DdaRecovery::kMaxProbe - milliseconds(1)) && r.probeDue(t + DdaRecovery::kMaxProbe));
    }
}

// Review of #100 r2, point 1: a rotation on a dual-monitor desktop that
// reorders DXGI's outputs. The stream started on A, listed first; after the
// rotation DXGI lists B first (the old code opened B: matchOutput() with no
// --capture-output takes index 0) and A, now portrait, second. The reopen
// must take A again, in its new size, and the pointer rectangle with it.
static void testOutputReorder() {
    using namespace twoMonitors;
    using namespace std::chrono;
    FakeAutoCapture cap;
    ReopenBackoff reopen;
    std::string err;
    cap.outs = {a(), b()};
    CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
    CHECK(cap.choice.pinned() && cap.choice.pinText().find(kA + " luid=0x5a5a target=0x5a5a:4352") == 0);
    CHECK(sameRect(cap.rect, DesktopRect{1920, 0, 1920, 1200}));
    reopen.succeeded();

    // Rotated: ACCESS_LOST, and DXGI lists the outputs the other way round.
    cap.outs = {b(), aPortrait()};
    CHECK(matchOutput(cap.outs, OutputSpec{}) == 0);  // what every reopen took before: B
    cap.now += reopen.failed("dda.acquire hr=0x887a0026 (access_lost)");
    CHECK(cap.open(err) && cap.backend == "dda");
    CHECK(cap.device == kA && cap.device != kB);
    CHECK(sameRect(cap.rect, DesktopRect{1920, 0, 1200, 1920}));
    CHECK(cap.choice.pick(cap.outs) == 1);
    reopen.succeeded();

    // And back, the order swapped again: still A, landscape again.
    cap.outs = {a(), b()};
    cap.now += reopen.failed("dda.acquire hr=0x887a0026 (access_lost)");
    CHECK(cap.open(err) && cap.device == kA && sameRect(cap.rect, DesktopRect{1920, 0, 1920, 1200}));
    CHECK(cap.ddaOpens == 3 && cap.gdiOpens == 0 && cap.failedOpens == 0);

    // Another output named \\.\DISPLAY2 on another adapter is not A.
    OutputEntry otherAdapter = aPortrait();
    otherAdapter.adapterLuid = 0x7777;
    otherAdapter.targets = {DisplayTarget{0x7777, 4352, mA.monitor}};
    CHECK(cap.choice.pick({b(), otherAdapter}) == -1);
    // Nor A's source put on another monitor (same LUID, device and connector).
    OutputEntry otherMonitor = a();
    otherMonitor.targets = {mOther};
    CHECK(cap.choice.pick({b(), otherMonitor}) == -1);
    CHECK(cap.choice.missing({b(), otherMonitor}).find("dda.no_output want=first pinned=" + kA) == 0);
}

// Review of #100 r2, point 1: A is not listed for a while after the
// rotation (removed, or listed late). Capture waits for it: DDA retries,
// then failed opens (gdi.no_output), never B by DDA and never GDI on the
// primary screen (B); once A is back the stream goes on with A.
static void testOutputMissing() {
    using namespace twoMonitors;
    using namespace std::chrono;
    FakeAutoCapture cap;
    ReopenBackoff reopen;
    std::string err = "dda.acquire hr=0x887a0026 (access_lost)";
    cap.outs = {a(), b()};
    CHECK(cap.open(err) && cap.device == kA);
    reopen.succeeded();
    cap.outs = {b()};
    int failed = 0;
    for (int i = 0; i < 40; ++i) {  // 40 reopens: over 30 s of 1 s waits
        cap.now += reopen.failed(err);
        CHECK(!cap.open(err));
        CHECK(cap.backend == "none" && cap.device.empty());
        ++failed;
        if (i < DdaRecovery::kRetries) {
            CHECK(err.find("dda.no_output want=first pinned=" + kA) == 0);
            CHECK(err.find("dda.retry=" + std::to_string(i + 1)) != std::string::npos);
        } else {
            CHECK(err.find("gdi.no_output pinned=" + kA) != std::string::npos);
        }
    }
    CHECK(failed == 40 && cap.ddaOpens == 1 && cap.gdiOpens == 0 && cap.primaryOpens == 0);
    // A is back, portrait and listed last: the stream goes on with it.
    cap.outs = {b(), aPortrait()};
    cap.now += reopen.failed(err);
    CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
    CHECK(sameRect(cap.rect, DesktopRect{1920, 0, 1200, 1920}));
    CHECK(cap.recovery.failures() == 0);
}

// Review of #100 r2, point 1: DDA retries run out after the rotation (A is
// listed, DuplicateOutput keeps failing). GDI then captures A, at A's place
// and size, not the primary screen B; the DDA probe brings DDA back on A.
static void testRetryExhaustionSameOutput() {
    using namespace twoMonitors;
    using namespace std::chrono;
    FakeAutoCapture cap;
    ReopenBackoff reopen;
    std::string err;
    cap.outs = {a(), b()};
    CHECK(cap.open(err) && cap.device == kA);
    reopen.succeeded();
    cap.outs = {b(), aPortrait()};
    cap.duplicateFailures = DdaRecovery::kRetries + 1;  // the retries, then the open that goes to GDI
    err = "dda.acquire hr=0x887a0026 (access_lost)";
    for (int i = 0; i < DdaRecovery::kRetries; ++i) {
        cap.now += reopen.failed(err);
        CHECK(!cap.open(err) && err.find("dda.duplicate") == 0);
    }
    cap.now += reopen.failed(err);
    CHECK(cap.open(err) && cap.backend == "gdi");  // the old code: GDI on the primary screen
    CHECK(cap.device == kA && cap.primaryOpens == 0);
    CHECK(sameRect(cap.rect, DesktopRect{1920, 0, 1200, 1920}));
    reopen.succeeded();
    // A turned again while on GDI (capture.cpp: gdi.output_changed): GDI
    // reopens on A, still not on B.
    cap.outs = {a(), b()};
    cap.duplicateFailures = 1;
    cap.now += reopen.failed("gdi.output_changed output=" + kA);
    CHECK(cap.open(err) && cap.backend == "gdi" && cap.device == kA);
    CHECK(sameRect(cap.rect, DesktopRect{1920, 0, 1920, 1200}));
    reopen.succeeded();
    // Gone while on GDI: no capture until it is back, then GDI on it again
    // (DuplicateOutput still failing), then the probe brings DDA back.
    cap.outs = {b()};
    cap.now += reopen.failed("gdi.output_lost output=" + kA);
    CHECK(!cap.open(err) && err.find("gdi.no_output pinned=" + kA) != std::string::npos);
    cap.outs = {b(), a()};
    cap.duplicateFailures = 1;
    cap.now += reopen.failed(err);
    CHECK(cap.open(err) && cap.backend == "gdi" && cap.device == kA);
    reopen.succeeded();
    cap.now += cap.recovery.probeWait();
    CHECK(cap.acquire(err) == -1 && err == "gdi.dda_probe");
    cap.now += reopen.failed(err);
    CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
    CHECK(cap.primaryOpens == 0);
}

// Review of #100 r2: what the pin is made of without --capture-output, and
// how long it lasts.
static void testOutputPinScope() {
    using namespace twoMonitors;
    // A display whose target has no monitor device path. Pinned (the
    // default must still stream there) by LUID, device name and the target
    // as read, but (review of #100 r6) the adapter and target id are only a
    // connector, so the pin knows no monitor: no reopen finds it, on the
    // same target or another, wherever listed, until the next stream.
    // Before r6 the same target id passed (equalTargets()).
    {
        OutputChoice c;
        const OutputEntry v{"Fake adapter", "\\\\.\\DISPLAY1", true, 0, 0, 1920, 1080, 0x1111,
                            {DisplayTarget{0x1111, 1, ""}}};
        const OutputEntry w{"Fake adapter", "\\\\.\\DISPLAY2", true, 1920, 0, 1280, 1024, 0x1111, {}};
        CHECK(c.pick({v, w}) == 0 && !c.pinned());
        c.opened(v);
        const std::string pin =
            "\\\\.\\DISPLAY1 luid=0x1111 target=0x1111:1 monitor=\"\" edid=none target_identity=none";
        CHECK(c.pinned() && !c.knowsMonitors() && c.pinText() == pin);
        CHECK(c.pick({v, w}) == -1 && c.pick({w, v}) == -1);  // the same target id: not shown to be the same monitor
        OutputEntry vNoTargets = v;
        vNoTargets.targets.clear();  // the monitors could not be read this time
        CHECK(c.pick({w, vNoTargets}) == -1);
        OutputEntry vMoved = v;
        vMoved.targets = {DisplayTarget{0x1111, 2, ""}};  // DISPLAY1 now shown on another target
        CHECK(c.pick({w, vMoved}) == -1);
        CHECK(c.pick({vMoved, w, v}) == -1);
        OutputEntry vPath = v;  // the same target with a device path now: which monitor, not that it is the one
        vPath.targets[0].monitor = "\\\\?\\DISPLAY#AUS27A1#5&1111&0&UID1" + kGuid;
        CHECK(c.pick({vPath, w}) == -1);
        CHECK(c.pick({w}) == -1);
        CHECK(c.missing({w}).find("dda.output_unverified want=first pinned=" + pin + " have=") == 0);
        CHECK(c.missing({v, w}).find("dda.output_unverified want=first pinned=" + pin + " have=") == 0);
        c.newStream();
        CHECK(!c.pinned() && c.pick({vPath, w}) == 0);
        c.opened(vPath);
        CHECK(c.knowsMonitors() && c.pick({w, vPath}) == 1 && c.pick({w, v}) == -1);
    }
    // A clone: one output on two monitors. Pinned by both; the same device
    // name on other targets is not it (review of #100 r5).
    {
        OutputChoice c;
        const OutputEntry clone{"Fake adapter", kA, true, 0, 0, 1920, 1200, kLuid, {mA, mB}};
        c.opened(clone);
        CHECK(c.pinned() && c.knowsMonitors());
        CHECK(c.pinText() == kA + " luid=0x5a5a target=" + targetText(mA) + " target=" + targetText(mB));
        OutputEntry swapped = clone;
        swapped.targets = {mB, mA};
        CHECK(c.pick({b(), swapped}) == 1);  // the same monitors, listed the other way round
        OutputEntry other = clone;
        other.targets = {mOther, mB};  // A's connector now has another monitor
        CHECK(c.pick({other}) == -1);
        OutputEntry one = clone;
        one.targets = {mA};
        CHECK(c.pick({one}) == -1);
    }
    // A clone on a target that names no monitor (review of #100 r6): the
    // other target's path does not vouch for that connector, so the pin
    // knows no monitor and is not found again.
    {
        OutputChoice c;
        const DisplayTarget bare{kLuid, 7, ""};
        const OutputEntry clone{"Fake adapter", kA, true, 0, 0, 1920, 1200, kLuid, {mA, bare}};
        c.opened(clone);
        CHECK(c.pinned() && !c.knowsMonitors());
        CHECK(c.pinText() == kA + " luid=0x5a5a target=" + targetText(mA) + " target=" + targetText(bare));
        CHECK(c.pick({clone, b()}) == -1);
        CHECK(c.missing({clone, b()}).find("dda.output_unverified want=first pinned=") == 0);
    }
    // newStream(): the next stream starts on the first output as it is then.
    {
        FakeAutoCapture cap;
        std::string err;
        cap.outs = {a(), b()};
        CHECK(cap.open(err) && cap.device == kA);
        cap.outs = {b(), a()};
        CHECK(cap.open(err) && cap.device == kA);  // same stream: A
        cap.choice.newStream();
        CHECK(!cap.choice.pinned());
        CHECK(cap.open(err) && cap.device == kB);  // a new stream: the first output
        CHECK(cap.choice.pinText().find(kB) == 0);
    }
    // --capture-output keeps its pin across streams, as before.
    {
        OutputChoice c;
        OutputSpec spec;
        CHECK(parseOutputSpec("1", spec));
        c.set(spec);
        CHECK(c.pick({b(), a()}) == 1 && c.pinned());
        c.opened(b());  // only the default pins here
        c.newStream();
        CHECK(c.pinned() && c.pick({a(), b()}) == 0);
    }
}

// Review of #100 r3, point 1: GDI on the pinned output. The stream is on A
// by DDA, then DuplicateOutput keeps failing past the retries, so the next
// open is GDI on A (autoFallback()'s GdiOutput). toGdiOpen() leaves `cap`
// just before that open.
static void toGdiOpen(FakeAutoCapture& cap, ReopenBackoff& reopen) {
    using namespace twoMonitors;
    std::string err;
    cap.outs = {a(), b()};
    CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
    reopen.succeeded();
    cap.duplicateFailures = DdaRecovery::kRetries + 1;
    err = "dda.acquire hr=0x887a0026 (access_lost)";
    for (int i = 0; i < DdaRecovery::kRetries; ++i) {
        cap.now += reopen.failed(err);
        CHECK(!cap.open(err) && err.find("dda.retry=") != std::string::npos);
    }
    cap.now += reopen.failed(err);
}

// The desktop changes between DXGI's list and GDI's read of it. Before,
// the BitBlt took DXGI's rectangle and the frame check compared with the
// mode read after the change, so it passed every frame while the copy kept
// reading where A had been; and a device of the same name on another
// monitor in the same mode passed too. Now the open fails, and the next one
// lists the outputs again and finds the pin again.
static void testGdiOutputBetweenReads() {
    using namespace twoMonitors;
    const auto npos = std::string::npos;
    // A moves to the left of B between the two reads, its mode the same.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        OutputEntry moved = a();
        moved.left = -1920;
        cap.betweenReads = [&] { cap.outs = {b(), moved}; };
        CHECK(!cap.open(err));
        CHECK(err.find("gdi.output_moved output=" + kA + " dxgi=1920,0 1920x1200 gdi=-1920,0 1920x1200") != npos);
        CHECK(cap.backend == "none" && cap.gdiOpens == 0 && cap.gdiFrames.empty());
        // The next open lists A at its new place: GDI there (DuplicateOutput
        // still failing), its rectangle the one GDI read, and frames from it.
        cap.duplicateFailures = 1;
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "gdi" && cap.device == kA);
        CHECK(sameRect(cap.rect, DesktopRect{-1920, 0, 1920, 1200}));
        CHECK(sameRect(cap.rect, DesktopRect{cap.gdiState.left, cap.gdiState.top, cap.gdiState.width,
                                             cap.gdiState.height}));
        CHECK(cap.acquire(err) == 1 && cap.gdiFrames.size() == 1);
        CHECK(!cap.gdiFrames.empty() && sameRect(cap.gdiFrames.back(), DesktopRect{-1920, 0, 1920, 1200}));
        CHECK(cap.primaryOpens == 0);
    }
    // A turned between the two reads: the size GDI reads is not DXGI's.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        cap.betweenReads = [&] { cap.outs = {aPortrait(), b()}; };
        CHECK(!cap.open(err));
        CHECK(err.find("gdi.output_moved output=" + kA + " dxgi=1920,0 1920x1200 gdi=1920,0 1200x1920") != npos);
        cap.duplicateFailures = 1;
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "gdi" && sameRect(cap.rect, DesktopRect{1920, 0, 1200, 1920}));
        CHECK(cap.gdiState.orientation == 1);
    }
    // A's device, \\.\DISPLAY2, is put on another monitor between the two
    // reads, at the same place in the same mode: not A.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        OutputEntry swapped = a();
        swapped.targets = {mOther};
        cap.betweenReads = [&] { cap.outs = {swapped, b()}; };
        CHECK(!cap.open(err));
        CHECK(err.find("gdi.output_monitor output=" + kA + " dxgi=target=" + targetText(mA) +
                       " gdi=target=" + targetText(mOther)) != npos);
        CHECK(cap.gdiOpens == 0 && cap.gdiFrames.empty());
        // The next open lists \\.\DISPLAY2 on the other monitor: not the
        // pin, so no capture at all (gdi.no_output), never that monitor.
        for (int i = 0; i < 5; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("gdi.no_output pinned=" + kA) != npos);
        }
        CHECK(cap.gdiOpens == 0 && cap.gdiFrames.empty() && cap.primaryOpens == 0);
        // A's monitor back on it: capture goes on with A.
        cap.outs = {a(), b()};
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.device == kA);
    }
    // Monitors read for the list but not for GDI's read (or the other way
    // round): which monitor is not known, so no open (review of #100 r4:
    // gdi.output_unverified).
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        cap.betweenReads = [&] { cap.displayConfigError = "display_config.query err=31"; };
        CHECK(!cap.open(err));
        CHECK(err.find("gdi.output_unverified output=" + kA + " dxgi=target=" + targetText(mA) +
                       " gdi=targets_unread") != npos);
        CHECK(cap.gdiOpens == 0 && cap.gdiFrames.empty());
    }
}

// The output changes while GDI captures it: read again after each copy, and
// that frame is dropped (it may hold another part of the desktop); the
// reopen checks it all again before the next frame.
static void testGdiOutputMidStream() {
    using namespace twoMonitors;
    const auto npos = std::string::npos;
    // Moved.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        CHECK(cap.open(err) && cap.backend == "gdi" && sameRect(cap.rect, DesktopRect{1920, 0, 1920, 1200}));
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1 && cap.acquire(err) == 1 && cap.gdiFrames.size() == 2);
        OutputEntry moved = a();
        moved.left = -1920;
        moved.top = 120;
        cap.outs = {b(), moved};
        CHECK(cap.acquire(err) == -1);
        CHECK(err == "gdi.output_changed output=" + kA + " from=1920,0 1920x1200 orientation=0 to=-1920,120 "
                     "1920x1200 orientation=0");
        CHECK(cap.gdiFrames.size() == 2 && cap.droppedFrames == 1);  // the copy from the old place is not handed out
        cap.duplicateFailures = 1;
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "gdi" && sameRect(cap.rect, DesktopRect{-1920, 120, 1920, 1200}));
        CHECK(cap.acquire(err) == 1 && !cap.gdiFrames.empty() &&
              sameRect(cap.gdiFrames.back(), DesktopRect{-1920, 120, 1920, 1200}));
    }
    // \\.\DISPLAY2 on another monitor, same place and mode.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        CHECK(cap.open(err) && cap.backend == "gdi");
        CHECK(cap.acquire(err) == 1);
        OutputEntry swapped = a();
        swapped.targets = {mOther};
        cap.outs = {swapped, b()};
        CHECK(cap.acquire(err) == -1);
        CHECK(err == "gdi.output_monitor output=" + kA + " from=target=" + targetText(mA) +
                     " to=target=" + targetText(mOther));
        CHECK(cap.gdiFrames.size() == 1 && cap.droppedFrames == 1);
        cap.now += reopen.failed(err);
        CHECK(!cap.open(err) && err.find("gdi.no_output pinned=" + kA) != npos);
        CHECK(cap.gdiFrames.size() == 1 && cap.primaryOpens == 0);
    }
    // Cloned onto a second monitor: the source's monitors changed.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        CHECK(cap.open(err) && cap.backend == "gdi");
        OutputEntry cloned = a();
        cloned.targets = {mA, mB};
        cap.outs = {cloned};
        CHECK(cap.acquire(err) == -1 && err.find("gdi.output_monitor output=" + kA) == 0);
    }
    // Gone, and the monitors no longer read.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        CHECK(cap.open(err) && cap.backend == "gdi");
        cap.displayConfigError = "display_config.query err=31";
        CHECK(cap.acquire(err) == -1 && err == "gdi.output_unverified output=" + kA + " from=target=" +
                                                   targetText(mA) + " to=targets_unread");
        cap.displayConfigError.clear();
        cap.outs = {b()};
        CHECK(cap.acquire(err) == -1 && err == "gdi.output_lost output=" + kA);
        CHECK(cap.droppedFrames == 2 && cap.gdiFrames.empty());
    }
    // Nothing changed: frames.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        CHECK(cap.open(err) && cap.backend == "gdi" && cap.device == kA);
        for (int i = 0; i < 10; ++i) CHECK(cap.acquire(err) == 1);
        CHECK(cap.gdiFrames.size() == 10 && cap.droppedFrames == 0);
    }
    // The monitors not read at open nor later (review of #100 r4): before,
    // two unread lists passed as the same monitors and GDI gave frames, so a
    // device of the same name on another monitor at the same place and size
    // passed too. Now no GDI open and no frame while they stay unread; the
    // pin holds no monitor either (DDA opened while they were not read), so
    // since review of #100 r5 neither DDA nor GDI finds it on a reopen
    // (dda.output_unverified, gdi.output_unverified ... target=unknown).
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        cap.displayConfigError = "display_config.query err=31";
        cap.outs = {a(), b()};
        CHECK(cap.open(err) && cap.backend == "dda");
        CHECK(cap.choice.pinned() && !cap.choice.knowsMonitors());
        CHECK(cap.choice.pinText() == kA + " luid=0x5a5a target=unknown");
        reopen.succeeded();
        cap.duplicateFailures = 1000;
        for (int i = 0; i < DdaRecovery::kRetries; ++i) {
            cap.now += reopen.failed(err.empty() ? "dda.acquire DXGI_ERROR_ACCESS_LOST" : err);
            CHECK(!cap.open(err) && err.find("dda.retry=") != npos);
            CHECK(err.find("dda.output_unverified want=first pinned=" + kA + " luid=0x5a5a target=unknown have=") == 0);
        }
        for (int i = 0; i < 20; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err));
            CHECK(err.find("dda.output_unverified want=first pinned=" + kA) == 0);
            CHECK(err.find("; gdi.output_unverified pinned=" + kA + " luid=0x5a5a target=unknown") != npos);
            CHECK(cap.backend == "none" && cap.gdiFrames.empty());  // nothing open, no frame
        }
        CHECK(cap.ddaOpens == 1 && cap.duplicateFailures == 1000);  // DuplicateOutput never even tried
        CHECK(cap.gdiOpens == 0 && cap.primaryOpens == 0 && cap.gdiFrames.empty() && cap.droppedFrames == 0);
        CHECK(reopen.failed(err) == std::chrono::milliseconds(1000));  // waits at the backoff's cap, not a busy loop
    }
}

// gdiOpenCheck(), gdiFrameCheck() and equalTargets() on their own.
static void testGdiOutputChecks() {
    using namespace twoMonitors;
    GdiOutputState g{true, 1920, 0, 1920, 1200, 0, {mA}, ""};
    CHECK(gdiOpenCheck(a(), "", g).empty());
    CHECK(gdiFrameCheck(kA, g, g).empty());
    GdiOutputState gone;
    CHECK(gdiOpenCheck(a(), "", gone) == "gdi.output_lost output=" + kA);
    CHECK(gdiFrameCheck(kA, g, gone) == "gdi.output_lost output=" + kA);
    // Each part of the rectangle.
    for (int i = 0; i < 4; ++i) {
        GdiOutputState m = g;
        (i == 0 ? m.left : i == 1 ? m.top : i == 2 ? m.width : m.height) += 1;
        CHECK(gdiOpenCheck(a(), "", m).find("gdi.output_moved output=" + kA) == 0);
        CHECK(gdiFrameCheck(kA, g, m).find("gdi.output_changed output=" + kA) == 0);
    }
    // Turned in place (a square output keeps its rectangle): the frame
    // check sees the orientation.
    GdiOutputState turned = g;
    turned.orientation = 2;  // DMDO_180
    CHECK(gdiFrameCheck(kA, g, turned) == "gdi.output_changed output=" + kA +
                                              " from=1920,0 1920x1200 orientation=0 to=1920,0 1920x1200 orientation=2");
    // Targets: the device path case-blind, any order; EDID ids, target id
    // and adapter compared; a target naming no monitor equal to itself
    // (nothing changed), not to another.
    DisplayTarget lower = mA;
    for (char& c : lower.monitor) c = char(std::tolower(static_cast<unsigned char>(c)));
    CHECK(equalTarget(mA, lower));
    DisplayTarget edid = mA;
    edid.edidIds = true;
    edid.edidManufacturer = 0x6836;
    CHECK(!equalTarget(mA, edid));
    DisplayTarget otherId = mA;
    otherId.id = 4359;
    CHECK(!equalTarget(mA, otherId));
    DisplayTarget otherLuid = mA;
    otherLuid.adapterLuid = 0x7777;
    CHECK(!equalTarget(mA, otherLuid));
    const DisplayTarget vm{0x1111, 1, ""}, vm2{0x1111, 2, ""};
    CHECK(equalTarget(vm, vm) && !sameTarget(vm, vm) && !equalTarget(vm, vm2));
    CHECK(equalTargets({mA, mB}, {mB, mA}) && equalTargets({}, {}));
    CHECK(!equalTargets({mA, mB}, {mA, mA}) && !equalTargets({mA}, {mA, mA}) && !equalTargets({mA}, {}));
    // Each target on one side is matched once: a monitor listed twice does not stand for another.
    CHECK(!equalTargets({mA, mA}, {mA, mB}) && !equalTargets({mB, mB}, {mA, mB}));
    // Review of #100 r4: a read that does not say which monitors, unread
    // (the display paths could not be read) or none (no path from the
    // device), on either side or both, is gdi.output_unverified: never
    // passed as the same monitors.
    const std::string err31 = "display_config.query err=31";
    GdiOutputState unread = g;
    unread.targets.clear();
    unread.targetsError = err31;
    GdiOutputState none = g;
    none.targets.clear();
    OutputEntry noTargets = a();
    noTargets.targets.clear();
    const std::string ua = "gdi.output_unverified output=" + kA;
    const std::string tA = "target=" + targetText(mA);
    CHECK(gdiTargetsKnown({mA}, "") && !gdiTargetsKnown({}, "") && !gdiTargetsKnown({}, err31) &&
          !gdiTargetsKnown({mA}, err31));
    CHECK(gdiOpenCheck(a(), "", unread) == ua + " dxgi=" + tA + " gdi=targets_unread");
    CHECK(gdiOpenCheck(a(), "", none) == ua + " dxgi=" + tA + " gdi=target=none");
    CHECK(gdiOpenCheck(noTargets, err31, g) == ua + " dxgi=targets_unread gdi=" + tA);
    CHECK(gdiOpenCheck(noTargets, "", g) == ua + " dxgi=target=none gdi=" + tA);
    CHECK(gdiOpenCheck(noTargets, err31, unread) == ua + " dxgi=targets_unread gdi=targets_unread");
    CHECK(gdiOpenCheck(noTargets, "", none) == ua + " dxgi=target=none gdi=target=none");
    CHECK(gdiOpenCheck(noTargets, err31, none).find(ua) == 0 && gdiOpenCheck(noTargets, "", unread).find(ua) == 0);
    CHECK(gdiOpenCheck(a(), err31, g).find(ua) == 0);  // the list's read failed, its targets kept: not trusted
    CHECK(gdiFrameCheck(kA, g, unread) == ua + " from=" + tA + " to=targets_unread");
    CHECK(gdiFrameCheck(kA, g, none) == ua + " from=" + tA + " to=target=none");
    CHECK(gdiFrameCheck(kA, unread, unread) == ua + " from=targets_unread to=targets_unread");
    CHECK(gdiFrameCheck(kA, none, none) == ua + " from=target=none to=target=none");
    CHECK(gdiFrameCheck(kA, unread, g).find(ua) == 0 && gdiFrameCheck(kA, none, g).find(ua) == 0);
    // Moved or gone is said first, as before.
    GdiOutputState unreadMoved = unread;
    unreadMoved.left = 0;
    CHECK(gdiOpenCheck(a(), "", unreadMoved).find("gdi.output_moved") == 0);
    CHECK(gdiFrameCheck(kA, g, unreadMoved).find("gdi.output_changed") == 0);
    CHECK(gdiFrameCheck(kA, g, GdiOutputState{}) == "gdi.output_lost output=" + kA);
}

// Review of #100 r4: GDI on the pinned output while Windows does not say
// which monitors the output's source is on (QueryDisplayConfig fails, or
// lists no path from that device). Each frame then is dropped and each
// reopen fails (gdi.output_unverified), never GDI on the primary screen or
// another output; once a read says the same monitors again, frames come
// from the output's place. Before, an unread or empty list on both reads
// passed as the same monitors. A pin made while none was read holds no
// monitor (review of #100 r5): no read can show it is that output, so no
// frame until the next stream, however the reads come back.
static void testGdiOutputUnverified() {
    using namespace twoMonitors;
    const auto npos = std::string::npos;
    const std::string err31 = "display_config.query err=31";
    // Lost mid-stream (the query fails), back after some reopens.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        CHECK(cap.open(err) && cap.backend == "gdi" && cap.device == kA);
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1 && cap.acquire(err) == 1 && cap.gdiFrames.size() == 2);
        cap.displayConfigError = err31;
        CHECK(cap.acquire(err) == -1);
        CHECK(err == "gdi.output_unverified output=" + kA + " from=target=" + targetText(mA) + " to=targets_unread");
        CHECK(cap.gdiFrames.size() == 2 && cap.droppedFrames == 1);
        // The list's targets are unread too, so the pin (A's monitor) is not
        // found: no open at all, never another output.
        cap.duplicateFailures = 1000;
        for (int i = 0; i < 8; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && cap.backend == "none");
            CHECK(err.find("gdi.no_output pinned=" + kA) != npos);
        }
        CHECK(cap.gdiFrames.size() == 2 && cap.gdiOpens == 1 && cap.primaryOpens == 0);
        // Read again: GDI on A, the frames from A's place.
        cap.displayConfigError.clear();
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "gdi" && cap.device == kA);
        CHECK(sameRect(cap.rect, DesktopRect{1920, 0, 1920, 1200}));
        CHECK(cap.gdiState.targetsError.empty() && cap.gdiState.targets.size() == 1 &&
              !cap.gdiState.targets.empty() && sameTarget(cap.gdiState.targets[0], mA));
        for (int i = 0; i < 5; ++i) CHECK(cap.acquire(err) == 1);
        CHECK(cap.gdiFrames.size() == 7 && cap.droppedFrames == 1);
        CHECK(sameRect(cap.gdiFrames.back(), DesktopRect{1920, 0, 1920, 1200}));
    }
    // The query works but lists no path from the device: the same.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        CHECK(cap.open(err) && cap.backend == "gdi");
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1);
        OutputEntry bare = a();
        bare.targets.clear();
        cap.outs = {bare, b()};
        CHECK(cap.acquire(err) == -1);
        CHECK(err == "gdi.output_unverified output=" + kA + " from=target=" + targetText(mA) + " to=target=none");
        CHECK(cap.gdiFrames.size() == 1 && cap.droppedFrames == 1);
        cap.duplicateFailures = 1000;
        for (int i = 0; i < 3; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("gdi.no_output pinned=" + kA) != npos);
        }
        CHECK(cap.gdiFrames.size() == 1 && cap.primaryOpens == 0);
        cap.outs = {a(), b()};
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "gdi" && cap.device == kA);
        CHECK(cap.acquire(err) == 1 && cap.gdiFrames.size() == 2);
    }
    // No path from the device from the start, or unread from the start (the
    // pin holds no monitor: DDA opened while none was listed or read).
    // Review of #100 r5: no DDA nor GDI open (dda.output_unverified,
    // gdi.output_unverified), and still none once A is listed on its
    // monitor and DuplicateOutput works, since nothing shows it is the
    // monitor the stream started on; the next stream starts afresh.
    for (const bool unread : {false, true}) {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        OutputEntry bare = a();
        bare.targets.clear();
        cap.outs = {bare, b()};
        if (unread) {
            cap.displayConfigError = err31;
            cap.outs = {a(), b()};
        }
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
        CHECK(cap.choice.pinText() == kA + " luid=0x5a5a target=unknown");
        reopen.succeeded();
        cap.duplicateFailures = 1000;
        err = "dda.acquire DXGI_ERROR_ACCESS_LOST";
        for (int i = 0; i < DdaRecovery::kRetries; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("dda.output_unverified want=first pinned=" + kA) == 0);
        }
        for (int i = 0; i < 5; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err));
            CHECK(err.find("; gdi.output_unverified pinned=" + kA + " luid=0x5a5a target=unknown") != npos);
        }
        CHECK(cap.gdiOpens == 0 && cap.gdiFrames.empty() && cap.primaryOpens == 0);
        cap.outs = {a(), b()};
        cap.displayConfigError.clear();
        cap.duplicateFailures = 0;  // DDA would open now
        for (int i = 0; i < 5; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("gdi.output_unverified pinned=" + kA) != npos);
        }
        CHECK(cap.ddaOpens == 1 && cap.gdiOpens == 0 && cap.gdiFrames.empty() && cap.ddaFrames == 0);
        cap.choice.newStream();
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
        CHECK(cap.choice.pinText() == kA + " luid=0x5a5a target=" + targetText(mA));
        CHECK(cap.acquire(err) == 1 && cap.ddaFrames == 1 && cap.primaryOpens == 0);
    }
    // Back, but A's device is now on another monitor at the same place and
    // size (swapped while unread): the pin is A's monitor, so still no
    // frame; A's monitor back: frames.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        toGdiOpen(cap, reopen);
        CHECK(cap.open(err) && cap.backend == "gdi");
        reopen.succeeded();
        cap.displayConfigError = err31;
        CHECK(cap.acquire(err) == -1 && err.find("gdi.output_unverified") == 0);
        OutputEntry swapped = a();
        swapped.targets = {mOther};
        cap.outs = {swapped, b()};
        cap.displayConfigError.clear();
        cap.duplicateFailures = 1000;
        for (int i = 0; i < 4; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("gdi.no_output pinned=" + kA) != npos);
        }
        CHECK(cap.gdiFrames.empty() && cap.gdiOpens == 1 && cap.primaryOpens == 0);
        cap.outs = {a(), b()};
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.device == kA && cap.acquire(err) == 1 && cap.gdiFrames.size() == 1);
    }
}

// Review of #100 r3, point 2: a takeover, another viewer's session while
// the stream runs. Driven as host_main.cpp's stream loop drives capture:
// planSession() on each pass with the session that holds the stream; on
// restartCapture capture closes and newStream(); a failed open waits its
// ReopenBackoff; a lost capture closes and opens again; going idle closes
// capture and newStream(). The real OutputChoice and autoFallback() decide
// in FakeAutoCapture.
struct FakeStreamLoop {
    FakeAutoCapture cap;
    OutputSpec spec;  // --capture-output; First: none
    bool streaming = false, open = false;
    uint64_t gen = 0;
    ReopenBackoff reopen;
    int restarts = 0, frames = 0;
    std::string err;

    explicit FakeStreamLoop(const OutputSpec& s = OutputSpec{}) : spec(s) { cap.choice.set(s); }
    // One pass while session g holds the stream: true when a frame came.
    bool pass(uint64_t g) {
        const SessionPlan p = planSession(streaming, gen, g, spec);
        if (p.newSession) {
            streaming = true;
            if (p.restartCapture) {
                open = false;
                cap.choice.newStream();
                reopen = ReopenBackoff{};
                ++restarts;
            }
            gen = g;
        }
        if (!open) {
            if (!cap.open(err)) {
                cap.now += reopen.failed(err);
                return false;
            }
            open = true;
        }
        if (cap.acquire(err) != 1) {
            open = false;
            cap.now += reopen.failed(err);
            return false;
        }
        reopen.succeeded();
        ++frames;
        return true;
    }
    void lost() { open = false; }  // ACCESS_LOST: the next pass opens again
    void idle() {
        if (!streaming) return;
        streaming = false;
        open = false;
        cap.choice.newStream();
        reopen = ReopenBackoff{};
    }
};

static void testTakeoverPin() {
    using namespace twoMonitors;
    const auto npos = std::string::npos;
    OutputSpec named;
    CHECK(parseOutputSpec(kA, named));
    // planSession() on its own.
    {
        const OutputSpec first;
        SessionPlan p = planSession(false, 0, 1, first);
        CHECK(p.newSession && !p.takeover && p.restartCapture);  // the first session
        p = planSession(true, 1, 1, first);
        CHECK(!p.newSession && !p.takeover && !p.restartCapture);  // the same session
        p = planSession(true, 1, 2, first);
        CHECK(p.newSession && p.takeover && p.restartCapture);  // a takeover
        p = planSession(false, 1, 2, first);
        CHECK(p.newSession && !p.takeover && p.restartCapture);  // after idle
        p = planSession(true, 1, 2, named);
        CHECK(p.newSession && p.takeover && !p.restartCapture);  // --capture-output: kept
        p = planSession(false, 0, 1, named);
        CHECK(p.newSession && !p.takeover && !p.restartCapture);
    }
    // Viewer 1's stream keeps to A; A goes; viewer 1 waits for it (the
    // stream's pin, review of #100 r2). Viewer 2 takes over: capture starts
    // again on the first output as it is now, B, at once. Before, the
    // takeover went on with viewer 1's pin and waited for A for good.
    {
        FakeStreamLoop loop;
        loop.cap.outs = {a(), b()};
        CHECK(loop.pass(1) && loop.cap.device == kA && loop.cap.choice.pinned());
        CHECK(loop.pass(1) && loop.restarts == 1);
        loop.cap.outs = {b()};
        loop.lost();
        for (int i = 0; i < 20; ++i) CHECK(!loop.pass(1));
        CHECK(loop.err.find("gdi.no_output pinned=" + kA) != npos);
        CHECK(loop.cap.choice.pinText().find(kA) == 0 && loop.restarts == 1);
        CHECK(loop.pass(2));  // the takeover
        CHECK(loop.cap.backend == "dda" && loop.cap.device == kB && loop.restarts == 2);
        CHECK(loop.cap.choice.pinText().find(kB) == 0);
        for (int i = 0; i < 5; ++i) CHECK(loop.pass(2) && loop.cap.device == kB);
        CHECK(loop.restarts == 2);  // the same session: no more restarts
        // A comes back: viewer 2's stream keeps to B.
        loop.cap.outs = {a(), b()};
        loop.lost();
        CHECK(loop.pass(2) && loop.cap.device == kB);
    }
    // A takeover while capture runs fine: the new viewer's stream starts on
    // the first output as DXGI lists it now, not on the output the last
    // viewer's stream had because it was first then.
    {
        FakeStreamLoop loop;
        loop.cap.outs = {a(), b()};
        CHECK(loop.pass(7) && loop.cap.device == kA);
        loop.cap.outs = {b(), a()};
        loop.lost();
        CHECK(loop.pass(7) && loop.cap.device == kA);  // viewer 1: still A
        CHECK(loop.pass(8) && loop.cap.device == kB && loop.restarts == 2);  // viewer 2: the first output now
        loop.idle();  // and after idle, as before
        loop.cap.outs = {a(), b()};
        CHECK(loop.pass(9) && loop.cap.device == kA && loop.restarts == 3);
    }
    // --capture-output: the takeover keeps the named output's pin, so the
    // new viewer waits for that output, never B in its place.
    {
        FakeStreamLoop loop(named);
        loop.cap.outs = {b(), a()};
        CHECK(loop.pass(1) && loop.cap.device == kA && loop.cap.choice.pinned());
        loop.cap.outs = {b()};
        loop.lost();
        CHECK(!loop.pass(1));
        for (int i = 0; i < 20; ++i) CHECK(!loop.pass(2) && loop.cap.device.empty());
        CHECK(loop.restarts == 0 && loop.cap.choice.pinText().find(kA) == 0);
        CHECK(loop.err.find("dda.no_output want=" + kA + " pinned=" + kA) == 0);
        loop.cap.outs = {b(), a()};
        CHECK(loop.pass(2) && loop.cap.device == kA);
    }
}

// Review of #100 r5: the monitors were not read when DDA first opened, so
// the pin holds only the adapter LUID and the GDI device name. After a
// loss A's device name is on another monitor (A's connector, at A's place
// and size) and DuplicateOutput works on it. Before, find() took that
// device on a reopen, DDA opened on it and GDI's check passed too, so the
// stream went on from another monitor. Now neither DDA nor GDI opens:
// no frame, whether the recovery's read says which monitor or not, and
// none when A's own monitor comes back, since nothing shows it is the
// monitor the stream started on. The next stream starts afresh.
static void testUnverifiedPin() {
    using namespace twoMonitors;
    using namespace std::chrono;
    const auto npos = std::string::npos;
    const std::string err31 = "display_config.query err=31";
    const std::string pin = kA + " luid=0x5a5a target=unknown";
    for (const bool readAfter : {true, false}) {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        cap.displayConfigError = err31;  // the first open: the topology unread
        cap.outs = {a(), b()};
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
        CHECK(cap.choice.pinned() && !cap.choice.knowsMonitors() && cap.choice.pinText() == pin);
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1 && cap.acquire(err) == 1 && cap.ddaFrames == 2);
        // Lost; A's device name now on another monitor, same place and size.
        OutputEntry other = a();
        other.targets = {mOther};
        cap.outs = {other, b()};
        if (readAfter) cap.displayConfigError.clear();
        cap.duplicateFailures = 0;  // DuplicateOutput would work on it
        err = "dda.acquire DXGI_ERROR_ACCESS_LOST";
        for (int i = 0; i < DdaRecovery::kRetries; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && cap.backend == "none");
            CHECK(err.find("dda.output_unverified want=first pinned=" + pin + " have=") == 0);
            CHECK(err.find(" dda.retry=" + std::to_string(i + 1)) != npos);
        }
        for (int i = 0; i < 20; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && cap.backend == "none");
            CHECK(err.find("dda.output_unverified want=first pinned=" + pin) == 0);
            CHECK(err.find("; gdi.output_unverified pinned=" + pin) != npos);
            CHECK(cap.acquire(err) == -1);  // nothing open: no frame
        }
        CHECK(cap.ddaOpens == 1 && cap.gdiOpens == 0 && cap.primaryOpens == 0);
        CHECK(cap.ddaFrames == 2 && cap.gdiFrames.empty());
        CHECK(reopen.failed(err) == milliseconds(1000));  // waits at the backoff's cap, not a busy loop
        // A's monitor back: still no frame.
        cap.outs = {a(), b()};
        cap.displayConfigError.clear();
        for (int i = 0; i < 3; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("gdi.output_unverified pinned=" + pin) != npos);
        }
        CHECK(cap.ddaOpens == 1 && cap.gdiOpens == 0 && cap.ddaFrames == 2);
        // The next stream: the first output as it is then, pinned with its monitor.
        cap.choice.newStream();
        CHECK(!cap.choice.pinned());
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
        CHECK(cap.choice.knowsMonitors() && cap.choice.pinText() == kA + " luid=0x5a5a target=" + targetText(mA));
        CHECK(cap.acquire(err) == 1 && cap.ddaFrames == 3);
    }
    // In the stream loop: viewer 1's stream stays paused; a new session
    // (planSession() restartCapture) starts afresh on the first output.
    {
        FakeStreamLoop loop;
        loop.cap.displayConfigError = err31;
        loop.cap.outs = {a(), b()};
        CHECK(loop.pass(1) && loop.cap.device == kA && loop.cap.choice.pinText() == pin);
        OutputEntry other = a();
        other.targets = {mOther};
        loop.cap.outs = {other, b()};
        loop.cap.displayConfigError.clear();
        loop.lost();
        for (int i = 0; i < 30; ++i) CHECK(!loop.pass(1));
        CHECK(loop.err.find("gdi.output_unverified pinned=" + pin) != npos);
        CHECK(loop.frames == 1 && loop.cap.ddaFrames == 1 && loop.restarts == 1 && loop.cap.gdiOpens == 0);
        CHECK(loop.pass(2) && loop.restarts == 2);  // the takeover: a new stream
        CHECK(loop.cap.backend == "dda" && loop.cap.device == kA && loop.cap.choice.knowsMonitors());
        CHECK(loop.cap.choice.pinText() == kA + " luid=0x5a5a target=" + targetText(mOther));
    }
}

// Review of #100 r6: a pin on a target with no monitor device path (forced,
// or a driver that gives no monitor device; EDID codes alone name a model,
// not a monitor) holds only a connector: the adapter and the target id,
// which another monitor plugged into that connector has too. Before, a
// reopen took the same target id as the pinned one (equalTargets()): DDA
// opened on it, or GDI once DDA's retries were spent, and the stream went on
// from whatever monitor was there. Now that pin knows no monitor
// (knowsMonitors()): after a loss target 7 comes back as before, with EDID
// codes, or with a device path, and neither DDA nor GDI opens, whether
// DuplicateOutput works or not; no frame comes until the next stream
// (dda.output_unverified, gdi.output_unverified). The virtual displays
// Morris streams from have a path: testVirtualDisplayReopen.
static void testSameTargetIdUnverified() {
    using namespace twoMonitors;
    using namespace std::chrono;
    const auto npos = std::string::npos;
    const DisplayTarget bare{kLuid, 7, ""};
    const std::string pin = kA + " luid=0x5a5a target=" + targetText(bare);
    DisplayTarget edid = bare;  // the same connector, EDID codes read, no path
    edid.edidIds = true;
    edid.edidManufacturer = 0xac10;
    edid.edidProduct = 0x41a2;
    DisplayTarget path = bare;  // a path now: which monitor is there, not that it is the one the stream had
    path.monitor = "\\\\?\\DISPLAY#AUS27A1#5&1a2b&0&UID7" + kGuid;
    // sameTargets() on its own: the same monitors in any order, each once;
    // never a target with no path, not even against itself.
    CHECK(sameTargets({mA, mB}, {mB, mA}) && sameTargets({mA}, {mA}) && sameTargets({}, {}));
    CHECK(!sameTargets({mA, mB}, {mA, mA}) && !sameTargets({mA, mA}, {mA, mB}) && !sameTargets({mA}, {mA, mA}));
    CHECK(!sameTargets({mA}, {}) && !sameTargets({mA}, {mOther}) && !sameTargets({path}, {mOther}));
    CHECK(!sameTargets({bare}, {bare}) && !sameTargets({edid}, {edid}) && !sameTargets({mA, bare}, {mA, bare}));
    CHECK(equalTargets({bare}, {bare}) && equalTargets({mA, bare}, {mA, bare}));  // what passed before r6
    for (const DisplayTarget& back : {bare, edid, path}) {
        for (const bool ddaWorks : {true, false}) {
            FakeAutoCapture cap;
            ReopenBackoff reopen;
            std::string err;
            OutputEntry vm = a();
            vm.targets = {bare};
            cap.outs = {vm, b()};
            CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA);
            CHECK(cap.choice.pinned() && !cap.choice.knowsMonitors() && cap.choice.pinText() == pin);
            reopen.succeeded();
            CHECK(cap.acquire(err) == 1 && cap.ddaFrames == 1);
            // Lost (a rotation, a desktop switch); target 7 again, at A's
            // place and size; DuplicateOutput works on it or keeps failing.
            vm.targets = {back};
            cap.outs = {vm, b()};
            cap.duplicateFailures = ddaWorks ? 0 : 1000;
            err = "dda.acquire DXGI_ERROR_ACCESS_LOST";
            for (int i = 0; i < DdaRecovery::kRetries; ++i) {
                cap.now += reopen.failed(err);
                CHECK(!cap.open(err) && cap.backend == "none");
                CHECK(err.find("dda.output_unverified want=first pinned=" + pin + " have=") == 0);
                CHECK(err.find(" dda.retry=" + std::to_string(i + 1)) != npos);
            }
            for (int i = 0; i < 20; ++i) {  // DDA's retries spent: GDI's turn, and still nothing
                cap.now += reopen.failed(err);
                CHECK(!cap.open(err) && cap.backend == "none");
                CHECK(err.find("dda.output_unverified want=first pinned=" + pin) == 0);
                CHECK(err.find("; gdi.output_unverified pinned=" + pin) != npos);
                CHECK(cap.acquire(err) == -1);  // nothing open: no frame
            }
            CHECK(cap.ddaOpens == 1 && cap.gdiOpens == 0 && cap.primaryOpens == 0);
            CHECK(cap.ddaFrames == 1 && cap.gdiFrames.empty());
            CHECK(reopen.failed(err) == milliseconds(1000));  // waits at the backoff's cap, not a busy loop
            // The next stream: the first output as it is then.
            cap.choice.newStream();
            cap.duplicateFailures = 0;
            CHECK(cap.open(err) && cap.backend == "dda" && cap.device == kA && cap.ddaOpens == 2);
            CHECK(cap.choice.knowsMonitors() == identifiesMonitor(back));
            CHECK(cap.acquire(err) == 1 && cap.ddaFrames == 2);
        }
    }
    // A clone with one target that names no monitor: the same targets come
    // back, and the other one's path does not vouch for that connector.
    {
        FakeAutoCapture cap;
        ReopenBackoff reopen;
        std::string err;
        OutputEntry clone = a();
        clone.targets = {mA, bare};
        cap.outs = {clone, b()};
        CHECK(cap.open(err) && cap.backend == "dda" && cap.choice.pinned() && !cap.choice.knowsMonitors());
        reopen.succeeded();
        err = "dda.acquire DXGI_ERROR_ACCESS_LOST";
        for (int i = 0; i < DdaRecovery::kRetries + 5; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("dda.output_unverified want=first pinned=" + kA) == 0);
        }
        CHECK(err.find("; gdi.output_unverified pinned=" + kA) != npos);
        CHECK(cap.ddaOpens == 1 && cap.gdiOpens == 0 && cap.primaryOpens == 0);
    }
    // In the stream loop: the very output the stream started on, back
    // after a loss, gives no frame; the takeover's new stream starts again.
    {
        FakeStreamLoop loop;
        OutputEntry vm = a();
        vm.targets = {bare};
        loop.cap.outs = {vm, b()};
        CHECK(loop.pass(1) && loop.cap.device == kA && loop.cap.choice.pinText() == pin);
        loop.lost();
        for (int i = 0; i < 30; ++i) CHECK(!loop.pass(1));
        CHECK(loop.err.find("gdi.output_unverified pinned=" + pin) != npos);
        CHECK(loop.frames == 1 && loop.restarts == 1 && loop.cap.ddaOpens == 1 && loop.cap.gdiOpens == 0);
        CHECK(loop.pass(2) && loop.restarts == 2);  // the takeover: a new stream
        CHECK(loop.cap.backend == "dda" && loop.cap.device == kA && loop.frames == 2);
    }
}

// The virtual displays Morris streams from, with the targets Windows gave
// them on win01 (review of #100 r6; the host's log, 2026-12-01): Hyper-V's
// display, \\.\DISPLAY1 on target 0x5c4e:5527112 with monitor MSH062E (the
// GitHub windows-host runner's Hyper-V display has the same path and
// codes), and the Parsec virtual display, \\.\DISPLAY2 on target
// 0xe1b8:256 with monitor PSCCDD0. Places, sizes and adapter names are made
// up. Both targets have a monitor device path, so the stream pins its
// monitor, with --capture-output \\.\DISPLAY2 (as win01's host runs) or
// without, and r6 does not pause them: a rotation reopens DDA on it, the
// turn read from the output (no flag); once DDA's retries are spent GDI
// opens on it and gives frames, and the probe brings DDA back. Another
// monitor on the same target id is not taken for it.
namespace win01 {
const std::string kGuid = "#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
const DisplayTarget kHyperV{0x5c4e, 5527112, "\\\\?\\DISPLAY#MSH062E#5&1a097cd8&0&UID5527112" + kGuid, true, 0x6836,
                            0x062e};
const DisplayTarget kVdd{0xe1b8, 256, "\\\\?\\DISPLAY#PSCCDD0#1&28a6823a&0&UID256" + kGuid, true, 0x6342, 0xcdd0};
const std::string kHyperVName = "\\\\.\\DISPLAY1", kVddName = "\\\\.\\DISPLAY2";
inline OutputEntry hyperV(int w = 1920, int h = 1080) {
    return OutputEntry{"Microsoft Hyper-V Video", kHyperVName, true, 0, 0, w, h, 0x5c4e, {kHyperV}};
}
inline OutputEntry vdd(int w = 1920, int h = 1080) {
    return OutputEntry{"Parsec Virtual Display Adapter", kVddName, true, 1920, 0, w, h, 0xe1b8, {kVdd}};
}
}  // namespace win01

static void testVirtualDisplayReopen() {
    using namespace win01;
    const auto npos = std::string::npos;
    CHECK(identifiesMonitor(kHyperV) && identifiesMonitor(kVdd));
    OutputSpec named;
    CHECK(parseOutputSpec(kVddName, named));
    struct Case {
        OutputSpec spec;
        std::vector<OutputEntry> landscape, portrait;  // DXGI's list before and after the turn
        std::string device;
        DisplayTarget target;
    };
    const Case cases[] = {
        // win01's host: --capture-output \\.\DISPLAY2.
        {named, {hyperV(), vdd()}, {vdd(1080, 1920), hyperV()}, kVddName, kVdd},
        // No --capture-output, the VDD listed first; after the turn DXGI lists Hyper-V's first.
        {OutputSpec{}, {vdd(), hyperV()}, {hyperV(), vdd(1080, 1920)}, kVddName, kVdd},
        // Hyper-V's display alone (the VDD unplugged, as on the CI runner).
        {OutputSpec{}, {hyperV()}, {hyperV(1080, 1920)}, kHyperVName, kHyperV},
    };
    for (const Case& k : cases) {
        FakeAutoCapture cap;
        cap.choice.set(k.spec);
        ReopenBackoff reopen;
        std::string err;
        cap.outs = k.landscape;
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == k.device);
        CHECK(cap.choice.pinned() && cap.choice.knowsMonitors());
        CHECK(cap.choice.pinText() == upperAscii(k.device) + " luid=" + luidText(k.target.adapterLuid) +
                                          " target=" + targetText(k.target));
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1);
        // Turned to portrait: the duplication is lost, DXGI lists the
        // outputs again, DuplicateOutput fails once and then works.
        cap.outs = k.portrait;
        cap.duplicateFailures = 1;
        err = "dda.acquire DXGI_ERROR_ACCESS_LOST";
        cap.now += reopen.failed(err);
        CHECK(!cap.open(err) && err.find("dda.duplicate") == 0 && err.find(" dda.retry=1") != npos);
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == k.device);
        CHECK(cap.rect.width == 1080 && cap.rect.height == 1920);
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1);
        // And back: DDA again at once.
        cap.outs = k.landscape;
        cap.now += reopen.failed("dda.acquire DXGI_ERROR_ACCESS_LOST");
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == k.device);
        CHECK(cap.rect.width == 1920 && cap.rect.height == 1080);
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1);
        // Turned again and DuplicateOutput keeps failing: past DDA's
        // retries GDI opens on that output (not the primary screen), with
        // frames at its new size; then the probe brings DDA back.
        cap.outs = k.portrait;
        cap.duplicateFailures = DdaRecovery::kRetries + 1;
        err = "dda.acquire DXGI_ERROR_ACCESS_LOST";
        for (int i = 0; i < DdaRecovery::kRetries; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("dda.duplicate") == 0);
        }
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "gdi" && cap.device == k.device && cap.primaryOpens == 0);
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1 && cap.acquire(err) == 1 && cap.gdiFrames.size() == 2);
        CHECK(cap.gdiFrames.back().width == 1080 && cap.gdiFrames.back().height == 1920 && cap.droppedFrames == 0);
        cap.now += cap.recovery.probeWait();
        CHECK(cap.acquire(err) == -1 && err == "gdi.dda_probe");
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == k.device);
        reopen.succeeded();
        CHECK(cap.acquire(err) == 1);
        CHECK(cap.ddaOpens == 4 && cap.gdiOpens == 1 && cap.ddaFrames == 4);
        // Another monitor on the same target id (another device path): not
        // it, DDA or GDI; the pinned monitor back: DDA again.
        std::vector<OutputEntry> other = k.portrait;
        for (OutputEntry& e : other)
            if (e.device == k.device)
                e.targets[0].monitor = "\\\\?\\DISPLAY#AUS27A1#5&1a2b&0&UID" + std::to_string(e.targets[0].id) + kGuid;
        cap.outs = other;
        err = "dda.acquire DXGI_ERROR_ACCESS_LOST";
        for (int i = 0; i < DdaRecovery::kRetries + 5; ++i) {
            cap.now += reopen.failed(err);
            CHECK(!cap.open(err) && err.find("dda.no_output want=") == 0);
            CHECK(err.find(" pinned=" + upperAscii(k.device)) != npos);
        }
        CHECK(err.find("; gdi.no_output pinned=" + upperAscii(k.device)) != npos);
        CHECK(cap.ddaOpens == 4 && cap.gdiOpens == 1);
        cap.outs = k.portrait;
        cap.now += reopen.failed(err);
        CHECK(cap.open(err) && cap.backend == "dda" && cap.device == k.device && cap.ddaOpens == 5);
        CHECK(cap.acquire(err) == 1);
    }
}

// DdaGeometry on its own: the first frame may differ from the mode (the
// staging copy is remade), a later one may not.
static void testGeometry() {
    DdaGeometry g;
    g.open(Rotation::R270, 1920, 1200, DesktopRect{-1200, 0, 1200, 1920});
    CHECK(g.width() == 1200 && g.height() == 1920);
    CHECK(g.desktopRect().left == -1200 && g.desktopRect().top == 0);
    CHECK(g.frame(1920, 1200) == DdaGeometry::Frame::Same);
    CHECK(g.frame(1920, 1200) == DdaGeometry::Frame::Same);
    CHECK(g.frame(1200, 1920) == DdaGeometry::Frame::ModeChanged);
    CHECK(g.sourceWidth() == 1920 && g.width() == 1200);

    g.open(Rotation::R90, 1920, 1200, DesktopRect{0, 0, 1200, 1920});
    CHECK(g.frame(1920, 1080) == DdaGeometry::Frame::Resized);  // the first frame has the last word
    CHECK(g.sourceWidth() == 1920 && g.sourceHeight() == 1080 && g.width() == 1080 && g.height() == 1920);
    CHECK(g.desktopRect().width == 1080 && g.desktopRect().height == 1920);
    CHECK(g.frame(1920, 1080) == DdaGeometry::Frame::Same);

    StreamFollow f;
    StreamFollow::Change c = f.take(1920, 1080, DesktopRect{0, 0, 1920, 1080});
    CHECK(c.size && c.desktop);
    c = f.take(1920, 1080, DesktopRect{0, 0, 1920, 1080});
    CHECK(!c.size && !c.desktop);
    c = f.take(1920, 1080, DesktopRect{1920, 0, 1920, 1080});
    CHECK(!c.size && c.desktop);
    c = f.take(1080, 1920, DesktopRect{1920, 0, 1080, 1920});
    CHECK(c.size && c.desktop);
    CHECK(f.width() == 1080 && f.height() == 1920);
}

// How long a turn takes (one extra pass over the picture on a rotated
// output only). Printed, not checked: CI machines differ.
static void bench() {
    const struct {
        Rotation r;
        int srcW, srcH;
    } cases[] = {{Rotation::R0, 1920, 1200},  {Rotation::R90, 1920, 1200}, {Rotation::R180, 1920, 1200},
                 {Rotation::R270, 1920, 1200}, {Rotation::R270, 2560, 1600}, {Rotation::R90, 3840, 2160}};
    for (const auto& c : cases) {
        const size_t pitch = size_t(c.srcW) * 4;
        std::vector<uint8_t> src(pitch * size_t(c.srcH), 0x5A), dst;
        int w = 0, h = 0;
        rotatedSize(c.r, c.srcW, c.srcH, w, h);
        dst.resize(size_t(w) * 4 * size_t(h));
        const int n = c.srcW * c.srcH > 4'000'000 ? 5 : 20;
        rotateBgra(c.r, src.data(), c.srcW, c.srcH, pitch, dst.data(), size_t(w) * 4);  // warm
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < n; ++i) rotateBgra(c.r, src.data(), c.srcW, c.srcH, pitch, dst.data(), size_t(w) * 4);
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / n;
        // The copy of the turned picture into the capture thread's grab
        // that CapturedFrame::turnInto saves (review of #100).
        std::vector<uint8_t> grab(dst.size());
        std::memcpy(grab.data(), dst.data(), dst.size());  // warm
        const auto t1 = std::chrono::steady_clock::now();
        for (int i = 0; i < n; ++i) std::memcpy(grab.data(), dst.data(), dst.size());
        const double copyMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count() / n;
        std::printf("bench.rotate rotation=%s source=%dx%d picture=%dx%d ms_per_frame=%.2f saved_copy_ms=%.2f\n",
                    name(c.r), c.srcW, c.srcH, w, h, ms, copyMs);
    }
}

// One line per test with its checks, for the CI log.
static void run(const char* testName, void (*test)()) {
    const int checks = gChecks, failures = gFailures;
    test();
    std::printf("%s %s: %d checks\n", gFailures == failures ? "PASS" : "FAIL", testName, gChecks - checks);
}

int main() {
    run("testRotationFromDxgi", testRotationFromDxgi);
    run("testCorners", testCorners);
    run("testPixels", testPixels);
    run("testPointer", testPointer);
    run("testGeometry", testGeometry);
    run("testMidSession", testMidSession);
    run("testSameConnection", testSameConnection);
    run("testDdaRetry", testDdaRetry);
    run("testOutputReorder", testOutputReorder);
    run("testOutputMissing", testOutputMissing);
    run("testRetryExhaustionSameOutput", testRetryExhaustionSameOutput);
    run("testOutputPinScope", testOutputPinScope);
    run("testGdiOutputBetweenReads", testGdiOutputBetweenReads);
    run("testGdiOutputMidStream", testGdiOutputMidStream);
    run("testGdiOutputChecks", testGdiOutputChecks);
    run("testGdiOutputUnverified", testGdiOutputUnverified);
    run("testTakeoverPin", testTakeoverPin);
    run("testUnverifiedPin", testUnverifiedPin);
    run("testSameTargetIdUnverified", testSameTargetIdUnverified);
    run("testVirtualDisplayReopen", testVirtualDisplayReopen);
    bench();
    std::printf("%s: %d checks, %d failed\n", gFailures ? "FAIL" : "OK", gChecks, gFailures);
    return gFailures ? 1 : 0;
}
