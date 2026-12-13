// Console unit test for the CPU presenter's area-average scaler
// (picture_scale.hpp, review of #106 r5 item 3). No Win32.
// 1. The weights: each output pixel's sum to exactly 1 << 14, none
//    negative, and every pair the SSE2 path reads lies inside the source.
// 2. Against a double-precision area average: within 1.5 of it on random
//    pictures at the lab size (1920x1080 -> 1793x1008), the CI window size,
//    a portrait picture, 2:1, one pixel short, odd and tiny sizes, one axis
//    only, and drawn larger. The SSE2 path gives the same bytes as the
//    scalar path.
// 3. The '+' of the lab: every 1-pixel column stroke at 1920 -> 1793 and
//    every 1-pixel row stroke at 1080 -> 1008 keeps >= 0.46 of its strength
//    in one output pixel; a 1-pixel '+' at 14 neighbouring columns (one
//    whole skip cycle of nearest pixel, with the lab's column 899) keeps
//    its upright above and below the bar.
// 4. How long one 1920x1080 -> 1793x1008 scale takes (printed, not checked).
#include "picture_scale.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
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

using Picture = std::vector<uint8_t>;  // top-down BGRA, tightly packed

Picture randomPicture(int w, int h, uint32_t seed) {
    std::mt19937 rng(seed);
    Picture p(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < p.size(); ++i) p[i] = (i % 4 == 3) ? 255 : static_cast<uint8_t>(rng() & 0xFF);
    return p;
}

Picture scaled(const Picture& src, int sw, int sh, int dw, int dh, bool simd) {
    AreaScaler s;
    Picture out(static_cast<size_t>(dw) * dh * 4, 0);
    if (!s.prepare(sw, sh, dw, dh)) return {};
    s.scale(src.data(), static_cast<size_t>(sw) * 4, out.data(), static_cast<size_t>(dw) * 4, simd);
    return out;
}

// The coverage of source pixel s by output pixel d along one axis, as a
// fraction of d (exact rationals in doubles).
std::vector<std::vector<std::pair<int, double>>> coverage(int srcN, int dstN) {
    std::vector<std::vector<std::pair<int, double>>> out(static_cast<size_t>(dstN));
    const double k = static_cast<double>(srcN) / dstN;
    for (int d = 0; d < dstN; ++d) {
        const double a = d * k, b = (d + 1) * k;
        for (int s = static_cast<int>(a); s < srcN && s < b; ++s) {
            const double ov = std::min<double>(b, s + 1) - std::max<double>(a, s);
            if (ov > 0) out[static_cast<size_t>(d)].push_back({s, ov / k});
        }
    }
    return out;
}

void checkAxis(const AreaScaler::Axis& a, const std::string& label) {
    bool sums = true, nonNegative = true, inside = true;
    for (int d = 0; d < a.dstN; ++d) {
        int sum = 0;
        for (int k = 0; k < 2 * a.pairs; ++k) {
            const int16_t w = a.w[static_cast<size_t>(d) * 2 * a.pairs + k];
            sum += w;
            if (w < 0) nonNegative = false;
            if (w != 0 && a.start[static_cast<size_t>(d)] + k >= a.srcN) inside = false;
            if (w != 0 && k >= 2 * a.used[static_cast<size_t>(d)]) inside = false;
        }
        if (sum != AreaScaler::kOne) sums = false;
        if (a.pairsInside() && a.start[static_cast<size_t>(d)] + 2 * a.used[static_cast<size_t>(d)] > a.srcN) inside = false;
    }
    if (!sums || !nonNegative || !inside)
        std::printf("  %s: sums %d, non-negative %d, inside %d\n", label.c_str(), sums, nonNegative, inside);
    EXPECT(sums);
    EXPECT(nonNegative);
    EXPECT(inside);
}

