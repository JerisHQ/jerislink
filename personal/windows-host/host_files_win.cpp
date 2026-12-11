#include "host_files_win.hpp"

#include "../windows-client/file_path_safety.hpp"
#include "../windows-client/send_to_win.hpp"  // kClientAccess

#include <aclapi.h>
#include <bcrypt.h>
#include <exdisp.h>
#include <oleauto.h>
#include <sddl.h>
#include <servprov.h>
#include <shellapi.h>
#include <shldisp.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <thread>

namespace jlh::fileswin {

namespace wire = jl::file;
using files::fmt;

// ------------------------------------------------------------ SHA-256

namespace {

BCRYPT_ALG_HANDLE shaAlgorithm() {
    static BCRYPT_ALG_HANDLE alg = [] {
        BCRYPT_ALG_HANDLE a = nullptr;
        if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return BCRYPT_ALG_HANDLE(nullptr);
        return a;
    }();
    return alg;
}

class Sha256 final : public files::Digest {
public:
    Sha256() {
        if (BCRYPT_ALG_HANDLE a = shaAlgorithm()) ok_ = BCryptCreateHash(a, &h_, nullptr, 0, nullptr, 0, 0) >= 0;
    }
    ~Sha256() override {
        if (h_) BCryptDestroyHash(h_);
    }
    void update(const uint8_t* p, size_t n) override {
        while (ok_ && n > 0) {
            const ULONG step = ULONG(std::min<size_t>(n, 1u << 30));
            ok_ = BCryptHashData(h_, const_cast<PUCHAR>(p), step, 0) >= 0;
            p += step;
            n -= step;
        }
    }
    std::vector<uint8_t> finish() override {
        std::vector<uint8_t> out(32);
        if (!ok_ || BCryptFinishHash(h_, out.data(), ULONG(out.size()), 0) < 0) out.clear();
        ok_ = false;
        return out;
    }

private:
    BCRYPT_HASH_HANDLE h_ = nullptr;
    bool ok_ = false;
};

}  // namespace

files::DigestFactory sha256() {
    return [] { return std::unique_ptr<files::Digest>(new Sha256()); };
}

// ------------------------------------------------------------ clipboard

namespace clip {

namespace {

constexpr UINT kRunOnOwner = WM_APP + 1;

// One job for the owner thread (Owner::run): posted, and waited for.
struct OwnerJob {
    const std::function<void()>* f = nullptr;
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
};

LRESULT CALLBACK ownerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kRunOnOwner) {
        auto* job = reinterpret_cast<OwnerJob*>(lp);
        (*job->f)();
        // Notified with the lock held: the caller cannot see `done` and
        // free the job before this is through with it.
        std::lock_guard<std::mutex> g(job->m);
        job->done = true;
        job->cv.notify_one();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// The clipboard owner: a message-only window on a thread of its own that
// pumps messages for the whole run. Windows sends the owner
// WM_DESTROYCLIPBOARD and, for delayed formats, WM_RENDERFORMAT; the host
// renders nothing late (every SetClipboardData has its data), so the
// default handling is right. Every clipboard call is run on this thread.
// Review of #106 r6 (item 2): a call is posted to the thread's queue and
// the caller waits for it there, holding none of the host's locks (the
// desktop gate's is never held while a call waits its turn). Posted, not
// sent: a thread that waits on a SendMessage of its own (GetClipboardData
// sending WM_RENDERFORMAT to a program that renders late, EmptyClipboard
// sending WM_DESTROYCLIPBOARD) still runs messages sent to it meanwhile,
// so a sent call could run inside another call's open clipboard. Posted
// calls run one after the other, from the thread's own loop.
class Owner {
public:
    static Owner& get() {
        static Owner* o = new Owner();   // never destroyed: the thread runs until the process ends
        return *o;
    }
    HWND hwnd() const { return hwnd_; }
    // Runs `f` on the owner thread (now, when called there) and returns
    // once it ran. False when there is no owner window or the call could
    // not be posted.
    bool run(const std::function<void()>& f) {
        if (!hwnd_) return false;
        if (GetCurrentThreadId() == thread_) {
            f();
            return true;
        }
        OwnerJob job;
        job.f = &f;
        if (!PostMessageW(hwnd_, kRunOnOwner, 0, reinterpret_cast<LPARAM>(&job))) return false;
        std::unique_lock<std::mutex> g(job.m);
        job.cv.wait(g, [&] { return job.done; });
        return true;
    }

private:
    Owner() {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ready) return;
        std::thread([this, ready] {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = ownerProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"JerisLinkHostClipboard";
            RegisterClassExW(&wc);
            HWND w = CreateWindowExW(0, wc.lpszClassName, L"JerisLink Host clipboard", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                     nullptr, wc.hInstance, nullptr);
            thread_ = GetCurrentThreadId();
            hwnd_ = w;
            SetEvent(ready);
            if (!w) return;
            MSG m;
            while (GetMessageW(&m, nullptr, 0, 0) > 0) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }).detach();
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
    }

    HWND hwnd_ = nullptr;
    DWORD thread_ = 0;
};

// Runs on the owner thread: the clipboard opened with the owner window.
bool openClipboard() {
    const HWND owner = Owner::get().hwnd();
    if (!owner) return false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(owner)) return true;
        Sleep(10);
    }
    return false;
}

template <typename T>
T onOwner(T fail, const std::function<T()>& f) {
    T out = fail;
    const std::function<void()> call = [&] { out = f(); };
    Owner::get().run(call);
    return out;
}

HGLOBAL globalCopy(const void* p, size_t n) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, n);
    if (!h) return nullptr;
    void* dst = GlobalLock(h);
    if (!dst) {
        GlobalFree(h);
        return nullptr;
    }
    std::memcpy(dst, p, n);
    GlobalUnlock(h);
    return h;
}

}  // namespace

HWND ownerWindow() { return Owner::get().hwnd(); }

namespace {

// CF_UNICODETEXT as UTF-8, with the clipboard already open (readText's
// rules).
std::optional<std::string> textWhileOpen() {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return std::nullopt;
    std::wstring text;
    bool got = false;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            const SIZE_T cap = GlobalSize(h) / sizeof(wchar_t);
            size_t n = 0;
            while (n < cap && p[n]) ++n;
            text.assign(p, n);
            GlobalUnlock(h);
            got = true;
        }
    }
    if (!got) return std::nullopt;
    if (text.empty()) return std::string();
    std::string utf8 = fsw::narrow(text);
    if (utf8.empty()) return std::nullopt;   // unpaired surrogate
    return utf8;
}

