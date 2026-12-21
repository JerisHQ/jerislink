#pragma once

#include "../core/clipboard_channel.hpp"

#include <cstdint>
#include <string>

// TextClipboard on the Win32 clipboard (CF_UNICODETEXT).
class WinTextClipboard : public TextClipboard {
public:
    uint64_t changeCount() override;
    bool readText(std::string& utf8) override;
    Write writeText(const std::string& utf8) override;
};
