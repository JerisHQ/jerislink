#pragma once
// Text helpers shared by the Windows viewer and the Mac viewer (M0): a
// password typed as std::wstring to NFC UTF-8 (the bytes PBKDF2 takes), and
// UTF-8 to std::wstring.
//
// wchar_t is UTF-16 on Windows and UTF-32 on Apple; both are handled.
// Windows: NormalizeString + WideCharToMultiByte, as conn_auth.hpp did
// before. Apple: CFStringNormalize (kCFStringNormalizationFormC). CF keeps
// its own copies of the text while it works; they are freed, but cannot be
// wiped from here.

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#else
#error "text_compat.hpp: no Unicode normalization for this platform (Windows or Apple)"
#endif

#include <cstdint>
#include <string>

#include "crypto_compat.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "normaliz.lib")
#endif

namespace jl::text {

inline void wipe(std::wstring& s) {
    if (!s.empty()) crypto::secureZero(&s[0], s.size() * sizeof(wchar_t));
    s.clear();
}
inline void wipe(std::string& s) {
    if (!s.empty()) crypto::secureZero(&s[0], s.size());
    s.clear();
}

// NFC, then UTF-8. Empty or invalid input (an unpaired surrogate, a code
// point past U+10FFFF) gives an empty result. The NFC copy made here is
// wiped (Windows) or released (Apple) on every path out, std::bad_alloc from
// the result's allocation included.
inline std::string nfcUtf8(const std::wstring& text) {
    if (text.empty()) return {};
#ifdef _WIN32
    std::wstring nfc;
    const crypto::OnExit wipeNfc([&] { wipe(nfc); });
    int need = NormalizeString(NormalizationC, text.c_str(), int(text.size()), nullptr, 0);
    for (int attempt = 0; attempt < 4 && need > 0; ++attempt) {
        nfc.assign(size_t(need), L'\0');
        int got = NormalizeString(NormalizationC, text.c_str(), int(text.size()), &nfc[0], need);
        if (got > 0) { nfc.resize(size_t(got)); break; }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return {};
        need = -got;
        wipe(nfc);  // a partial NFC copy may already hold password text; the next assign may free its buffer
    }
    if (nfc.empty()) return {};
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, nfc.c_str(), int(nfc.size()), nullptr, 0, nullptr, nullptr);
    std::string out;
    if (bytes > 0) {
        out.assign(size_t(bytes), '\0');
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, nfc.c_str(), int(nfc.size()), &out[0], bytes, nullptr, nullptr);
    }
    return out;
#else
    static_assert(sizeof(wchar_t) == 4, "Apple wchar_t is UTF-32");
    for (wchar_t c : text) {
        const uint32_t cp = uint32_t(c);
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return {};
    }
#if defined(__LITTLE_ENDIAN__) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    const CFStringEncoding utf32 = kCFStringEncodingUTF32LE;
#else
    const CFStringEncoding utf32 = kCFStringEncodingUTF32BE;
#endif
    // The CFString keeps its own copy; the input buffer stays the caller's.
    CFStringRef in = CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(text.data()),
                                             CFIndex(text.size() * sizeof(wchar_t)), utf32, false);
    if (!in) return {};
    CFMutableStringRef m = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, in);
    CFRelease(in);
    if (!m) return {};
    const crypto::OnExit releaseM([&] { CFRelease(m); });
    CFStringNormalize(m, kCFStringNormalizationFormC);
    const CFIndex len = CFStringGetLength(m);
    CFIndex bytes = 0;
    CFStringGetBytes(m, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, nullptr, 0, &bytes);
    std::string out;
    if (bytes > 0) {
        out.assign(size_t(bytes), '\0');
        CFIndex got = 0;
        const CFIndex used = CFStringGetBytes(m, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false,
                                              reinterpret_cast<UInt8*>(&out[0]), bytes, &got);
        if (used != len || got != bytes) wipe(out);
    }
    return out;
#endif
}

// UTF-8 to std::wstring (UTF-16 on Windows, UTF-32 elsewhere). A bad byte
// sequence becomes U+FFFD.
inline std::wstring wideFromUtf8(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t b = uint8_t(s[i]);
        uint32_t cp = 0xFFFD;
        size_t len = 1;
        if (b < 0x80) {
            cp = b;
        } else if ((b >> 5) == 0x6 || (b >> 4) == 0xE || (b >> 3) == 0x1E) {
            len = (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xE ? 3 : 4;
            uint32_t v = len == 2 ? (b & 0x1F) : len == 3 ? (b & 0x0F) : (b & 0x07);
            bool good = i + len <= s.size();
            for (size_t k = 1; good && k < len; ++k) {
                const uint8_t c = uint8_t(s[i + k]);
                if ((c >> 6) != 0x2) good = false;
                else v = (v << 6) | (c & 0x3F);
            }
            const uint32_t minimum = len == 2 ? 0x80 : len == 3 ? 0x800 : 0x10000;
            if (good && v >= minimum && v <= 0x10FFFF && !(v >= 0xD800 && v <= 0xDFFF)) cp = v;
            else len = 1;
        }
        i += len;
        if constexpr (sizeof(wchar_t) == 2) {
            if (cp >= 0x10000) {
                cp -= 0x10000;
                out.push_back(wchar_t(0xD800 + (cp >> 10)));
                out.push_back(wchar_t(0xDC00 + (cp & 0x3FF)));
                continue;
            }
        }
        out.push_back(wchar_t(cp));
    }
    return out;
}

}  // namespace jl::text