// `text` in code page `cp` (NUL included) as clipboard format `format`,
// with the clipboard open. False when it could not be converted or set.
bool putNarrowWhileOpen(UINT format, UINT cp, const std::wstring& text) {
    if (text.size() >= size_t(INT_MAX)) return false;
    const int wide = int(text.size() + 1);
    const int n = WideCharToMultiByte(cp, 0, text.c_str(), wide, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    std::string narrow(size_t(n), '\0');
    if (WideCharToMultiByte(cp, 0, text.c_str(), wide, narrow.data(), n, nullptr, nullptr) != n) return false;
    HGLOBAL h = globalCopy(narrow.data(), narrow.size());
    if (!h) return false;
    if (SetClipboardData(format, h)) return true;
    GlobalFree(h);
    return false;
}

// A locale's default code page (`what`: LOCALE_IDEFAULTANSICODEPAGE or
// LOCALE_IDEFAULTCODEPAGE); `fallback` when it cannot be read. A locale
// with no ANSI or OEM code page of its own gives 0 (CP_ACP) or 1
// (CP_OEMCP), which WideCharToMultiByte takes as they are.
UINT localeCodePage(LCID locale, LCTYPE what, UINT fallback) {
    DWORD cp = 0;
    if (GetLocaleInfoW(locale, what | LOCALE_RETURN_NUMBER, reinterpret_cast<LPWSTR>(&cp),
                       sizeof(cp) / sizeof(wchar_t)) == 0)
        return fallback;
    return UINT(cp);
}

// Empties the clipboard (it is open) and puts `text` on it: CF_UNICODETEXT,
// CF_LOCALE (the current input language), and CF_TEXT and CF_OEMTEXT in
// that locale's ANSI and OEM code pages.
// Review of #106 r4 (item 3), found on the CI runner: with only
// CF_UNICODETEXT, CloseClipboard adds CF_LOCALE, CF_TEXT and CF_OEMTEXT
// itself, and each moves the sequence number once more (three in all),
// after the write's own number was read; with all four set in the open,
// the close moves it no more (the runner's numbers are in PR #106). So
// they are set here, in the write's own open, and the number read before
// CloseClipboard is the one the clipboard keeps, as for files. Windows'
// own rule is followed: CF_LOCALE is what the close would set ("Standard
// Clipboard Formats", CF_LOCALE: the current input language), and the
// narrow text is converted with that locale's code pages, as Windows
// converts the Unicode text for CF_TEXT and CF_OEMTEXT ("Clipboard
// Formats", synthesized formats). A narrow form that cannot be made is
// left out: the write still holds, the close adds that form and moves the
// number, and the write's number then never matches, so nothing of it is
// undone (undoWrite skips).
bool putTextWhileOpen(const std::wstring& text);
// Review of #106 r6 (item 2): the second half of putTextWhileOpen, on a
// clipboard this open has emptied. SetClipboardData with the data in hand
// sends no message and waits on no program.
bool setTextWhileOpen(const std::wstring& text) {
    HGLOBAL h = globalCopy(text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    if (!h || !SetClipboardData(CF_UNICODETEXT, h)) {
        if (h) GlobalFree(h);
        return false;
    }
    const LANGID language = LOWORD(reinterpret_cast<uintptr_t>(GetKeyboardLayout(0)));
    const LCID locale = MAKELCID(language, SORT_DEFAULT);
    if (HGLOBAL l = globalCopy(&locale, sizeof(locale))) {
        if (!SetClipboardData(CF_LOCALE, l)) GlobalFree(l);
    }
    putNarrowWhileOpen(CF_TEXT, localeCodePage(locale, LOCALE_IDEFAULTANSICODEPAGE, CP_ACP), text);
    putNarrowWhileOpen(CF_OEMTEXT, localeCodePage(locale, LOCALE_IDEFAULTCODEPAGE, CP_OEMCP), text);
    return true;
}

bool putTextWhileOpen(const std::wstring& text) { return EmptyClipboard() && setTextWhileOpen(text); }

// Review of #106 r7 (item 1): everything the clipboard holds, every
// format, copied with the clipboard open, so that a write that does not
// stay once EmptyClipboard ran puts it all back in that same open: what
// the clipboard held before the write, in the order it held it. Data in
// global memory (text, files, DIBs, registered formats) is copied as
// bytes; bitmaps, metafiles and palettes as copies of their own. Reading a
// format a program renders late asks that program to render it
// (GetClipboardData), with none of the host's locks held.
// Review of #106 r8 (item 1): the backup is whole or the write does not
// start. A format with no data of its own to copy (owner display: its
// owner draws it; the private range: handles only their owner reads; the
// GDI object range: objects of a kind not known here), data that could
// not be had or copied, or more than kBackupMaxBytes in all: take() says
// no, at the first such format, and nothing is emptied. Every handle the
// put-back needs is made in take(), before EmptyClipboard; put() only
// hands them to SetClipboardData, and counts each one it refuses
// (`lost`), never silently.
// Review of #106 r9: the limit counts every copy, not only global memory:
// a bitmap (its rows by their width in bytes), an enhanced metafile or a
// metafile picture's metafile (its bits), a palette (its entries), each
// told before it is copied and refused when its size cannot be told or
// would take the backup past kBackupMaxBytes.
// Review of #106 r11: a bitmap's copy is the same bitmap, not one in the
// screen's colour format (r10), so what is put back is what the clipboard
// held: its bits a pixel, its colour table and its pixels, a monochrome
// mask still a monochrome mask. A DIB section is copied as a DIB section
// made from its own header, colour masks and colour table, its bits read
// into it with GetDIBits in that same format; any other bitmap (device
// dependent) with CreateBitmap at its own width, height and bits a pixel,
// from the bits GetBitmapBits reads. Each is counted before it is made
// (a DIB section: its bits and its colour table or masks; any other: its
// bits, with room for them twice while it is made, read out and then
// copied), read back once made and compared with the source (DIB section
// or not, size, bits a pixel, planes, header, masks, colour table). A
// bitmap that cannot be copied this way (more than one plane, a DIB
// section compressed other than BI_RGB or BI_BITFIELDS, a colour table
// that cannot be read) or whose copy differs or is bigger than counted is
// refused, before EmptyClipboard, like any format the backup cannot copy.
std::atomic<UINT> gFailRestore{0};  // failRestoreForTest
std::atomic<size_t> gBackupLimit{kBackupMaxBytes};  // backupLimitForTest
std::atomic<bool> gBitmapDiffers{false};  // bitmapCopyDiffersForTest

class Saved {
public:
    Saved() = default;
    Saved(const Saved&) = delete;
    Saved& operator=(const Saved&) = delete;
    ~Saved() {
        for (Item& i : items_) drop(i);
    }

    // The clipboard is open. True when every format was copied; false at
    // the first that could not be (`uncopied`; 0: the formats could not
    // be listed).
    bool take() {
        size_t bytes = 0;
        UINT f = 0;
        for (;;) {
            SetLastError(ERROR_SUCCESS);
            f = EnumClipboardFormats(f);
            if (f == 0) return GetLastError() == ERROR_SUCCESS;  // the end, or a failure
            Item i;
            i.format = f;
            const bool copyable = f != CF_OWNERDISPLAY && !(f >= CF_PRIVATEFIRST && f <= CF_PRIVATELAST) &&
                                  !(f >= CF_GDIOBJFIRST && f <= CF_GDIOBJLAST);
            const HANDLE h = copyable ? GetClipboardData(f) : nullptr;
            if (!h || !copy(i, h, bytes)) {
                uncopied_ = f;
                return false;
            }
            items_.push_back(i);
        }
    }

    // The clipboard is open and emptied: each format back, in its order.
    // Only SetClipboardData, with handles made in take(): one it refuses
    // is counted in lost() and freed with the backup.
    void put() {
        const UINT fail = gFailRestore.load();
        for (Item& i : items_) {
            if (!i.h) continue;
            if (i.format != fail && SetClipboardData(i.format, i.h)) {
                i.h = nullptr;  // the clipboard's now
            } else {
                ++lost_;
            }
        }
    }

    size_t formats() const { return items_.size(); }
    UINT uncopied() const { return uncopied_; }
    size_t lost() const { return lost_; }

private:
    enum class Kind { bytes, bitmap, enhmeta, metapict, palette };
    struct Item {
        UINT format = 0;
        Kind kind = Kind::bytes;
        HANDLE h = nullptr;  // ready for SetClipboardData; null once the clipboard has it
    };

    // Review of #106 r9: whether `n` bytes more keep the backup within its
    // limit, every kind counted alike. 0: a size not told, so no.
    static bool fits(size_t n, size_t bytes) {
        const size_t limit = gBackupLimit.load();
        return n != 0 && bytes <= limit && n <= limit - bytes;
    }
    // `a` times `b`, or SIZE_MAX when that does not fit in a size_t.
    static size_t times(size_t a, size_t b) { return a != 0 && b > SIZE_MAX / a ? SIZE_MAX : a * b; }
    // The bytes a bitmap holds: its rows by their width in bytes, by its
    // planes (0: not told).
    static size_t bitmapBytes(HANDLE h) {
        BITMAP bm{};
        if (GetObjectW(h, int(sizeof(bm)), &bm) != int(sizeof(bm))) return 0;
        if (bm.bmWidthBytes <= 0 || bm.bmHeight == 0 || bm.bmPlanes == 0) return 0;
        const size_t rows = bm.bmHeight < 0 ? size_t(0) - size_t(bm.bmHeight) : size_t(bm.bmHeight);
        return times(times(size_t(bm.bmWidthBytes), rows), bm.bmPlanes);
    }
    // A DIB section's colour table (`table`, room for 256): how many
    // entries it has (0: none, or not read).
    static UINT colourTable(HBITMAP bmp, RGBQUAD* table) {
        UINT n = 0;
        if (HDC dc = CreateCompatibleDC(nullptr)) {
            const HGDIOBJ was = SelectObject(dc, bmp);
            if (was && was != HGDI_ERROR) {
                n = GetDIBColorTable(dc, 0, 256, table);
                SelectObject(dc, was);
            }
            DeleteDC(dc);
        }
        return n;
    }
    // Review of #106 r11: whether `out` is the same bitmap as `src` (`ds`,
    // as GetObjectW told it: `got` bytes, a BITMAP or a DIBSECTION): the
    // same kind, size, row width, planes and bits a pixel, and for a DIB
    // section the same header, masks and colour table.
    static bool sameAs(HBITMAP src, const DIBSECTION& ds, int got, HBITMAP out) {
        DIBSECTION o{};
        if (GetObjectW(out, int(sizeof(o)), &o) != got) return false;
        const BITMAP& a = ds.dsBm;
        const BITMAP& b = o.dsBm;
        if (a.bmWidth != b.bmWidth || a.bmHeight != b.bmHeight || a.bmWidthBytes != b.bmWidthBytes ||
            a.bmPlanes != b.bmPlanes || a.bmBitsPixel != b.bmBitsPixel)
            return false;
        if (got == int(sizeof(BITMAP))) return true;
        const BITMAPINFOHEADER& x = ds.dsBmih;
        const BITMAPINFOHEADER& y = o.dsBmih;
        if (x.biWidth != y.biWidth || x.biHeight != y.biHeight || x.biBitCount != y.biBitCount ||
            x.biCompression != y.biCompression ||
            std::memcmp(ds.dsBitfields, o.dsBitfields, sizeof(o.dsBitfields)) != 0)
            return false;
        if (x.biBitCount > 8) return true;
        RGBQUAD p[256]{}, q[256]{};
        const UINT m = colourTable(src, p);
        return m != 0 && colourTable(out, q) == m && std::memcmp(p, q, m * sizeof(RGBQUAD)) == 0;
    }
    // Review of #106 r11: a DIB section `src` (`ds`) made again from its own
    // header, colour masks and colour table, its `bits` bytes of pixels read
    // into the copy by GetDIBits in that same format, so none is converted.
    // `n`: the bytes counted, its bits and its table or masks, checked
    // against the limit before the copy is made (null: not made).
    static HBITMAP sameDib(HBITMAP src, const DIBSECTION& ds, size_t bits, size_t& n, size_t bytes) {
        const BITMAPINFOHEADER& h = ds.dsBmih;
        const WORD bpp = h.biBitCount;
        const bool masks = h.biCompression == BI_BITFIELDS && (bpp == 16 || bpp == 32);
        if (h.biCompression != BI_RGB && !masks) return nullptr;
        if (bpp != ds.dsBm.bmBitsPixel || h.biWidth != ds.dsBm.bmWidth ||
            (h.biHeight != ds.dsBm.bmHeight && h.biHeight != -ds.dsBm.bmHeight))
            return nullptr;
        RGBQUAD table[256]{};
        UINT colours = 0;
        if (bpp <= 8) {
            colours = colourTable(src, table);
            if (colours == 0) return nullptr;
        }
        const size_t extra = masks ? sizeof(ds.dsBitfields) : colours * sizeof(RGBQUAD);
        n = bits > SIZE_MAX - extra ? SIZE_MAX : bits + extra;
        if (!fits(n, bytes)) return nullptr;
        std::vector<uint8_t> info(sizeof(BITMAPINFOHEADER) + 256 * sizeof(RGBQUAD));
        auto* bi = reinterpret_cast<BITMAPINFO*>(info.data());
        bi->bmiHeader = h;
        bi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi->bmiHeader.biClrUsed = colours;  // a table of its own (none past 8 bits a pixel)
        bi->bmiHeader.biClrImportant = 0;
        if (masks) std::memcpy(bi->bmiColors, ds.dsBitfields, sizeof(ds.dsBitfields));
        if (colours != 0) std::memcpy(bi->bmiColors, table, colours * sizeof(RGBQUAD));
        void* to = nullptr;
        HBITMAP out = CreateDIBSection(nullptr, bi, DIB_RGB_COLORS, &to, nullptr, 0);
        if (!out) return nullptr;
        std::vector<uint8_t> form(info);  // GetDIBits writes into its header and table
        const int rows = ds.dsBm.bmHeight;
        HDC dc = CreateCompatibleDC(nullptr);
        const bool ok = to && dc &&
                        GetDIBits(dc, src, 0, UINT(rows), to, reinterpret_cast<BITMAPINFO*>(form.data()),
                                  DIB_RGB_COLORS) == rows;
        if (dc) DeleteDC(dc);
        if (!ok) {
            DeleteObject(out);
            return nullptr;
        }
        return out;
    }
    // Review of #106 r11: `src` made again, the same bitmap (null: it cannot
    // be, or would take the backup past its limit). `n`: the bytes counted
    // for it, told before it is made (0: not told).
    static HBITMAP sameBitmap(HBITMAP src, size_t& n, size_t bytes) {
        n = 0;
        DIBSECTION ds{};
        const int got = GetObjectW(src, int(sizeof(ds)), &ds);
        if (got != int(sizeof(BITMAP)) && got != int(sizeof(ds))) return nullptr;
        const BITMAP& bm = ds.dsBm;
        if (bm.bmWidth <= 0 || bm.bmHeight <= 0 || bm.bmWidthBytes <= 0 || bm.bmPlanes != 1 || bm.bmBitsPixel == 0)
            return nullptr;
        const size_t bits = times(size_t(bm.bmWidthBytes), size_t(bm.bmHeight));
        HBITMAP out = nullptr;
        if (got == int(sizeof(BITMAP))) {
            // Device dependent: its bits as they are, read out, then copied
            // in; room for both while it is made, its copy counted after.
            n = bits;
            if (!fits(times(bits, 2), bytes) || bits > size_t(LONG_MAX)) return nullptr;
            const std::unique_ptr<uint8_t[]> raw(new (std::nothrow) uint8_t[bits]);
            if (!raw || GetBitmapBits(src, LONG(bits), raw.get()) != LONG(bits)) return nullptr;
            out = CreateBitmap(bm.bmWidth, bm.bmHeight, 1, bm.bmBitsPixel, raw.get());
        } else {
            out = sameDib(src, ds, bits, n, bytes);
        }
        if (out && (gBitmapDiffers.load() || !sameAs(src, ds, got, out))) {
            DeleteObject(out);
            out = nullptr;
        }
        return out;
    }
    // A copy made (`i.h`): its `n` bytes are counted.
    static bool counted(const Item& i, size_t n, size_t& bytes) {
        if (!i.h) return false;
        bytes += n;
        return true;
    }

    // `i.h` set only when the copy is whole. Its size is told and checked
    // against the limit before it is made (review of #106 r9).
    static bool copy(Item& i, HANDLE h, size_t& bytes) {
        switch (i.format) {
        case CF_BITMAP:
        case CF_DSPBITMAP: {
            // Review of #106 r11: the same bitmap, counted before it is made.
            i.kind = Kind::bitmap;
            size_t n = 0;
            i.h = sameBitmap(static_cast<HBITMAP>(h), n, bytes);
            if (i.h) {
                const size_t made = bitmapBytes(i.h);
                if (made == 0 || made > n) drop(i);  // not what was counted
            }
            return counted(i, n, bytes);
        }
        case CF_ENHMETAFILE:
        case CF_DSPENHMETAFILE: {
            i.kind = Kind::enhmeta;
            const size_t n = GetEnhMetaFileBits(static_cast<HENHMETAFILE>(h), 0, nullptr);
            if (!fits(n, bytes)) return false;
            i.h = CopyEnhMetaFileW(static_cast<HENHMETAFILE>(h), nullptr);
            return counted(i, n, bytes);
        }
        case CF_PALETTE: {
            i.kind = Kind::palette;
            WORD entries = 0;
            if (GetObjectW(h, int(sizeof(entries)), &entries) != int(sizeof(entries)) || entries == 0) return false;
            const size_t n = sizeof(LOGPALETTE) + entries * sizeof(PALETTEENTRY);
            if (!fits(n, bytes)) return false;
            std::vector<uint8_t> lp(n);
            auto* pal = reinterpret_cast<LOGPALETTE*>(lp.data());
            pal->palVersion = 0x300;
            pal->palNumEntries = entries;
            if (GetPaletteEntries(static_cast<HPALETTE>(h), 0, entries, pal->palPalEntry) != entries) return false;
            i.h = CreatePalette(pal);
            return counted(i, n, bytes);
        }
        case CF_METAFILEPICT:
        case CF_DSPMETAFILEPICT: {
            i.kind = Kind::metapict;
            if (GlobalSize(h) < sizeof(METAFILEPICT)) return false;
            const auto* p = static_cast<const METAFILEPICT*>(GlobalLock(h));
            if (!p) return false;
            METAFILEPICT mp = *p;
            GlobalUnlock(h);
            const UINT bits = GetMetaFileBitsEx(mp.hMF, 0, nullptr);
            const size_t n = bits == 0 ? 0 : sizeof(mp) + size_t(bits);
            if (!fits(n, bytes)) return false;
            mp.hMF = CopyMetaFileW(mp.hMF, nullptr);
            if (!mp.hMF) return false;
            i.h = globalCopy(&mp, sizeof(mp));
            if (!i.h) DeleteMetaFile(mp.hMF);
            return counted(i, n, bytes);
        }
        default: {
            const SIZE_T n = GlobalSize(h);
            if (!fits(n, bytes)) return false;
            const void* p = GlobalLock(h);
            if (!p) return false;
            i.h = globalCopy(p, n);
            GlobalUnlock(h);
            return counted(i, n, bytes);
        }
        }
    }

    // What an item still holds (not taken by the clipboard).
    static void drop(Item& i) {
        if (!i.h) return;
        switch (i.kind) {
        case Kind::bytes: GlobalFree(i.h); break;
        case Kind::metapict: {
            if (const auto* p = static_cast<const METAFILEPICT*>(GlobalLock(i.h))) {
                DeleteMetaFile(p->hMF);
                GlobalUnlock(i.h);
            }
            GlobalFree(i.h);
            break;
        }
        case Kind::bitmap:
        case Kind::palette: DeleteObject(i.h); break;
        case Kind::enhmeta: DeleteEnhMetaFile(static_cast<HENHMETAFILE>(i.h)); break;
        }
        i.h = nullptr;
    }

    std::vector<Item> items_;
    UINT uncopied_ = 0;
    size_t lost_ = 0;
};


}  // namespace

std::optional<std::string> readText() {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return std::nullopt;
    return onOwner<std::optional<std::string>>(std::nullopt, [] () -> std::optional<std::string> {
        if (!openClipboard()) return std::nullopt;
        std::optional<std::string> text = textWhileOpen();
        CloseClipboard();
        return text;
    });
}

bool writeText(const std::string& utf8, DWORD* seqOut) {
    const std::wstring text = fsw::widen(utf8);
    if (text.empty() && !utf8.empty()) return false;
    return onOwner<bool>(false, [&] {
        if (!openClipboard()) return false;
        const bool ok = putTextWhileOpen(text);
        // Review of #106 r4 (item 3): read before CloseClipboard, so it is
        // this write's number, never that of a program's write right after.
        if (ok && seqOut) *seqOut = GetClipboardSequenceNumber();
        CloseClipboard();
        return ok;
    });
}

TextWrite replaceText(const std::string& utf8) {
    TextWrite w;
    const std::wstring text = fsw::widen(utf8);
    if (text.empty() && !utf8.empty()) return w;
    return onOwner<TextWrite>(w, [&] {
        TextWrite out;
        if (!openClipboard()) {
            out.err = GetLastError();
            return out;
        }
        out.before = textWhileOpen();
        if (out.before == utf8) {
            out.ok = true;
        } else {
            out.ok = out.wrote = putTextWhileOpen(text);
            if (!out.ok) out.err = GetLastError();
        }
        if (out.ok) out.seq = GetClipboardSequenceNumber();
        CloseClipboard();
        return out;
    });
}

TextBefore readTextBefore() {
    return onOwner<TextBefore>(TextBefore{}, [] {
        TextBefore out;
        if (!openClipboard()) {
            out.err = GetLastError();
            return out;
        }
        out.text = textWhileOpen();
        out.seq = GetClipboardSequenceNumber();
        out.ok = true;
        CloseClipboard();
        return out;
    });
}

TextWrite replaceTextIfUnchanged(const std::string& utf8, const TextBefore& before) {
    return replaceTextIfUnchanged(utf8, before, Landing{});
}

namespace {

// The steps every write a Landing can hold back takes, the clipboard open
// (replaceTextIfUnchanged and writeFiles): the first check, the backup,
// the check again, EmptyClipboard, then `set` under land() and, when the
// write did not stay, the backup put back before CloseClipboard.
struct Steps {
    bool withheld = false, changed = false, refused = false, emptied = false, ran = false;
    UINT uncopied = 0;
    DWORD restored = 0, err = 0;
    size_t formats = 0, lost = 0;
};

// `set` returns whether the write is on the clipboard.
Steps writeWhileOpen(const Landing& landing, const std::function<bool()>& set) {
    Steps out;
    if (landing.may && !landing.may()) {
        out.withheld = true;  // nothing touched
        return out;
    }
    Saved saved;
    if (landing.land) {
        // Review of #106 r7 (item 1): what goes back if the write does not
        // stay: all of it, every format. Review of #106 r8 (item 1): only
        // a whole backup lets the write start.
        if (!saved.take()) {
            out.refused = true;  // nothing touched
            out.uncopied = saved.uncopied();
            return out;
        }
        out.formats = saved.formats();
        // Review of #106 r8 (item 2): the backup may have waited on a
        // program that renders late; a takeover or a lock meanwhile is
        // seen here, before anything is emptied.
        if (landing.may && !landing.may()) {
            out.withheld = true;  // nothing touched
            return out;
        }
    }
    // Review of #106 r6 (item 2): with none of the checks' locks held: the
    // old owner gets WM_DESTROYCLIPBOARD here and may take its time.
    if (!EmptyClipboard()) {
        out.err = GetLastError();
        return out;
    }
    out.emptied = true;
    bool ok = false;
    const auto put = [&] {
        out.ran = true;
        ok = set();
        if (!ok) out.err = GetLastError();
    };
    Landed l = Landed::landed;
    if (landing.land) l = landing.land(put);
    else put();
    if (!landing.land || (l == Landed::landed && ok)) return out;
    // The write does not stay: held back (set() never ran: the clipboard
    // is still empty), taken back (review of #106 r8, item 3: the desktop
    // changed once it was set) or failed part-way. What set() put there
    // leaves, and what the clipboard held goes back, in this same open:
    // nobody saw the clipboard empty or the write on it.
    out.withheld = l == Landed::withheld;
    out.changed = l == Landed::changed;
    if (out.ran && !EmptyClipboard()) {
        out.err = GetLastError();  // the write is still there: restored stays 0
        return out;
    }
    saved.put();
    out.lost = saved.lost();
    out.restored = GetClipboardSequenceNumber();  // before CloseClipboard (r4, item 3)
    return out;
}

}  // namespace

TextWrite replaceTextIfUnchanged(const std::string& utf8, const TextBefore& before, const Landing& landing) {
    TextWrite w;
    const std::wstring text = fsw::widen(utf8);
    if (text.empty() && !utf8.empty()) return w;
    return onOwner<TextWrite>(w, [&] {
        TextWrite out;
        if (!openClipboard()) {
            out.err = GetLastError();
            return out;
        }
        if (GetClipboardSequenceNumber() != before.seq) {
            out.stale = true;
            CloseClipboard();
            return out;
        }
        out.before = before.text;
        if (out.before == utf8) {
            // Already there: nothing is written, the checks still answer.
            // Changed: nothing of this call's to take back.
            const auto held = [&] {
                out.ok = true;
                out.seq = GetClipboardSequenceNumber();
            };
            Landed l = Landed::landed;
            if (landing.land) l = landing.land(held);
            else held();
            out.withheld = l == Landed::withheld;
            out.changed = l == Landed::changed;
            if (l != Landed::landed) {
                out.ok = false;
                out.seq = 0;
            }
            CloseClipboard();
            return out;
        }
        DWORD seq = 0;
        const Steps st = writeWhileOpen(landing, [&] {
            if (!setTextWhileOpen(text)) return false;
            seq = GetClipboardSequenceNumber();  // before CloseClipboard (r4, item 3)
            return true;
        });
        out.withheld = st.withheld;
        out.changed = st.changed;
        out.refused = st.refused;
        out.uncopied = st.uncopied;
        out.restored = st.restored;
        out.formats = st.formats;
        out.lost = st.lost;
        out.err = st.err;
        out.wrote = st.ran && seq != 0;
        out.ok = out.wrote && st.restored == 0 && !st.changed;
        out.seq = out.ok || (st.changed && st.restored == 0) ? seq : 0;
        CloseClipboard();
        return out;
    });
}

DWORD sequence() { return GetClipboardSequenceNumber(); }

bool hasFiles() { return IsClipboardFormatAvailable(CF_HDROP) != 0; }

std::vector<std::wstring> readFiles() {
    if (!hasFiles()) return {};
    return onOwner<std::vector<std::wstring>>({}, [] {
        std::vector<std::wstring> out;
        if (!openClipboard()) return out;
        if (HANDLE h = GetClipboardData(CF_HDROP)) {
            if (auto drop = static_cast<HDROP>(GlobalLock(h))) {
                const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < n && i <= wire::kMaxEntries; ++i) {
                    const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                    if (len == 0) continue;
                    std::wstring p(size_t(len) + 1, L'\0');
                    if (DragQueryFileW(drop, i, p.data(), len + 1) == len) {
                        p.resize(len);
                        out.push_back(std::move(p));
                    }
                }
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
        return out;
    });
}

bool writeFiles(const std::vector<std::wstring>& paths, DWORD* seqOut) {
    return writeFiles(paths, seqOut, Landing{});
}

bool writeFiles(const std::vector<std::wstring>& paths, DWORD* seqOut, const Landing& landing, HeldBack* held) {
    if (held) *held = HeldBack{};
    if (seqOut) *seqOut = 0;
    if (paths.empty()) return false;
    size_t chars = 1;   // the closing NUL
    for (const auto& p : paths) chars += p.size() + 1;
    std::vector<uint8_t> buf(sizeof(DROPFILES) + chars * sizeof(wchar_t), 0);
    auto* df = reinterpret_cast<DROPFILES*>(buf.data());
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    auto* at = reinterpret_cast<wchar_t*>(buf.data() + sizeof(DROPFILES));
    for (const auto& p : paths) {
        std::memcpy(at, p.c_str(), p.size() * sizeof(wchar_t));
        at += p.size() + 1;
    }
    static const UINT effectFormat = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    const DWORD effect = DROPEFFECT_COPY;
    return onOwner<bool>(false, [&] {
        if (!openClipboard()) return false;
        DWORD seq = 0;
        // As replaceTextIfUnchanged (writeWhileOpen): review of #106 r6
        // (item 2), r7 (item 1) and r8 (items 1 to 3).
        const Steps st = writeWhileOpen(landing, [&] {
            // SetClipboardData with the data in hand waits on no program.
            HGLOBAL h = globalCopy(buf.data(), buf.size());
            if (!h) return false;
            if (!SetClipboardData(CF_HDROP, h)) {
                GlobalFree(h);
                return false;
            }
            if (effectFormat) {
                if (HGLOBAL e = globalCopy(&effect, sizeof(effect))) {
                    if (!SetClipboardData(effectFormat, e)) GlobalFree(e);
                }
            }
            seq = GetClipboardSequenceNumber();  // before CloseClipboard (r4, item 3)
            return true;
        });
        const bool wrote = st.ran && seq != 0;
        const bool ok = wrote && st.restored == 0 && !st.changed;
        if (held) {
            held->withheld = st.withheld;
            held->changed = st.changed;
            held->wrote = wrote;
            held->refused = st.refused;
            held->uncopied = st.uncopied;
            held->restored = st.restored;
            held->formats = st.formats;
            held->lost = st.lost;
        }
        // Changed and not taken back (EmptyClipboard failed): the files
        // are still there, under this number.
        if (seqOut) *seqOut = ok || (st.changed && st.restored == 0) ? seq : 0;
        CloseClipboard();
        return ok;
    });
}

Undo undoWrite(DWORD seq, const std::optional<std::string>* before, DWORD* seqOut) {
    if (seqOut) *seqOut = 0;
    std::wstring text;
    const bool restore = before && before->has_value();
    if (restore) {
        text = fsw::widen(**before);
        if (text.empty() && !(*before)->empty()) return Undo::failed;
    }
    return onOwner<Undo>(Undo::failed, [&] {
        if (!openClipboard()) return Undo::failed;
        // Checked and acted on with the clipboard open: nobody can write
        // between the check and EmptyClipboard.
        Undo out = Undo::skipped;
        if (undoMatches(GetClipboardOwner(), Owner::get().hwnd(), GetClipboardSequenceNumber(), seq)) {
            if (restore) out = putTextWhileOpen(text) ? Undo::done : Undo::failed;
            else out = EmptyClipboard() ? Undo::done : Undo::failed;
            // Review of #106 r4 (item 3): the number the undo left, read
            // before CloseClipboard.
            if (out == Undo::done && seqOut) *seqOut = GetClipboardSequenceNumber();
        }
        CloseClipboard();
        return out;
    });
}

void failRestoreForTest(UINT format) { gFailRestore = format; }

void backupLimitForTest(size_t bytes) { gBackupLimit = bytes ? bytes : kBackupMaxBytes; }

void bitmapCopyDiffersForTest(bool differs) { gBitmapDiffers = differs; }

}  // namespace clip

// ------------------------------------------------------------ memory

void Memory::rememberSend(uint32_t transfer, const SentFolder& folder) {
    std::lock_guard<std::mutex> g(m_);
    if (!sends_.count(transfer)) order_.push_back(transfer);
    sends_[transfer] = folder;
    while (order_.size() > 32) {
        sends_.erase(order_.front());
        order_.erase(order_.begin());
    }
    last_ = folder;
}

std::optional<SentFolder> Memory::sendFolder(uint32_t transfer, bool& known) {
    std::lock_guard<std::mutex> g(m_);
    const auto it = sends_.find(transfer);
    known = it != sends_.end();
    if (known) return it->second;
    return last_;
}

fsw::Handle Memory::keepPaste(fsw::Handle top) {
    fsw::FileId id;
    if (top && !fsw::fileIdOf(top.get(), id)) id = fsw::FileId();
    std::lock_guard<std::mutex> g(m_);
    fsw::Handle before = std::move(kept_);
    kept_ = std::move(top);
    keptId_ = id;
    return before;
}

bool Memory::isKept(const fsw::FileId& id) {
    std::lock_guard<std::mutex> g(m_);
    return kept_ && fsw::sameId(keptId_, id.volume, id.id);
}

bool Memory::firstSweep(const char* key) {
    std::lock_guard<std::mutex> g(m_);
    if (std::find(swept_.begin(), swept_.end(), key) != swept_.end()) return false;
    swept_.push_back(key);
    return true;
}

// ------------------------------------------------------------ uploads

namespace {

constexpr ACCESS_MASK kAddChildren = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
constexpr int64_t kStaleSeconds = 24 * 60 * 60;

std::vector<std::wstring> components(const std::string& path) {
    std::vector<std::wstring> out;
    size_t at = 0;
    for (;;) {
        const size_t cut = path.find('/', at);
        out.push_back(fsw::widen(path.substr(at, cut == std::string::npos ? std::string::npos : cut - at)));
        if (cut == std::string::npos) break;
        at = cut + 1;
    }
    return out;
}

// The folders of `parts` under `root`, made as needed, none a link.
fsw::Handle folders(HANDLE root, const std::vector<std::wstring>& parts, size_t count) {
    fsw::Handle cur = fsw::reopen(root, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY |
                                            FILE_READ_ATTRIBUTES);
    for (size_t i = 0; i < count && cur; ++i) cur = fsw::dir(cur.get(), parts[i], fsw::Make::OpenOrCreate);
    return cur;
}

// ShellWindows (exdisp.h) and the service id of a top-level browser
// (shlguid.h), here so no GUID library is needed for them.
const CLSID kShellWindows = {0x9ba05972, 0xf6a8, 0x11cf, {0xa4, 0x42, 0x00, 0xa0, 0xc9, 0x0a, 0x8f, 0x39}};
const GUID kTopLevelBrowser = {0x4c96be40, 0x915c, 0x11cf, {0x99, 0xd3, 0x00, 0xaa, 0x00, 0x4a, 0xe8, 0x37}};

template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() {
        if (p) p->Release();
    }
    T** put() { return &p; }
    void** pv() { return reinterpret_cast<void**>(&p); }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

// A VARIANT holding a BSTR (VT_BSTR) or an int (VT_I4), cleared at the end.
struct Var {
    VARIANT v;
    explicit Var(const wchar_t* s) {
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(s);
    }
    explicit Var(long n) {
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = n;
    }
    Var(const Var&) = delete;
    Var& operator=(const Var&) = delete;
    ~Var() { VariantClear(&v); }
};

DWORD windowPid(HWND w) {
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid;
}

// A showFolder answer that means the shell was not asked (it is not the
// user's own unelevated one), not that the folder is wrong.
bool shellSkip(const char* why) { return why && std::strncmp(why, "shell_", 6) == 0; }

// Asks the session's shell (Explorer, which runs with the user's own token
// and not the host's) to explore `folder`: the desktop window's shell view
// gives Explorer's IShellDispatch2, whose ShellExecute runs inside
// Explorer (Raymond Chen's way of starting something unelevated from an
// elevated process). "explore" is a verb only folders have. Nothing here
// opens the folder with the host's token. Only while the desktop shell is
// still the process `pid` that was checked (shellTokenVerdict): not one
// started since. The failing step (and `hr`), or nullptr.
const char* exploreAsUser(const std::wstring& folder, DWORD pid, HRESULT& hr) {
    Com<IShellWindows> windows;
    hr = CoCreateInstance(kShellWindows, nullptr, CLSCTX_LOCAL_SERVER, __uuidof(IShellWindows), windows.pv());
    if (FAILED(hr) || !windows) return "shell_windows";
    Var loc(long(CSIDL_DESKTOP));
    VARIANT root;
    VariantInit(&root);
    LONG hwnd = 0;
    Com<IDispatch> desktop;
    hr = windows->FindWindowSW(&loc.v, &root, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, desktop.put());
    if (hr != S_OK || !desktop) {
        if (SUCCEEDED(hr)) hr = E_FAIL;
        return "desktop";
    }
    if (pid == 0 || windowPid(GetShellWindow()) != pid ||
        (hwnd != 0 && windowPid(reinterpret_cast<HWND>(static_cast<intptr_t>(hwnd))) != pid)) {
        hr = E_ACCESSDENIED;
        return "shell_changed";
    }
    Com<IServiceProvider> services;
    hr = desktop->QueryInterface(__uuidof(IServiceProvider), services.pv());
    if (FAILED(hr) || !services) return "service_provider";
    Com<IShellBrowser> browser;
    hr = services->QueryService(kTopLevelBrowser, __uuidof(IShellBrowser), browser.pv());
    if (FAILED(hr) || !browser) return "browser";
    Com<IShellView> view;
    hr = browser->QueryActiveShellView(view.put());
    if (FAILED(hr) || !view) return "view";
    Com<IDispatch> background;
    hr = view->GetItemObject(SVGIO_BACKGROUND, __uuidof(IDispatch), background.pv());
    if (FAILED(hr) || !background) return "background";
    Com<IShellFolderViewDual> dual;
    hr = background->QueryInterface(__uuidof(IShellFolderViewDual), dual.pv());
    if (FAILED(hr) || !dual) return "folder_view";
    Com<IDispatch> app;
    hr = dual->get_Application(app.put());
    if (FAILED(hr) || !app) return "application";
    Com<IShellDispatch2> shell;
    hr = app->QueryInterface(__uuidof(IShellDispatch2), shell.pv());
    if (FAILED(hr) || !shell) return "shell_dispatch";
    BSTR file = SysAllocStringLen(folder.data(), UINT(folder.size()));
    Var args(L""), dir(L""), verb(L"explore"), show(long(SW_SHOWNORMAL));
    if (!file || !args.v.bstrVal || !dir.v.bstrVal || !verb.v.bstrVal) {
        if (file) SysFreeString(file);
        hr = E_OUTOFMEMORY;
        return "alloc";
    }
    hr = shell->ShellExecute(file, args.v, dir.v, verb.v, show.v);
    SysFreeString(file);
    return FAILED(hr) ? "execute" : nullptr;
}

// Explorer explores `folder` (exploreAsUser) on a thread of its own (a COM
// apartment, not impersonating) while `held` keeps the folder and every
// folder above it from being renamed or replaced; Explorer looks the path
// up after ShellExecute returns, so the folder stays held a little longer.
// A failure is logged; the host never opens it itself instead.
void openInUserShell(const std::wstring& folder, fsw::Handle held, DWORD pid, files::LogFn log, uint32_t transfer) {
    std::thread([folder, h = std::move(held), pid, log, transfer]() mutable {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        HRESULT hr = S_OK;
        const char* failed = exploreAsUser(folder, pid, hr);
        if (failed && log)
            log(fmt("file.open_folder=failed transfer=%u step=%s hr=0x%08lx", transfer, failed, (unsigned long)hr));
        if (!failed) Sleep(3000);
        h.reset();
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

bool writeAll(HANDLE h, const std::string& s) {
    size_t at = 0;
    while (at < s.size()) {
        DWORD wrote = 0;
        const DWORD step = DWORD(std::min<size_t>(s.size() - at, 1u << 20));
        if (!WriteFile(h, s.data() + at, step, &wrote, nullptr) || wrote == 0) return false;
        at += wrote;
    }
    return true;
}

// The staging ledger (ledgerName(key), in the folder staging goes in): a
// header line, then one line per staging folder this host made there.
//   header "jlledger2\t<volume>\t<file id>\t<mac>": the ledger file's own
//   volume and file id (hex); mac is HMAC-SHA256 with the host's ledger
//   key (ledgerKey) over them and the volume and file id of the folder the
//   ledger is in. Only the host can make it (the user's programs can
//   neither read nor change the key) and it fits only the one file the
//   host made for the one folder: a copy has another file id, another
//   folder's ledger moved here was made for another folder, anything else
//   has no valid mac. A file under the ledger's name without the header
//   it must have is never written, truncated or read past the header.
//   lines "<name>\t<volume>\t<file id>\t<made>\t<mac>" (hex, hex, Unix
//   seconds, hex): mac is HMAC-SHA256 with the key over the rest of the
//   line and the folder's volume and file id. A line the user's programs
//   write or edit, one copied from another ledger, one of an earlier
//   format or key does not verify and is dropped without anything being
//   opened. A line that verifies is still only a candidate: the sweep
//   removes its folder only when it is still the very folder recorded
//   (same volume and file id, opened without following a link), and does
//   it with the user's rights.
// The name comes from the key, so a new key starts a ledger of its own
// rather than meet one it cannot verify (r3's ".jlledger" is left alone).
const wchar_t kLedgerKeyPath[] = L"SOFTWARE\\JerisLinkHost\\Ledger";
const wchar_t kLedgerKeyValue[] = L"Key";
constexpr size_t kMaxLedgerBytes = 4u << 20;
// "jlledger2" \t 16 hex \t 32 hex \t 64 hex \n
constexpr size_t kHeaderBytes = 9 + 1 + 16 + 1 + 32 + 1 + 64 + 1;
// While a staging folder is in use it is held open without
// FILE_SHARE_DELETE: nobody else can rename or delete it, so the handle the
// host removes it through is the folder it made, still at its name.
constexpr DWORD kHoldShare = FILE_SHARE_READ | FILE_SHARE_WRITE;
constexpr long kSharingViolation = long(0xC0000043);
constexpr long kNotADirectory = long(0xC0000103);

struct LedgerLine {
    std::wstring name;
    fsw::FileId id;
    int64_t made = 0;
    std::string mac;   // hex as read; "" for a line without one
};

std::string hexOf(const uint8_t* p, size_t n) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += digits[p[i] >> 4];
        s += digits[p[i] & 15];
    }
    return s;
}

bool fromHex(const std::string& s, uint8_t* out, size_t n) {
    if (s.size() != n * 2) return false;
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (size_t i = 0; i < n; ++i) {
        const int hi = nibble(s[2 * i]), lo = nibble(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = uint8_t(hi << 4 | lo);
    }
    return true;
}

std::string idText(const fsw::FileId& id) {
    uint8_t vol[8];
    for (int i = 0; i < 8; ++i) vol[i] = uint8_t(id.volume >> (56 - 8 * i));
    return hexOf(vol, 8) + "\t" + hexOf(id.id, 16);
}

BCRYPT_ALG_HANDLE hmacAlgorithm() {
    static BCRYPT_ALG_HANDLE alg = [] {
        BCRYPT_ALG_HANDLE a = nullptr;
        if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0)
            return BCRYPT_ALG_HANDLE(nullptr);
        return a;
    }();
    return alg;
}

// HMAC-SHA256 of `msg` with the ledger key, hex ("" with no key or when it
// cannot be made).
std::string hmacHex(const LedgerKey& key, const std::string& msg) {
    if (key.source == "none") return {};
    BCRYPT_ALG_HANDLE alg = hmacAlgorithm();
    BCRYPT_HASH_HANDLE h = nullptr;
    if (!alg || BCryptCreateHash(alg, &h, nullptr, 0, const_cast<PUCHAR>(key.bytes.data()), ULONG(key.bytes.size()), 0) < 0)
        return {};
    uint8_t mac[32];
    const bool ok = BCryptHashData(h, reinterpret_cast<PUCHAR>(const_cast<char*>(msg.data())), ULONG(msg.size()), 0) >= 0 &&
                    BCryptFinishHash(h, mac, sizeof(mac), 0) >= 0;
    BCryptDestroyHash(h);
    return ok ? hexOf(mac, sizeof(mac)) : std::string();
}

// The same bytes, compared in constant time.
bool sameText(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= unsigned(uint8_t(a[i]) ^ uint8_t(b[i]));
    return diff == 0;
}

// The mac of `l` in the ledger of the folder `where` ("" when it cannot be
// made).
std::string ledgerMac(const LedgerKey& key, const fsw::FileId& where, const LedgerLine& l) {
    return hmacHex(key, "jlledger1\n" + idText(where) + "\n" + fsw::narrow(l.name) + "\t" + idText(l.id) + "\t" +
                            std::to_string(l.made));
}

// The line as the ledger holds it, signed ("" when it cannot be signed).
std::string ledgerText(const LedgerKey& key, const fsw::FileId& where, const LedgerLine& l) {
    const std::string mac = ledgerMac(key, where, l);
    if (mac.empty()) return {};
    return fsw::narrow(l.name) + "\t" + idText(l.id) + "\t" + std::to_string(l.made) + "\t" + mac + "\n";
}

// `l` was written by this host, in this very ledger, with this key.
bool ledgerVerified(const LedgerKey& key, const fsw::FileId& where, const LedgerLine& l) {
    const std::string mac = ledgerMac(key, where, l);
    return !mac.empty() && sameText(mac, l.mac);
}

// The header of the ledger file `self` made for the folder `where` ("" when
// it cannot be signed).
std::string ledgerHeader(const LedgerKey& key, const fsw::FileId& where, const fsw::FileId& self) {
    const std::string mac = hmacHex(key, "jlledger2 file\n" + idText(where) + "\n" + idText(self));
    if (mac.empty()) return {};
    return "jlledger2\t" + idText(self) + "\t" + mac + "\n";
}

// Lines that do not parse (one cut short by a crash, an edit) are left out.
std::vector<LedgerLine> parseLedger(const std::string& text) {
    std::vector<LedgerLine> out;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        std::vector<std::string> f;
        for (size_t s = 0;;) {
            const size_t t = line.find('\t', s);
            f.push_back(line.substr(s, t == std::string::npos ? std::string::npos : t - s));
            if (t == std::string::npos) break;
            s = t + 1;
        }
        // Four fields: a line of r2's format, read so it is counted and
        // dropped (it has no mac).
        if ((f.size() != 4 && f.size() != 5) || f[3].empty() || f[3].size() > 18) continue;
        if (f.size() == 5 && f[4].size() > 64) continue;
        LedgerLine l;
        l.name = fsw::widen(f[0]);
        uint8_t vol[8];
        if (l.name.empty() || !fsw::validName(l.name) || !fromHex(f[1], vol, 8) || !fromHex(f[2], l.id.id, 16)) continue;
        bool digits = true;
        for (char c : f[3]) {
            if (c < '0' || c > '9') digits = false;
            else l.made = l.made * 10 + (c - '0');
        }
        if (!digits) continue;
        for (int i = 0; i < 8; ++i) l.id.volume = (l.id.volume << 8) | vol[i];
        if (f.size() == 5) l.mac = f[4];
        out.push_back(std::move(l));
    }
    return out;
}

}  // namespace

std::wstring ledgerName(const LedgerKey& key) {
    const std::string mac = hmacHex(key, "jlledger2 name");
    if (mac.size() < 16) return {};
    return L".jlledger-" + fsw::widen(mac.substr(0, 16));
}

const char* ledgerKeyTrust(PSECURITY_DESCRIPTOR sd) {
    const auto adminOrSystem = [](PSID sid) {
        return sid && IsValidSid(sid) && (IsWellKnownSid(sid, WinBuiltinAdministratorsSid) || IsWellKnownSid(sid, WinLocalSystemSid));
    };
    PSID owner = nullptr;
    BOOL defaulted = FALSE;
    if (!sd || !IsValidSecurityDescriptor(sd) || !GetSecurityDescriptorOwner(sd, &owner, &defaulted) || !adminOrSystem(owner))
        return "untrusted_owner";
    BOOL present = FALSE;
    PACL dacl = nullptr;
    if (!GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) || !present || !dacl) return "untrusted_dacl";
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* ace = nullptr;
        if (!GetAce(dacl, i, &ace) || !ace) return "untrusted_dacl";
        const auto* head = static_cast<const ACE_HEADER*>(ace);
        if (head->AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (head->AceType != ACCESS_ALLOWED_ACE_TYPE) return "untrusted_dacl";
        if (!adminOrSystem(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart)) return "untrusted_dacl";
    }
    return nullptr;
}