void testSize(int sw, int sh, int dw, int dh, uint32_t seed) {
    const std::string label = std::to_string(sw) + "x" + std::to_string(sh) + " -> " + std::to_string(dw) + "x" +
                              std::to_string(dh);
    AreaScaler s;
    EXPECT(s.prepare(sw, sh, dw, dh));
    checkAxis(s.columns(), label + " columns");
    checkAxis(s.rows(), label + " rows");
    const Picture src = randomPicture(sw, sh, seed);
    const Picture scalar = scaled(src, sw, sh, dw, dh, false);
    const Picture simd = scaled(src, sw, sh, dw, dh, true);
    EXPECT(scalar == simd);
    // The double reference is slow at full size: check every row of small
    // pictures, and a band of rows of big ones.
    const bool big = static_cast<int64_t>(dw) * dh > 200000;
    const int rowStep = big ? 97 : 1;
    const auto cx = coverage(sw, dw), cy = coverage(sh, dh);
    double worst = 0.0;
    for (int y = 0; y < dh; y += rowStep)
        for (int x = 0; x < dw; ++x)
            for (int c = 0; c < 4; ++c) {
                double want = 0.0;
                for (const auto& [sy, wy] : cy[static_cast<size_t>(y)])
                    for (const auto& [sx, wx] : cx[static_cast<size_t>(x)])
                        want += wy * wx * src[(static_cast<size_t>(sy) * sw + sx) * 4 + c];
                worst = std::max(worst, std::fabs(want - scalar[(static_cast<size_t>(y) * dw + x) * 4 + c]));
            }
    EXPECT(worst <= 1.5);
    bool alpha = true;
    for (size_t i = 3; i < scalar.size(); i += 4) alpha = alpha && scalar[i] == 255;
    EXPECT(alpha);
    std::printf("%-24s pairs %d x %d, worst %.3f from the exact average, SSE2 %s\n", label.c_str(),
                s.columns().pairs, s.rows().pairs, worst,
                AreaScaler::simdAvailable() ? (scalar == simd ? "same bytes" : "DIFFERS") : "not built");
}

void testSizes() {
    testSize(1920, 1080, 1793, 1008, 1);  // the lab: 1920x1080 in a 1920x1009 client area
    testSize(1920, 1080, 1024, 576, 2);   // the CI runner's window
    testSize(1080, 1920, 392, 697, 3);    // portrait
    testSize(3840, 2160, 1920, 1080, 4);  // 2:1
    testSize(1921, 1081, 1920, 1080, 5);  // one short
    testSize(37, 23, 11, 7, 6);
    testSize(5, 5, 1, 1, 7);
    testSize(2, 2, 1, 1, 8);
    testSize(3, 1, 2, 1, 9);
    testSize(1, 3, 1, 2, 10);
    testSize(1000, 3, 999, 1, 11);
    testSize(7, 7, 7, 3, 12);  // rows only
    testSize(7, 7, 3, 7, 13);  // columns only
    testSize(100, 50, 150, 75, 14);  // drawn larger
    testSize(13, 9, 4, 3, 15);  // over 2:1, three or four taps
}

// A 1-pixel stroke of 255 on 0 at source column s, picture `src` wide and 2
// high, drawn `dst` wide: the strongest output pixel, as a fraction of 255.
double columnStroke(int src, int dst, int s, AreaScaler& sc, Picture& in, Picture& out) {
    std::fill(in.begin(), in.end(), 0);
    for (int y = 0; y < 2; ++y) in[(static_cast<size_t>(y) * src + s) * 4 + 1] = 255;
    sc.scale(in.data(), static_cast<size_t>(src) * 4, out.data(), static_cast<size_t>(dst) * 4);
    int best = 0;
    for (int x = 0; x < dst; ++x) best = std::max<int>(best, out[static_cast<size_t>(x) * 4 + 1]);
    return best / 255.0;
}

void testStrokes() {
    {
        const int src = 1920, dst = 1793;
        AreaScaler sc;
        sc.prepare(src, 2, dst, 2);
        Picture in(static_cast<size_t>(src) * 2 * 4), out(static_cast<size_t>(dst) * 2 * 4);
        double worst = 1.0;
        for (int s = 0; s < src; ++s) worst = std::min(worst, columnStroke(src, dst, s, sc, in, out));
        EXPECT(worst >= 0.46);
        const double lab = columnStroke(src, dst, 899, sc, in, out);
        EXPECT(lab >= 0.46);
        std::printf("1920 -> 1793 columns: every 1-pixel column stroke keeps >= %.3f (column 899: %.3f)\n", worst, lab);
    }
    {
        // Rows: a picture 2 wide, 1080 high, drawn 1008 high.
        const int src = 1080, dst = 1008;
        AreaScaler sc;
        sc.prepare(2, src, 2, dst);
        Picture in(static_cast<size_t>(src) * 2 * 4), out(static_cast<size_t>(dst) * 2 * 4);
        double worst = 1.0;
        for (int s = 0; s < src; ++s) {
            std::fill(in.begin(), in.end(), 0);
            in[(static_cast<size_t>(s) * 2) * 4 + 1] = 255;
            in[(static_cast<size_t>(s) * 2 + 1) * 4 + 1] = 255;
            sc.scale(in.data(), 8, out.data(), 8);
            int best = 0;
            for (int y = 0; y < dst; ++y) best = std::max<int>(best, out[(static_cast<size_t>(y) * 2) * 4 + 1]);
            worst = std::min(worst, best / 255.0);
        }
        EXPECT(worst >= 0.46);
        std::printf("1080 -> 1008 rows: every 1-pixel row stroke keeps >= %.3f\n", worst);
    }
}

