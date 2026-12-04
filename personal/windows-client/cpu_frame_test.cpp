// Console unit test for the CPU (GDI) presenter frame (cpu_frame.hpp). No Win32.
// 1. Layout rules: display aperture, SPS crop hint, whole surface, and the
//    bounds check that keeps every NV12 read inside the buffer.
// 2. The lab case from issue #93: a viewer without a D3D11 video device
//    starts its CPU presenter at 3712x2088, then the decoder's stream change
//    brings the real size (1728x1088 surface, 1080 rows shown). A 6x4
//    colour grid is drawn into the NV12 buffer and read back from the BGRA
//    picture, like the lab's screen grid check (PASS needs 0.75).
// 3. The race behind it (lab r2): the host answers the viewer's video
//    config before its first frame on the first session after a host start,
//    so remote_size is 0x0 on one connect and 1728x1080 on the next one to
//    the same host. Both starts have to end in the same picture.
// 4. The display area (Pepper r1 on PR #96): the picture can start away from
//    the top-left corner (aperture offset), and the pan/scan aperture counts
//    only when MF_MT_PAN_SCAN_ENABLED is set. The grid is drawn at an offset,
//    even and odd, inside a surface with a black border, and read back.
#include "cpu_frame.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace jl;

static int gFailures = 0;