std::wstring ledgerKeyLockName(const std::wstring& path) {
    std::wstring name = L"Global\\JerisLinkHost.LedgerKey:" + path;
    std::replace(name.begin() + 7, name.end(), L'\\', L'/');   // no backslash after the namespace
    return name;
}

namespace {

// The machine-wide lock around one use of the key at HKLM\path (see
// loadLedgerKey): a mutex owned by Administrators with a DACL of
// Administrators and SYSTEM only. One made by anybody else (a user who got
// the name first) is never waited on.
class LedgerKeyLock {
public:
    LedgerKeyLock() = default;
    LedgerKeyLock(const LedgerKeyLock&) = delete;
    LedgerKeyLock& operator=(const LedgerKeyLock&) = delete;
    ~LedgerKeyLock() {
        if (owned_) ReleaseMutex(h_);
        if (h_) CloseHandle(h_);
    }
    // "" once held; else why not ("lock_timeout", "lock_untrusted_dacl").
    std::string take(const std::wstring& path, DWORD waitMs) {
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:BAD:P(A;;GA;;;BA)(A;;GA;;;SY)", SDDL_REVISION_1,
                                                                  &sd, nullptr))
            return "lock_sd err=" + std::to_string(GetLastError());
        SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
        h_ = CreateMutexExW(&sa, ledgerKeyLockName(path).c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE | READ_CONTROL);
        const DWORD made = GetLastError();
        LocalFree(sd);
        if (!h_) return "lock err=" + std::to_string(made);
        // Made now or by another host: the same owner and DACL as the key.
        PSECURITY_DESCRIPTOR got = nullptr;
        const DWORD read = GetSecurityInfo(h_, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                           nullptr, nullptr, nullptr, nullptr, &got);
        if (read != ERROR_SUCCESS) return "lock_security err=" + std::to_string(read);
        const char* bad = ledgerKeyTrust(got);
        LocalFree(got);
        if (bad) return std::string("lock_") + bad;
        const DWORD w = WaitForSingleObject(h_, waitMs);
        // Abandoned: a host ended while it held the lock. What it left in
        // the registry is read again below, as for any other turn.
        if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) {
            owned_ = true;
            return {};
        }
        if (w == WAIT_TIMEOUT) return "lock_timeout";
        return "lock_wait err=" + std::to_string(GetLastError());
    }

