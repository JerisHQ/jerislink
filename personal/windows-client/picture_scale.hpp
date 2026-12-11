// Windows viewer: the CPU presenter's area-average scaler (review of #106
// r5, item 3). The CPU (GDI) presenter used to scale the picture down with
// StretchDIBits HALFTONE inside WM_PAINT, on the UI thread with frameMu_
// held: one 1920x1080 -> 1793x1008 scale took 26.7 ms in the lab, over the
// 16.7 ms a frame has at 60 fps, and input waited behind it. This scales on
// the video thread instead, into a picture the size it is drawn, so WM_PAINT
// only copies it 1:1. No Win32: the tests run it anywhere.
//
// Area average, as HALFTONE: along each axis, output pixel d covers the
// source span [d * src / dst, (d + 1) * src / dst) and is the mean of the
// source pixels under it, each weighted by how much of it is covered. A
// 1-pixel stroke is never skipped: drawn k times smaller it keeps at least
// 0.5 / k of its strength in one output pixel (1920 -> 1793: 0.47), so the
// upright of a '+' stays.
//
// Separable: each output row is made from its source rows into one row of
// the source width, and then that row is scaled across. Weights are 14-bit
// fixed point, the weights of one output pixel summing to exactly 1 << 14.
// The SSE2 path and the scalar path compute the same integer sums and give
// the same bytes.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(_M_X64) || defined(_M_AMD64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define JL_PICTURE_SCALE_SSE2 1
#include <emmintrin.h>
#else
#define JL_PICTURE_SCALE_SSE2 0
#endif

namespace jl {

class AreaScaler {
public:
    static constexpr int kShift = 14;
    static constexpr int kOne = 1 << kShift;

    // The weights of one axis.
    struct Axis {
        int srcN = 0, dstN = 0;
        int pairs = 0;            // tap pairs per output pixel, the most any one needs
        std::vector<int> start;   // output d reads source pixels start[d] ..
        std::vector<int> used;    // .. start[d] + 2 * used[d] - 1 (the rest weigh 0)
        std::vector<int16_t> w;   // dstN * 2 * pairs weights, from start[d]
        std::vector<int32_t> wp;  // the same, two per int32 (low: even tap)
        bool identity() const { return srcN == dstN; }
        // Every pair lies inside the source (the SSE2 path reads both).
        bool pairsInside() const { return srcN >= 2 * pairs; }
    };

    // False for a size under 1. Cheap when the sizes did not change.
    bool prepare(int srcW, int srcH, int dstW, int dstH) {
        if (srcW < 1 || srcH < 1 || dstW < 1 || dstH < 1) return false;
        if (srcW == xs_.srcN && dstW == xs_.dstN && srcH == ys_.srcN && dstH == ys_.dstN) return true;
        build(xs_, srcW, dstW);
        build(ys_, srcH, dstH);
        row_.assign(static_cast<size_t>(srcW) * 4, 0);
        return true;
    }

    int srcW() const { return xs_.srcN; }
    int srcH() const { return ys_.srcN; }
    int dstW() const { return xs_.dstN; }
    int dstH() const { return ys_.dstN; }
    const Axis& columns() const { return xs_; }
    const Axis& rows() const { return ys_; }
    static bool simdAvailable() { return JL_PICTURE_SCALE_SSE2 != 0; }

