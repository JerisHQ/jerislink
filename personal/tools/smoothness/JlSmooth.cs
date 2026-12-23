// JlSmooth.cs: shared core of the smoothness tools (jlsmooth.ps1 probe,
// jlsmooth-analyze.ps1). Compiled by Windows PowerShell 5.1 Add-Type, so it
// sticks to C# 5: no string interpolation, no ?. , no expression bodies.
//
// Page   - the test page's frame, bit for bit the same as jlsmooth-page.html
// Locate - finds the page in a screen picture, maps page to screen, reads
//          the barcode and the latency patch
// Dda    - DXGI Desktop Duplication (whole frame or one region per frame)
// Ui     - windows, focus, SendInput keys and clicks
// Stats, Quality (SSIM-Y, PSNR-Y, area resample), Png, Csv, Analyzer
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Imaging;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;

namespace JlSmooth
{
    // A BGRA picture (the byte order of DXGI B8G8R8A8 and of GDI+ 32bpp).
    public class Img
    {
        public int W, H;
        public byte[] P;
        public Img(int w, int h) { W = w; H = h; P = new byte[w * h * 4]; }
        public int Luma(int x, int y)
        {
            int i = (y * W + x) * 4;
            return (77 * P[i + 2] + 150 * P[i + 1] + 29 * P[i]) >> 8;
        }
        public byte[] ToRgba()
        {
            byte[] o = new byte[P.Length];
            for (int i = 0; i < P.Length; i += 4) { o[i] = P[i + 2]; o[i + 1] = P[i + 1]; o[i + 2] = P[i]; o[i + 3] = P[i + 3]; }
            return o;
        }
        public string Sha256Rgba()
        {
            using (var sha = SHA256.Create()) return Hex(sha.ComputeHash(ToRgba()));
        }
        public static string Hex(byte[] b)
        {
            var sb = new StringBuilder(b.Length * 2);
            foreach (byte x in b) sb.Append(x.ToString("x2"));
            return sb.ToString();
        }
        public Img Crop(int x0, int y0, int w, int h)
        {
            var o = new Img(w, h);
            for (int y = 0; y < h; y++) Buffer.BlockCopy(P, ((y0 + y) * W + x0) * 4, o.P, y * w * 4, w * 4);
            return o;
        }
    }

    public class State
    {
        public int Mode, W, H, Dpr4, Patch, Missed, KeyCount, Lag10;
        public uint Id;
    }

    public class Layout
    {
        public int W, H, Dpr4, K, B, BarX, BarY, PatchX, PatchY, PatchS, S1, S2, S4, Box;
        public int[] Fx, Fy;
        public bool Ok;
        public Layout(int w, int h, int dpr4)
        {
            W = w; H = h; Dpr4 = dpr4; K = 4 * dpr4;
            B = 12 * K; BarX = 9 * K; BarY = K;
            PatchX = 31 * K; PatchY = K; PatchS = 10 * K;
            S1 = (6 * dpr4 + 2) / 4; S2 = (4 * dpr4 + 2) / 4; S4 = (2 * dpr4 + 2) / 4;
            Box = 30 * dpr4;
            Fx = new int[] { K, W - 8 * K, K, W - 8 * K };
            Fy = new int[] { K, K, H - 8 * K, H - 8 * K };
            Ok = dpr4 >= 1 && dpr4 <= 15 && W >= 50 * K && H >= 24 * K && W < 65536 && H < 65536;
        }
    }

    public static class Page
    {
        public const int Version = 1, T = 512;
        public const uint SeedHeavy = 0x5EED0001, SeedNoise = 0x5EED0002, SeedText = 0x5EED0003;

        // mulberry32
        public class Prng
        {
            uint a;
            public Prng(uint seed) { a = seed; }
            public uint Next()
            {
                unchecked
                {
                    a += 0x6D2B79F5;
                    uint t = a;
                    t = (t ^ (t >> 15)) * (t | 1);
                    t ^= t + (t ^ (t >> 7)) * (t | 61);
                    return t ^ (t >> 14);
                }
            }
        }

        public static uint Gray(uint n) { return n ^ (n >> 1); }
        public static uint Ungray(uint g) { uint n = g; for (uint m = g >> 1; m != 0; m >>= 1) n ^= m; return n; }

        public static uint[] Words(State st)
        {
            int lag = Math.Min(65535, Math.Max(0, st.Lag10));
            return new uint[] {
                (Gray(st.Id & 0xFFFF) << 4) | (uint)(st.Mode & 15),
                ((uint)(st.Missed & 0xFFFF) << 4) | (uint)(st.KeyCount & 15),
                ((uint)lag << 4) | 0xA,
                ((uint)(st.W & 0xFFFF) << 4) | (uint)(st.Dpr4 & 15),
                ((uint)(st.H & 0xFFFF) << 4) | (uint)Version
            };
        }

        static void Px(byte[] d, int x, int y, int r, int g, int b)
        {
            int i = (y * T + x) * 4;
            d[i] = (byte)b; d[i + 1] = (byte)g; d[i + 2] = (byte)r; d[i + 3] = 255;
        }

        static Img heavy, still;
        public static Img HeavyTile { get { if (heavy == null) heavy = MakeHeavy(); return heavy; } }
        public static Img StillTile { get { if (still == null) still = MakeStill(); return still; } }

        static Img MakeHeavy()
        {
            var t = new Img(T, T);
            var r = new Prng(SeedHeavy);
            for (int by = 0; by < T / 4; by++)
                for (int bx = 0; bx < T / 4; bx++)
                {
                    uint v = r.Next();
                    int R = (int)(v & 255), G = (int)((v >> 8) & 255), B = (int)((v >> 16) & 255);
                    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) Px(t.P, bx * 4 + x, by * 4 + y, R, G, B);
                }
            return t;
        }

        static Img MakeStill()
        {
            var t = new Img(T, T);
            byte[] d = t.P;
            int x, y;
            for (y = 0; y < T; y++)
            {
                for (x = 0; x < 128; x++)
                {
                    int on = y < 256 ? ((x + y) & 1) : (((x >> 1) + (y >> 1)) & 1);
                    int c = on != 0 ? 0 : 255;
                    Px(d, x, y, c, c, c);
                }
                for (x = 128; x < 256; x++) Px(d, x, y, ((x - 128) * 2) & 255, (y >> 1) & 255, (x + y) & 255);
                for (x = 384; x < 512; x++) Px(d, x, y, 255, 255, 255);
            }
            var r2 = new Prng(SeedNoise);
            for (int by = 0; by < T / 2; by++)
                for (int bx = 0; bx < 64; bx++)
                {
                    uint v = r2.Next();
                    for (y = 0; y < 2; y++) for (x = 0; x < 2; x++)
                            Px(d, 256 + bx * 2 + x, by * 2 + y, (int)(v & 255), (int)((v >> 8) & 255), (int)((v >> 16) & 255));
                }
            var r3 = new Prng(SeedText);
            for (int cy = 0; cy < 42; cy++)
                for (int cx = 0; cx < 16; cx++)
                {
                    uint v = r3.Next();
                    if ((v >> 30) == 0) continue;
                    for (int j = 0; j < 6; j++)
                        for (int i = 0; i < 5; i++)
                            if (((v >> (j * 5 + i)) & 1) != 0) Px(d, 384 + cx * 8 + 1 + i, cy * 12 + 3 + j, 32, 32, 32);
                }
            return t;
        }

        public static void Fill(Img im, int r, int g, int b, int x, int y, int w, int h)
        {
            int x0 = Math.Max(0, x), y0 = Math.Max(0, y), x1 = Math.Min(im.W, x + w), y1 = Math.Min(im.H, y + h);
            if (x1 <= x0 || y1 <= y0) return;
            byte[] p = im.P;
            int rowLen = (x1 - x0) * 4;
            int first = (y0 * im.W + x0) * 4;
            for (int i = 0; i < rowLen; i += 4) { p[first + i] = (byte)b; p[first + i + 1] = (byte)g; p[first + i + 2] = (byte)r; p[first + i + 3] = 255; }
            for (int yy = y0 + 1; yy < y1; yy++) Buffer.BlockCopy(p, first, p, (yy * im.W + x0) * 4, rowLen);
        }

        static void Blit(Img im, Img tile, int x, int y)
        {
            int x0 = Math.Max(0, x), y0 = Math.Max(0, y), x1 = Math.Min(im.W, x + tile.W), y1 = Math.Min(im.H, y + tile.H);
            if (x1 <= x0 || y1 <= y0) return;
            for (int yy = y0; yy < y1; yy++)
                Buffer.BlockCopy(tile.P, ((yy - y) * tile.W + (x0 - x)) * 4, im.P, (yy * im.W + x0) * 4, (x1 - x0) * 4);
        }

        static void BlitTiles(Img im, Img tile, int off, int y0)
        {
            for (int y = y0; y < im.H; y += T)
                for (int x = -off; x < im.W; x += T) Blit(im, tile, x, y);
        }

        // Content offset of the tiles for a mode and frame id (0 if no tiles).
        public static int TileOffset(int mode, uint id, Layout L)
        {
            if (mode == 1) return (int)(((id % T) * (uint)L.S1) % T);
            if (mode == 4) return (int)(((id % T) * (uint)L.S4) % T);
            return 0;
        }

        public static Layout Draw(Img im, State st)
        {
            var L = new Layout(st.W, st.H, st.Dpr4);
            int W = st.W, H = st.H, k = L.K, B = L.B;
            if (!L.Ok) { Fill(im, 200, 0, 0, 0, 0, W, H); return L; }
            uint id = st.Id;
            switch (st.Mode)
            {
                case 1: BlitTiles(im, HeavyTile, TileOffset(1, id, L), B); break;
                case 2:
                    {
                        Fill(im, 128, 128, 128, 0, B, W, H - B);
                        long range = W - L.Box, m2 = 2 * range;
                        long p = ((id % m2) * L.S2) % m2;
                        long bx = p <= range ? p : m2 - p;
                        int by = B + (H - B - L.Box) / 2;
                        Fill(im, 240, 200, 40, (int)bx, by, L.Box, L.Box);
                        break;
                    }
                case 3: BlitTiles(im, StillTile, 0, B); break;
                case 4: BlitTiles(im, StillTile, TileOffset(4, id, L), B); break;
                default: Fill(im, 128, 128, 128, 0, B, W, H - B); break;
            }
            Fill(im, 255, 255, 255, 0, 0, W, B);
            for (int f = 0; f < 4; f++)
            {
                int x = L.Fx[f], y = L.Fy[f];
                Fill(im, 255, 255, 255, x - k, y - k, 9 * k, 9 * k);
                Fill(im, 0, 0, 0, x, y, 7 * k, 7 * k);
                Fill(im, 255, 255, 255, x + k, y + k, 5 * k, 5 * k);
                Fill(im, 0, 0, 0, x + 2 * k, y + 2 * k, 3 * k, 3 * k);
            }
            uint[] w = Words(st);
            for (int r = 0; r < 10; r++)
            {
                uint word = w[r >> 1]; int inv = r & 1;
                for (int c = 0; c < 20; c++)
                {
                    int bit = (int)((word >> (19 - c)) & 1);
                    if ((bit ^ inv) != 0) Fill(im, 0, 0, 0, L.BarX + c * k, L.BarY + r * k, k, k);
                }
            }
            if ((st.Patch & 1) != 0) Fill(im, 0, 0, 0, L.PatchX, L.PatchY, L.PatchS, L.PatchS);
            return L;
        }

        public static Img Render(State st)
        {
            var im = new Img(st.W, st.H);
            Draw(im, st);
            return im;
        }