private:
    HANDLE h_ = nullptr;
    bool owned_ = false;
};

}  // namespace

// Runs with the host's token: called outside UserContext::run (Disk's
// constructor, tests).
LedgerKey loadLedgerKey(UserContext& user, const std::wstring& path, DWORD lockWaitMs) {
    LedgerKey k;
    if (BCryptGenRandom(nullptr, k.bytes.data(), ULONG(k.bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        k.source = "none";   // no key: nothing is recorded, so nothing is swept
        k.why = "random";
        return k;
    }
    HANDLE t = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &t)) {
        CloseHandle(t);
        k.why = "impersonating";
        return k;
    }
    // Two hosts started at once (each loads the key before either listens)
    // take turns here, so the first use on this machine has one writer:
    // every other host reads the key that one wrote. Held to the end.
    LedgerKeyLock lock;
    if (std::string why = lock.take(path, lockWaitMs); !why.empty()) {
        k.why = why;
        return k;
    }
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)", SDDL_REVISION_1, &sd,
                                                              nullptr)) {
        k.why = "sd err=" + std::to_string(GetLastError());
        return k;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HKEY h = nullptr;
    DWORD disposition = 0;
    const LSTATUS made = RegCreateKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                                         KEY_QUERY_VALUE | KEY_SET_VALUE | READ_CONTROL, &sa, &h, &disposition);
    LocalFree(sd);
    if (made != ERROR_SUCCESS) {
        k.why = "open err=" + std::to_string(made);
        return k;
    }
    // Made now or long ago, by the host or not: used only while its owner
    // and DACL are what the host gives it (Administrators or SYSTEM own
    // it; nobody else is allowed anything).
    std::vector<uint8_t> desc;
    DWORD descSize = 0;
    LSTATUS got = RegGetKeySecurity(h, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, nullptr, &descSize);
    if (got == ERROR_INSUFFICIENT_BUFFER && descSize > 0) {
        desc.resize(descSize);
        got = RegGetKeySecurity(h, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, desc.data(), &descSize);
    }
    if (got != ERROR_SUCCESS || desc.empty()) {
        RegCloseKey(h);
        k.why = "security err=" + std::to_string(got);
        return k;
    }
    if (const char* bad = ledgerKeyTrust(desc.data())) {
        RegCloseKey(h);
        k.why = bad;
        return k;
    }
    // And the user context must not be able to open the key at all (not to
    // read it, not to change it or its DACL).
    LSTATUS asUser = ERROR_SUCCESS;
    const bool ran = user.run([&] {
        HKEY u = nullptr;
        asUser = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, MAXIMUM_ALLOWED, &u);
        if (asUser == ERROR_SUCCESS && u) RegCloseKey(u);
    });
    if (!ran || asUser != ERROR_ACCESS_DENIED) {
        RegCloseKey(h);
        k.why = ran ? "user_can_open err=" + std::to_string(asUser) : "user_context";
        return k;
    }
    uint8_t stored[32];
    DWORD type = 0, size = sizeof(stored);
    const LSTATUS read = RegQueryValueExW(h, kLedgerKeyValue, nullptr, &type, stored, &size);
    if (read == ERROR_FILE_NOT_FOUND) {
        // The first run on this machine: this run's key becomes the
        // machine's. What the registry holds afterwards is the key, read
        // back, never only what was written.
        const LSTATUS wrote = RegSetValueExW(h, kLedgerKeyValue, 0, REG_BINARY, k.bytes.data(), DWORD(k.bytes.size()));
        if (wrote != ERROR_SUCCESS) {
            k.why = "write err=" + std::to_string(wrote);
        } else {
            type = 0;
            size = sizeof(stored);
            const LSTATUS again = RegQueryValueExW(h, kLedgerKeyValue, nullptr, &type, stored, &size);
            if (again == ERROR_SUCCESS && type == REG_BINARY && size == sizeof(stored)) {
                std::memcpy(k.bytes.data(), stored, sizeof(stored));
                k.source = "machine";
                k.made = true;
            } else {
                k.why = "reread err=" + std::to_string(again);
            }
        }
    } else if (read == ERROR_SUCCESS && type == REG_BINARY && size == sizeof(stored)) {
        std::memcpy(k.bytes.data(), stored, sizeof(stored));
        k.source = "machine";
    } else {
        k.why = "bad_value err=" + std::to_string(read);
    }
    SecureZeroMemory(stored, sizeof(stored));
    RegCloseKey(h);
    return k;
}