    // Top-down BGRA, srcW x srcH -> dstW x dstH as prepared. simd false: the
    // scalar path (the tests compare the two).
    void scale(const uint8_t* src, size_t srcStride, uint8_t* dst, size_t dstStride, bool simd = true) {
#if !JL_PICTURE_SCALE_SSE2
        (void)simd;
#endif
        const size_t rowBytes = static_cast<size_t>(xs_.srcN) * 4;
        for (int y = 0; y < ys_.dstN; ++y) {
            const uint8_t* row = src + static_cast<size_t>(y) * srcStride;
            if (!ys_.identity()) {
#if JL_PICTURE_SCALE_SSE2
                if (simd && ys_.pairsInside())
                    rowsSse2(src, srcStride, rowBytes, y, row_.data());
                else
#endif
                    rowsScalar(src, srcStride, rowBytes, y, row_.data());
                row = row_.data();
            }
            uint8_t* out = dst + static_cast<size_t>(y) * dstStride;
            if (xs_.identity()) {
                std::memcpy(out, row, rowBytes);
                continue;
            }
#if JL_PICTURE_SCALE_SSE2
            if (simd && xs_.pairsInside())
                columnsSse2(row, out);
            else
#endif
                columnsScalar(row, out);
        }
    }

private:
    static void build(Axis& a, int srcN, int dstN) {
        a.srcN = srcN;
        a.dstN = dstN;
        // Source pixel s spans [s * dstN, (s + 1) * dstN) and output pixel d
        // spans [d * srcN, (d + 1) * srcN), in units of 1 / (srcN * dstN).
        int maxTaps = 1;
        for (int d = 0; d < dstN; ++d) {
            const int64_t lo = static_cast<int64_t>(d) * srcN;
            const int first = static_cast<int>(lo / dstN);
            const int last = static_cast<int>((lo + srcN - 1) / dstN);
            maxTaps = std::max(maxTaps, last - first + 1);
        }
        a.pairs = (maxTaps + 1) / 2;
        const int span = 2 * a.pairs;
        a.start.assign(static_cast<size_t>(dstN), 0);
        a.used.assign(static_cast<size_t>(dstN), 0);
        a.w.assign(static_cast<size_t>(dstN) * span, 0);
        a.wp.assign(static_cast<size_t>(dstN) * a.pairs, 0);
        for (int d = 0; d < dstN; ++d) {
            const int64_t lo = static_cast<int64_t>(d) * srcN;
            const int64_t hi = lo + srcN;
            const int first = static_cast<int>(lo / dstN);
            const int last = static_cast<int>((hi - 1) / dstN);
            // Near the far edge the pairs start earlier, so they stay inside.
            const int s0 = srcN >= span ? std::min(first, srcN - span) : 0;
            a.start[static_cast<size_t>(d)] = s0;
            a.used[static_cast<size_t>(d)] = (last - s0) / 2 + 1;
            int16_t* w = a.w.data() + static_cast<size_t>(d) * span;
            // Cumulative rounding: the weights sum to exactly kOne.
            int64_t covered = 0;
            int prev = 0;
            for (int s = first; s <= last; ++s) {
                const int64_t sLo = static_cast<int64_t>(s) * dstN;
                covered += std::min(hi, sLo + dstN) - std::max(lo, sLo);
                const int at = static_cast<int>((covered * kOne + srcN / 2) / srcN);
                w[s - s0] = static_cast<int16_t>(at - prev);
                prev = at;
            }
            for (int p = 0; p < a.pairs; ++p)
                a.wp[static_cast<size_t>(d) * a.pairs + p] =
                    static_cast<int32_t>(static_cast<uint32_t>(static_cast<uint16_t>(w[2 * p])) |
                                         (static_cast<uint32_t>(static_cast<uint16_t>(w[2 * p + 1])) << 16));
        }
    }

    static uint8_t round8(int32_t sum) { return static_cast<uint8_t>((sum + (kOne >> 1)) >> kShift); }

    // Output row y from its source rows, the whole width, into out.
    void rowsScalar(const uint8_t* src, size_t stride, size_t rowBytes, int y, uint8_t* out) const {
        const int span = 2 * ys_.pairs;
        const int s0 = ys_.start[static_cast<size_t>(y)];
        const int n = std::min(2 * ys_.used[static_cast<size_t>(y)], ys_.srcN - s0);
        const int16_t* w = ys_.w.data() + static_cast<size_t>(y) * span;
        for (size_t x = 0; x < rowBytes; ++x) {
            int32_t sum = 0;
            for (int k = 0; k < n; ++k) sum += w[k] * src[static_cast<size_t>(s0 + k) * stride + x];
            out[x] = round8(sum);
        }
    }

