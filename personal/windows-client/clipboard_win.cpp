// The Win32 clipboard behind ClipboardChannel (M0: the channel itself is
// shared with the Mac viewer). Moved from clipboard_channel.cpp unchanged:
// CF_UNICODETEXT, five tries 10 ms apart to open the clipboard, strict
// UTF-16 <-> UTF-8 conversion.

#include "clipboard_win.hpp"

#include <windows.h>
#include <cstring>

namespace {

bool wideToUtf8(const std::wstring& text, std::string& utf8) {
    utf8.clear();
    if (text.empty()) return true;
    const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    utf8.resize(static_cast<size_t>(needed));
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), utf8.data(), needed, nullptr, nullptr) == needed;
}

bool utf8ToWide(const std::string& utf8, std::wstring& text) {
    text.clear();
    if (utf8.empty()) return true;
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return false;
    text.resize(static_cast<size_t>(needed));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), text.data(), needed) == needed;
}

bool readClipboardText(std::wstring& text) {
    text.clear();
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(nullptr)) {
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (!h) {
                CloseClipboard();
                return false;
            }
            const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
            if (!p) {
                CloseClipboard();
                return false;
            }
            text.assign(p);
            GlobalUnlock(h);
            CloseClipboard();
            return true;
        }
        Sleep(10);
    }
    return false;
}

bool writeClipboardText(const std::wstring& text) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(nullptr)) {
            if (!EmptyClipboard()) {
                CloseClipboard();
                return false;
            }
            const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (!h) {
                CloseClipboard();
                return false;
            }
            void* p = GlobalLock(h);
            if (!p) {
                GlobalFree(h);
                CloseClipboard();
                return false;
            }
            std::memcpy(p, text.c_str(), bytes);
            GlobalUnlock(h);
            if (!SetClipboardData(CF_UNICODETEXT, h)) {
                GlobalFree(h);
                CloseClipboard();
                return false;
            }
            CloseClipboard();
            return true;
        }
        Sleep(10);
    }
    return false;
}

}  // namespace

uint64_t WinTextClipboard::changeCount() {
    return GetClipboardSequenceNumber();
}

bool WinTextClipboard::readText(std::string& utf8) {
    std::wstring wide;
    return readClipboardText(wide) && wideToUtf8(wide, utf8);
}

TextClipboard::Write WinTextClipboard::writeText(const std::string& utf8) {
    std::wstring wide;
    if (!utf8ToWide(utf8, wide)) return Write::BadText;
    return writeClipboardText(wide) ? Write::Applied : Write::Failed;
}