namespace {

// Why the open `h` is not the ledger this host made for the folder `where`
// with `key` (nullptr when it is). Only its header is read.
const char* ledgerRefusal(HANDLE h, const LedgerKey& key, const fsw::FileId& where) {
    if (fsw::isReparse(h)) return "link";
    FILE_STANDARD_INFO si{};
    if (!GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof(si))) return "info";
    if (si.Directory) return "folder";
    if (si.DeletePending) return "deleting";
    // A second name: what is written would change the other file too.
    if (si.NumberOfLinks != 1) return "links";
    fsw::FileId self;
    if (!fsw::fileIdOf(h, self)) return "info";
    const std::string want = ledgerHeader(key, where, self);
    if (want.empty()) return "no_key";
    std::string got(want.size(), '\0');
    DWORD n = 0;
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) || !ReadFile(h, got.data(), DWORD(got.size()), &n, nullptr))
        return "info";
    if (n != got.size() || !sameText(want, got)) return "other_file";
    return nullptr;
}

// A ledger for the folder `base` (`where`) under `name`: made under a
// temporary name with its header, then renamed to `name`, never over
// anything there. True when it is in place or something else already took
// the name (the caller opens and checks what is there).
bool makeLedger(HANDLE base, const std::wstring& name, const LedgerKey& key, const fsw::FileId& where) {
    const std::wstring temp =
        name + L".new-" + std::to_wstring(GetCurrentThreadId()) + L"-" + std::to_wstring(GetTickCount64());
    fsw::Handle h = fsw::newFile(base, temp);
    if (!h) return false;
    fsw::FileId self;
    const std::string header = fsw::fileIdOf(h.get(), self) ? ledgerHeader(key, where, self) : std::string();
    bool placed = false, taken = false;
    if (!header.empty() && writeAll(h.get(), header)) {
        FILE_BASIC_INFO bi{};
        bi.FileAttributes = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE;
        SetFileInformationByHandle(h.get(), FileBasicInfo, &bi, sizeof(bi));   // hidden: nice to have
        placed = fsw::renameTo(h.get(), base, name);
        taken = !placed && fsw::lastStatus() == fsw::kNameCollision;
    }
    if (!placed) fsw::removeOpen(h.get());
    return placed || taken;
}

// The ledger of the folder `base` (file id `where`) for `key`, open with
// `access` and held (FILE_SHARE_READ only: nobody else writes, renames or
// deletes it while it is open), its header read and checked: only the file
// this host made for `base` with `key` is returned, positioned after the
// header. When `make`, a missing ledger is made first. Otherwise nullptr and
// `refused` says why; nothing past the header was read and nothing written:
//   "missing" (none, and not `make`), "open" (could not be opened: see
//   fsw::lastStatus), "link", "folder", "deleting", "links", "other_file"
//   (the header is not this host's for this file and folder: a
//   replacement, a copy, another folder's ledger), "info", "make",
//   "no_key".
fsw::Handle openLedger(HANDLE base, const LedgerKey& key, const fsw::FileId& where, ACCESS_MASK access, bool make,
                       const char*& refused) {
    refused = nullptr;
    const std::wstring name = ledgerName(key);
    if (name.empty()) {
        refused = "no_key";
        return {};
    }
    for (int attempt = 0; attempt < 24; ++attempt) {
        fsw::Handle h = fsw::openName(base, name, access | FILE_READ_DATA | FILE_READ_ATTRIBUTES, FILE_SHARE_READ);
        if (h) {
            refused = ledgerRefusal(h.get(), key, where);
            if (refused) return {};
            return h;
        }
        const long st = fsw::lastStatus();
        if (st == kSharingViolation) {   // another transfer of this host has it
            Sleep(10);
            continue;
        }
        if (st != fsw::kNameNotFound) break;
        if (!make) {
            refused = "missing";
            return {};
        }
        if (!makeLedger(base, name, key, where)) {
            refused = "make";
            return {};
        }
    }
    refused = "open";
    return {};
}

