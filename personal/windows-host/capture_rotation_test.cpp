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
//    reopen, the pointer mapping moved), in the same viewer session, through
//    0 -> 90 -> 180 -> 270 -> 0; a mode change that comes without
//    ACCESS_LOST (a frame of another size) loses capture instead of
//    stretching the old one;
//  - a timing line: one turn of a 1920 x 1200 portrait panel and others.
// Exit 0 when every check passes.

#include "capture_rotation.hpp"
#include "capture_output.hpp"  // ReopenBackoff
#include "host_protocol.hpp"   // DesktopRect, normToDesktop

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
                store(scan.data() + pitch * size_t(sy) + size_t(sx) * 4, marker ? 0xFFFF00FFu : desktopPixel(x, y));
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
// new size and desktop rectangle followed, the same session all along.
static void testMidSession() {
    FakeDisplay d;
    FakeCapture cap;
    ReopenBackoff reopen;
    StreamFollow follow;
    std::string err;
    const int sessionId = 7;  // the viewer's session: nothing here may end it
    int session = sessionId, encoderOpens = 0, desktopMoves = 0, keyframesOwed = 0;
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
        CHECK(session == sessionId);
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
    CHECK(session == sessionId);

    // A value DXGI does not define: the open fails, nothing is guessed.
    d.dxgi = 9;
    CHECK(!cap.open(d, err) && err == "dda.rotation_unknown");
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
        std::printf("bench.rotate rotation=%s source=%dx%d picture=%dx%d ms_per_frame=%.2f\n", name(c.r), c.srcW,
                    c.srcH, w, h, ms);
    }
}

int main() {
    testRotationFromDxgi();
    testCorners();
    testPixels();
    testPointer();
    testGeometry();
    testMidSession();
    bench();
    std::printf("%s: %d checks, %d failed\n", gFailures ? "FAIL" : "OK", gChecks, gFailures);
    return gFailures ? 1 : 0;
}