        public static State Golden(int mode, uint id, int w, int h, int dpr4, int patch)
        {
            var s = new State();
            s.Mode = mode; s.Id = id; s.W = w; s.H = h; s.Dpr4 = dpr4; s.Patch = patch;
            s.Missed = 0x1234; s.KeyCount = 5; s.Lag10 = 0x0ABC;
            return s;
        }
    }

    // What one read of the barcode says.
    public class FrameRead
    {
        public bool Valid;
        public string Reason = "";
        public uint Id16;
        public int Mode, Missed, Keys, Lag10, W, H, Dpr4, Ver, PatchLuma = -1, MinDiff;
        public uint[] Words = new uint[5];
    }

    // Page coordinates to screen coordinates: screen = page * S + O.
    public class Map
    {
        public double Sx, Sy, Ox, Oy;
        public int W, H, Dpr4;
        public Layout L;
        public string Source = "";
        public double X(double px) { return px * Sx + Ox; }
        public double Y(double py) { return py * Sy + Oy; }
        public override string ToString()
        {
            return string.Format(CultureInfo.InvariantCulture, "page={0}x{1} dpr4={2} sx={3:F6} sy={4:F6} ox={5:F3} oy={6:F3} frame={7},{8},{9},{10}",
                W, H, Dpr4, Sx, Sy, Ox, Oy, (int)Math.Floor(Ox), (int)Math.Floor(Oy), (int)Math.Ceiling(X(W)), (int)Math.Ceiling(Y(H)));
        }
        public string Save()
        {
            return string.Format(CultureInfo.InvariantCulture, "W={0}\nH={1}\ndpr4={2}\nsx={3:R}\nsy={4:R}\nox={5:R}\noy={6:R}\n", W, H, Dpr4, Sx, Sy, Ox, Oy);
        }
        public static Map Load(Dictionary<string, string> kv)
        {
            var m = new Map();
            m.W = int.Parse(kv["W"], CultureInfo.InvariantCulture); m.H = int.Parse(kv["H"], CultureInfo.InvariantCulture);
            m.Dpr4 = int.Parse(kv["dpr4"], CultureInfo.InvariantCulture);
            m.Sx = double.Parse(kv["sx"], CultureInfo.InvariantCulture); m.Sy = double.Parse(kv["sy"], CultureInfo.InvariantCulture);
            m.Ox = double.Parse(kv["ox"], CultureInfo.InvariantCulture); m.Oy = double.Parse(kv["oy"], CultureInfo.InvariantCulture);
            m.L = new Layout(m.W, m.H, m.Dpr4);
            return m;
        }
        // Screen rectangle (inclusive x0,y0, exclusive x1,y1) that holds the
        // barcode and the patch, with half a cell to spare.
        public int[] BandBox(int screenW, int screenH)
        {
            int k = L.K;
            int x0 = (int)Math.Floor(X(L.BarX - k / 2.0)), y0 = (int)Math.Floor(Y(L.BarY - k / 2.0));
            int x1 = (int)Math.Ceiling(X(L.PatchX + L.PatchS + k / 2.0)), y1 = (int)Math.Ceiling(Y(L.BarY + 10 * k + k / 2.0));
            x0 = Math.Max(0, x0); y0 = Math.Max(0, y0); x1 = Math.Min(screenW, x1); y1 = Math.Min(screenH, y1);
            return new int[] { x0, y0, x1, y1 };
        }
    }

    public class Finder
    {
        public double X, Y, M; public int Hits;
        public override string ToString() { return string.Format(CultureInfo.InvariantCulture, "({0:F1},{1:F1} m={2:F2} hits={3})", X, Y, M, Hits); }
    }

    public static class Locate
    {
        // Mean luma of the pixels whose centres fall in the given screen
        // rectangle (continuous coordinates). picture is a region of the
        // screen whose top-left is at (rx, ry).
        public static int MeanLuma(Img pic, int rx, int ry, double x0, double y0, double x1, double y1)
        {
            int ix0 = (int)Math.Ceiling(x0 - 0.5), ix1 = (int)Math.Ceiling(x1 - 0.5);
            int iy0 = (int)Math.Ceiling(y0 - 0.5), iy1 = (int)Math.Ceiling(y1 - 0.5);
            if (ix1 <= ix0) { ix0 = (int)Math.Floor((x0 + x1) / 2); ix1 = ix0 + 1; }
            if (iy1 <= iy0) { iy0 = (int)Math.Floor((y0 + y1) / 2); iy1 = iy0 + 1; }
            long s = 0; int n = 0;
            for (int y = iy0; y < iy1; y++)
            {
                int yy = y - ry; if (yy < 0 || yy >= pic.H) continue;
                for (int x = ix0; x < ix1; x++)
                {
                    int xx = x - rx; if (xx < 0 || xx >= pic.W) continue;
                    s += pic.Luma(xx, yy); n++;
                }
            }
            return n == 0 ? -1 : (int)(s / n);
        }

        // Reads the five words through a map. pic is the whole screen
        // (rx = ry = 0) or the band box region.
        public static FrameRead Read(Img pic, int rx, int ry, Map m)
        {
            var fr = new FrameRead();
            Layout L = m.L; int k = L.K;
            fr.MinDiff = 999;
            for (int w = 0; w < 5; w++)
            {
                uint v = 0;
                for (int c = 0; c < 20; c++)
                {
                    double px0 = L.BarX + c * k + k * 0.25, px1 = L.BarX + c * k + k * 0.75;
                    double r0 = L.BarY + 2 * w * k, r1 = r0 + k;
                    int a = MeanLuma(pic, rx, ry, m.X(px0), m.Y(r0 + k * 0.25), m.X(px1), m.Y(r0 + k * 0.75));
                    int b = MeanLuma(pic, rx, ry, m.X(px0), m.Y(r1 + k * 0.25), m.X(px1), m.Y(r1 + k * 0.75));
                    if (a < 0 || b < 0) { fr.Reason = "outside"; return fr; }
                    int d = Math.Abs(a - b);
                    if (d < fr.MinDiff) fr.MinDiff = d;
                    v = (v << 1) | (a < b ? 1u : 0u);
                }
                fr.Words[w] = v;
            }
            uint[] wd = fr.Words;
            fr.Id16 = Page.Ungray(wd[0] >> 4) & 0xFFFF; fr.Mode = (int)(wd[0] & 15);
            fr.Missed = (int)(wd[1] >> 4); fr.Keys = (int)(wd[1] & 15);
            fr.Lag10 = (int)(wd[2] >> 4);
            fr.W = (int)(wd[3] >> 4); fr.Dpr4 = (int)(wd[3] & 15);
            fr.H = (int)(wd[4] >> 4); fr.Ver = (int)(wd[4] & 15);
            fr.PatchLuma = MeanLuma(pic, rx, ry, m.X(L.PatchX + L.PatchS * 0.2), m.Y(L.PatchY + L.PatchS * 0.2), m.X(L.PatchX + L.PatchS * 0.8), m.Y(L.PatchY + L.PatchS * 0.8));
            if (fr.MinDiff < 40) fr.Reason = "weak bits (min diff " + fr.MinDiff + ")";
            else if ((wd[2] & 15) != 0xA) fr.Reason = "bad w2 tag";
            else if (fr.Ver != Page.Version) fr.Reason = "bad version " + fr.Ver;
            else if (m.W != 0 && (fr.W != m.W || fr.H != m.H || fr.Dpr4 != m.Dpr4)) fr.Reason = "page size changed to " + fr.W + "x" + fr.H + "/" + fr.Dpr4;
            else fr.Valid = true;
            return fr;
        }

        static int[] Runs(bool[] line, int n, out int[] starts, out bool firstBlack, out int count)
        {
            int[] len = new int[n + 1]; starts = new int[n + 1]; count = 0; firstBlack = n > 0 && line[0];
            int s = 0;
            for (int i = 1; i <= n; i++)
            {
                if (i == n || line[i] != line[s]) { starts[count] = s; len[count] = i - s; count++; s = i; }
            }
            return len;
        }

        static bool Ratio(int r0, int r1, int r2, int r3, int r4, out double m)
        {
            m = (r0 + r1 + r2 + r3 + r4) / 7.0;
            if (m < 1.5) return false;
            double lo = 0.5 * m, hi = 1.5 * m;
            return r0 >= lo && r0 <= hi && r1 >= lo && r1 <= hi && r3 >= lo && r3 <= hi && r4 >= lo && r4 <= hi && r2 >= 2 * m && r2 <= 4 * m;
        }

        // Vertical 1:1:3:1:1 through (x, y); returns centre y and module, or NaN.
        static double CheckVertical(bool[] bin, int W, int H, int x, int y, out double mv)
        {
            mv = double.NaN;
            if (!bin[y * W + x]) return double.NaN;
            int a = y; while (a > 0 && bin[(a - 1) * W + x]) a--;           // centre black run [a, b)
            int b = y; while (b < H && bin[b * W + x]) b++;
            int c = a; while (c > 0 && !bin[(c - 1) * W + x]) c--;          // white above [c, a)
            int d = c; while (d > 0 && bin[(d - 1) * W + x]) d--;           // black above [d, c)
            int e = b; while (e < H && !bin[e * W + x]) e++;                // white below [b, e)
            int f = e; while (f < H && bin[f * W + x]) f++;                 // black below [e, f)
            if (d == c || f == e || c == 0 && d == 0) return double.NaN;
            int r0 = c - d, r1 = a - c, r2 = b - a, r3 = e - b, r4 = f - e;
            double m;
            if (!Ratio(r0, r1, r2, r3, r4, out m)) return double.NaN;
            mv = ((f - r4 / 2.0) - (d + r0 / 2.0)) / 6.0;
            return (a + b) / 2.0;
        }

        // Finds the page's four finders in a screen picture and builds the map.
        public static Map Find(Img pic, out string log)
        {
            var sb = new StringBuilder();
            int W = pic.W, H = pic.H;
            var bin = new bool[W * H];
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) bin[y * W + x] = pic.Luma(x, y) < 128;
            var hits = new List<double[]>(); // cx, cy, mh, mv
            var line = new bool[W];
            for (int y = 0; y < H; y++)
            {
                Array.Copy(bin, y * W, line, 0, W);
                int[] st; bool fb; int n;
                int[] len = Runs(line, W, out st, out fb, out n);
                for (int i = 0; i + 4 < n; i++)
                {
                    if (!line[st[i]]) continue;
                    double m;
                    if (!Ratio(len[i], len[i + 1], len[i + 2], len[i + 3], len[i + 4], out m)) continue;
                    double cx = st[i + 2] + len[i + 2] / 2.0;
                    double mh = ((st[i + 4] + len[i + 4] / 2.0) - (st[i] + len[i] / 2.0)) / 6.0;
                    double mv;
                    double cy = CheckVertical(bin, W, H, (int)Math.Floor(cx), y, out mv);
                    if (double.IsNaN(cy)) continue;
                    if (mv < 0.6 * mh || mv > 1.6 * mh) continue;
                    hits.Add(new double[] { cx, cy, mh, mv });
                }
            }
            // Cluster.
            var cl = new List<double[]>(); // sumx, sumy, summh, summv, n
            foreach (var h in hits)
            {
                bool done = false;
                foreach (var c in cl)
                {
                    double n = c[4];
                    if (Math.Abs(c[0] / n - h[0]) <= 2 * h[2] && Math.Abs(c[1] / n - h[1]) <= 2 * h[2])
                    { c[0] += h[0]; c[1] += h[1]; c[2] += h[2]; c[3] += h[3]; c[4] += 1; done = true; break; }
                }
                if (!done) cl.Add(new double[] { h[0], h[1], h[2], h[3], 1 });
            }
            int maxHits = 0;
            foreach (var c in cl) maxHits = Math.Max(maxHits, (int)c[4]);
            var fs = new List<Finder>();
            foreach (var c in cl)
            {
                if (c[4] < Math.Max(3, 0.3 * maxHits)) continue;
                var f = new Finder(); f.X = c[0] / c[4]; f.Y = c[1] / c[4]; f.M = (c[2] + c[3]) / (2 * c[4]); f.Hits = (int)c[4];
                if (f.M >= 2) fs.Add(f);
            }
            sb.AppendFormat("finder hits={0} clusters={1} strong={2}", hits.Count, cl.Count, fs.Count);
            foreach (var f in fs) sb.Append(" " + f);
            log = sb.ToString();
            if (fs.Count < 4) { log += " | fewer than 4 finders"; return null; }
            Finder tl = fs[0], tr = fs[0], bl = fs[0], br = fs[0];
            foreach (var f in fs)
            {
                if (f.X + f.Y < tl.X + tl.Y) tl = f;
                if (f.X + f.Y > br.X + br.Y) br = f;
                if (f.X - f.Y > tr.X - tr.Y) tr = f;
                if (f.X - f.Y < bl.X - bl.Y) bl = f;
            }
            double mx = (tl.M + tr.M + bl.M + br.M) / 4;
            if (tl == tr || tl == bl || br == tr || br == bl
                || Math.Abs(tl.Y - tr.Y) > 2 * mx || Math.Abs(bl.Y - br.Y) > 2 * mx
                || Math.Abs(tl.X - bl.X) > 2 * mx || Math.Abs(tr.X - br.X) > 2 * mx)
            { log += " | finders do not form an upright rectangle"; return null; }
            foreach (var f in new Finder[] { tl, tr, bl, br })
                if (f.M < 0.7 * mx || f.M > 1.3 * mx) { log += " | finder sizes differ"; return null; }
            // Provisional map from the module (one module = k page px), to read W, H, dpr4.
            var pm = new Map();
            pm.W = 0; pm.Dpr4 = 1; pm.L = new Layout(1000, 1000, 1);
            double mAvg = (tl.M + tr.M + bl.M + br.M) / 4;
            int kk = pm.L.K;
            pm.Sx = mAvg / kk; pm.Sy = mAvg / kk;
            pm.Ox = tl.X - 4.5 * kk * pm.Sx; pm.Oy = tl.Y - 4.5 * kk * pm.Sy;
            FrameRead fr = Read(pic, 0, 0, pm);
            if (fr.MinDiff < 40 || fr.Ver != Page.Version || (fr.Words[2] & 15) != 0xA)
            { log += " | barcode not readable (" + (fr.Reason.Length > 0 ? fr.Reason : "bad tags") + ")"; return null; }
            var L = new Layout(fr.W, fr.H, fr.Dpr4);
            if (!L.Ok) { log += " | page reports bad size " + fr.W + "x" + fr.H + "/" + fr.Dpr4; return null; }
            int k = L.K;
            var m2 = new Map();
            m2.W = fr.W; m2.H = fr.H; m2.Dpr4 = fr.Dpr4; m2.L = L;
            m2.Sx = ((tr.X - tl.X) + (br.X - bl.X)) / 2 / (fr.W - 9.0 * k);
            m2.Sy = ((bl.Y - tl.Y) + (br.Y - tr.Y)) / 2 / (fr.H - 9.0 * k);
            double cxl = 4.5 * k, cxr = fr.W - 4.5 * k, cyt = 4.5 * k, cyb = fr.H - 4.5 * k;
            m2.Ox = ((tl.X - cxl * m2.Sx) + (bl.X - cxl * m2.Sx) + (tr.X - cxr * m2.Sx) + (br.X - cxr * m2.Sx)) / 4;
            m2.Oy = ((tl.Y - cyt * m2.Sy) + (tr.Y - cyt * m2.Sy) + (bl.Y - cyb * m2.Sy) + (br.Y - cyb * m2.Sy)) / 4;
            double modRatio = mAvg / (k * (m2.Sx + m2.Sy) / 2);
            if (modRatio < 0.8 || modRatio > 1.25) { log += " | finder module does not match the page size (ratio " + modRatio.ToString("F2", CultureInfo.InvariantCulture) + ")"; return null; }
            FrameRead fr2 = Read(pic, 0, 0, m2);
            if (!fr2.Valid) { log += " | barcode check through the final map failed: " + fr2.Reason; return null; }
            m2.Source = log;
            log += " | map " + m2;
            return m2;
        }
    }

    public static class Stats
    {
        // Percentile, type 7 (linear between closest ranks; as R, numpy, Excel PERCENTILE.INC).
        public static double Pct(double[] sorted, double p)
        {
            int n = sorted.Length;
            if (n == 0) return double.NaN;
            if (n == 1) return sorted[0];
            double h = (n - 1) * p;
            int lo = (int)Math.Floor(h);
            if (lo >= n - 1) return sorted[n - 1];
            return sorted[lo] + (h - lo) * (sorted[lo + 1] - sorted[lo]);
        }
        public static double[] Sorted(IEnumerable<double> v) { var a = new List<double>(v).ToArray(); Array.Sort(a); return a; }
        public static double Mean(double[] a) { if (a.Length == 0) return double.NaN; double s = 0; foreach (var x in a) s += x; return s / a.Length; }
    }

    public static class Quality
    {
        public static double[] LumaPlane(Img im)
        {
            var y = new double[im.W * im.H];
            for (int i = 0, j = 0; j < y.Length; i += 4, j++) y[j] = 0.299 * im.P[i + 2] + 0.587 * im.P[i + 1] + 0.114 * im.P[i];
            return y;
        }

        // Weights of source cells [s0, s1) covering target pixel t, where
        // target pixel t covers source [(t - o) / s, (t + 1 - o) / s).
        public static List<KeyValuePair<int, double>>[] AreaWeights(int targetStart, int targetCount, double s, double o, int srcLen)
        {
            var res = new List<KeyValuePair<int, double>>[targetCount];
            for (int t = 0; t < targetCount; t++)
            {
                double a = (targetStart + t - o) / s, b = (targetStart + t + 1 - o) / s;
                var l = new List<KeyValuePair<int, double>>();
                int i0 = (int)Math.Floor(a), i1 = (int)Math.Ceiling(b);
                double tot = 0;
                for (int i = i0; i < i1; i++)
                {
                    if (i < 0 || i >= srcLen) continue;
                    double w = Math.Min(b, i + 1) - Math.Max(a, i);
                    if (w <= 0) continue;
                    l.Add(new KeyValuePair<int, double>(i, w)); tot += w;
                }
                for (int j = 0; j < l.Count; j++) l[j] = new KeyValuePair<int, double>(l[j].Key, l[j].Value / tot);
                res[t] = l;
            }
            return res;
        }

        // Area-average resample of a page plane (pw x ph) onto screen pixels
        // [x0, x0 + w) x [y0, y0 + h) through the map.
        public static double[] Resample(double[] src, int pw, int ph, Map m, int x0, int y0, int w, int h)
        {
            var wx = AreaWeights(x0, w, m.Sx, m.Ox, pw);
            var wy = AreaWeights(y0, h, m.Sy, m.Oy, ph);
            int rows0 = int.MaxValue, rows1 = -1;
            foreach (var l in wy) foreach (var kv in l) { rows0 = Math.Min(rows0, kv.Key); rows1 = Math.Max(rows1, kv.Key); }
            var tmp = new double[(rows1 - rows0 + 1) * w];
            for (int r = rows0; r <= rows1; r++)
                for (int x = 0; x < w; x++)
                {
                    double s = 0; foreach (var kv in wx[x]) s += kv.Value * src[r * pw + kv.Key];
                    tmp[(r - rows0) * w + x] = s;
                }
            var o = new double[w * h];
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                {
                    double s = 0; foreach (var kv in wy[y]) s += kv.Value * tmp[(kv.Key - rows0) * w + x];
                    o[y * w + x] = s;
                }
            return o;
        }

        static double[] Gauss()
        {
            var g = new double[11]; double s = 0;
            for (int i = 0; i < 11; i++) { g[i] = Math.Exp(-((i - 5) * (i - 5)) / (2 * 1.5 * 1.5)); s += g[i]; }
            for (int i = 0; i < 11; i++) g[i] /= s;
            return g;
        }

        // Valid 11x11 Gaussian filtering: output (w-10) x (h-10).
        static double[] Filter(double[] a, int w, int h, double[] g)
        {
            int ow = w - 10, oh = h - 10;
            var t = new double[ow * h];
            for (int y = 0; y < h; y++)
                for (int x = 0; x < ow; x++)
                {
                    double s = 0; int b = y * w + x;
                    for (int i = 0; i < 11; i++) s += g[i] * a[b + i];
                    t[y * ow + x] = s;
                }
            var o = new double[ow * oh];
            for (int y = 0; y < oh; y++)
                for (int x = 0; x < ow; x++)
                {
                    double s = 0;
                    for (int i = 0; i < 11; i++) s += g[i] * t[(y + i) * ow + x];
                    o[y * ow + x] = s;
                }
            return o;
        }

        // Mean SSIM of luma planes a (reference) and b, w x h. mask (w x h,
        // may be null) picks the window centres that count.
        public static double Ssim(double[] a, double[] b, int w, int h, bool[] mask)
        {
            if (w < 11 || h < 11) return double.NaN;
            double C1 = (0.01 * 255) * (0.01 * 255), C2 = (0.03 * 255) * (0.03 * 255);
            var g = Gauss();
            int n = w * h;
            var aa = new double[n]; var bb = new double[n]; var ab = new double[n];
            for (int i = 0; i < n; i++) { aa[i] = a[i] * a[i]; bb[i] = b[i] * b[i]; ab[i] = a[i] * b[i]; }
            var ma = Filter(a, w, h, g); var mb = Filter(b, w, h, g);
            var saa = Filter(aa, w, h, g); var sbb = Filter(bb, w, h, g); var sab = Filter(ab, w, h, g);
            int ow = w - 10, oh = h - 10;
            double sum = 0; long cnt = 0;
            for (int y = 0; y < oh; y++)
                for (int x = 0; x < ow; x++)
                {
                    if (mask != null && !mask[(y + 5) * w + x + 5]) continue;
                    int i = y * ow + x;
                    double mua = ma[i], mub = mb[i];
                    double va = saa[i] - mua * mua, vb = sbb[i] - mub * mub, cv = sab[i] - mua * mub;
                    sum += ((2 * mua * mub + C1) * (2 * cv + C2)) / ((mua * mua + mub * mub + C1) * (va + vb + C2));
                    cnt++;
                }
            return cnt == 0 ? double.NaN : sum / cnt;
        }

        public static double Psnr(double[] a, double[] b, bool[] mask)
        {
            double s = 0; long n = 0;
            for (int i = 0; i < a.Length; i++)
            {
                if (mask != null && !mask[i]) continue;
                double d = a[i] - b[i]; s += d * d; n++;
            }
            if (n == 0) return double.NaN;
            double mse = s / n;
            if (mse <= 0) return 100;
            return Math.Min(100, 10 * Math.Log10(255.0 * 255.0 / mse));
        }

        public class Score { public double SsimAll, PsnrAll, SsimText, PsnrText; public int X0, Y0, W, H; public string Note = ""; }

        // Compares a captured screen with the page frame (mode, id16) drawn
        // at the page size and resampled through the map. Region: page rows
        // [B, H - 9k), all columns, minus a 2 px margin on screen. Text zone:
        // columns that show tile x >= 384.
        // The last reference (resampled page and text mask) is kept: a still
        // page gives the same reference for every shot.
        static string cKey; static double[] cRef; static bool[] cMask; static int cText;

        public static Score Compare(Img screen, Map m, int mode, uint id16)
        {
            var L = m.L;
            int x0 = (int)Math.Ceiling(m.X(0)) + 2, x1 = (int)Math.Floor(m.X(m.W)) - 2;
            int y0 = (int)Math.Ceiling(m.Y(L.B)) + 2, y1 = (int)Math.Floor(m.Y(m.H - 9 * L.K)) - 2;
            x0 = Math.Max(0, x0); y0 = Math.Max(0, y0); x1 = Math.Min(screen.W, x1); y1 = Math.Min(screen.H, y1);
            var sc = new Score(); sc.X0 = x0; sc.Y0 = y0; sc.W = x1 - x0; sc.H = y1 - y0;
            if (sc.W < 11 || sc.H < 11) { sc.Note = "region too small"; sc.SsimAll = sc.PsnrAll = sc.SsimText = sc.PsnrText = double.NaN; return sc; }
            int off = Page.TileOffset(mode, id16, L);
            string key = string.Format(CultureInfo.InvariantCulture, "{0}|{1}|{2}|{3}|{4}|{5}|{6}|{7}", mode, off, (mode == 1 || mode == 3 || mode == 4) ? 0 : id16,
                m.Save().Replace('\n', ';'), x0, y0, sc.W, sc.H);
            if (key != cKey)
            {
                var st = new State(); st.Mode = mode; st.Id = id16; st.W = m.W; st.H = m.H; st.Dpr4 = m.Dpr4;
                double[] refY = LumaPlane(Page.Render(st));
                cRef = Resample(refY, m.W, m.H, m, x0, y0, sc.W, sc.H);
                // Text mask: page columns in the text zone, resampled, >= 0.5.
                var col = new double[m.W];
                for (int x = 0; x < m.W; x++) col[x] = ((x + off) % Page.T) >= 384 ? 1 : 0;
                var wx = AreaWeights(x0, sc.W, m.Sx, m.Ox, m.W);
                cMask = new bool[sc.W * sc.H]; cText = 0;
                for (int x = 0; x < sc.W; x++)
                {
                    double s = 0; foreach (var kv in wx[x]) s += kv.Value * col[kv.Key];
                    if (s >= 0.5) for (int y = 0; y < sc.H; y++) { cMask[y * sc.W + x] = true; cText++; }
                }
                cKey = key;
            }
            double[] r = cRef; bool[] mask = cMask; int nText = cText;
            double[] t = LumaPlane(screen.Crop(x0, y0, sc.W, sc.H));
            sc.SsimAll = Ssim(r, t, sc.W, sc.H, null);
            sc.PsnrAll = Psnr(r, t, null);
            if (mode == 3 || mode == 4)
            {
                sc.SsimText = Ssim(r, t, sc.W, sc.H, mask);
                sc.PsnrText = nText > 0 ? Psnr(r, t, mask) : double.NaN;
            }
            else { sc.SsimText = sc.PsnrText = double.NaN; }
            return sc;
        }
    }

    public static class Png
    {
        // 24-bit PNG (DDA leaves alpha undefined; it is not needed).
        public static void Save(Img im, string path)
        {
            using (var bmp = new Bitmap(im.W, im.H, PixelFormat.Format24bppRgb))
            {
                var data = bmp.LockBits(new Rectangle(0, 0, im.W, im.H), ImageLockMode.WriteOnly, PixelFormat.Format24bppRgb);
                try
                {
                    var row = new byte[im.W * 3];
                    for (int y = 0; y < im.H; y++)
                    {
                        int s = y * im.W * 4;
                        for (int x = 0; x < im.W; x++) { row[x * 3] = im.P[s + x * 4]; row[x * 3 + 1] = im.P[s + x * 4 + 1]; row[x * 3 + 2] = im.P[s + x * 4 + 2]; }
                        Marshal.Copy(row, 0, new IntPtr(data.Scan0.ToInt64() + (long)y * data.Stride), row.Length);
                    }
                }
                finally { bmp.UnlockBits(data); }
                bmp.Save(path, ImageFormat.Png);
            }
        }
        public static Img Load(string path)
        {
            using (var bmp = new Bitmap(path))
            {
                var im = new Img(bmp.Width, bmp.Height);
                var data = bmp.LockBits(new Rectangle(0, 0, im.W, im.H), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
                try
                {
                    for (int y = 0; y < im.H; y++)
                        Marshal.Copy(new IntPtr(data.Scan0.ToInt64() + (long)y * data.Stride), im.P, y * im.W * 4, im.W * 4);
                }
                finally { bmp.UnlockBits(data); }
                return im;
            }
        }
    }

    public static class Csv
    {
        public static List<Dictionary<string, string>> Read(string path)
        {
            var rows = new List<Dictionary<string, string>>();
            string[] lines = File.ReadAllLines(path);
            if (lines.Length == 0) return rows;
            string[] head = lines[0].Split(',');
            for (int i = 1; i < lines.Length; i++)
            {
                if (lines[i].Length == 0) continue;
                string[] f = lines[i].Split(',');
                var d = new Dictionary<string, string>();
                for (int j = 0; j < head.Length && j < f.Length; j++) d[head[j]] = f[j];
                rows.Add(d);
            }
            return rows;
        }
        public static Dictionary<string, string> ReadKv(string path)
        {
            var d = new Dictionary<string, string>();
            if (!File.Exists(path)) return d;
            foreach (var l in File.ReadAllLines(path))
            {
                int i = l.IndexOf('=');
                if (i > 0) d[l.Substring(0, i).Trim()] = l.Substring(i + 1).Trim();
            }
            return d;
        }
        public static double D(Dictionary<string, string> r, string k)
        {
            string v; if (!r.TryGetValue(k, out v) || v.Length == 0) return double.NaN;
            return double.Parse(v, CultureInfo.InvariantCulture);
        }
        public static long L(Dictionary<string, string> r, string k) { return long.Parse(r[k], CultureInfo.InvariantCulture); }
        public static string F(double v, int dp)
        {
            if (double.IsNaN(v)) return "";
            return v.ToString("F" + dp, CultureInfo.InvariantCulture);
        }
    }
    // Builds screen pictures for tests: a page frame shown through a map
    // (area resample, as a viewer that scales the picture) on a gray screen.
    public static class Synth
    {
        public static Img Place(Img page, Map m, int sw, int sh, int bg)
        {
            var o = new Img(sw, sh);
            Page.Fill(o, bg, bg, bg, 0, 0, sw, sh);
            int x0 = Math.Max(0, (int)Math.Floor(m.X(0))), x1 = Math.Min(sw, (int)Math.Ceiling(m.X(page.W)));
            int y0 = Math.Max(0, (int)Math.Floor(m.Y(0))), y1 = Math.Min(sh, (int)Math.Ceiling(m.Y(page.H)));
            int w = x1 - x0, h = y1 - y0;
            var planes = new double[3][];
            for (int c = 0; c < 3; c++)
            {
                var src = new double[page.W * page.H];
                for (int i = 0; i < src.Length; i++) src[i] = page.P[i * 4 + c];
                planes[c] = Quality.Resample(src, page.W, page.H, m, x0, y0, w, h);
            }
            var wx = Quality.AreaWeights(x0, w, m.Sx, m.Ox, page.W);
            var wy = Quality.AreaWeights(y0, h, m.Sy, m.Oy, page.H);
            for (int y = 0; y < h; y++)
            {
                double cy = 0; foreach (var kv in wy[y]) cy += kv.Value;
                double fy = Math.Min(1, Math.Max(0, (Math.Min(y0 + y + 1, m.Y(page.H)) - Math.Max(y0 + y, m.Y(0)))));
                for (int x = 0; x < w; x++)
                {
                    double fx = Math.Min(1, Math.Max(0, (Math.Min(x0 + x + 1, m.X(page.W)) - Math.Max(x0 + x, m.X(0)))));
                    double cover = fx * fy;
                    int i = ((y0 + y) * sw + x0 + x) * 4;
                    for (int c = 0; c < 3; c++)
                    {
                        double v = cover * planes[c][y * w + x] + (1 - cover) * bg;
                        o.P[i + c] = (byte)Math.Max(0, Math.Min(255, Math.Round(v)));
                    }
                }
            }
            return o;
        }

        public static void AddConst(Img im, int d)
        {
            for (int i = 0; i < im.P.Length; i += 4)
                for (int c = 0; c < 3; c++) im.P[i + c] = (byte)Math.Max(0, Math.Min(255, im.P[i + c] + d));
        }
    }

    public static class Native
    {
        [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
        [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
        [StructLayout(LayoutKind.Sequential)] public struct MOUSEINPUT { public int dx, dy; public uint data, flags, time; public IntPtr extra; }
        [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort vk, scan; public uint flags, time; public IntPtr extra; }
        [StructLayout(LayoutKind.Explicit)] public struct INPUTU { [FieldOffset(0)] public MOUSEINPUT mi; [FieldOffset(0)] public KEYBDINPUT ki; }
        [StructLayout(LayoutKind.Sequential)] public struct INPUT { public uint type; public INPUTU u; }
        public delegate bool EnumProc(IntPtr h, IntPtr l);
        [DllImport("user32.dll", SetLastError = true)] public static extern uint SendInput(uint n, INPUT[] inputs, int size);
        [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
        [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
        [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
        [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
        [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
        [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
        [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
        [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
        [DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);
        [DllImport("user32.dll")] public static extern IntPtr MonitorFromPoint(POINT p, uint flags);
        [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
        [DllImport("kernel32.dll", SetLastError = true)] public static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
        [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
        [DllImport("advapi32.dll", SetLastError = true)] public static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
        [DllImport("advapi32.dll", SetLastError = true)] public static extern bool GetTokenInformation(IntPtr token, int cls, IntPtr info, int len, out int needed);
        [DllImport("advapi32.dll")] public static extern IntPtr GetSidSubAuthorityCount(IntPtr sid);
        [DllImport("advapi32.dll")] public static extern IntPtr GetSidSubAuthority(IntPtr sid, uint index);
    }

    public static class Ui
    {
        public const ushort ScanJ = 0x24, ScanCtrl = 0x1D, ScanAlt = 0x38, ScanBacktick = 0x29;
        public static ushort ScanDigit(int d) { return (ushort)(d == 0 ? 0x0B : 0x01 + d); }
        const uint KEYUP = 0x2, SCANCODE = 0x8;

        static Native.INPUT KeyInput(ushort scan, bool up)
        {
            var i = new Native.INPUT();
            i.type = 1;
            i.u.ki.scan = scan;
            i.u.ki.flags = SCANCODE | (up ? KEYUP : 0);
            return i;
        }
        public static void Send(params Native.INPUT[] inputs)
        {
            uint n = Native.SendInput((uint)inputs.Length, inputs, Marshal.SizeOf(typeof(Native.INPUT)));
            if (n != inputs.Length) throw new Exception("SendInput sent " + n + " of " + inputs.Length + " (error " + Marshal.GetLastWin32Error() + ")");
        }
        // Key down now; key up after holdMs on another thread, so a capture
        // loop is never held up. Returns the QPC time just before key down.
        public static long Tap(ushort scan, int holdMs)
        {
            long t0 = Stopwatch.GetTimestamp();
            Send(KeyInput(scan, false));
            var th = new Thread(delegate () { Thread.Sleep(holdMs); Send(KeyInput(scan, true)); });
            th.IsBackground = true; th.Start();
            return t0;
        }
        public static void TapNow(ushort scan, int holdMs) { Send(KeyInput(scan, false)); Thread.Sleep(holdMs); Send(KeyInput(scan, true)); }
        // Keys down in order, then up in reverse order.
        public static void Chord(ushort[] scans, int holdMs)
        {
            foreach (var s in scans) { Send(KeyInput(s, false)); Thread.Sleep(20); }
            Thread.Sleep(holdMs);
            for (int i = scans.Length - 1; i >= 0; i--) { Send(KeyInput(scans[i], true)); Thread.Sleep(20); }
        }
        public static void Click(int x, int y)
        {
            int w = Native.GetSystemMetrics(0), h = Native.GetSystemMetrics(1);
            var mv = new Native.INPUT(); mv.type = 0;
            mv.u.mi.dx = (int)Math.Round(x * 65535.0 / Math.Max(1, w - 1)); mv.u.mi.dy = (int)Math.Round(y * 65535.0 / Math.Max(1, h - 1));
            mv.u.mi.flags = 0x0001 | 0x8000; // MOVE | ABSOLUTE
            var dn = new Native.INPUT(); dn.type = 0; dn.u.mi.flags = 0x0002;
            var up = new Native.INPUT(); up.type = 0; up.u.mi.flags = 0x0004;
            Send(mv); Thread.Sleep(30); Send(dn); Thread.Sleep(40); Send(up);
        }
        public static void Park(int x, int y) { Native.SetCursorPos(x, y); }

        // Largest visible top-level window of any of the processes.
        public static IntPtr MainWindow(int[] pids, out string desc)
        {
            IntPtr best = IntPtr.Zero; long area = 0; string d = "";
            var set = new Dictionary<int, bool>(); foreach (int p in pids) set[p] = true;
            Native.EnumWindows(delegate (IntPtr h, IntPtr l)
            {
                uint pid; Native.GetWindowThreadProcessId(h, out pid);
                if (!set.ContainsKey((int)pid) || !Native.IsWindowVisible(h)) return true;
                Native.RECT r; Native.GetWindowRect(h, out r);
                long a = (long)(r.R - r.L) * (r.B - r.T);
                if (a > area)
                {
                    area = a; best = h;
                    var cls = new StringBuilder(128); Native.GetClassName(h, cls, 128);
                    d = string.Format("hwnd=0x{0:x} pid={1} class={2} rect={3},{4},{5},{6}", h.ToInt64(), pid, cls, r.L, r.T, r.R, r.B);
                }
                return true;
            }, IntPtr.Zero);
            desc = d;
            return best;
        }

        public static bool IsForeground(IntPtr h) { return h != IntPtr.Zero && Native.GetForegroundWindow() == h; }

        // Brings the window to the front. Windows lets a process do that
        // right after it sent input, so tap Alt first.
        public static bool Focus(IntPtr h)
        {
            if (h == IntPtr.Zero) return false;
            for (int i = 0; i < 3; i++)
            {
                if (IsForeground(h)) return true;
                TapNow(ScanAlt, 10);
                Native.BringWindowToTop(h);
                Native.SetForegroundWindow(h);
                Thread.Sleep(150);
            }
            return IsForeground(h);
        }

        public static int WindowPid(IntPtr h)
        {
            if (h == IntPtr.Zero) return 0;
            uint pid; Native.GetWindowThreadProcessId(h, out pid);
            return (int)pid;
        }

        // Mandatory integrity level of a process: the last RID of its
        // integrity SID (0x1000 low, 0x2000 medium, 0x2100 medium plus,
        // 0x3000 high, 0x4000 system), or -1 when it cannot be read.
        public static int IntegrityLevel(int pid)
        {
            if (pid <= 0) return -1;
            IntPtr proc = Native.OpenProcess(0x1000, false, pid); // PROCESS_QUERY_LIMITED_INFORMATION
            if (proc == IntPtr.Zero) return -1;
            IntPtr tok = IntPtr.Zero, buf = IntPtr.Zero;
            try
            {
                if (!Native.OpenProcessToken(proc, 0x8, out tok)) return -1; // TOKEN_QUERY
                int need;
                Native.GetTokenInformation(tok, 25, IntPtr.Zero, 0, out need); // TokenIntegrityLevel
                if (need <= 0) return -1;
                buf = Marshal.AllocHGlobal(need);
                if (!Native.GetTokenInformation(tok, 25, buf, need, out need)) return -1;
                IntPtr sid = Marshal.ReadIntPtr(buf); // TOKEN_MANDATORY_LABEL.Label.Sid
                int n = Marshal.ReadByte(Native.GetSidSubAuthorityCount(sid));
                if (n < 1) return -1;
                return Marshal.ReadInt32(Native.GetSidSubAuthority(sid, (uint)(n - 1)));
            }
            finally
            {
                if (buf != IntPtr.Zero) Marshal.FreeHGlobal(buf);
                if (tok != IntPtr.Zero) Native.CloseHandle(tok);
                Native.CloseHandle(proc);
            }
        }

        public static string LevelName(int level)
        {
            if (level < 0) return "unknown";
            if (level >= 0x4000) return "system";
            if (level >= 0x3000) return "high";
            if (level >= 0x2100) return "medium+";
            if (level >= 0x2000) return "medium";
            if (level >= 0x1000) return "low";
            return "untrusted";
        }

        // Windows drops input a process sends to a window of a process at a
        // higher integrity level (UIPI). Unknown levels are not counted here;
        // the page mode switch still checks that keys arrive.
        public static bool KeysBlocked(int probe, int app) { return probe >= 0 && app >= 0 && app > probe; }
    }

    public class Dda : IDisposable
    {
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)] public struct OUT_DESC { [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string Name; public Native.RECT R; public int Attached, Rotation; public IntPtr Monitor; }
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)] public struct AD_DESC1 { [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string Desc; public uint Vendor, Device, SubSys, Rev; public UIntPtr Vid, Sys, Shared; public uint LuidLo; public int LuidHi; public uint Flags; }
        [StructLayout(LayoutKind.Sequential)] public struct OUTDUPL_DESC { public uint W, H, RefNum, RefDen, Format, Scanline, Scaling, Rotation; public int InSysMem; }
        [StructLayout(LayoutKind.Sequential)] public struct FRAME_INFO { public long LastPresentTime, LastMouseUpdateTime; public uint AccumulatedFrames; public int RectsCoalesced, ProtectedMasked, PtrX, PtrY, PtrVisible; public uint MetaSize, PtrShapeSize; }
        [StructLayout(LayoutKind.Sequential)] public struct TEX2D_DESC { public uint Width, Height, MipLevels, ArraySize, Format, SampleCount, SampleQuality, Usage, BindFlags, CPUAccessFlags, MiscFlags; }
        [StructLayout(LayoutKind.Sequential)] public struct MAPPED { public IntPtr pData; public uint RowPitch, DepthPitch; }
        [StructLayout(LayoutKind.Sequential)] public struct BOX { public uint Left, Top, Front, Right, Bottom, Back; }

        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int QID(IntPtr s, ref Guid g, out IntPtr o);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate uint RelD(IntPtr s);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int EnumD(IntPtr s, uint i, out IntPtr o);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int ODescD(IntPtr s, out OUT_DESC d);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int ADescD(IntPtr s, out AD_DESC1 d);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int DupOutD(IntPtr s, IntPtr dev, out IntPtr o);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate void DupDescD(IntPtr s, out OUTDUPL_DESC d);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int AcquireD(IntPtr s, uint t, out FRAME_INFO fi, out IntPtr res);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int NoArgD(IntPtr s);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int CreateTex2DD(IntPtr s, ref TEX2D_DESC d, IntPtr init, out IntPtr t);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate void CopyResD(IntPtr s, IntPtr dst, IntPtr src);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate void CopySubD(IntPtr s, IntPtr dst, uint dstSub, uint x, uint y, uint z, IntPtr src, uint srcSub, ref BOX box);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int MapD(IntPtr s, IntPtr res, uint sub, int type, uint flags, out MAPPED m);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate void UnmapD(IntPtr s, IntPtr res, uint sub);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate void VoidD(IntPtr s);
        [DllImport("dxgi.dll")] static extern int CreateDXGIFactory1(ref Guid g, out IntPtr f);
        [DllImport("d3d11.dll")] static extern int D3D11CreateDevice(IntPtr adapter, int driverType, IntPtr software, uint flags, IntPtr levels, uint nLevels, uint sdk, out IntPtr device, out int level, out IntPtr ctx);

        static T F<T>(IntPtr o, int i) where T : class
        {
            IntPtr vt = Marshal.ReadIntPtr(o);
            return (T)(object)Marshal.GetDelegateForFunctionPointer(Marshal.ReadIntPtr(vt, i * IntPtr.Size), typeof(T));
        }
        static void Rel(IntPtr p) { if (p != IntPtr.Zero) F<RelD>(p, 2)(p); }
        static IntPtr QI(IntPtr o, string g) { Guid id = new Guid(g); IntPtr r; Chk(F<QID>(o, 0)(o, ref id, out r), "QueryInterface " + g); return r; }
        static void Chk(int hr, string what) { if (hr < 0) throw new DdaException(what, hr); }

        public const int WaitTimeout = unchecked((int)0x887A0027), AccessLost = unchecked((int)0x887A0026);
        IntPtr dev, ctx, dup, staging, tex;
        IntPtr[] boxStg = new IntPtr[2];
        bool held;
        public int W, H;
        public uint RefNum, RefDen;
        public string Adapter = "", Output = "";
        public FRAME_INFO Fi;
        public long Reopens;

        public string Open()
        {
            var pt = new Native.POINT();
            IntPtr hmon = Native.MonitorFromPoint(pt, 1); // MONITOR_DEFAULTTOPRIMARY
            Guid gf = new Guid("770aae78-f26f-4dba-a829-253c83d1b387");
            IntPtr f; Chk(CreateDXGIFactory1(ref gf, out f), "CreateDXGIFactory1");
            IntPtr adapter = IntPtr.Zero, output = IntPtr.Zero;
            var sb = new StringBuilder();
            try
            {
                for (uint ai = 0; ai < 16 && output == IntPtr.Zero; ai++)
                {
                    IntPtr ad; if (F<EnumD>(f, 12)(f, ai, out ad) < 0) break;
                    AD_DESC1 adesc; F<ADescD>(ad, 10)(ad, out adesc);
                    for (uint oi = 0; oi < 16; oi++)
                    {
                        IntPtr op; if (F<EnumD>(ad, 7)(ad, oi, out op) < 0) break;
                        OUT_DESC od; F<ODescD>(op, 7)(op, out od);
                        sb.AppendFormat("[{0}] {1} {2},{3},{4},{5}; ", adesc.Desc, od.Name, od.R.L, od.R.T, od.R.R, od.R.B);
                        if (od.Monitor == hmon && output == IntPtr.Zero) { output = op; Adapter = adesc.Desc; Output = od.Name; } else Rel(op);
                    }
                    if (output != IntPtr.Zero) adapter = ad; else Rel(ad);
                }
            }
            finally { Rel(f); }
            if (output == IntPtr.Zero) throw new Exception("no DXGI output shows the primary monitor: " + sb);
            try
            {
                int lvl;
                Chk(D3D11CreateDevice(adapter, 0, IntPtr.Zero, 0x20, IntPtr.Zero, 0, 7, out dev, out lvl, out ctx), "D3D11CreateDevice");
                IntPtr o1 = QI(output, "00cddea8-939b-4b83-a340-a685226666cc");
                try { Chk(F<DupOutD>(o1, 22)(o1, dev, out dup), "DuplicateOutput"); } finally { Rel(o1); }
            }
            finally { Rel(output); Rel(adapter); }
            OUTDUPL_DESC d; F<DupDescD>(dup, 7)(dup, out d);
            W = (int)d.W; H = (int)d.H; RefNum = d.RefNum; RefDen = d.RefDen;
            var sd = new TEX2D_DESC(); sd.Width = d.W; sd.Height = d.H; sd.MipLevels = 1; sd.ArraySize = 1; sd.Format = 87; sd.SampleCount = 1; sd.Usage = 3; sd.CPUAccessFlags = 0x20000;
            Chk(F<CreateTex2DD>(dev, 5)(dev, ref sd, IntPtr.Zero, out staging), "staging texture");
            for (int i = 0; i < 2; i++) Chk(F<CreateTex2DD>(dev, 5)(dev, ref sd, IntPtr.Zero, out boxStg[i]), "box staging texture");
            return string.Format(CultureInfo.InvariantCulture, "dda {0}x{1} refresh={2}/{3} ({4:F2} Hz) adapter=[{5}] output={6}", W, H, RefNum, RefDen, Hz, Adapter, Output);
        }
        public double Hz { get { return RefDen == 0 ? 0 : (double)RefNum / RefDen; } }

        void ReleaseHeld()
        {
            if (!held) return;
            Rel(tex); tex = IntPtr.Zero;
            F<NoArgD>(dup, 14)(dup);
            held = false;
        }

        // 1 = a new desktop image is held (read it with ReadFull/CopyBox),
        // 0 = nothing new within the timeout (or only the pointer moved),
        // 3 = access lost (mode change, secure desktop); reopened.
        public int Acquire(int timeoutMs)
        {
            ReleaseHeld();
            FRAME_INFO fi; IntPtr res;
            int hr = F<AcquireD>(dup, 8)(dup, (uint)Math.Max(0, timeoutMs), out fi, out res);
            if (hr == WaitTimeout) return 0;
            if (hr == AccessLost)
            {
                Close(); Thread.Sleep(200); Open(); Reopens++;
                return 3;
            }
            Chk(hr, "AcquireNextFrame");
            held = true; Fi = fi;
            if (fi.LastPresentTime == 0) { Rel(res); return 0; }
            try { tex = QI(res, "6f15aaf2-d208-4e89-9ab4-489535d34f9c"); } finally { Rel(res); }
            return 1;
        }

        void MapInto(IntPtr stg, Img dst, int w, int h)
        {
            MAPPED m; Chk(F<MapD>(ctx, 14)(ctx, stg, 0, 1, 0, out m), "Map");
            try
            {
                for (int y = 0; y < h; y++) Marshal.Copy(new IntPtr(m.pData.ToInt64() + (long)y * m.RowPitch), dst.P, y * w * 4, w * 4);
            }
            finally { F<UnmapD>(ctx, 15)(ctx, stg, 0); }
        }
        public Img ReadFull()
        {
            if (tex == IntPtr.Zero) throw new Exception("no frame held");
            var im = new Img(W, H);
            F<CopyResD>(ctx, 47)(ctx, staging, tex);
            MapInto(staging, im, W, H);
            return im;
        }
        // Box reads in two steps. CopyBox queues a copy of the box
        // [x0, x1) x [y0, y1) of the held frame into staging slot 0 or 1 and
        // submits it; MapBox reads a slot back into dst (x1-x0 by y1-y0).
        // Map waits for the copy. Without a GPU that wait lasts up to one
        // refresh, so the probe maps a slot one frame later, when its copy
        // is done, and never waits on the frame it just got.
        public void CopyBox(int slot, int x0, int y0, int x1, int y1)
        {
            if (tex == IntPtr.Zero) throw new Exception("no frame held");
            var b = new BOX(); b.Left = (uint)x0; b.Top = (uint)y0; b.Front = 0; b.Right = (uint)x1; b.Bottom = (uint)y1; b.Back = 1;
            F<CopySubD>(ctx, 46)(ctx, boxStg[slot], 0, 0, 0, 0, tex, 0, ref b);
            F<VoidD>(ctx, 111)(ctx); // Flush
        }
        public void MapBox(int slot, int w, int h, Img dst) { MapInto(boxStg[slot], dst, w, h); }

        public void Close()
        {
            if (dup != IntPtr.Zero) ReleaseHeld();
            Rel(staging); Rel(boxStg[0]); Rel(boxStg[1]); Rel(dup); Rel(ctx); Rel(dev);
            staging = boxStg[0] = boxStg[1] = dup = ctx = dev = IntPtr.Zero; held = false;
        }
        public void Dispose() { Close(); }
    }

    public class DdaException : Exception
    {
        public int HResult2;
        public DdaException(string what, int hr) : base(what + " failed hr=0x" + hr.ToString("x8")) { HResult2 = hr; }
    }

    public class FrameRec
    {
        public long Qpc; public uint Accum; public FrameRead R;
        public string Row()
        {
            return string.Format(CultureInfo.InvariantCulture, "{0},{1},{2},{3},{4},{5},{6},{7}", Qpc, Accum, R.Valid ? (int)R.Id16 : -1, R.Valid ? R.Mode : -1,
                R.Valid ? 1 : 0, R.PatchLuma, R.Valid ? R.Missed : -1, R.Valid ? R.Keys : -1);
        }
        public const string Header = "qpc,accum,id16,mode,valid,patch_luma,missed,keys";
    }

    // The capture side of the probe. Not thread safe: one thread at a time.
    public class Probe
    {
        public Dda D; public Map M; public int[] Box; public Img Band;
        public IntPtr Target;
        public FrameRec Last, LastValid;
        public long Frames, ValidFrames;
        public static double Freq { get { return Stopwatch.Frequency; } }
        public static double Ms(long dq) { return dq * 1000.0 / Stopwatch.Frequency; }

        public Probe(Dda d, Map m)
        {
            D = d; M = m;
            Box = m.BandBox(d.W, d.H);
            Band = new Img(Box[2] - Box[0], Box[3] - Box[1]);
        }

        // Test seams. A probe made with no screen takes its frames from
        // Source; the window and key calls can be swapped the same way.
        public Probe() { }
        public Func<int, FrameRec> Source;
        public Func<IntPtr, bool> IsForeground = Ui.IsForeground;
        public Func<IntPtr, bool> Focus = Ui.Focus;
        public Func<ushort, int, long> Tap = Ui.Tap;
        public Action<ushort, int> TapNow = Ui.TapNow;

        // Time the probe spends on each new frame besides waiting for it
        // (copy, map, read; ms). If it nears one refresh, the probe itself
        // makes the screen merge frames.
        public List<double> Busy = new List<double>();

        // Frames are read one step late: a new frame's box is copied, then
        // the frame before it (whose copy is done) is read and returned. With
        // no new frame within the timeout, the waiting frame is read then.
        // Each record keeps its own present time, so timing is not shifted.
        FrameRec pending; int pendingSlot, nextSlot;

        public FrameRec Next(int timeoutMs)
        {
            if (Source != null) { var s = Source(timeoutMs); if (s != null) Took(s); return s; }
            int r = D.Acquire(timeoutMs);
            if (r == 3) { pending = null; return null; } // reopened: the copies are gone
            if (r != 1) return pending != null ? ReadPending() : null;
            long b0 = Stopwatch.GetTimestamp();
            var rec = new FrameRec(); rec.Qpc = D.Fi.LastPresentTime; rec.Accum = D.Fi.AccumulatedFrames;
            int slot = nextSlot; nextSlot ^= 1;
            D.CopyBox(slot, Box[0], Box[1], Box[2], Box[3]);
            FrameRec done = pending != null ? ReadPending() : null;
            pending = rec; pendingSlot = slot;
            if (Busy.Count < 100000) Busy.Add(Ms(Stopwatch.GetTimestamp() - b0));
            return done;
        }

        FrameRec ReadPending()
        {
            var rec = pending; pending = null;
            D.MapBox(pendingSlot, Box[2] - Box[0], Box[3] - Box[1], Band);
            rec.R = Locate.Read(Band, Box[0], Box[1], M);
            Took(rec);
            return rec;
        }

        void Took(FrameRec rec)
        {
            Last = rec; Frames++;
            if (rec.R.Valid) { LastValid = rec; ValidFrames++; }
        }

        public List<FrameRec> CaptureFor(double ms)
        {
            var l = new List<FrameRec>();
            long end = Stopwatch.GetTimestamp() + (long)(ms * Freq / 1000);
            while (true)
            {
                long left = end - Stopwatch.GetTimestamp();
                if (left <= 0) break;
                var r = Next((int)Math.Min(50, Math.Max(1, Ms(left))));
                if (r != null) l.Add(r);
            }
            return l;
        }

        // Starts a new set on the page: presses the digit for the content mode
        // until a frame from after the press shows that mode and an empty lag
        // mean. The page empties the mean only when it gets a digit, and a
        // mean of any key reads as more than 0. So neither a frame from before
        // the press nor a digit that was lost passes for a new set, also when
        // the page was in that mode already.
        public bool SetMode(int mode, double timeoutMs)
        {
            long start = Stopwatch.GetTimestamp(), pressed = 0; int presses = 0;
            while (true)
            {
                double ms = Ms(Stopwatch.GetTimestamp() - start);
                if (ms >= timeoutMs) return false;
                if (presses == 0 || ms > presses * 1500)
                {
                    if (FocusFor() == "lost") return false; // never a key into another window
                    if (presses == 0) pressed = Stopwatch.GetTimestamp();
                    TapNow(Ui.ScanDigit(mode), 30); presses++;
                }
                var r = Next(20);
                if (r != null && r.R.Valid && r.Qpc > pressed && r.R.Mode == mode && r.R.Lag10 == 0) return true;
            }
        }

        // "ok" or "refocused" when the target window has the focus (only
        // then may a key be sent), "lost" when it is not there or cannot
        // be brought to the front.
        string FocusFor()
        {
            if (Target == IntPtr.Zero) return "lost";
            if (IsForeground(Target)) return "ok";
            return Focus(Target) && IsForeground(Target) ? "refocused" : "lost";
        }

        public const string LatencyHeader = "trial,wait_ms,t0_qpc,t1_qpc,loop_ms,valid,reason,frame_id,accum,patch_to,keys_before,keys_after,focus";

        // One latency trial: random wait, J key, wait for the patch to flip.
        public string Trial(int n, Random rnd, int holdMs, double timeoutMs)
        {
            int wait = 250 + rnd.Next(501);
            long ws = Stopwatch.GetTimestamp();
            while (Ms(Stopwatch.GetTimestamp() - ws) < wait) Next(5);
            if (Target == IntPtr.Zero) return Row(n, wait, 0, 0, false, "no target window", null, -1, -1, "lost");
            string focus = FocusFor();
            if (focus == "lost") return Row(n, wait, 0, 0, false, "focus lost; no key sent", null, -1, -1, focus);
            if (LastValid == null || Last == null || !Last.R.Valid)
                return Row(n, wait, 0, 0, false, "no valid frame before the key", null, -1, -1, focus);
            bool before = LastValid.R.PatchLuma < 128;
            int keysBefore = LastValid.R.Keys;
            long t0 = Tap(Ui.ScanJ, holdMs);
            while (true)
            {
                double el = Ms(Stopwatch.GetTimestamp() - t0);
                if (el > timeoutMs) return Row(n, wait, t0, 0, false, "no flip within " + timeoutMs + " ms", null, keysBefore, -1, focus);
                var r = Next((int)Math.Max(1, Math.Min(20, timeoutMs - el)));
                if (r == null || r.R.PatchLuma < 0) continue;
                bool now = r.R.PatchLuma < 128;
                if (now == before) continue;
                int keysAfter = r.R.Valid ? r.R.Keys : -1;
                bool ok = true; string why = "";
                // The answer counts only when the flip frame's barcode reads
                // and shows exactly one more key than before.
                if (r.Qpc < t0) { ok = false; why = "frame older than key"; }
                else if (!r.R.Valid) { ok = false; why = "barcode unreadable on the flip frame"; }
                else if (keysAfter != ((keysBefore + 1) & 15)) { ok = false; why = "key count " + keysBefore + "->" + keysAfter; }
                return Row(n, wait, t0, r.Qpc, ok, why, r, keysBefore, keysAfter, focus);
            }
        }

        static string Row(int n, int wait, long t0, long t1, bool ok, string why, FrameRec r, int kb, int ka, string focus)
        {
            double loop = t1 > 0 && t0 > 0 ? Ms(t1 - t0) : double.NaN;
            return string.Format(CultureInfo.InvariantCulture, "{0},{1},{2},{3},{4},{5},{6},{7},{8},{9},{10},{11},{12}",
                n, wait, t0, t1, Csv.F(loop, 3), ok ? 1 : 0, why.Replace(',', ';'),
                r != null && r.R.Valid ? (int)r.R.Id16 : -1, r != null ? (int)r.Accum : -1,
                r != null ? (r.R.PatchLuma < 128 ? "black" : "white") : "", kb, ka, focus);
        }

        // Background capture (outage): frames go to a list until Stop.
        Thread bg; volatile bool bgStop; List<FrameRec> bgRows; Exception bgError;
        public void StartBackground()
        {
            bgRows = new List<FrameRec>(); bgStop = false; bgError = null;
            bg = new Thread(delegate ()
            {
                try { while (!bgStop) { var r = Next(20); if (r != null) lock (bgRows) bgRows.Add(r); } }
                catch (Exception e) { bgError = e; }
            });
            bg.IsBackground = true; bg.Start();
        }
        public bool BackgroundRunning { get { return bg != null; } }
        public int BackgroundCount { get { if (bgRows == null) return 0; lock (bgRows) return bgRows.Count; } }
        public List<FrameRec> Snapshot() { if (bgRows == null) return new List<FrameRec>(); lock (bgRows) return new List<FrameRec>(bgRows); }
        public List<FrameRec> StopBackground()
        {
            if (bg == null) return new List<FrameRec>();
            bgStop = true; bg.Join(); bg = null;
            if (bgError != null) throw new Exception("background capture failed: " + bgError.Message, bgError);
            return bgRows;
        }

        public static void WriteFrames(string path, List<FrameRec> rows)
        {
            using (var w = new StreamWriter(path, false, new UTF8Encoding(false)))
            {
                w.WriteLine(FrameRec.Header);
                foreach (var r in rows) w.WriteLine(r.Row());
            }
        }

        // Ids per second, frames per second and valid share over a capture.
        public string BusyText()
        {
            if (Busy.Count == 0) return "probe work per frame: no frames";
            double[] s = Stats.Sorted(Busy);
            return string.Format(CultureInfo.InvariantCulture, "probe work per frame p50 {0:F2} p95 {1:F2} max {2:F2} ms ({3} frames)",
                Stats.Pct(s, 0.5), Stats.Pct(s, 0.95), s[s.Length - 1], s.Length);
        }

        public static string Describe(List<FrameRec> rows)
        {
            if (rows.Count < 2) return "frames=" + rows.Count;
            int valid = 0, newIds = 0; long prev = -1;
            foreach (var r in rows) { if (!r.R.Valid) continue; valid++; if (r.R.Id16 != prev) newIds++; prev = r.R.Id16; }
            double s = Ms(rows[rows.Count - 1].Qpc - rows[0].Qpc) / 1000;
            return string.Format(CultureInfo.InvariantCulture, "frames={0} valid={1} new_ids={2} seconds={3:F2} fps={4:F1} new_id_rate={5:F1}/s",
                rows.Count, valid, newIds, s, s > 0 ? (rows.Count - 1) / s : 0, s > 0 ? (newIds - 1) / s : 0);
        }
    }

    // Turns the probe's CSV files into numbers. Pure functions (rows or
    // files in, numbers out), so the tests can feed it made-up runs.
    public static class Analyzer
    {
        public const double StutterMs = 33.4, FreezeMs = 100, MaxInvalidPct = 5, MaxUncertainPct = 1, VsyncMs = 16.7;
        public const double StableWindowMs = 500, CatchUpIds = 3, DropAfterMs = 10000, FitMs = 5000, GarbleMs = 5000;
        public const int StableMinIds = 27;

        public class Frame { public long Qpc; public uint Accum; public int Id16 = -1, Mode = -1, Missed = -1; public bool Valid; }

        public static List<Frame> Frames(List<Dictionary<string, string>> rows)
        {
            var l = new List<Frame>();
            foreach (var r in rows)
            {
                var f = new Frame();
                f.Qpc = Csv.L(r, "qpc"); f.Accum = (uint)Csv.L(r, "accum");
                f.Valid = r["valid"] == "1";
                f.Id16 = (int)Csv.L(r, "id16"); f.Mode = (int)Csv.L(r, "mode");
                string m;
                if (r.TryGetValue("missed", out m) && m.Length > 0) f.Missed = int.Parse(m, CultureInfo.InvariantCulture);
                l.Add(f);
            }
            return l;
        }

        public static List<Frame> Frames(List<FrameRec> recs)
        {
            var l = new List<Frame>();
            foreach (var r in recs)
            {
                var f = new Frame(); f.Qpc = r.Qpc; f.Accum = r.Accum; f.Valid = r.R.Valid;
                if (r.R.Valid) { f.Id16 = (int)r.R.Id16; f.Mode = r.R.Mode; f.Missed = r.R.Missed; }
                l.Add(f);
            }
            return l;
        }

        // Signed difference of two 16-bit frame ids.
        public static int IdDelta(int now, int prev) { return ((now - prev + 32768) & 0xFFFF) - 32768; }

        // A frame that shows a newer id than every frame before it. Idx is
        // the id unwrapped to a running count; Step is how far it moved.
        // UnreadBefore: a frame whose barcode did not read was captured
        // since the previous new frame (it may have shown the skipped ids).
        // MergedBefore: a frame captured since the previous new frame merged
        // presents (AccumulatedFrames > 1) though it read as a repeat, an
        // older id or another page mode (the merged presents may have shown
        // the skipped ids).
        public class NewFrame { public long Qpc, Idx; public int Step; public uint Accum; public bool UnreadBefore, MergedBefore; }

        public static List<NewFrame> NewFrames(List<Frame> fs, int mode, out int repeats, out int reorders)
        {
            var l = new List<NewFrame>(); repeats = 0; reorders = 0;
            int prev = -1; long idx = 0; bool unread = false, merged = false;
            foreach (var f in fs)
            {
                if (!f.Valid) { unread = true; continue; }
                if (mode >= 0 && f.Mode != mode) { if (f.Accum > 1) merged = true; continue; }
                int d = prev < 0 ? 0 : IdDelta(f.Id16, prev);
                if (prev >= 0 && d == 0) { repeats++; if (f.Accum > 1) merged = true; continue; }
                if (d < 0) { reorders++; if (f.Accum > 1) merged = true; continue; }
                if (prev < 0) idx = f.Id16; else idx += d;
                prev = f.Id16;
                var n = new NewFrame(); n.Qpc = f.Qpc; n.Idx = idx; n.Step = d; n.Accum = f.Accum; n.UnreadBefore = unread; n.MergedBefore = merged;
                l.Add(n); unread = false; merged = false;
            }
            return l;
        }

        // ---- fps and dropped frames ----
        public class FpsResult
        {
            public int Rows, Valid, Garbled, WrongMode, NewIds, Repeats, Reorders, UncertainFrames, Stutters, Freezes, Windows;
            public long Span, Dropped, UncertainIds, HostMissed = -1;
            public double Seconds, IdRate, FpsP50, FpsP5, IntP50, IntP95, IntP99, StutterPerMin, FreezeMaxMs, DropPct, UncertainPct, RepeatPct, GarbledPct;
            public List<double> Intervals = new List<double>(), PerSecond = new List<double>();
            public bool Ok; public string Why = "";
        }

        public static FpsResult Fps(List<Frame> fs, double freq, int mode) { return Fps(fs, freq, mode, MaxUncertainPct); }

        // maxUncertainPct: the probe's own check may use a looser limit on a
        // test machine whose screen merges frames (CI); the summary always
        // uses MaxUncertainPct.
        public static FpsResult Fps(List<Frame> fs, double freq, int mode, double maxUncertainPct)
        {
            var r = new FpsResult();
            int firstMissed = -1, lastMissed = -1;
            foreach (var f in fs)
            {
                r.Rows++;
                if (f.Accum > 1) r.UncertainFrames++;
                if (!f.Valid) { r.Garbled++; continue; }
                r.Valid++;
                if (mode >= 0 && f.Mode != mode) { r.WrongMode++; continue; }
                if (f.Missed >= 0) { if (firstMissed < 0) firstMissed = f.Missed; lastMissed = f.Missed; }
            }
            int rep, reo;
            var nf = NewFrames(fs, mode, out rep, out reo);
            r.Repeats = rep; r.Reorders = reo; r.NewIds = nf.Count;
            if (firstMissed >= 0) r.HostMissed = (lastMissed - firstMissed) & 0xFFFF;
            for (int i = 1; i < nf.Count; i++)
            {
                double iv = (nf[i].Qpc - nf[i - 1].Qpc) * 1000.0 / freq;
                r.Intervals.Add(iv);
                if (iv > StutterMs) r.Stutters++;
                if (iv > FreezeMs) r.Freezes++;
                if (iv > r.FreezeMaxMs) r.FreezeMaxMs = iv;
                // Skipped ids are dropped only when nothing between the two
                // readable frames could have shown them: one present
                // (AccumulatedFrames 1), no unread frame and no merged frame
                // in the gap.
                if (nf[i].Step > 1)
                {
                    if (nf[i].Accum <= 1 && !nf[i].UnreadBefore && !nf[i].MergedBefore) r.Dropped += nf[i].Step - 1;
                    else r.UncertainIds += nf[i].Step - 1;
                }
            }
            if (nf.Count >= 2)
            {
                r.Span = nf[nf.Count - 1].Idx - nf[0].Idx + 1;
                r.Seconds = (nf[nf.Count - 1].Qpc - nf[0].Qpc) / freq;
                r.IdRate = r.Seconds > 0 ? (r.Span - 1) / r.Seconds : double.NaN;
                // New frames in each whole second from the first new frame.
                long win = (long)Math.Round(freq), end = nf[nf.Count - 1].Qpc;
                int j = 0;
                for (long t = nf[0].Qpc; t + win <= end; t += win)
                {
                    while (j < nf.Count && nf[j].Qpc < t) j++;
                    int c = 0;
                    for (int k = j; k < nf.Count && nf[k].Qpc < t + win; k++) c++;
                    r.PerSecond.Add(c);
                }
            }
            r.Windows = r.PerSecond.Count;
            double[] ps = Stats.Sorted(r.PerSecond), iv2 = Stats.Sorted(r.Intervals);
            r.FpsP50 = Stats.Pct(ps, 0.5); r.FpsP5 = Stats.Pct(ps, 0.05);
            r.IntP50 = Stats.Pct(iv2, 0.5); r.IntP95 = Stats.Pct(iv2, 0.95); r.IntP99 = Stats.Pct(iv2, 0.99);
            r.StutterPerMin = r.Seconds > 0 ? r.Stutters / (r.Seconds / 60) : double.NaN;
            r.DropPct = r.Span > 0 ? 100.0 * r.Dropped / r.Span : double.NaN;
            r.UncertainPct = r.Rows > 0 ? 100.0 * r.UncertainFrames / r.Rows : double.NaN;
            r.RepeatPct = r.Valid > 0 ? 100.0 * r.Repeats / r.Valid : double.NaN;
            r.GarbledPct = r.Rows > 0 ? 100.0 * r.Garbled / r.Rows : double.NaN;
            var why = new List<string>();
            if (r.NewIds < 2) why.Add("fewer than 2 frames");
            if (r.UncertainPct > maxUncertainPct) why.Add("probe uncertain " + Csv.F(r.UncertainPct, 2) + "% > " + Csv.F(maxUncertainPct, 2) + "%");
            if (r.WrongMode > 0) why.Add(r.WrongMode + " frames in another content mode");
            r.Ok = why.Count == 0; r.Why = string.Join("; ", why.ToArray());
            return r;
        }

        // ---- latency ----
        public class LatResult
        {
            public int Trials, Valid, Refocused, Lost;
            public double InvalidPct, P50, P95, P99, Mean, PageLagMs = double.NaN, RttMs = double.NaN, G2gP50 = double.NaN, G2gP95 = double.NaN;
            public List<double> Loops = new List<double>();
            public SortedDictionary<string, int> Reasons = new SortedDictionary<string, int>();
            public bool Ok; public string Why = "";
        }

        public static LatResult Latency(List<Dictionary<string, string>> rows, double pageLagMs, double rttMs)
        {
            var r = new LatResult(); r.PageLagMs = pageLagMs; r.RttMs = rttMs;
            foreach (var row in rows)
            {
                r.Trials++;
                string focus;
                if (row.TryGetValue("focus", out focus)) { if (focus == "refocused") r.Refocused++; else if (focus == "lost") r.Lost++; }
                double loop = Csv.D(row, "loop_ms");
                if (row["valid"] == "1" && !double.IsNaN(loop)) { r.Loops.Add(loop); r.Valid++; continue; }
                string why; row.TryGetValue("reason", out why);
                if (string.IsNullOrEmpty(why)) why = "invalid";
                int c; r.Reasons.TryGetValue(why, out c); r.Reasons[why] = c + 1;
            }
            FinishLat(r);
            return r;
        }

        public static LatResult Pool(List<LatResult> sets)
        {
            var p = new LatResult();
            double lag = 0; int nLag = 0;
            foreach (var s in sets)
            {
                p.Trials += s.Trials; p.Valid += s.Valid; p.Refocused += s.Refocused; p.Lost += s.Lost;
                p.Loops.AddRange(s.Loops);
                foreach (var kv in s.Reasons) { int c; p.Reasons.TryGetValue(kv.Key, out c); p.Reasons[kv.Key] = c + kv.Value; }
                if (!double.IsNaN(s.PageLagMs)) { lag += s.PageLagMs; nLag++; }
                if (double.IsNaN(p.RttMs)) p.RttMs = s.RttMs;
            }
            p.PageLagMs = nLag > 0 ? lag / nLag : double.NaN;
            FinishLat(p);
            return p;
        }

        static void FinishLat(LatResult r)
        {
            double[] s = Stats.Sorted(r.Loops);
            r.P50 = Stats.Pct(s, 0.5); r.P95 = Stats.Pct(s, 0.95); r.P99 = Stats.Pct(s, 0.99); r.Mean = Stats.Mean(s);
            r.InvalidPct = r.Trials > 0 ? 100.0 * (r.Trials - r.Valid) / r.Trials : double.NaN;
            if (!double.IsNaN(r.RttMs) && !double.IsNaN(r.PageLagMs))
            {
                double c = r.RttMs / 2 + r.PageLagMs + VsyncMs;
                r.G2gP50 = r.P50 - c; r.G2gP95 = r.P95 - c;
            }
            var why = new List<string>();
            if (r.Valid == 0) why.Add("no valid trial");
            if (r.InvalidPct > MaxInvalidPct) why.Add("invalid " + Csv.F(r.InvalidPct, 1) + "% > " + MaxInvalidPct + "%");
            r.Ok = why.Count == 0; r.Why = string.Join("; ", why.ToArray());
        }

        // ---- recovery after an outage ----
        public class OutEvent
        {
            public int N; public double Seconds; public long TBlock, TUnblock;
            public double FreezeMs = double.NaN, FirstMs = double.NaN, StableMs = double.NaN, CatchUpMs = double.NaN, BehindAtFirst = double.NaN;
            public int Garbled; public bool Blocked, Dropped; public string Note = "";
            // From the outage file: whether the block happened, the rules.
            public bool Failed; public long RulesAdded = -1, RulesLeft = -1; public string RowNote = "";
        }

        // Time from the last new frame up to tUnblock (how long the picture
        // stood still while the app was cut off).
        public static double Freeze(List<NewFrame> nf, long tUnblock, double freq)
        {
            NewFrame last = null;
            foreach (var n in nf) { if (n.Qpc <= tUnblock) last = n; else break; }
            return last == null ? double.NaN : (tUnblock - last.Qpc) * 1000.0 / freq;
        }

        public static double FreezeFromRecs(List<FrameRec> recs, long tUnblock, double freq)
        {
            int a, b;
            return Freeze(NewFrames(Frames(recs), -1, out a, out b), tUnblock, freq);
        }

        public static OutEvent OutageEvent(List<NewFrame> nf, List<Frame> all, int n, double seconds, long tb, long tu, double freq)
        {
            var e = new OutEvent(); e.N = n; e.Seconds = seconds; e.TBlock = tb; e.TUnblock = tu;
            double ms = 1000.0 / freq;
            var notes = new List<string>();
            int iLast = -1;
            for (int i = 0; i < nf.Count; i++) { if (nf[i].Qpc <= tu) iLast = i; else break; }
            if (iLast < 0) { e.Note = "no frame before the outage"; return e; }
            e.FreezeMs = (tu - nf[iLast].Qpc) * ms;
            e.Blocked = e.FreezeMs >= 0.8 * seconds * 1000;
            if (!e.Blocked) notes.Add("picture did not stop (freeze " + Csv.F(e.FreezeMs, 0) + " ms)");
            int iFirst = iLast + 1;
            if (iFirst >= nf.Count || (nf[iFirst].Qpc - tu) * ms > DropAfterMs) { e.Dropped = true; notes.Add("no new frame within 10 s"); }
            else e.FirstMs = (nf[iFirst].Qpc - tu) * ms;
            if (!e.Dropped)
            {
                // Stable: the first 500 ms window that starts on a new frame,
                // holds >= 27 new ids and has no gap over 100 ms.
                for (int i = iFirst; i < nf.Count; i++)
                {
                    double s0 = (nf[i].Qpc - tu) * ms;
                    if (s0 > DropAfterMs) break;
                    long wEnd = nf[i].Qpc + (long)Math.Round(StableWindowMs / ms);
                    int j = i, c = 0; bool gap = false;
                    while (j < nf.Count && nf[j].Qpc < wEnd)
                    {
                        if (j > i && (nf[j].Qpc - nf[j - 1].Qpc) * ms > FreezeMs) { gap = true; break; }
                        c++; j++;
                    }
                    if (!gap && j >= nf.Count) break; // the data ends inside the window
                    if (!gap && (wEnd - nf[j - 1].Qpc) * ms > FreezeMs) gap = true;
                    if (!gap && c >= StableMinIds) { e.StableMs = s0; break; }
                }
                if (double.IsNaN(e.StableMs)) notes.Add("never stable within 10 s");
                // Catch-up: live id = the id rate and offset fitted over the
                // 5 s before the block, carried forward in time.
                var fit = new List<NewFrame>();
                foreach (var f in nf) { double back = (tb - f.Qpc) * ms; if (back >= 0 && back <= FitMs) fit.Add(f); }
                if (fit.Count >= 30 && fit[fit.Count - 1].Qpc > fit[0].Qpc)
                {
                    double rate = (double)(fit[fit.Count - 1].Idx - fit[0].Idx) / (fit[fit.Count - 1].Qpc - fit[0].Qpc);
                    var offs = new List<double>();
                    foreach (var f in fit) offs.Add(f.Idx - rate * (f.Qpc - tb));
                    double off = Stats.Pct(Stats.Sorted(offs), 0.5);
                    e.BehindAtFirst = off + rate * (nf[iFirst].Qpc - tb) - nf[iFirst].Idx;
                    for (int i = iFirst; i < nf.Count; i++)
                    {
                        double s0 = (nf[i].Qpc - tu) * ms;
                        if (s0 > DropAfterMs) break;
                        double live = off + rate * (nf[i].Qpc - tb);
                        if (Math.Abs(nf[i].Idx - live) <= CatchUpIds) { e.CatchUpMs = s0; break; }
                    }
                    if (double.IsNaN(e.CatchUpMs)) notes.Add("did not catch up within 10 s");
                }
                else notes.Add("too few frames before the block to fit the live id");
            }
            foreach (var f in all)
            {
                double s0 = (f.Qpc - tu) * ms;
                if (s0 > 0 && s0 <= GarbleMs && !f.Valid) e.Garbled++;
            }
            e.Note = string.Join("; ", notes.ToArray());
            return e;
        }

        public const string OutageHeader = "n,seconds,t_block_qpc,t_unblock_qpc,rules_added,rules_left,note";

        public static List<OutEvent> Outage(List<Dictionary<string, string>> events, List<Frame> all, double freq)
        {
            int a, b;
            var nf = NewFrames(all, -1, out a, out b);
            var l = new List<OutEvent>();
            foreach (var ev in events)
            {
                long tb = Csv.L(ev, "t_block_qpc"), tu = Csv.L(ev, "t_unblock_qpc");
                int n = (int)Csv.L(ev, "n"); double sec = Csv.D(ev, "seconds");
                // A row whose block did not happen is kept (marked Failed),
                // so the set check sees it.
                OutEvent e;
                if (tb <= 0 || tu <= 0) { e = new OutEvent(); e.N = n; e.Seconds = sec; e.TBlock = tb; e.TUnblock = tu; e.Failed = true; e.Note = "no block"; }
                else e = OutageEvent(nf, all, n, sec, tb, tu, freq);
                string v;
                e.RulesAdded = ev.TryGetValue("rules_added", out v) && v.Length > 0 ? long.Parse(v, CultureInfo.InvariantCulture) : -1;
                e.RulesLeft = ev.TryGetValue("rules_left", out v) && v.Length > 0 ? long.Parse(v, CultureInfo.InvariantCulture) : -1;
                e.RowNote = ev.TryGetValue("note", out v) ? v : "";
                l.Add(e);
            }
            return l;
        }

        // Why an outage set does not count, or "" when it does: every
        // planned outage (meta durations) is in the file in order, with the
        // planned length, its block done with both rules and no rule left.
        public static string OutageSetCheck(List<OutEvent> evs, Dictionary<string, string> meta)
        {
            var bad = new List<string>();
            List<double> plan = null;
            string d;
            if (meta.TryGetValue("durations", out d) && d.Trim().Length > 0)
            {
                plan = new List<double>();
                foreach (var x in d.Split(',')) if (x.Trim().Length > 0) plan.Add(double.Parse(x.Trim(), CultureInfo.InvariantCulture));
            }
            if (plan == null) bad.Add("no planned durations in the meta file");
            else if (evs.Count != plan.Count) bad.Add(evs.Count + " outages in the file, " + plan.Count + " planned");
            for (int i = 0; i < evs.Count; i++)
            {
                var e = evs[i]; var p = new List<string>();
                if (e.N != i + 1) p.Add("out of order (row " + (i + 1) + ")");
                if (e.Failed) p.Add("no block");
                if (e.RulesAdded != 2) p.Add(e.RulesAdded + " of 2 rules added");
                if (e.RulesLeft != 0) p.Add(e.RulesLeft + " rules left");
                if (plan != null && i < plan.Count && Math.Abs(e.Seconds - plan[i]) > 0.05) p.Add(Csv.F(e.Seconds, 1) + " s, planned " + Csv.F(plan[i], 1) + " s");
                if (p.Count > 0) bad.Add("outage " + e.N + ": " + string.Join(", ", p.ToArray()) + (e.RowNote.Length > 0 ? " (" + e.RowNote + ")" : ""));
            }
            return string.Join("; ", bad.ToArray());
        }

        // ---- picture quality ----
        public class QualResult
        {
            public int Shots, Scored;
            public double SsimAllP50 = double.NaN, SsimAllP5 = double.NaN, PsnrAllP50 = double.NaN, PsnrAllP5 = double.NaN;
            public double SsimTextP50 = double.NaN, SsimTextP5 = double.NaN, PsnrTextP50 = double.NaN, PsnrTextP5 = double.NaN;
            public double Mbps = double.NaN, Seconds = double.NaN;
            public List<string> Rows = new List<string>();
            public bool Ok; public string Why = "";
        }

        public const string ScoresHeader = "set,content,shot,id16,mode,ssim_all,psnr_all,ssim_text,psnr_text,png";

        public static Map MapFromMeta(Dictionary<string, string> meta)
        {
            var mk = new Dictionary<string, string>();
            foreach (var kv in meta) if (kv.Key.StartsWith("map.")) mk[kv.Key.Substring(4)] = kv.Value;
            return Map.Load(mk);
        }

        public static QualResult QualitySet(string dir, string set, string content, List<Dictionary<string, string>> rows, Dictionary<string, string> meta)
        {
            var q = new QualResult();
            Map m;
            try { m = MapFromMeta(meta); }
            catch (Exception ex) { q.Why = "no page map in the meta file (" + ex.Message + ")"; return q; }
            var sa = new List<double>(); var pa = new List<double>(); var st = new List<double>(); var pt = new List<double>();
            foreach (var r in rows)
            {
                q.Shots++;
                if (r["valid"] != "1") continue;
                string png = Path.Combine(dir, r["png"]);
                if (!File.Exists(png)) continue;
                int mode = (int)Csv.L(r, "mode"); uint id = (uint)Csv.L(r, "id16");
                Quality.Score sc = Quality.Compare(Png.Load(png), m, mode, id);
                if (double.IsNaN(sc.SsimAll)) continue;
                q.Scored++;
                sa.Add(sc.SsimAll); pa.Add(sc.PsnrAll);
                if (!double.IsNaN(sc.SsimText)) st.Add(sc.SsimText);
                if (!double.IsNaN(sc.PsnrText)) pt.Add(sc.PsnrText);
                q.Rows.Add(string.Join(",", new string[] { set, content, r["shot"], r["id16"], r["mode"], Csv.F(sc.SsimAll, 5), Csv.F(sc.PsnrAll, 3), Csv.F(sc.SsimText, 5), Csv.F(sc.PsnrText, 3), r["png"] }));
            }
            double[] a = Stats.Sorted(sa), b = Stats.Sorted(pa), c = Stats.Sorted(st), d = Stats.Sorted(pt);
            q.SsimAllP50 = Stats.Pct(a, 0.5); q.SsimAllP5 = Stats.Pct(a, 0.05);
            q.PsnrAllP50 = Stats.Pct(b, 0.5); q.PsnrAllP5 = Stats.Pct(b, 0.05);
            q.SsimTextP50 = Stats.Pct(c, 0.5); q.SsimTextP5 = Stats.Pct(c, 0.05);
            q.PsnrTextP50 = Stats.Pct(d, 0.5); q.PsnrTextP5 = Stats.Pct(d, 0.05);
            double freq = MetaD(meta, "qpc_freq", 1e7);
            double b0 = MetaD(meta, "nic_rx_start", double.NaN), b1 = MetaD(meta, "nic_rx_end", double.NaN);
            double t0 = MetaD(meta, "qpc_start", double.NaN), t1 = MetaD(meta, "qpc_end", double.NaN);
            if (!double.IsNaN(t0) && !double.IsNaN(t1) && t1 > t0)
            {
                q.Seconds = (t1 - t0) / freq;
                if (!double.IsNaN(b0) && !double.IsNaN(b1)) q.Mbps = (b1 - b0) * 8 / q.Seconds / 1e6;
            }
            var why = new List<string>();
            if (q.Scored == 0) why.Add("no shot could be scored");
            else if (q.Scored < q.Shots * 0.9) why.Add("only " + q.Scored + " of " + q.Shots + " shots scored");
            q.Ok = why.Count == 0; q.Why = string.Join("; ", why.ToArray());
            return q;
        }

        // ---- whole run ----
        public static string AppOf(string set, Dictionary<string, string> meta)
        {
            string a;
            if (meta.TryGetValue("app", out a) && a.Length > 0) return a;
            if (set.StartsWith("calib")) return "local";
            if (set.StartsWith("A")) return "jerislink";
            if (set.StartsWith("B")) return "parsec";
            return "?";
        }

        public static int ContentMode(string content)
        {
            switch (content)
            {
                case "latency": return 0;
                case "heavy": return 1;
                case "light": return 2;
                case "still": return 3;
                case "motion": return 4;
            }
            return -1;
        }

        public static double MetaD(Dictionary<string, string> m, string k, double dflt)
        {
            string v; double d;
            if (m.TryGetValue(k, out v) && double.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out d)) return d;
            return dflt;
        }

        public static Dictionary<string, string> MetaOf(string csvPath)
        {
            return Csv.ReadKv(Path.Combine(Path.GetDirectoryName(csvPath), Path.GetFileNameWithoutExtension(csvPath) + ".meta.txt"));
        }

        public class Summary
        {
            public StringBuilder Md = new StringBuilder();
            public List<string> Lines = new List<string>();
            public List<string> Scores = new List<string>();
            public List<string> Invalid = new List<string>();
            public void Put(string kind, string set, string app, string content, string metric, double v, int dp)
            {
                Lines.Add(kind + "," + set + "," + app + "," + content + "," + metric + "," + Csv.F(v, dp));
            }
            public string Value(string kind, string set, string content, string metric)
            {
                string pre = kind + "," + set + ",";
                foreach (var l in Lines)
                {
                    if (!l.StartsWith(pre)) continue;
                    string[] f = l.Split(',');
                    if (f[3] == content && f[4] == metric) return f[5];
                }
                return null;
            }
        }

        static string F(double v, int dp) { string s = Csv.F(v, dp); return s.Length == 0 ? "-" : s; }
        static string Status(bool ok, string why) { return ok ? "valid" : "INVALID: " + why; }

        static void PutLat(Summary S, string set, string app, LatResult r)
        {
            S.Put("latency", set, app, "latency", "trials", r.Trials, 0);
            S.Put("latency", set, app, "latency", "valid", r.Valid, 0);
            S.Put("latency", set, app, "latency", "invalid_pct", r.InvalidPct, 2);
            S.Put("latency", set, app, "latency", "loop_p50_ms", r.P50, 2);
            S.Put("latency", set, app, "latency", "loop_p95_ms", r.P95, 2);
            S.Put("latency", set, app, "latency", "loop_p99_ms", r.P99, 2);
            S.Put("latency", set, app, "latency", "loop_mean_ms", r.Mean, 2);
            S.Put("latency", set, app, "latency", "page_lag_ms", r.PageLagMs, 2);
            S.Put("latency", set, app, "latency", "rtt_ms", r.RttMs, 2);
            S.Put("latency", set, app, "latency", "g2g_est_p50_ms", r.G2gP50, 2);
            S.Put("latency", set, app, "latency", "g2g_est_p95_ms", r.G2gP95, 2);
            S.Put("latency", set, app, "latency", "valid_set", r.Ok ? 1 : 0, 0);
            S.Md.AppendLine("| " + set + " | " + app + " | " + r.Valid + "/" + r.Trials + " | " + F(r.InvalidPct, 1) + " | " + F(r.P50, 1) + " | " + F(r.P95, 1) + " | " + F(r.P99, 1)
                + " | " + F(r.Mean, 1) + " | " + F(r.PageLagMs, 1) + " | " + F(r.G2gP50, 1) + " | " + F(r.G2gP95, 1) + " | " + Status(r.Ok, r.Why) + " |");
        }

        static FpsResult PoolFps(List<FpsResult> l)
        {
            var p = new FpsResult();
            foreach (var r in l)
            {
                p.Rows += r.Rows; p.Valid += r.Valid; p.Garbled += r.Garbled; p.WrongMode += r.WrongMode; p.NewIds += r.NewIds; p.Repeats += r.Repeats;
                p.Reorders += r.Reorders; p.UncertainFrames += r.UncertainFrames; p.Stutters += r.Stutters; p.Freezes += r.Freezes; p.Span += r.Span;
                p.Dropped += r.Dropped; p.UncertainIds += r.UncertainIds; p.Seconds += r.Seconds;
                if (r.HostMissed >= 0) p.HostMissed = Math.Max(0, p.HostMissed) + r.HostMissed;
                p.Intervals.AddRange(r.Intervals); p.PerSecond.AddRange(r.PerSecond);
                p.FreezeMaxMs = Math.Max(p.FreezeMaxMs, r.FreezeMaxMs);
            }
            p.Windows = p.PerSecond.Count;
            double[] ps = Stats.Sorted(p.PerSecond), iv = Stats.Sorted(p.Intervals);
            p.FpsP50 = Stats.Pct(ps, 0.5); p.FpsP5 = Stats.Pct(ps, 0.05);
            p.IntP50 = Stats.Pct(iv, 0.5); p.IntP95 = Stats.Pct(iv, 0.95); p.IntP99 = Stats.Pct(iv, 0.99);
            p.StutterPerMin = p.Seconds > 0 ? p.Stutters / (p.Seconds / 60) : double.NaN;
            p.IdRate = p.Seconds > 0 ? (p.Span - l.Count) / p.Seconds : double.NaN;
            p.DropPct = p.Span > 0 ? 100.0 * p.Dropped / p.Span : double.NaN;
            p.UncertainPct = p.Rows > 0 ? 100.0 * p.UncertainFrames / p.Rows : double.NaN;
            p.RepeatPct = p.Valid > 0 ? 100.0 * p.Repeats / p.Valid : double.NaN;
            p.GarbledPct = p.Rows > 0 ? 100.0 * p.Garbled / p.Rows : double.NaN;
            p.Ok = true;
            return p;
        }

        static void PutFps(Summary S, string set, string app, string content, FpsResult r)
        {
            S.Put("fps", set, app, content, "seconds", r.Seconds, 2);
            S.Put("fps", set, app, content, "frames", r.Rows, 0);
            S.Put("fps", set, app, content, "new_ids", r.NewIds, 0);
            S.Put("fps", set, app, content, "host_id_rate", r.IdRate, 2);
            S.Put("fps", set, app, content, "fps_p50", r.FpsP50, 2);
            S.Put("fps", set, app, content, "fps_p5", r.FpsP5, 2);
            S.Put("fps", set, app, content, "interval_p50_ms", r.IntP50, 2);
            S.Put("fps", set, app, content, "interval_p95_ms", r.IntP95, 2);
            S.Put("fps", set, app, content, "interval_p99_ms", r.IntP99, 2);
            S.Put("fps", set, app, content, "stutters", r.Stutters, 0);
            S.Put("fps", set, app, content, "stutters_per_min", r.StutterPerMin, 2);
            S.Put("fps", set, app, content, "freezes", r.Freezes, 0);
            S.Put("fps", set, app, content, "freeze_max_ms", r.FreezeMaxMs, 1);
            S.Put("fps", set, app, content, "dropped_ids", r.Dropped, 0);
            S.Put("fps", set, app, content, "drop_pct", r.DropPct, 3);
            S.Put("fps", set, app, content, "uncertain_ids", r.UncertainIds, 0);
            S.Put("fps", set, app, content, "uncertain_frames_pct", r.UncertainPct, 3);
            S.Put("fps", set, app, content, "repeats", r.Repeats, 0);
            S.Put("fps", set, app, content, "repeat_pct", r.RepeatPct, 3);
            S.Put("fps", set, app, content, "reorders", r.Reorders, 0);
            S.Put("fps", set, app, content, "garbled", r.Garbled, 0);
            S.Put("fps", set, app, content, "host_missed_vsyncs", r.HostMissed, 0);
            S.Put("fps", set, app, content, "valid_set", r.Ok ? 1 : 0, 0);
            S.Md.AppendLine("| " + set + " | " + app + " | " + content + " | " + F(r.Seconds, 0) + " | " + F(r.FpsP50, 1) + " | " + F(r.FpsP5, 1) + " | " + F(r.IntP50, 1)
                + " | " + F(r.IntP95, 1) + " | " + F(r.IntP99, 1) + " | " + F(r.StutterPerMin, 1) + " | " + r.Freezes + " (" + F(r.FreezeMaxMs, 0) + ")"
                + " | " + F(r.DropPct, 2) + " | " + F(r.RepeatPct, 2) + " | " + F(r.UncertainPct, 2) + " | " + (r.HostMissed < 0 ? "-" : r.HostMissed.ToString(CultureInfo.InvariantCulture))
                + " | " + Status(r.Ok, r.Why) + " |");
        }

        static double Median(List<double> v) { return Stats.Pct(Stats.Sorted(v), 0.5); }
        static double Max(List<double> v) { double m = double.NaN; foreach (var x in v) if (double.IsNaN(m) || x > m) m = x; return m; }

        // Reads every probe file in dir and writes summary.md, summary.csv and
        // quality-scores.csv to outDir. Returns the markdown.
        public static string Run(string dir, string outDir, double rttJerislink, double rttParsec)
        {
            List<string> invalid;
            return Run(dir, outDir, rttJerislink, rttParsec, out invalid);
        }

        // Writes summary.md, summary.csv and quality-scores.csv to outDir and
        // returns the markdown; invalid lists the sets that do not count.
        public static string Run(string dir, string outDir, double rttJerislink, double rttParsec, out List<string> invalid)
        {
            var S = new Summary();
            string[] files = Directory.GetFiles(dir, "*.csv");
            Array.Sort(files, StringComparer.OrdinalIgnoreCase);
            S.Md.AppendLine("# Smoothness run " + Path.GetFileName(dir.TrimEnd('\\', '/')));
            S.Md.AppendLine();
            S.Md.AppendLine("Loop = key press on the viewer to the page's answer on the viewer screen (one clock). g2g est = loop - RTT/2 - page lag - " + VsyncMs + " ms (reference only; none for the local calib run).");
            S.Md.AppendLine();

            // Latency.
            S.Md.AppendLine("## Latency (ms)");
            S.Md.AppendLine();
            S.Md.AppendLine("| set | app | valid | invalid % | p50 | p95 | p99 | mean | page lag | g2g est p50 | g2g est p95 | status |");
            S.Md.AppendLine("|---|---|---|---|---|---|---|---|---|---|---|---|");
            var latByApp = new SortedDictionary<string, List<LatResult>>();
            foreach (var f in files)
            {
                string name = Path.GetFileNameWithoutExtension(f);
                if (!name.EndsWith("-latency")) continue;
                string set = name.Substring(0, name.Length - "-latency".Length);
                var meta = MetaOf(f); string app = AppOf(set, meta);
                // No g2g estimate for the local calib run: nothing crosses a network.
                double rtt = app == "jerislink" ? rttJerislink : app == "parsec" ? rttParsec : double.NaN;
                var r = Latency(Csv.Read(f), MetaD(meta, "page_lag_ms", double.NaN), rtt);
                PutLat(S, set, app, r);
                if (!r.Ok) S.Invalid.Add("latency " + set + ": " + r.Why);
                foreach (var kv in r.Reasons) S.Lines.Add("latency_reason," + set + "," + app + ",latency," + kv.Key.Replace(',', ';') + "," + kv.Value);
                if (r.Ok && app != "local")
                {
                    if (!latByApp.ContainsKey(app)) latByApp[app] = new List<LatResult>();
                    latByApp[app].Add(r);
                }
            }
            foreach (var kv in latByApp) PutLat(S, "pooled", kv.Key, Pool(kv.Value));
            S.Md.AppendLine();

            // FPS.
            S.Md.AppendLine("## Frame pacing and dropped frames");
            S.Md.AppendLine();
            S.Md.AppendLine("| set | app | content | s | fps p50 | fps p5 | interval p50 | p95 | p99 | stutters/min | freezes (max ms) | drop % | repeat % | uncertain % | host missed | status |");
            S.Md.AppendLine("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|");
            var fpsBy = new SortedDictionary<string, List<FpsResult>>();
            foreach (var f in files)
            {
                string name = Path.GetFileNameWithoutExtension(f);
                int at = name.IndexOf("-fps-", StringComparison.Ordinal);
                if (at <= 0) continue;
                string set = name.Substring(0, at), content = name.Substring(at + 5);
                var meta = MetaOf(f); string app = AppOf(set, meta);
                int mode = (int)MetaD(meta, "mode", ContentMode(content));
                var r = Fps(Frames(Csv.Read(f)), MetaD(meta, "qpc_freq", 1e7), mode);
                PutFps(S, set, app, content, r);
                if (!r.Ok) S.Invalid.Add("fps " + set + " " + content + ": " + r.Why);
                if (r.Ok && app != "local")
                {
                    string key = app + "|" + content;
                    if (!fpsBy.ContainsKey(key)) fpsBy[key] = new List<FpsResult>();
                    fpsBy[key].Add(r);
                }
            }
            foreach (var kv in fpsBy) { string[] k = kv.Key.Split('|'); PutFps(S, "pooled", k[0], k[1], PoolFps(kv.Value)); }
            S.Md.AppendLine();

            // Outage.
            S.Md.AppendLine("## Recovery after a UDP outage (ms from unblock)");
            S.Md.AppendLine();
            S.Md.AppendLine("| file | app | n | outage s | freeze | first frame | stable | caught up | behind at first (ids) | garbled | note |");
            S.Md.AppendLine("|---|---|---|---|---|---|---|---|---|---|---|");
            var outSum = new List<string>();
            foreach (var f in files)
            {
                string name = Path.GetFileNameWithoutExtension(f);
                if (!name.EndsWith("-outage")) continue;
                string set = name.Substring(0, name.Length - "-outage".Length);
                string framesPath = Path.Combine(Path.GetDirectoryName(f), name + "-frames.csv");
                var meta = MetaOf(f); string app = AppOf(set, meta);
                if (!File.Exists(framesPath)) { S.Invalid.Add("outage " + set + ": no frames file"); continue; }
                double freq = MetaD(meta, "qpc_freq", 1e7);
                var evs = Outage(Csv.Read(f), Frames(Csv.Read(framesPath)), freq);
                string setBad = OutageSetCheck(evs, meta);
                if (setBad.Length > 0) S.Invalid.Add("outage " + set + ": " + setBad);
                var byDur = new SortedDictionary<double, List<OutEvent>>();
                foreach (var e in evs)
                {
                    S.Put("outage_event", set + "#" + e.N, app, Csv.F(e.Seconds, 1), "rules_added", e.RulesAdded, 0);
                    S.Put("outage_event", set + "#" + e.N, app, Csv.F(e.Seconds, 1), "rules_left", e.RulesLeft, 0);
                    if (e.Failed)
                    {
                        S.Md.AppendLine("| " + set + " | " + app + " | " + e.N + " | " + F(e.Seconds, 1) + " | - | - | - | - | - | - | no block" + (e.RowNote.Length > 0 ? " (" + e.RowNote + ")" : "") + " |");
                        continue;
                    }
                    S.Md.AppendLine("| " + set + " | " + app + " | " + e.N + " | " + F(e.Seconds, 1) + " | " + F(e.FreezeMs, 0) + " | " + F(e.FirstMs, 0) + " | " + F(e.StableMs, 0)
                        + " | " + F(e.CatchUpMs, 0) + " | " + F(e.BehindAtFirst, 1) + " | " + e.Garbled + " | " + (e.Note.Length == 0 ? "" : e.Note) + " |");
                    string ev = "outage_event";
                    S.Put(ev, set + "#" + e.N, app, Csv.F(e.Seconds, 1), "freeze_ms", e.FreezeMs, 1);
                    S.Put(ev, set + "#" + e.N, app, Csv.F(e.Seconds, 1), "first_frame_ms", e.FirstMs, 1);
                    S.Put(ev, set + "#" + e.N, app, Csv.F(e.Seconds, 1), "stable_ms", e.StableMs, 1);
                    S.Put(ev, set + "#" + e.N, app, Csv.F(e.Seconds, 1), "catch_up_ms", e.CatchUpMs, 1);
                    S.Put(ev, set + "#" + e.N, app, Csv.F(e.Seconds, 1), "garbled", e.Garbled, 0);
                    S.Put(ev, set + "#" + e.N, app, Csv.F(e.Seconds, 1), "blocked", e.Blocked ? 1 : 0, 0);
                    S.Put(ev, set + "#" + e.N, app, Csv.F(e.Seconds, 1), "dropped", e.Dropped ? 1 : 0, 0);
                    if (!byDur.ContainsKey(e.Seconds)) byDur[e.Seconds] = new List<OutEvent>();
                    byDur[e.Seconds].Add(e);
                }
                if (evs.Count == 0) S.Invalid.Add("outage " + set + ": no events");
                foreach (var kv in byDur)
                {
                    List<double> fi = new List<double>(), sb = new List<double>(), cu = new List<double>();
                    int blocked = 0, dropped = 0, notCaught = 0;
                    foreach (var e in kv.Value)
                    {
                        if (!e.Blocked) continue;
                        blocked++;
                        if (e.Dropped) { dropped++; continue; }
                        fi.Add(e.FirstMs);
                        if (!double.IsNaN(e.StableMs)) sb.Add(e.StableMs);
                        if (!double.IsNaN(e.CatchUpMs)) cu.Add(e.CatchUpMs); else notCaught++;
                    }
                    string c = Csv.F(kv.Key, 1);
                    S.Put("outage", set, app, c, "events", kv.Value.Count, 0);
                    S.Put("outage", set, app, c, "blocked_events", blocked, 0);
                    S.Put("outage", set, app, c, "sessions_dropped", dropped, 0);
                    S.Put("outage", set, app, c, "first_frame_p50_ms", Median(fi), 1);
                    S.Put("outage", set, app, c, "stable_p50_ms", Median(sb), 1);
                    S.Put("outage", set, app, c, "stable_max_ms", Max(sb), 1);
                    S.Put("outage", set, app, c, "catch_up_p50_ms", Median(cu), 1);
                    S.Put("outage", set, app, c, "catch_up_max_ms", Max(cu), 1);
                    S.Put("outage", set, app, c, "not_caught_up", notCaught, 0);
                    outSum.Add("| " + set + " | " + app + " | " + c + " | " + blocked + "/" + kv.Value.Count + " | " + dropped + " | " + F(Median(fi), 0) + " | " + F(Median(sb), 0)
                        + " | " + F(Max(sb), 0) + " | " + F(Median(cu), 0) + " | " + F(Max(cu), 0) + " |");
                    if (blocked < kv.Value.Count) S.Invalid.Add("outage " + set + " " + c + " s: " + (kv.Value.Count - blocked) + " events where the picture did not stop");
                }
            }
            S.Md.AppendLine();
            S.Md.AppendLine("| file | app | outage s | blocked/events | dropped | first p50 | stable p50 | stable max | caught up p50 | caught up max |");
            S.Md.AppendLine("|---|---|---|---|---|---|---|---|---|---|");
            foreach (var l in outSum) S.Md.AppendLine(l);
            S.Md.AppendLine();

            // Quality.
            S.Md.AppendLine("## Picture quality (luma, against the page drawn again from its frame id)");
            S.Md.AppendLine();
            S.Md.AppendLine("| set | app | content | scored | SSIM p50 | SSIM p5 | PSNR p50 | PSNR p5 | text SSIM p50 | text PSNR p50 | NIC Mbps | status |");
            S.Md.AppendLine("|---|---|---|---|---|---|---|---|---|---|---|---|");
            foreach (var f in files)
            {
                string name = Path.GetFileNameWithoutExtension(f);
                int at = name.IndexOf("-quality-", StringComparison.Ordinal);
                if (at <= 0 || name.EndsWith("-nic")) continue;
                string set = name.Substring(0, at), content = name.Substring(at + 9);
                var meta = MetaOf(f); string app = AppOf(set, meta);
                var q = QualitySet(dir, set, content, Csv.Read(f), meta);
                S.Scores.AddRange(q.Rows);
                S.Put("quality", set, app, content, "shots", q.Shots, 0);
                S.Put("quality", set, app, content, "scored", q.Scored, 0);
                S.Put("quality", set, app, content, "ssim_p50", q.SsimAllP50, 5);
                S.Put("quality", set, app, content, "ssim_p5", q.SsimAllP5, 5);
                S.Put("quality", set, app, content, "psnr_p50", q.PsnrAllP50, 3);
                S.Put("quality", set, app, content, "psnr_p5", q.PsnrAllP5, 3);
                S.Put("quality", set, app, content, "text_ssim_p50", q.SsimTextP50, 5);
                S.Put("quality", set, app, content, "text_ssim_p5", q.SsimTextP5, 5);
                S.Put("quality", set, app, content, "text_psnr_p50", q.PsnrTextP50, 3);
                S.Put("quality", set, app, content, "text_psnr_p5", q.PsnrTextP5, 3);
                S.Put("quality", set, app, content, "nic_mbps", q.Mbps, 3);
                S.Put("quality", set, app, content, "valid_set", q.Ok ? 1 : 0, 0);
                if (!q.Ok) S.Invalid.Add("quality " + set + " " + content + ": " + q.Why);
                S.Md.AppendLine("| " + set + " | " + app + " | " + content + " | " + q.Scored + "/" + q.Shots + " | " + F(q.SsimAllP50, 4) + " | " + F(q.SsimAllP5, 4) + " | " + F(q.PsnrAllP50, 2)
                    + " | " + F(q.PsnrAllP5, 2) + " | " + F(q.SsimTextP50, 4) + " | " + F(q.PsnrTextP50, 2) + " | " + F(q.Mbps, 2) + " | " + Status(q.Ok, q.Why) + " |");
            }
            S.Md.AppendLine();
            S.Md.AppendLine("## Invalid sets");
            S.Md.AppendLine();
            if (S.Invalid.Count == 0) S.Md.AppendLine("None.");
            foreach (var l in S.Invalid) S.Md.AppendLine("- " + l);

            Directory.CreateDirectory(outDir);
            var enc = new UTF8Encoding(false);
            File.WriteAllText(Path.Combine(outDir, "summary.md"), S.Md.ToString(), enc);
            var csv = new StringBuilder("kind,set,app,content,metric,value\n");
            foreach (var l in S.Lines) csv.Append(l).Append('\n');
            File.WriteAllText(Path.Combine(outDir, "summary.csv"), csv.ToString(), enc);
            var sc = new StringBuilder(ScoresHeader + "\n");
            foreach (var l in S.Scores) sc.Append(l).Append('\n');
            File.WriteAllText(Path.Combine(outDir, "quality-scores.csv"), sc.ToString(), enc);
            invalid = S.Invalid;
            return S.Md.ToString();
        }
    }
}