int64_t systemNow() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return fsw::unixTime((int64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

class WinStaging final : public files::Staging {
public:
    // `top` is the staging folder t<id>-<tick>, held (kHoldShare) with
    // DELETE until it is removed or kept; `parts` and `filesDir` are in it.
    WinStaging(Disk& disk, uint32_t transfer, fsw::Handle top, fsw::Handle send, fsw::Handle parts,
               fsw::Handle filesDir)
        : disk_(disk),
          transfer_(transfer),
          top_(std::move(top)),
          send_(std::move(send)),
          parts_(std::move(parts)),
          files_(std::move(filesDir)) {}
    ~WinStaging() override {
        if (!settled_) discard();
    }

    HANDLE filesHandle() const { return files_.get(); }
    bool ready() const { return top_ && parts_ && files_; }

    bool openPart(uint32_t index) override {
        bool ok = false;
        disk_.ctx().run([&] {
            part_ = fsw::newFile(parts_.get(), L"p" + std::to_wstring(index));
            ok = bool(part_);
        });
        return ok;
    }

    bool writePart(const uint8_t* p, size_t n) override {
        bool ok = true;
        disk_.ctx().run([&] {
            while (ok && n > 0) {
                const DWORD step = DWORD(std::min<size_t>(n, 1u << 20));
                DWORD wrote = 0;
                ok = part_ && WriteFile(part_.get(), p, step, &wrote, nullptr) && wrote == step;
                p += step;
                n -= step;
            }
        });
        return ok;
    }

    bool commitPart(const files::UploadEntry& e) override {
        bool ok = false;
        disk_.ctx().run([&] {
            if (!part_) return;
            const auto parts = components(e.path);
            fsw::Handle parent = folders(files_.get(), parts, parts.size() - 1);
            if (!parent) {
                disk_.log(fmt("file.stage=failed transfer=%u step=folder status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
                return;
            }
            // The zone stream first: writing it moves the file's time.
            if (!fsw::markInternet(part_.get()) && !motwLogged_) {
                motwLogged_ = true;
                disk_.log(fmt("file.motw=failed transfer=%u status=0x%08lx", transfer_, (unsigned long)fsw::lastStatus()));
            }
            fsw::setMtime(part_.get(), e.mtime);
            if (!fsw::renameTo(part_.get(), parent.get(), parts.back())) {
                disk_.log(fmt("file.stage=failed transfer=%u step=rename status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
                return;
            }
            part_.reset();
            ok = true;
        });
        return ok;
    }

    bool landPaste(const std::vector<std::string>& tops) override {
        std::wstring at;
        disk_.ctx().run([&] { at = fsw::pathOf(files_.get()); });
        if (at.empty()) return false;
        std::vector<std::wstring> paths;
        for (const std::string& t : tops) paths.push_back(at + L"\\" + fsw::widen(t));
        // The clipboard is the session's, written by the owner thread (clip).
        const auto& set = disk_.config().setClipboardFiles;
        DWORD own = 0;
        const DWORD seq = set ? set(paths) : (clip::writeFiles(paths, &own) ? own : 0);
        if (seq == 0) return false;
        disk_.memory().noteOwnWrite(seq);
        return true;
    }

    size_t landSend(const std::vector<std::string>& tops, size_t& renamed, const std::function<bool()>& live) override {
        size_t moved = 0;
        renamed = 0;
        std::optional<SentFolder> landed;
        disk_.ctx().run([&] {
            part_.reset();
            for (const std::string& top : tops) {
                if (live && !live()) break;
                fsw::Handle h = fsw::openName(files_.get(), fsw::widen(top), DELETE | FILE_READ_ATTRIBUTES);
                if (!h || fsw::isReparse(h.get())) break;
                bool done = false;
                for (int n = 1; n < 1000 && !done; ++n) {
                    const std::wstring name = fsw::widen(n == 1 ? top : jl::file::path::clashName(top, n));
                    if (fsw::renameTo(h.get(), send_.get(), name)) {
                        done = true;
                        if (n > 1) ++renamed;
                    } else if (fsw::lastStatus() != fsw::kNameCollision) {
                        break;
                    }
                }
                if (!done) {
                    disk_.log(fmt("file.send_move=failed transfer=%u status=0x%08lx", transfer_,
                                  (unsigned long)fsw::lastStatus()));
                    break;
                }
                ++moved;
            }
            if (moved > 0) {
                SentFolder f;
                f.path = fsw::pathOf(send_.get());
                if (!f.path.empty() && fsw::fileIdOf(send_.get(), f.id)) {
                    disk_.memory().rememberSend(transfer_, f);
                    landed = f;
                }
            }
        });
        // Out of the user context: showFolder enters it for the folder and
        // asks about the shell with the host's token.
        if (landed && (!live || live())) {
            const char* shown = disk_.showFolder(*landed, transfer_);
            disk_.log(shellSkip(shown) ? fmt("file.send_open=skipped transfer=%u reason=%s", transfer_, shown)
                                       : fmt("file.send_open=%s transfer=%u", shown, transfer_));
        }
        return moved;
    }

    void keep() override {
        settled_ = true;
        const bool ran = disk_.ctx().run([&] {
            part_.reset();
            parts_.reset();
            files_.reset();
            // The paste before this one, through the handle it was made with.
            fsw::Handle before = disk_.memory().keepPaste(std::move(top_));
            if (before && !fsw::removeOpen(before.get()))
                disk_.log(fmt("file.stage=cleanup_failed transfer=%u step=previous status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
        });
        if (!ran) disk_.log(fmt("file.stage=cleanup_failed transfer=%u step=user_context", transfer_));
    }

    void discard() override {
        settled_ = true;
        const bool ran = disk_.ctx().run([&] {
            part_.reset();
            parts_.reset();
            files_.reset();
            // Through the handle it was made with: never a name looked up again.
            if (!top_ || !fsw::removeOpen(top_.get()))
                disk_.log(fmt("file.stage=cleanup_failed transfer=%u status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
            top_.reset();
        });
        if (!ran) disk_.log(fmt("file.stage=cleanup_failed transfer=%u step=user_context", transfer_));
    }

private:
    Disk& disk_;
    uint32_t transfer_;
    fsw::Handle top_, send_;
    fsw::Handle parts_, files_, part_;
    bool settled_ = false;
    bool motwLogged_ = false;
};

}  // namespace

const LedgerKey& ledgerKey(UserContext& user) {
    static std::mutex m;
    static std::optional<LedgerKey> key;
    std::lock_guard<std::mutex> lock(m);
    if (!key) key = loadLedgerKey(user, kLedgerKeyPath);
    return *key;
}

Disk::Disk(UserContext& ctx, Memory& mem, DiskConfig cfg, std::function<bool()> live, files::LogFn log)
    : ctx_(ctx), mem_(mem), cfg_(std::move(cfg)), live_(std::move(live)), log_(std::move(log)) {
    // Loaded here, outside any UserContext::run: the registry key is the
    // host's, not the user's.
    if (!cfg_.ledgerKey) (void)ledgerKey(ctx_);
}

const LedgerKey& Disk::key() { return cfg_.ledgerKey ? *cfg_.ledgerKey : ledgerKey(ctx_); }

std::optional<std::string> Disk::checkPath(const std::vector<uint8_t>& raw) {
    const auto v = jl::file::path::validate(raw, false);
    if (!v.ok()) return std::nullopt;
    return v.utf8;
}

std::string Disk::fold(const std::string& path) {
    const std::wstring w = fsw::widen(path);
    if (w.empty()) return path;
    const int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, w.c_str(), int(w.size()), nullptr, 0, nullptr,
                                nullptr, 0);
    if (n <= 0) return path;
    std::wstring up(size_t(n), L'\0');
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, w.c_str(), int(w.size()), up.data(), n, nullptr, nullptr, 0);
    const std::string out = fsw::narrow(up);
    return out.empty() ? path : out;
}

fsw::Handle Disk::base(uint8_t purpose, fsw::Handle* sendFolder) {
    const auto userRoot = [&](const std::wstring& path) -> fsw::Handle {
        fsw::Handle root = fsw::openRoot(path);
        if (!root) return {};
        // The user's own token must be allowed to add here: a folder setting
        // (HKCU) pointed at a place only administrators may write into is
        // refused, the host is elevated.
        if (!ctx_.may(root.get(), kAddChildren)) {
            log("file.stage=refused reason=user_may_not_write");
            return {};
        }
        return root;
    };
    if (purpose == wire::purpose::kSend) {
        fsw::Handle send;
        if (!cfg_.sendFolder.empty()) {
            send = userRoot(cfg_.sendFolder);
        } else {
            fsw::Handle dl = userRoot(ctx_.knownFolder(FOLDERID_Downloads));
            if (dl) send = fsw::dir(dl.get(), L"JerisLink", fsw::Make::OpenOrCreate);
        }
        if (!send) return {};
        fsw::Handle staging = fsw::dir(send.get(), L".jlstaging", fsw::Make::OpenOrCreate, true);
        if (!staging) return {};
        sweep(staging.get(), "send");
        if (sendFolder) *sendFolder = std::move(send);
        return staging;
    }
    fsw::Handle inc;
    if (!cfg_.incoming.empty()) {
        inc = userRoot(cfg_.incoming);
    } else {
        fsw::Handle la = userRoot(ctx_.knownFolder(FOLDERID_LocalAppData));
        fsw::Handle app = la ? fsw::dir(la.get(), L"JerisLinkHost", fsw::Make::OpenOrCreate) : fsw::Handle();
        if (app) inc = fsw::dir(app.get(), L"incoming", fsw::Make::OpenOrCreate);
    }
    if (inc) sweep(inc.get(), "incoming");
    return inc;
}

int64_t Disk::now() const { return cfg_.now ? cfg_.now() : systemNow(); }

bool Disk::record(HANDLE baseDir, const std::wstring& name, const fsw::FileId& id) {
    const LedgerKey& k = key();
    if (k.source == "none") {
        log("file.ledger=refused reason=no_key");
        return false;
    }
    // A key for this run only: a later run could not verify the line, and
    // the machine key's ledger is not this run's to change. Nothing is
    // written; this run's staging is still removed through its handle.
    if (k.source != "machine") return true;
    fsw::FileId where;
    if (!fsw::fileIdOf(baseDir, where)) return false;
    LedgerLine l;
    l.name = name;
    l.id = id;
    l.made = now();
    const std::string line = ledgerText(k, where, l);
    if (line.empty()) {
        log("file.ledger=refused reason=no_key");
        return false;
    }
    const char* refused = nullptr;
    // Appended (FILE_APPEND_DATA: always at the end, never over the header).
    fsw::Handle ledger = openLedger(baseDir, k, where, FILE_APPEND_DATA, true, refused);
    if (!ledger) {
        log(fmt("file.ledger=refused reason=%s", refused ? refused : "open"));
        return false;
    }
    return writeAll(ledger.get(), line);
}

void Disk::sweep(HANDLE baseDir, const char* key) {
    if (!mem_.firstSweep(key)) return;
    const LedgerKey& k = this->key();
    if (k.source != "machine") {
        // Without the machine key no line can be verified: the ledger is
        // neither read nor rewritten, so what it lists is still swept once
        // the key is back.
        log(fmt("file.ledger=kept where=%s reason=%s_key", key, k.source.c_str()));
        return;
    }
    fsw::FileId where;
    if (!fsw::fileIdOf(baseDir, where)) {
        log(fmt("file.ledger=unreadable where=%s status=0x%08lx", key, (unsigned long)fsw::lastStatus()));
        return;
    }
    const char* refused = nullptr;
    fsw::Handle ledger = openLedger(baseDir, k, where, GENERIC_READ | GENERIC_WRITE, false, refused);
    if (!ledger) {
        if (std::strcmp(refused, "missing") == 0) return;   // nothing staged here yet
        if (std::strcmp(refused, "open") == 0)
            log(fmt("file.ledger=unreadable where=%s status=0x%08lx", key, (unsigned long)fsw::lastStatus()));
        else
            log(fmt("file.ledger=refused where=%s reason=%s", key, refused));
        return;
    }
    const auto size = fsw::sizeOf(ledger.get());
    if (!size || *size > kMaxLedgerBytes || *size < kHeaderBytes) {
        log(fmt("file.ledger=unreadable where=%s status=0x%08lx", key, (unsigned long)fsw::lastStatus()));
        return;
    }
    // The lines after the header (openLedger left it read).
    std::string text(size_t(*size - kHeaderBytes), '\0');
    DWORD got = 0;
    if (!text.empty() && (!ReadFile(ledger.get(), text.data(), DWORD(text.size()), &got, nullptr) || got != text.size())) {
        log(fmt("file.ledger=unreadable where=%s", key));
        return;
    }
    const int64_t t = now();
    std::string keepText;
    size_t removed = 0, dropped = 0, unverified = 0, failed = 0;
    for (const LedgerLine& l : parseLedger(text)) {
        // Not written by this host into this ledger with this key: nothing
        // is opened for it.
        if (!ledgerVerified(k, where, l)) {
            ++unverified;
            continue;
        }
        // The name as itself (a link there is refused), held so nobody can
        // swap it between the check and the removal.
        fsw::Handle h = fsw::dir(baseDir, l.name, fsw::Make::Open, false, DELETE, kHoldShare);
        fsw::FileId id;
        if (!h) {
            const long st = fsw::lastStatus();
            if (st == fsw::kNameNotFound || st == fsw::kRefusedLink || st == kNotADirectory) {
                ++dropped;   // gone, or not a folder of ours there now: left alone
            } else {
                keepText += ledgerText(k, where, l);   // in use or not openable now: next time
            }
            continue;
        }
        if (!fsw::fileIdOf(h.get(), id) || !fsw::sameId(id, l.id.volume, l.id.id)) {
            ++dropped;   // another folder under the name: not this host's, left alone
            continue;
        }
        if (t - l.made < kStaleSeconds || mem_.isKept(id)) {
            keepText += ledgerText(k, where, l);
            continue;
        }
        if (fsw::removeOpen(h.get())) {
            ++removed;
        } else {
            ++failed;
            keepText += ledgerText(k, where, l);
        }
    }
    if (keepText != text) {
        // Still the one plain file (a second name made since it was opened
        // would be written through too).
        FILE_STANDARD_INFO si{};
        LARGE_INTEGER body{};
        body.QuadPart = LONGLONG(kHeaderBytes);
        if (!GetFileInformationByHandleEx(ledger.get(), FileStandardInfo, &si, sizeof(si)) || si.NumberOfLinks != 1) {
            log(fmt("file.ledger=refused where=%s reason=links", key));
        } else if (!SetFilePointerEx(ledger.get(), body, nullptr, FILE_BEGIN) || !writeAll(ledger.get(), keepText) ||
                   !SetEndOfFile(ledger.get())) {
            log(fmt("file.ledger=write_failed where=%s", key));
        }
    }
    if (removed || dropped || unverified || failed)
        log(fmt("file.stage=swept where=%s removed=%zu dropped=%zu unverified=%zu failed=%zu", key, removed, dropped,
                unverified, failed));
}

std::optional<uint64_t> Disk::freeBytes(uint8_t purpose) {
    std::optional<uint64_t> out;
    ctx_.run([&] {
        fsw::Handle b = base(purpose, nullptr);
        if (b) out = fsw::freeBytes(b.get());
    });
    return out;
}

std::unique_ptr<files::Staging> Disk::begin(uint32_t transfer, uint8_t purpose,
                                            const std::vector<files::UploadEntry>& entries, uint8_t& status) {
    std::unique_ptr<files::Staging> out;
    status = wire::status::kFailed;
    const bool ran = ctx_.run([&] {
        fsw::Handle send;
        fsw::Handle b = base(purpose, purpose == wire::purpose::kSend ? &send : nullptr);
        if (!b) {
            status = wire::status::kDenied;
            return;
        }
        std::wstring name;
        fsw::Handle top;
        const ULONGLONG tick = GetTickCount64();
        for (int attempt = 0; attempt < 8 && !top; ++attempt) {
            name = L"t" + std::to_wstring(transfer) + L"-" + std::to_wstring(tick + ULONGLONG(attempt));
            top = fsw::dir(b.get(), name, fsw::Make::Create, false, DELETE, kHoldShare);
            if (!top && fsw::lastStatus() != fsw::kNameCollision) break;
        }
        if (!top) {
            log(fmt("file.stage=failed transfer=%u step=create status=0x%08lx", transfer, (unsigned long)fsw::lastStatus()));
            return;
        }
        // In the ledger before anything goes in, or not at all: what the
        // ledger does not list is never swept.
        fsw::FileId id;
        if (!fsw::fileIdOf(top.get(), id) || !record(b.get(), name, id)) {
            log(fmt("file.ledger=failed transfer=%u status=0x%08lx", transfer, (unsigned long)fsw::lastStatus()));
            fsw::removeOpen(top.get());
            return;
        }
        fsw::Handle parts = fsw::dir(top.get(), L"parts", fsw::Make::Create);
        fsw::Handle filesDir = parts ? fsw::dir(top.get(), L"files", fsw::Make::Create) : fsw::Handle();
        auto stg = std::make_unique<WinStaging>(*this, transfer, std::move(top), std::move(send), std::move(parts),
                                                std::move(filesDir));
        bool made = stg->ready();
        // Folder entries now (as the Mac), so empty folders arrive too.
        for (const files::UploadEntry& e : entries) {
            if (!made) break;
            if (e.kind != wire::kind::kDir) continue;
            const auto parts2 = components(e.path);
            made = bool(folders(stg->filesHandle(), parts2, parts2.size()));
        }
        if (!made) {
            log(fmt("file.stage=failed transfer=%u step=folders status=0x%08lx", transfer, (unsigned long)fsw::lastStatus()));
            stg->discard();
            return;
        }
        out = std::move(stg);
    });
    if (!ran) log(fmt("file.stage=failed transfer=%u step=user_context", transfer));
    return out;
}

const char* Disk::showFolder(const SentFolder& f, uint32_t transfer) {
    const char* why = nullptr;
    fsw::Handle held;
    const bool ran = ctx_.run([&] {
        // By its path again, every component as itself: a link anywhere on
        // the way is refused, never followed.
        fsw::Handle h = fsw::openPath(f.path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE);
        if (!h) {
            const long st = fsw::lastStatus();
            why = st == fsw::kRefusedLink                                          ? "link"
                  : st == fsw::kNameNotFound || st == long(0xC000003A)             ? "missing"
                  : st == kSharingViolation                                        ? "busy"
                  : st == kNotADirectory                                           ? "not_folder"
                                                                                   : "failed";
            return;
        }
        fsw::FileId id;
        if (fsw::isReparse(h.get())) why = "link";
        else if (!fsw::isDirectory(h.get())) why = "not_folder";
        else if (!fsw::fileIdOf(h.get(), id)) why = "failed";
        else if (!fsw::sameId(id, f.id.volume, f.id.id)) why = "other_folder";
        if (!why) held = std::move(h);
    });
    if (!ran) return "user_context";
    if (why) return why;
    // Handed only to the user's own shell in this session, not elevated
    // (win01's built-in Administrator: Explorer at High, so skipped). Asked
    // with the host's token, out of the user context: reading another
    // process's token is not file work. The files stay where they landed.
    DWORD pid = 0;
    if (const char* shell = cfg_.shellCheck ? cfg_.shellCheck(pid) : desktopShellVerdict(pid, ctx_)) return shell;
    // H7b r2 (review of #106 r2, item 3): the step that hands the folder
    // to the shell runs inside openUnder, which checks right then (not
    // before) that it may (host_main.cpp: the user's own desktop,
    // unlocked, under the desktop gate's lock).
    const auto under = [&](const std::function<void()>& open, const std::function<void()>& undo) -> const char* {
        if (cfg_.openUnder) return cfg_.openUnder(open, undo);
        open();
        return nullptr;
    };
    if (cfg_.openFolder) {
        if (const char* skipped = under([&] { cfg_.openFolder(f.path); }, [] {})) return skipped;  // still held
    } else if (ctx_.startsExplorer()) {
        // The agent (SYSTEM): Explorer started with the user's own
        // restricted token (SessionContext::startExplorer), not the shell
        // COM path. It hands the folder to the user's shell checked above
        // and ends; the folder stays held until then and 3 s more (at most
        // 13 s), as openInUserShell does. It is made suspended, and only
        // its resume runs inside openUnder: held back, it is ended before
        // any of it ran; when the input desktop moved while it was resumed,
        // it is ended at once.
        // Review of #106 r3 (item 3): that ending is best effort. Explorer
        // started this way hands the folder to the user's running shell
        // (another Explorer process) and may already have done so when it
        // is ended: a request already handed to an existing Explorer cannot
        // be taken back, and that window opens.
        HANDLE process = nullptr, thread = nullptr;
        DWORD err = 0;
        if (const char* failed = ctx_.startExplorer(f.path, process, thread, err)) {
            log(fmt("file.open_folder=failed transfer=%u step=%s err=%lu", transfer, failed, (unsigned long)err));
            return "open_failed";
        }
        fsw::Handle p(process), t(thread);
        DWORD resumed = 0;
        const char* skipped = under([&] { resumed = ResumeThread(t.get()); },
                                    [&] { TerminateProcess(p.get(), ERROR_CANCELLED); });
        if (skipped) {
            TerminateProcess(p.get(), ERROR_CANCELLED);  // held back: never ran
            return skipped;
        }
        if (resumed == DWORD(-1)) {
            err = GetLastError();
            TerminateProcess(p.get(), ERROR_CANCELLED);
            log(fmt("file.open_folder=failed transfer=%u step=resume err=%lu", transfer, (unsigned long)err));
            return "open_failed";
        }
        log(fmt("file.open_folder=started transfer=%u how=explorer pid=%lu", transfer,
                (unsigned long)GetProcessId(p.get())));
        std::thread([p = std::move(p), h = std::move(held)]() mutable {
            WaitForSingleObject(p.get(), 10000);
            Sleep(3000);
            h.reset();
        }).detach();
    } else {
        // The user's own Explorer asked over COM on a thread of its own
        // (not the agent's way, so never with the desktop gate on).
        if (const char* skipped = under([&] { openInUserShell(f.path, std::move(held), pid, log_, transfer); }, [] {}))
            return skipped;
    }
    return "ok";
}

void Disk::reveal(uint32_t transfer) {
    if (live_ && !live_()) {
        log(fmt("file.reveal=void transfer=%u", transfer));
        return;
    }
    bool known = false;
    std::optional<SentFolder> folder = mem_.sendFolder(transfer, known);
    if (!folder) {
        // Nothing sent yet this run: the send folder, if there is one.
        const bool ran = ctx_.run([&] {
            fsw::Handle send;
            fsw::Handle staging = base(wire::purpose::kSend, &send);
            SentFolder f;
            if (send) f.path = fsw::pathOf(send.get());
            if (!f.path.empty() && fsw::fileIdOf(send.get(), f.id)) folder = f;
        });
        if (!ran) {
            log(fmt("file.reveal=failed transfer=%u step=user_context", transfer));
            return;
        }
    }
    if (!folder) {
        log(fmt("file.reveal=none transfer=%u", transfer));
        return;
    }
    const char* shown = showFolder(*folder, transfer);
    if (std::strcmp(shown, "ok") == 0) log(fmt("file.reveal=%s transfer=%u", known ? "ok" : "unknown", transfer));
    else if (shellSkip(shown)) log(fmt("file.reveal=skipped transfer=%u reason=%s", transfer, shown));
    else log(fmt("file.reveal=refused transfer=%u reason=%s", transfer, shown));
}


// ------------------------------------------------------------ Explorer copy

namespace {

constexpr ACCESS_MASK kLook = FILE_READ_ATTRIBUTES | READ_CONTROL;

std::wstring leafOf(const std::wstring& full) {
    size_t end = full.size();
    while (end > 0 && (full[end - 1] == L'\\' || full[end - 1] == L'/')) --end;
    const size_t cut = full.find_last_of(L"\\/", end == 0 ? 0 : end - 1);
    const size_t from = cut == std::wstring::npos ? 0 : cut + 1;
    if (from >= end) return {};
    std::wstring leaf = full.substr(from, end - from);
    if (leaf.find(L':') != std::wstring::npos) return {};   // "C:" (a drive root) or a stream
    return leaf;
}

const char* missingOr(const char* other) {
    const long st = fsw::lastStatus();
    const bool gone = st == fsw::kNameNotFound || st == long(0xC000003A) /* OBJECT_PATH_NOT_FOUND */ ||
                      st == long(0xC0070002) || st == long(0xC0070003);   // Win32 FILE/PATH_NOT_FOUND
    return gone ? "missing" : other;
}

class ManifestWalk {
public:
    explicit ManifestWalk(UserContext& ctx) : ctx_(ctx) {}

    // nullptr: go on; otherwise the refusal.
    const char* add(fsw::Handle h, const std::wstring& full, const std::string& rel) {
        if (!h) return missingOr("unreadable");
        if (fsw::isReparse(h.get())) {
            ++m.skipped;
            return nullptr;
        }
        const bool isDir = fsw::isDirectory(h.get());
        if (!ctx_.may(h.get(), isDir ? FILE_LIST_DIRECTORY | FILE_TRAVERSE : FILE_READ_DATA)) return "unreadable";
        const auto v = jl::file::path::validate(std::vector<uint8_t>(rel.begin(), rel.end()), false);
        if (!v.ok()) return "bad_path";
        if (m.items.size() >= wire::kMaxEntries) return "too_many";
        files::AnnounceItem it;
        it.kind = isDir ? wire::kind::kDir : wire::kind::kFile;
        const auto size = isDir ? std::optional<uint64_t>(0) : fsw::sizeOf(h.get());
        const auto mtime = fsw::mtimeOf(h.get());
        fsw::FileId id;
        if (!size || !mtime || !fsw::fileIdOf(h.get(), id)) return "unreadable";
        it.size = *size;
        it.mtime = *mtime;
        it.path.assign(v.utf8.begin(), v.utf8.end());
        it.full = full;
        it.volume = id.volume;
        std::memcpy(it.fileId, id.id, 16);
        m.total += it.size;
        if (m.total > wire::kMaxTotalBytes) return "too_big";
        m.items.push_back(std::move(it));
        if (!isDir) return nullptr;
        fsw::Handle d = fsw::reopen(h.get(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES);
        h.reset();
        std::vector<fsw::Child> kids;
        if (!d || !fsw::list(d.get(), kids)) return "unreadable";
        std::vector<std::pair<std::string, std::wstring>> named;
        for (fsw::Child& k : kids) {
            if (k.isReparse()) {
                ++m.skipped;
                continue;
            }
            const std::string n = fsw::narrow(k.name);
            if (n.empty() || !fsw::validName(k.name)) return "bad_path";
            named.emplace_back(n, std::move(k.name));
        }
        std::sort(named.begin(), named.end());
        for (const auto& [n, w] : named) {
            if (const char* stop = add(fsw::openName(d.get(), w, kLook), full + L"\\" + w, rel + "/" + n)) return stop;
        }
        return nullptr;
    }

    files::Manifest m;

private:
    UserContext& ctx_;
};

class HandleReader final : public files::Reader {
public:
    explicit HandleReader(fsw::Handle h) : h_(std::move(h)) {}
    int64_t read(uint8_t* p, size_t n) override {
        DWORD got = 0;
        if (!ReadFile(h_.get(), p, DWORD(std::min<size_t>(n, 1u << 30)), &got, nullptr)) return -1;
        return int64_t(got);
    }

private:
    fsw::Handle h_;
};

class HandlePositional final : public files::PositionalReader {
public:
    explicit HandlePositional(fsw::Handle h) : h_(std::move(h)) {}
    int64_t readAt(uint8_t* p, size_t n, uint64_t offset) override {
        OVERLAPPED ov{};
        ov.Offset = DWORD(offset & 0xFFFFFFFFu);
        ov.OffsetHigh = DWORD(offset >> 32);
        DWORD got = 0;
        if (!ReadFile(h_.get(), p, DWORD(std::min<size_t>(n, 1u << 30)), &got, &ov)) {
            return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
        }
        return int64_t(got);
    }

private:
    fsw::Handle h_;
};

constexpr DWORD kShareReaders = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

}  // namespace

files::Manifest buildManifest(UserContext& ctx, const std::vector<std::wstring>& paths) {
    files::Manifest out;
    const bool ran = ctx.run([&] {
        ManifestWalk walk(ctx);
        for (const std::wstring& full : paths) {
            const std::wstring leaf = leafOf(full);
            const std::string rel = fsw::narrow(leaf);
            if (leaf.empty() || rel.empty()) {
                out.refused = "bad_path";
                return;
            }
            if (const char* stop = walk.add(fsw::openPath(full, kLook), full, rel)) {
                out.refused = stop;
                return;
            }
        }
        out = std::move(walk.m);
        if (out.items.empty()) out.refused = out.skipped > 0 ? "only_links" : "empty";
    });
    if (!ran) out.refused = "unreadable";   // never read as the host itself
    if (out.refused) out.items.clear();
    return out;
}

files::Opener announceOpener(UserContext& ctx) {
    return [&ctx](const files::AnnounceItem& it) -> std::unique_ptr<files::Reader> {
        std::unique_ptr<files::Reader> out;
        ctx.run([&] {
            fsw::Handle h = fsw::openPath(it.full, GENERIC_READ, kShareReaders);
            if (!h || fsw::isReparse(h.get()) || fsw::isDirectory(h.get())) return;
            fsw::FileId id;
            if (!fsw::fileIdOf(h.get(), id) || !fsw::sameId(id, it.volume, it.fileId)) return;
            const auto size = fsw::sizeOf(h.get());
            if (!size || *size != it.size) return;
            if (!ctx.may(h.get(), FILE_READ_DATA)) return;
            out = std::make_unique<HandleReader>(std::move(h));
        });
        return out;
    };
}

// ------------------------------------------------------------ Send to

PushBuild buildPush(UserContext& ctx, const std::vector<std::wstring>& items) {
    PushBuild out;
    const auto checked = jl::sendto::checkItems(items);
    if (checked != jl::sendto::Reply::Started) {
        out.refused = checked;
        out.step = "path";
        return out;
    }
    const bool ran = ctx.run([&] {
        for (size_t i = 0; i < items.size(); ++i) {
            const std::wstring& full = items[i];
            // Review of #102 (item 6): the first step that refuses the item
            // is kept for the log (sendto.request step= item= status=).
            const auto refuse = [&](const char* step, long status) {
                out.refused = jl::sendto::Reply::BadRequest;
                out.step = step;
                out.item = i;
                out.status = status;
                out.files.clear();
            };
            fsw::Handle h = fsw::openPath(full, GENERIC_READ, kShareReaders);
            if (!h) return refuse("open", fsw::lastStatus());
            if (fsw::isReparse(h.get())) return refuse("link", 0);
            if (fsw::isDirectory(h.get())) return refuse("folder", 0);
            if (!ctx.may(h.get(), FILE_READ_DATA)) return refuse("access", 0);
            const std::wstring leaf = leafOf(full);
            const std::string utf8 = fsw::narrow(leaf);
            const auto v = jl::file::path::validate(std::vector<uint8_t>(utf8.begin(), utf8.end()), false);
            if (leaf.empty() || !v.ok()) return refuse("name", 0);
            const auto size = fsw::sizeOf(h.get());
            if (!size) return refuse("size", 0);
            const auto mtime = fsw::mtimeOf(h.get());
            if (!mtime) return refuse("mtime", 0);
            files::PushFile f;
            f.name.assign(v.utf8.begin(), v.utf8.end());
            f.size = *size;
            f.mtime = *mtime;
            f.file = std::make_unique<HandlePositional>(std::move(h));
            out.files.push_back(std::move(f));
        }
    });
    if (!ran) {   // never read as the host itself
        out.refused = jl::sendto::Reply::Failed;
        out.step = "user_context";
        out.files.clear();
    }
    return out;
}

jl::sendto::Reply pipeReply(files::PushReply r) {
    using R = jl::sendto::Reply;
    switch (r) {
    case files::PushReply::Ok: return R::Started;
    case files::PushReply::NotConnected: return R::NotConnected;
    case files::PushReply::OldViewer: return R::HostOld;
    case files::PushReply::Busy: return R::Busy;
    case files::PushReply::BadName: return R::BadRequest;
    default: return R::Failed;
    }
}

namespace {

// A token's information of class `cls`, as raw bytes ({} when it cannot be
// read).
std::vector<uint8_t> tokenInfo(HANDLE token, TOKEN_INFORMATION_CLASS cls) {
    DWORD size = 0;
    GetTokenInformation(token, cls, nullptr, 0, &size);
    if (size == 0) return {};
    std::vector<uint8_t> buf(size);
    if (!GetTokenInformation(token, cls, buf.data(), size, &size)) return {};
    return buf;
}

// TOKEN_USER of a token, as raw bytes ({} when it cannot be read).
std::vector<uint8_t> tokenUser(HANDLE token) { return tokenInfo(token, TokenUser); }

PSID userSid(std::vector<uint8_t>& user) {
    return user.empty() ? nullptr : reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
}

std::vector<uint8_t> processUser() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    fsw::Handle hold(token);
    return tokenUser(token);
}

std::wstring sessionSid() {
    auto user = processUser();
    const PSID sid = userSid(user);
    LPWSTR text = nullptr;
    if (!sid || !ConvertSidToStringSidW(sid, &text) || !text) return {};
    std::wstring s = text;
    LocalFree(text);
    return s;
}

std::wstring imagePath(HANDLE process) {
    std::wstring p(32768, L'\0');
    DWORD n = DWORD(p.size());
    if (!QueryFullProcessImageNameW(process, 0, p.data(), &n)) return {};
    p.resize(n);
    return p;
}

DWORD mySession() {
    DWORD s = DWORD(-1);
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &s)) return DWORD(-1);
    return s;
}

DWORD leftMs(ULONGLONG deadline) {
    const ULONGLONG now = GetTickCount64();
    return now >= deadline ? 0 : DWORD(std::min<ULONGLONG>(deadline - now, 60000));
}

bool waitIo(HANDLE h, OVERLAPPED& ov, BOOL issued, DWORD ms, DWORD& bytes) {
    bytes = 0;
    if (!issued && GetLastError() != ERROR_IO_PENDING) return false;
    if (WaitForSingleObject(ov.hEvent, ms) != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, &bytes, TRUE);
        bytes = 0;
        return false;
    }
    return GetOverlappedResult(h, &ov, &bytes, FALSE) != 0;
}

// Dialog text on this PC (send_to.hpp's is the viewer's).
const wchar_t* hostMessage(jl::sendto::Reply r) {
    using R = jl::sendto::Reply;
    switch (r) {
    case R::NotConnected:
        return L"JerisLink Host is not running, or no viewer is connected. Connect from the viewer, then try again.";
    case R::Busy: return L"A transfer is already running. Wait for it to finish, then try again.";
    case R::HostOld: return L"The connected viewer can't receive files from this PC. Update JerisLink on the viewer.";
    case R::Connecting: return L"JerisLink is still connecting. Try again in a moment.";
    case R::BadRequest:
        return L"JerisLink couldn't read the selected items. Send to takes files you can open (not folders or links).";
    case R::NothingSelected: return L"Select files first, then right-click › Send to › JerisLink.";
    case R::TooMany: return L"Too many items. Send at most 1,000 at a time.";
    case R::NotTrusted:
        return L"JerisLink couldn't reach JerisLink Host safely. Restart JerisLink Host, then try again.";
    default: return L"Sending to the viewer failed. Try again.";
    }
}


}  // namespace

const char* shellTokenVerdict(HANDLE token, PSID user, DWORD session) {
    if (!token || !user || !IsValidSid(user) || session == DWORD(-1)) return "shell_unverified";
    auto who = tokenUser(token);
    const PSID sid = userSid(who);
    DWORD s = DWORD(-1), size = 0;
    if (!sid || !EqualSid(sid, user) || !GetTokenInformation(token, TokenSessionId, &s, sizeof(s), &size) || s != session)
        return "shell_unverified";
    TOKEN_ELEVATION e{};
    if (!GetTokenInformation(token, TokenElevation, &e, sizeof(e), &size)) return "shell_unverified";
    if (e.TokenIsElevated) return "shell_elevated";
    auto il = tokenInfo(token, TokenIntegrityLevel);
    const PSID label = il.empty() ? nullptr : reinterpret_cast<TOKEN_MANDATORY_LABEL*>(il.data())->Label.Sid;
    if (!label || !IsValidSid(label) || *GetSidSubAuthorityCount(label) == 0) return "shell_unverified";
    if (*GetSidSubAuthority(label, *GetSidSubAuthorityCount(label) - 1) >= SECURITY_MANDATORY_HIGH_RID)
        return "shell_elevated";
    auto g = tokenInfo(token, TokenGroups);
    if (g.empty()) return "shell_unverified";
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(g.data());
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
        const DWORD a = groups->Groups[i].Attributes;
        if ((a & SE_GROUP_ENABLED) && !(a & SE_GROUP_USE_FOR_DENY_ONLY) && isAdminGroup(groups->Groups[i].Sid))
            return "shell_elevated";
    }
    return nullptr;
}

namespace {

// desktopShellVerdict's body: the shell checked against `user`.
const char* shellVerdictFor(DWORD& pid, PSID user) {
    pid = 0;
    // Asked with the host's own token only: a thread that impersonates is
    // not told yes.
    HANDLE t = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &t)) {
        CloseHandle(t);
        return "shell_unverified";
    }
    const HWND shell = GetShellWindow();
    if (!shell || !GetWindowThreadProcessId(shell, &pid) || pid == 0) return "shell_unverified";
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return "shell_unverified";
    fsw::Handle holdProcess(process);
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return "shell_unverified";
    fsw::Handle holdToken(token);
    return shellTokenVerdict(token, user, mySession());
}

}  // namespace

const char* desktopShellVerdict(DWORD& pid) {
    auto me = processUser();
    return shellVerdictFor(pid, userSid(me));
}

const char* desktopShellVerdict(DWORD& pid, UserContext& ctx) {
    pid = 0;
    PSID user = nullptr;
    const std::wstring text = ctx.userSid();
    if (text.empty() || !ConvertStringSidToSidW(text.c_str(), &user) || !user) return "shell_unverified";
    const char* verdict = shellVerdictFor(pid, user);
    LocalFree(user);
    return verdict;
}

namespace {

// clientIsUser's body: `isUser` says whether the client's token user is the one.
bool clientIs(HANDLE pipe, const std::function<bool(PSID)>& isUser) {
    const DWORD session = mySession();
    ULONG clientSession = ULONG(-1);
    if (session == DWORD(-1) || !GetNamedPipeClientSessionId(pipe, &clientSession) || clientSession != session)
        return false;
    // The client's own token (identification level: it connects with
    // SECURITY_IDENTIFICATION; anonymous cannot be opened and is refused).
    if (!ImpersonateNamedPipeClient(pipe)) return false;
    HANDLE token = nullptr;
    const BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
    if (!RevertToSelf()) std::terminate();   // never go on as the client
    if (!opened) return false;
    fsw::Handle hold(token);
    DWORD tokenSession = DWORD(-1), got = 0;
    if (!GetTokenInformation(token, TokenSessionId, &tokenSession, sizeof(tokenSession), &got) || tokenSession != session)
        return false;
    auto theirs = tokenUser(token);
    const PSID a = userSid(theirs);
    return a && isUser(a);
}

}  // namespace

bool clientIsUser(HANDLE pipe) {
    auto mine = processUser();
    const PSID b = userSid(mine);
    return clientIs(pipe, [b](PSID a) { return b && EqualSid(a, b) != FALSE; });
}

bool clientIsUser(HANDLE pipe, UserContext& ctx) {
    return clientIs(pipe, [&ctx](PSID a) { return ctx.isUser(a); });
}

bool serverIsHost(HANDLE pipe, std::string* why) {
    const auto no = [why](const char* step) {
        const DWORD e = GetLastError();
        if (why) *why = std::string(step) + " err=" + std::to_string(e);
        return false;
    };
    const DWORD session = mySession();
    ULONG serverSession = ULONG(-1);
    if (session == DWORD(-1) || !GetNamedPipeServerSessionId(pipe, &serverSession)) return no("session");
    if (serverSession != session) return no("other_session");
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD got = GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr,
                                      nullptr, &sd);
    if (got != ERROR_SUCCESS || !sd) {
        SetLastError(got);
        return no("owner");
    }
    const bool adminOwned =
        owner && (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) || IsWellKnownSid(owner, WinLocalSystemSid));
    LocalFree(sd);
    if (!adminOwned) return no("not_admin_owned");
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || pid == 0) return no("server_pid");
    fsw::Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return no("open_server");
    const std::wstring a = imagePath(proc.get()), b = imagePath(GetCurrentProcess());
    if (a.empty() || b.empty()) return no("image_path");
    if (CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(), int(b.size()), TRUE) != CSTR_EQUAL)
        return no("other_exe");
    return true;
}