    // One row across: out gets dstW pixels.
    void columnsScalar(const uint8_t* row, uint8_t* out) const {
        const int span = 2 * xs_.pairs;
        for (int d = 0; d < xs_.dstN; ++d) {
            const int s0 = xs_.start[static_cast<size_t>(d)];
            const int n = std::min(2 * xs_.used[static_cast<size_t>(d)], xs_.srcN - s0);
            const int16_t* w = xs_.w.data() + static_cast<size_t>(d) * span;
            const uint8_t* p = row + static_cast<size_t>(s0) * 4;
            int32_t b = 0, g = 0, r = 0, al = 0;
            for (int k = 0; k < n; ++k) {
                b += w[k] * p[k * 4 + 0];
                g += w[k] * p[k * 4 + 1];
                r += w[k] * p[k * 4 + 2];
                al += w[k] * p[k * 4 + 3];
            }
            uint8_t* o = out + static_cast<size_t>(d) * 4;
            o[0] = round8(b);
            o[1] = round8(g);
            o[2] = round8(r);
            o[3] = round8(al);
        }
    }

#if JL_PICTURE_SCALE_SSE2
    // 16 bytes at a time: two source rows interleaved as 16-bit pairs, one
    // _mm_madd_epi16 per pair of rows gives four 32-bit sums.
    void rowsSse2(const uint8_t* src, size_t stride, size_t rowBytes, int y, uint8_t* out) const {
        const int s0 = ys_.start[static_cast<size_t>(y)];
        const int used = ys_.used[static_cast<size_t>(y)];
        const int32_t* wp = ys_.wp.data() + static_cast<size_t>(y) * ys_.pairs;
        const __m128i zero = _mm_setzero_si128();
        const __m128i half = _mm_set1_epi32(kOne >> 1);
        size_t x = 0;
        for (; x + 16 <= rowBytes; x += 16) {
            __m128i acc0 = zero, acc1 = zero, acc2 = zero, acc3 = zero;
            for (int p = 0; p < used; ++p) {
                const __m128i wv = _mm_set1_epi32(wp[p]);
                const uint8_t* ra = src + static_cast<size_t>(s0 + 2 * p) * stride + x;
                const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ra));
                const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ra + stride));
                const __m128i alo = _mm_unpacklo_epi8(a, zero), ahi = _mm_unpackhi_epi8(a, zero);
                const __m128i blo = _mm_unpacklo_epi8(b, zero), bhi = _mm_unpackhi_epi8(b, zero);
                acc0 = _mm_add_epi32(acc0, _mm_madd_epi16(_mm_unpacklo_epi16(alo, blo), wv));
                acc1 = _mm_add_epi32(acc1, _mm_madd_epi16(_mm_unpackhi_epi16(alo, blo), wv));
                acc2 = _mm_add_epi32(acc2, _mm_madd_epi16(_mm_unpacklo_epi16(ahi, bhi), wv));
                acc3 = _mm_add_epi32(acc3, _mm_madd_epi16(_mm_unpackhi_epi16(ahi, bhi), wv));
            }
            acc0 = _mm_srai_epi32(_mm_add_epi32(acc0, half), kShift);
            acc1 = _mm_srai_epi32(_mm_add_epi32(acc1, half), kShift);
            acc2 = _mm_srai_epi32(_mm_add_epi32(acc2, half), kShift);
            acc3 = _mm_srai_epi32(_mm_add_epi32(acc3, half), kShift);
            const __m128i bytes = _mm_packus_epi16(_mm_packs_epi32(acc0, acc1), _mm_packs_epi32(acc2, acc3));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x), bytes);
        }
        if (x < rowBytes) {
            // The last bytes of a row that is not a multiple of 16.
            const int span = 2 * ys_.pairs;
            const int16_t* w = ys_.w.data() + static_cast<size_t>(y) * span;
            for (; x < rowBytes; ++x) {
                int32_t sum = 0;
                for (int k = 0; k < 2 * used; ++k) sum += w[k] * src[static_cast<size_t>(s0 + k) * stride + x];
                out[x] = round8(sum);
            }
        }
    }

    // One output pixel at a time: each pair of source pixels is loaded as 8
    // bytes and laid out [b0 b1 g0 g1 r0 r1 a0 a1], so one _mm_madd_epi16
    // gives the pair's weighted b, g, r, a.
    void columnsSse2(const uint8_t* row, uint8_t* out) const {
        const __m128i zero = _mm_setzero_si128();
        const __m128i half = _mm_set1_epi32(kOne >> 1);
        for (int d = 0; d < xs_.dstN; ++d) {
            const int s0 = xs_.start[static_cast<size_t>(d)];
            const int used = xs_.used[static_cast<size_t>(d)];
            const int32_t* wp = xs_.wp.data() + static_cast<size_t>(d) * xs_.pairs;
            const uint8_t* p = row + static_cast<size_t>(s0) * 4;
            __m128i acc = zero;
            for (int k = 0; k < used; ++k) {
                const __m128i v = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p + k * 8)), zero);
                const __m128i pair = _mm_unpacklo_epi16(v, _mm_srli_si128(v, 8));
                acc = _mm_add_epi32(acc, _mm_madd_epi16(pair, _mm_set1_epi32(wp[k])));
            }
            acc = _mm_srai_epi32(_mm_add_epi32(acc, half), kShift);
            const __m128i px = _mm_packus_epi16(_mm_packs_epi32(acc, acc), zero);
            const int32_t v = _mm_cvtsi128_si32(px);
            std::memcpy(out + static_cast<size_t>(d) * 4, &v, 4);
        }
    }
#endif

    Axis xs_, ys_;
    std::vector<uint8_t> row_;  // one output row from its source rows, the source width
};

}  // namespace jl