// A white 1-pixel '+' (arms 6 pixels) on a dark grey field, centred at
// (cx, cy) of a 1920x1080 picture drawn 1793x1008. Above and below the bar,
// the drawn rows that cover the upright must each have a pixel that stands
// out from the field by >= 0.46 of the stroke's contrast: the upright is
// there, so the '+' does not read as '-'.
void testPlus() {
    const int sw = 1920, sh = 1080, dw = 1793, dh = 1008;
    const uint8_t field = 40, ink = 255;
    AreaScaler sc;
    sc.prepare(sw, sh, dw, dh);
    Picture in(static_cast<size_t>(sw) * sh * 4), out(static_cast<size_t>(dw) * dh * 4);
    int kept = 0, tried = 0;
    for (int cx = 893; cx < 907; ++cx) {
        const int cy = 540;
        for (size_t i = 0; i < in.size(); ++i) in[i] = (i % 4 == 3) ? 255 : field;
        auto ink1 = [&](int x, int y) {
            uint8_t* p = &in[(static_cast<size_t>(y) * sw + x) * 4];
            p[0] = p[1] = p[2] = ink;
        };
        for (int d = -6; d <= 6; ++d) {
            ink1(cx + d, cy);
            ink1(cx, cy + d);
        }
        sc.scale(in.data(), static_cast<size_t>(sw) * 4, out.data(), static_cast<size_t>(dw) * 4);
        // Drawn rows wholly above and below the bar's row, inside the upright.
        const double k = static_cast<double>(sh) / dh;
        bool upright = true;
        for (int sy : {cy - 5, cy - 3, cy + 3, cy + 5}) {
            const int dy = static_cast<int>(sy / k);
            int best = 0;
            for (int dx = static_cast<int>((cx - 3) / (static_cast<double>(sw) / dw));
                 dx <= static_cast<int>((cx + 3) / (static_cast<double>(sw) / dw)); ++dx)
                best = std::max<int>(best, out[(static_cast<size_t>(dy) * dw + dx) * 4 + 1] - field);
            if (best < 0.46 * (ink - field)) upright = false;
        }
        ++tried;
        if (upright) ++kept;
    }
    EXPECT(kept == tried);
    std::printf("1-pixel '+' at columns 893..906 (the lab's 899 among them): upright kept in %d of %d\n", kept, tried);
}

void timeLab() {
    const int sw = 1920, sh = 1080, dw = 1793, dh = 1008;
    const Picture src = randomPicture(sw, sh, 42);
    Picture out(static_cast<size_t>(dw) * dh * 4);
    AreaScaler sc;
    sc.prepare(sw, sh, dw, dh);
    for (bool simd : {true, false}) {
        if (simd && !AreaScaler::simdAvailable()) continue;
        std::vector<double> ms;
        for (int i = 0; i < 21; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            sc.scale(src.data(), static_cast<size_t>(sw) * 4, out.data(), static_cast<size_t>(dw) * 4, simd);
            ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        std::sort(ms.begin(), ms.end());
        std::printf("1920x1080 -> 1793x1008 %s: p50 %.2f ms, max %.2f ms (21 runs; printed, not checked)\n",
                    simd ? "SSE2" : "scalar", ms[ms.size() / 2], ms.back());
    }
}

}  // namespace

int main() {
    testSizes();
    testStrokes();
    testPlus();
    timeLab();
    if (gFailures) {
        std::printf("%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("picture_scale tests passed\n");
    return 0;
}
