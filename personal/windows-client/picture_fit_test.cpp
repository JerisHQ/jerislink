// Console unit test for how the CPU (GDI) presenter scales the picture
// (picture_fit.hpp). No Win32.
// 1. Where the picture goes: the lab case is a 1920x1080 host picture in a
//    1920x1009 client area, drawn 1793x1009 at x=63.
// 2. pictureScale(): Average whenever the picture is drawn smaller than it
//    is (even by one row), Nearest at its own size or larger.
// 3. Why: a model of the two GDI modes on one picture row. Nearest pixel
//    (pixel-centre sampling, as COLORONCOLOR) of 1920 columns into 1793
//    never reads 127 of them, among them the column the upright of a '+'
//    sat on in the lab (picture column 899, drawn column 839|840): the '+'
//    read as '-'. Averaging the columns each drawn pixel covers (as
//    HALFTONE) keeps close to half of any 1-pixel stroke or more (a
//    stroke split evenly over two drawn columns: 0.5 / (1920 / 1793) = 0.47).
#include "picture_fit.hpp"

#include <algorithm>
#include <cstdio>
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

bool same(const FitRect& r, int x, int y, int w, int h) { return r.x == x && r.y == y && r.w == w && r.h == h; }

// Nearest pixel, pixel-centre sampling: drawn column d shows picture column
// floor((d + 0.5) * src / dst).
std::vector<int> nearestRow(const std::vector<int>& src, int dst) {
    const int n = static_cast<int>(src.size());
    std::vector<int> out(dst);
    for (int d = 0; d < dst; ++d) out[d] = src[std::min(n - 1, static_cast<int>((d + 0.5) * n / dst))];
    return out;
}

// Area average: drawn column d is the mean of the picture columns it covers.
std::vector<double> averageRow(const std::vector<int>& src, int dst) {
    const int n = static_cast<int>(src.size());
    const double k = static_cast<double>(n) / dst;
    std::vector<double> out(dst, 0.0);
    for (int d = 0; d < dst; ++d) {
        const double a = d * k, b = (d + 1) * k;
        double sum = 0.0;
        for (int s = static_cast<int>(a); s < n && s < b; ++s)
            sum += src[s] * (std::min<double>(b, s + 1) - std::max<double>(a, s));
        out[d] = sum / k;
    }
    return out;
}

void testFit() {
    EXPECT(same(fitPicture(1920, 1009, 1920, 1080), 63, 0, 1793, 1009));
    EXPECT(same(fitPicture(1920, 1080, 1920, 1080), 0, 0, 1920, 1080));
    EXPECT(same(fitPicture(2560, 1440, 1920, 1080), 0, 0, 2560, 1440));
}

void testScale() {
    // The lab case: drawn smaller.
    EXPECT(pictureScale(fitPicture(1920, 1009, 1920, 1080), 1920, 1080) == PictureScale::Average);
    // Its own size and larger.
    EXPECT(pictureScale(fitPicture(1920, 1080, 1920, 1080), 1920, 1080) == PictureScale::Nearest);
    EXPECT(pictureScale(fitPicture(2560, 1440, 1920, 1080), 1920, 1080) == PictureScale::Nearest);
    EXPECT(pictureScale(fitPicture(1920, 1009, 1024, 768), 1024, 768) == PictureScale::Nearest);
    // One column or one row short is still smaller.
    EXPECT(pictureScale(fitPicture(1920, 1080, 1921, 1080), 1921, 1080) == PictureScale::Average);
    EXPECT(pictureScale(FitRect{0, 0, 1920, 1079}, 1920, 1080) == PictureScale::Average);
    EXPECT(pictureScale(FitRect{0, 0, 1919, 1080}, 1920, 1080) == PictureScale::Average);
    // A tall picture in a wide window.
    EXPECT(pictureScale(fitPicture(1920, 1009, 1080, 1920), 1080, 1920) == PictureScale::Average);
    EXPECT(std::string(pictureScaleName(PictureScale::Average)) == "average");
    EXPECT(std::string(pictureScaleName(PictureScale::Nearest)) == "nearest");
}

void testStroke() {
    const int src = 1920, dst = 1793;

    // Columns nearest pixel never reads.
    std::vector<int> ids(src);
    for (int s = 0; s < src; ++s) ids[s] = s;
    const std::vector<int> read = nearestRow(ids, dst);
    std::vector<bool> seen(src, false);
    for (int s : read) seen[s] = true;
    const int skipped = static_cast<int>(std::count(seen.begin(), seen.end(), false));
    EXPECT(skipped == src - dst);
    EXPECT(!seen[899]);                // the lab's '+' upright
    EXPECT(read[839] == 898 && read[840] == 900);

    // Every 1-pixel stroke, at every picture column: nearest loses 127 of
    // them; averaging keeps close to half of each or more.
    int lostNearest = 0;
    double worstAverage = 1.0;
    for (int s = 0; s < src; ++s) {
        std::vector<int> row(src, 0);
        row[s] = 255;
        const std::vector<int> n = nearestRow(row, dst);
        if (*std::max_element(n.begin(), n.end()) == 0) ++lostNearest;
        const std::vector<double> a = averageRow(row, dst);
        worstAverage = std::min(worstAverage, *std::max_element(a.begin(), a.end()) / 255.0);
    }
    EXPECT(lostNearest == src - dst);
    EXPECT(worstAverage >= 0.46);
    std::printf("1920 -> 1793 columns: nearest skips %d, loses %d of %d 1-pixel strokes; average keeps >= %.2f of each\n",
                skipped, lostNearest, src, worstAverage);
}

}  // namespace

int main() {
    testFit();
    testScale();
    testStroke();
    if (gFailures) {
        std::printf("%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("picture_fit tests passed\n");
    return 0;
}