static void expect(bool ok, const char* what, int line) {
    if (!ok) {
        ++gFailures;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}
#define EXPECT(cond) expect((cond), #cond, __LINE__)

namespace {

struct Rgb { int r, g, b; };

// 24 distinct colours, one per grid cell (6 columns x 4 rows).
std::vector<Rgb> gridColours() {
    static const int kLevels[] = {40, 128, 216};
    std::vector<Rgb> out;
    for (int r : kLevels)
        for (int g : kLevels)
            for (int b : kLevels) {
                if (out.size() == 24) return out;
                if (r == g && g == b) continue;  // skip the greys
                out.push_back({r, g, b});
            }
    return out;
}

constexpr int kCols = 6;
constexpr int kRows = 4;

int clampByte(double v) { return v < 0 ? 0 : (v > 255 ? 255 : static_cast<int>(v + 0.5)); }

// BT.709 limited range, the inverse of Nv12ToBgra's maths.
void toYuv(const Rgb& c, int* y, int* u, int* v) {
    *y = clampByte(16 + (46.742 * c.r + 157.243 * c.g + 15.874 * c.b) / 256.0);
    *u = clampByte(128 + (-25.765 * c.r - 86.674 * c.g + 112.439 * c.b) / 256.0);
    *v = clampByte(128 + (112.439 * c.r - 102.129 * c.g - 10.310 * c.b) / 256.0);
}

Rgb cellColour(uint32_t x, uint32_t y, uint32_t picW, uint32_t picH) {
    static const std::vector<Rgb> colours = gridColours();
    if (x >= picW || y >= picH) return {0, 0, 0};  // alignment rows below the picture
    const uint32_t col = x * kCols / picW;
    const uint32_t row = y * kRows / picH;
    return colours[row * kCols + col];
}

// Writes the grid picture (picW x picH) into an NV12 surface with the given
// stride and storage height, at the front of `buf`. Returns the valid length.
size_t writeGrid(std::vector<uint8_t>& buf, uint32_t picW, uint32_t picH,
                 uint32_t stride, uint32_t storageH) {
    Nv12Layout l{picW, picH, stride, storageH};
    const size_t len = nv12BufferBytes(l);
    if (buf.size() < len) buf.resize(len, 0);
    uint8_t* uvPlane = buf.data() + static_cast<size_t>(stride) * storageH;
    for (uint32_t y = 0; y < storageH; ++y) {
        for (uint32_t x = 0; x < stride; ++x) {
            int Y, U, V;
            toYuv(cellColour(x, y, picW, picH), &Y, &U, &V);
            buf[static_cast<size_t>(y) * stride + x] = static_cast<uint8_t>(Y);
            if ((y % 2) == 0 && (x % 2) == 0 && x + 1 < stride) {
                uint8_t* uv = uvPlane + static_cast<size_t>(y / 2) * stride + x;
                uv[0] = static_cast<uint8_t>(U);
                uv[1] = static_cast<uint8_t>(V);
            }
        }
    }
    return len;
}

// The grid picture (picW x picH) at (ox, oy) inside a surface with the given
// stride and storage height; everything around it is black. Returns the
// valid length.
size_t writeGridAt(std::vector<uint8_t>& buf, uint32_t picW, uint32_t picH, uint32_t ox, uint32_t oy,
                   uint32_t stride, uint32_t storageH) {
    Nv12Layout l{picW, picH, stride, storageH};
    const size_t len = nv12BufferBytes(l);
    if (buf.size() < len) buf.resize(len, 0);
    auto colourAt = [&](uint32_t x, uint32_t y) -> Rgb {
        if (x < ox || y < oy) return {0, 0, 0};
        return cellColour(x - ox, y - oy, picW, picH);
    };
    uint8_t* uvPlane = buf.data() + static_cast<size_t>(stride) * storageH;
    for (uint32_t y = 0; y < storageH; ++y) {
        for (uint32_t x = 0; x < stride; ++x) {
            int Y, U, V;
            toYuv(colourAt(x, y), &Y, &U, &V);
            buf[static_cast<size_t>(y) * stride + x] = static_cast<uint8_t>(Y);
            if ((y % 2) == 0 && (x % 2) == 0 && x + 1 < stride) {
                uint8_t* uv = uvPlane + static_cast<size_t>(y / 2) * stride + x;
                uv[0] = static_cast<uint8_t>(U);
                uv[1] = static_cast<uint8_t>(V);
            }
        }
    }
    return len;
}

// Cells whose centre pixel in the BGRA picture matches the grid colour.
int gridMatches(const Nv12ToBgra& f) {
    static const std::vector<Rgb> colours = gridColours();
    const uint32_t w = f.width(), h = f.height();
    if (!f.hasPicture() || w == 0 || h == 0) return 0;
    int matches = 0;
    for (int row = 0; row < kRows; ++row)
        for (int col = 0; col < kCols; ++col) {
            const uint32_t x = static_cast<uint32_t>((col * 2 + 1) * w / (kCols * 2));
            const uint32_t y = static_cast<uint32_t>((row * 2 + 1) * h / (kRows * 2));
            const uint8_t* p = f.bgra().data() + (static_cast<size_t>(y) * w + x) * 4;
            const Rgb& want = colours[row * kCols + col];
            if (std::abs(p[2] - want.r) <= 24 && std::abs(p[1] - want.g) <= 24 &&
                std::abs(p[0] - want.b) <= 24)
                ++matches;
        }
    return matches;
}

// The CPU decoder's output buffers are allocated for its initial size
// (MfCpuDecoder::drain: max(cbSize, width * height * 3 / 2)), so reads past
// the valid length land in zeroed, still-allocated memory: green in NV12.
std::vector<uint8_t> decoderBuffer(uint32_t initW, uint32_t initH) {
    return std::vector<uint8_t>(static_cast<size_t>(initW) * initH * 3 / 2, 0);
}

void testLayoutRules() {
    // The lab stream: 1728x1080 in a 1728x1088 surface, no aperture, SPS crop known.
    EXPECT((cpuNv12Layout(1728, 1088, 1728, 0, 0, 1728, 1080) == Nv12Layout{1728, 1080, 1728, 1088}));
    // An aperture wins, also over the SPS hint, and keeps the decoder's stride.
    EXPECT((cpuNv12Layout(1920, 1088, 1920, 1920, 1080, 0, 0) == Nv12Layout{1920, 1080, 1920, 1088}));
    EXPECT((cpuNv12Layout(1920, 1088, 2048, 1920, 1080, 1918, 1078) == Nv12Layout{1920, 1080, 2048, 1088}));
    // An aperture larger than the surface is ignored.
    EXPECT((cpuNv12Layout(1728, 1088, 1728, 3712, 2088, 0, 0) == Nv12Layout{1728, 1088, 1728, 1088}));
    // The first output type, before the stream change: the SPS size is far
    // from the 3712x2088 surface, so it is not a crop and the surface is kept.
    EXPECT((cpuNv12Layout(3712, 2088, 3712, 0, 0, 1728, 1080) == Nv12Layout{3712, 2088, 3712, 2088}));
    // No stride in the type: the frame width.
    EXPECT((cpuNv12Layout(1024, 768, 0, 0, 0, 0, 0) == Nv12Layout{1024, 768, 1024, 768}));

    EXPECT(nv12LayoutUsable({1728, 1080, 1728, 1088}));
    // The 2ec2886 presenter after the stream change: 3712x2088 shown with a
    // 1728 stride and 1088 rows. Not usable: it reads past the buffer.
    EXPECT(!nv12LayoutUsable({3712, 2088, 1728, 1088}));
    EXPECT(!nv12LayoutUsable({1729, 1080, 1729, 1088}));  // last UV pair past the row
    EXPECT(nv12LayoutUsable({1729, 1080, 1744, 1088}));
    EXPECT(!nv12LayoutUsable({1728, 1089, 1728, 1088}));
    EXPECT(!nv12LayoutUsable({0, 1080, 1728, 1088}));
    EXPECT(nv12BufferBytes({1728, 1080, 1728, 1088}) == size_t{1728} * 1632);
    EXPECT(nv12BufferBytes({1728, 1081, 1728, 1081}) == size_t{1728} * (1081 + 541));
}

// One stream change at the CPU fallback, then the grid read back.
void runStreamChange(const char* name, uint32_t surfW, uint32_t surfH, uint32_t stride,
                     uint32_t apW, uint32_t apH, uint32_t spsW, uint32_t spsH,
                     uint32_t wantW, uint32_t wantH) {
    const uint32_t initW = 3712, initH = 2088;  // viewer_options.hpp default, remote_size=0x0
    Nv12ToBgra f;
    f.setLayout(cpuNv12Layout(initW, initH, initW, 0, 0, spsW, spsH));
    const bool resized = f.setLayout(cpuNv12Layout(surfW, surfH, stride, apW, apH, spsW, spsH));
    std::vector<uint8_t> buf = decoderBuffer(initW, initH);
    const size_t len = writeGrid(buf, wantW, wantH, stride, surfH);
    const bool converted = f.convert(buf.data(), len);
    const int matches = gridMatches(f);
    std::printf("cpu %s: surface %ux%u stride %u aperture %ux%u sps %ux%u -> picture %ux%u "
                "converted=%d grid=%d/24 (%.2f)\n",
                name, surfW, surfH, stride, apW, apH, spsW, spsH, f.width(), f.height(),
                converted ? 1 : 0, matches, matches / 24.0);
    EXPECT(resized);
    EXPECT(converted);
    EXPECT(f.width() == wantW);
    EXPECT(f.height() == wantH);
    EXPECT(nv12BufferBytes(f.layout()) <= len);
    EXPECT(matches * 4 >= 24 * 3);  // the lab's PASS line, 0.75
    EXPECT(matches == 24);
}

void testStreamChanges() {
    runStreamChange("laptop host 1728x1080", 1728, 1088, 1728, 0, 0, 1728, 1080, 1728, 1080);
    runStreamChange("vm host 1920x1080 aperture", 1920, 1088, 1920, 1920, 1080, 1920, 1080, 1920, 1080);
    runStreamChange("vm host 1024x768", 1024, 768, 1024, 0, 0, 1024, 768, 1024, 768);
    runStreamChange("padded stride", 1728, 1088, 1792, 0, 0, 1728, 1080, 1728, 1080);
}

// A host restart at another size: the picture follows the second change too.
void testSecondChange() {
    Nv12ToBgra f;
    f.setLayout(cpuNv12Layout(3712, 2088, 3712, 0, 0, 0, 0));
    std::vector<uint8_t> buf = decoderBuffer(3712, 2088);
    f.setLayout(cpuNv12Layout(1728, 1088, 1728, 0, 0, 1728, 1080));
    EXPECT(f.convert(buf.data(), writeGrid(buf, 1728, 1080, 1728, 1088)));
    EXPECT(gridMatches(f) == 24);
    const bool resized = f.setLayout(cpuNv12Layout(1920, 1088, 1920, 1920, 1080, 1728, 1080));
    EXPECT(resized);
    EXPECT(!f.hasPicture());  // nothing old is drawn at the new size
    EXPECT(f.convert(buf.data(), writeGrid(buf, 1920, 1080, 1920, 1088)));
    EXPECT(f.width() == 1920 && f.height() == 1080);
    EXPECT(gridMatches(f) == 24);
    // Same size, new stride only: not a resize, the picture stays.
    EXPECT(!f.setLayout(cpuNv12Layout(1920, 1088, 2048, 1920, 1080, 0, 0)));
    EXPECT(f.hasPicture());
}

// Lab r2, laptop host -> Hyper-V viewer, the same 1728x1080 stream twice:
//  - connect 1: video.negotiated remote_size=1728x1080, decoder.output
//    1728x1080 then 1728x1088, FIRST_PRESENT 1728x1080 (grid 1.0);
//  - after a host restart: remote_size=0x0 (the host answered before its
//    first frame), decoder.output 3712x2088 then 1728x1088, FIRST_PRESENT
//    3712x2088 on 2ec2886 (grid 0.38).
// The presenter follows the decoder's output types, so where it starts does
// not matter: both end at 1728x1080 with the whole grid.
void testStartSizeRace() {
    struct Start {
        const char* name;
        uint32_t initW, initH;  // what startCpu() is built with
    };
    const Start starts[] = {{"remote_size=1728x1080", 1728, 1080}, {"remote_size=0x0 (default 3712x2088)", 3712, 2088}};
    for (const Start& st : starts) {
        Nv12ToBgra f;
        // The decoder's first output type is its starting size; the stream's
        // SPS (1728x1080) is known from the first keyframe.
        f.setLayout(cpuNv12Layout(st.initW, st.initH, st.initW, 0, 0, 1728, 1080));
        // MF_E_TRANSFORM_STREAM_CHANGE: the 16-row aligned surface.
        f.setLayout(cpuNv12Layout(1728, 1088, 1728, 0, 0, 1728, 1080));
        // MfCpuDecoder::drain sizes its buffers for the starting size or the
        // sample, whichever is larger.
        std::vector<uint8_t> buf = decoderBuffer(st.initW > 1728 ? st.initW : 1728, st.initH > 1088 ? st.initH : 1088);
        const size_t len = writeGrid(buf, 1728, 1080, 1728, 1088);
        const bool converted = f.convert(buf.data(), len);
        const int matches = gridMatches(f);
        std::printf("cpu start %s: picture %ux%u converted=%d grid=%d/24 (%.2f)\n", st.name, f.width(), f.height(),
                    converted ? 1 : 0, matches, matches / 24.0);
        EXPECT(converted);
        EXPECT(f.width() == 1728 && f.height() == 1080);
        EXPECT(f.layout().storageHeight == 1088);
        EXPECT(matches == 24);
    }
}

Nv12Area areaAt(int32_t x, int32_t y, int32_t w, int32_t h) {
    Nv12Area a;
    a.present = true;
    a.x = x;
    a.y = y;
    a.w = w;
    a.h = h;
    return a;
}

// Which display area is the picture: the Media Foundation rule.
void testApertureRule() {
    const Nv12Area pan = areaAt(240, 0, 1440, 1080);
    const Nv12Area minDisp = areaAt(0, 4, 1920, 1080);
    const Nv12Area geo = areaAt(8, 8, 1904, 1072);
    Nv12Area got;

    Nv12Apertures a;
    EXPECT(pickNv12Area(a, &got) == Nv12AreaSource::None);
    EXPECT(!got.present);

    // Pan/scan present but not enabled: never used (2ec2886..5c2204b took it
    // when it was the only aperture).
    a.panScan = pan;
    EXPECT(pickNv12Area(a, &got) == Nv12AreaSource::None);
    a.geometric = geo;
    EXPECT(pickNv12Area(a, &got) == Nv12AreaSource::Geometric);
    EXPECT(got.x == 8 && got.y == 8 && got.w == 1904 && got.h == 1072);
    a.minimumDisplay = minDisp;
    EXPECT(pickNv12Area(a, &got) == Nv12AreaSource::MinimumDisplay);
    EXPECT(got.x == 0 && got.y == 4 && got.w == 1920 && got.h == 1080);

    // Pan/scan enabled: it wins over the others.
    a.panScanEnabled = true;
    EXPECT(pickNv12Area(a, &got) == Nv12AreaSource::PanScan);
    EXPECT(got.x == 240 && got.y == 0 && got.w == 1440 && got.h == 1080);
    // Enabled without a pan/scan aperture: the minimum display one.
    a.panScan = Nv12Area{};
    EXPECT(pickNv12Area(a, &got) == Nv12AreaSource::MinimumDisplay);
}

// The area's offset is kept in the layout and bounds-checked with it.
void testOffsetLayout() {
    EXPECT((cpuNv12Layout(1920, 1088, 1920, areaAt(0, 8, 1920, 1080), 0, 0) ==
            Nv12Layout{1920, 1080, 1920, 1088, 0, 8}));
    EXPECT((cpuNv12Layout(1408, 800, 1408, areaAt(64, 36, 1280, 720), 1280, 720) ==
            Nv12Layout{1280, 720, 1408, 800, 64, 36}));
    // Offset plus size past the surface, or a negative offset: ignored, the
    // whole surface is shown.
    EXPECT((cpuNv12Layout(1920, 1088, 1920, areaAt(8, 8, 1920, 1080), 0, 0) ==
            Nv12Layout{1920, 1088, 1920, 1088, 0, 0}));
    EXPECT((cpuNv12Layout(1920, 1088, 1920, areaAt(0, 16, 1920, 1080), 0, 0) ==
            Nv12Layout{1920, 1088, 1920, 1088, 0, 0}));
    EXPECT((cpuNv12Layout(1920, 1088, 1920, areaAt(-2, 0, 1280, 720), 0, 0) ==
            Nv12Layout{1920, 1088, 1920, 1088, 0, 0}));

    EXPECT(nv12LayoutUsable({1280, 720, 1408, 800, 64, 36}));
    EXPECT(nv12LayoutUsable({1280, 720, 1408, 800, 128, 80}));   // right and bottom edges exactly
    EXPECT(!nv12LayoutUsable({1280, 720, 1408, 800, 128, 81}));  // one row past the surface
    EXPECT(!nv12LayoutUsable({1280, 720, 1408, 800, 129, 80}));  // the last UV pair past the row
    EXPECT(nv12LayoutUsable({1279, 720, 1408, 800, 129, 80}));   // odd offset, odd width, fits
}

// An offset picture converted from its offset: the whole grid, no black
// border, also for an odd offsetX (the chroma pair of an even column).
void runOffsetPicture(const char* name, uint32_t surfW, uint32_t surfH, uint32_t stride, const Nv12Apertures& ap,
                      uint32_t picW, uint32_t picH, uint32_t ox, uint32_t oy) {
    Nv12Area area;
    const Nv12AreaSource source = pickNv12Area(ap, &area);
    Nv12ToBgra f;
    f.setLayout(cpuNv12Layout(3712, 2088, 3712, 0, 0, 0, 0));
    f.setLayout(cpuNv12Layout(surfW, surfH, stride, area, 0, 0));
    std::vector<uint8_t> buf = decoderBuffer(3712, 2088);
    const size_t len = writeGridAt(buf, picW, picH, ox, oy, stride, surfH);
    const bool converted = f.convert(buf.data(), len);
    const int matches = gridMatches(f);
    // The corners of the BGRA picture are picture pixels, not the border.
    bool cornersLit = converted;
    if (converted) {
        const uint32_t w = f.width(), h = f.height();
        const uint32_t xs[] = {0, w - 1}, ys[] = {0, h - 1};
        for (uint32_t y : ys)
            for (uint32_t x : xs) {
                const uint8_t* p = f.bgra().data() + (static_cast<size_t>(y) * w + x) * 4;
                if (p[0] < 20 && p[1] < 20 && p[2] < 20) cornersLit = false;
            }
    }
    std::printf("cpu offset %s: surface %ux%u stride %u area %s %dx%d+%d+%d -> picture %ux%u+%u+%u "
                "converted=%d grid=%d/24 corners_lit=%d\n",
                name, surfW, surfH, stride, nv12AreaSourceName(source), area.w, area.h, area.x, area.y,
                f.width(), f.height(), f.layout().offsetX, f.layout().offsetY, converted ? 1 : 0, matches,
                cornersLit ? 1 : 0);
    EXPECT(converted);
    EXPECT(f.width() == picW && f.height() == picH);
    EXPECT(f.layout().offsetX == ox && f.layout().offsetY == oy);
    EXPECT(matches == 24);
    EXPECT(cornersLit);
}

void testOffsetPictures() {
    Nv12Apertures centred;
    centred.minimumDisplay = areaAt(64, 36, 1280, 720);
    runOffsetPicture("minimum display, even offset", 1408, 800, 1408, centred, 1280, 720, 64, 36);
    Nv12Apertures odd;
    odd.geometric = areaAt(33, 7, 1279, 719);
    runOffsetPicture("geometric only, odd offset", 1408, 800, 1408, odd, 1279, 719, 33, 7);
    Nv12Apertures topCrop;
    topCrop.minimumDisplay = areaAt(0, 8, 1920, 1080);
    runOffsetPicture("8 rows cropped at the top", 1920, 1088, 2048, topCrop, 1920, 1080, 0, 8);
    Nv12Apertures panOn;
    panOn.panScanEnabled = true;
    panOn.panScan = areaAt(240, 0, 1440, 1080);
    panOn.minimumDisplay = areaAt(0, 0, 1920, 1080);
    runOffsetPicture("pan/scan enabled", 1920, 1088, 1920, panOn, 1440, 1080, 240, 0);
    // Pan/scan aperture present but not enabled: the whole 1920x1080 picture
    // is shown, not the 1440-wide window into it.
    Nv12Apertures panOff;
    panOff.panScan = areaAt(240, 0, 1440, 1080);
    panOff.minimumDisplay = areaAt(0, 0, 1920, 1080);
    runOffsetPicture("pan/scan present, not enabled", 1920, 1088, 1920, panOff, 1920, 1080, 0, 0);
}

// Short buffers and unusable layouts are refused, nothing is read.
void testRefusals() {
    Nv12ToBgra f;
    f.setLayout(cpuNv12Layout(1728, 1088, 1728, 0, 0, 1728, 1080));
    std::vector<uint8_t> buf = decoderBuffer(3712, 2088);
    const size_t len = writeGrid(buf, 1728, 1080, 1728, 1088);
    EXPECT(!f.convert(buf.data(), len - 1));
    EXPECT(!f.hasPicture());
    EXPECT(!f.convert(nullptr, len));
    Nv12ToBgra bad;
    bad.setLayout({3712, 2088, 1728, 1088});
    EXPECT(!bad.convert(buf.data(), buf.size()));
    EXPECT(!bad.hasPicture());
}

}  // namespace

int main() {
    testLayoutRules();
    testStreamChanges();
    testSecondChange();
    testStartSizeRace();
    testRefusals();
    testApertureRule();
    testOffsetLayout();
    testOffsetPictures();
    if (gFailures) {
        std::printf("%d check(s) FAILED\n", gFailures);
        return 1;
    }
    std::printf("all cpu frame tests passed\n");
    return 0;
}