jl::sendto::Reply askHost(const std::wstring& name, const std::vector<std::wstring>& items, DWORD timeoutMs,
                          std::string* why) {
    using R = jl::sendto::Reply;
    const auto request = jl::sendto::encodeRequest(items);
    if (request.size() > jl::sendto::kMaxRequestBytes) return R::TooMany;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    fsw::Handle pipe;
    for (;;) {
        // Identification only: the host can see who we are, not act as us.
        // Review of #102 (item 2): a client's rights only (kClientAccess),
        // what the agent's pipe grants the console user.
        HANDLE h = CreateFileW(name.c_str(), jl::sendto::kClientAccess, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            pipe = fsw::Handle(h);
            break;
        }
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return R::NotConnected;
        if (e == ERROR_ACCESS_DENIED) return R::NotTrusted;
        if (e != ERROR_PIPE_BUSY) return R::Failed;
        const DWORD left = leftMs(deadline);
        if (left == 0) return R::Failed;
        if (!WaitNamedPipeW(name.c_str(), std::min<DWORD>(left, 2000)) && GetLastError() == ERROR_FILE_NOT_FOUND)
            return R::NotConnected;
    }
    if (!serverIsHost(pipe.get(), why)) return R::NotTrusted;
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) return R::Failed;
    fsw::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return R::Failed;
    OVERLAPPED ov{};
    ov.hEvent = event.get();
    DWORD bytes = 0;
    BOOL issued = WriteFile(pipe.get(), request.data(), DWORD(request.size()), nullptr, &ov);
    if (!waitIo(pipe.get(), ov, issued, leftMs(deadline), bytes) || bytes != request.size()) return R::Failed;
    uint8_t buf[16] = {};
    ResetEvent(ov.hEvent);
    issued = ReadFile(pipe.get(), buf, sizeof(buf), nullptr, &ov);
    if (!waitIo(pipe.get(), ov, issued, leftMs(deadline), bytes)) return R::Failed;
    R reply = R::Failed;
    if (!jl::sendto::decodeReply(buf, bytes, reply)) return R::Failed;
    return reply;
}

std::wstring hostPipeName() { return hostPipeName(sessionSid()); }

std::wstring hostPipeName(const std::wstring& sid) {
    DWORD session = 0;
    if (sid.empty() || !ProcessIdToSessionId(GetCurrentProcessId(), &session)) return {};
    return L"\\\\.\\pipe\\JerisLinkHost.SendTo." + sid + L"." + std::to_wstring(session);
}

int runSendTo(const jl::sendto::Args& args) {
    using R = jl::sendto::Reply;
    R r = jl::sendto::checkArgs(args);
    if (r == R::Started) {
        const std::wstring name = hostPipeName();
        // The host waits up to 10 s for the viewer to take the push.
        r = name.empty() ? R::Failed : askHost(name, args.items, 15000);
    }
    wchar_t quiet[8] = {};
    const bool silent = GetEnvironmentVariableW(L"JERISLINK_SENDTO_QUIET", quiet, 8) == 1 && quiet[0] == L'1';
    if (r != R::Started && !silent) {
        const UINT icon = r == R::NotTrusted || r == R::Failed ? MB_ICONWARNING : MB_ICONINFORMATION;
        MessageBoxW(nullptr, hostMessage(r), L"JerisLink", MB_OK | icon | MB_SETFOREGROUND);
    }
    return jl::sendto::exitCode(r);
}

int installSendTo() {
    std::wstring exe(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
    if (n == 0 || n >= exe.size()) return 1;
    exe.resize(n);
    SelfContext self;
    const std::wstring folder = self.knownFolder(FOLDERID_SendTo);
    if (folder.empty()) return 1;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int rc = 1;
    IShellLinkW* link = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                   reinterpret_cast<void**>(&link)))) {
        link->SetPath(exe.c_str());
        link->SetArguments(jl::sendto::kFlag);
        link->SetDescription(L"Send to the connected JerisLink viewer");
        link->SetIconLocation(exe.c_str(), 0);
        IPersistFile* file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file)))) {
            const std::wstring lnk = folder + L"\\JerisLink.lnk";
            if (SUCCEEDED(file->Save(lnk.c_str(), TRUE))) rc = 0;
            file->Release();
        }
        link->Release();
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return rc;
}

}  // namespace jlh::fileswin
