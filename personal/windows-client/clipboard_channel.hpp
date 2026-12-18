#pragma once

#include "../core/net_compat.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

// The OS clipboard as ClipboardChannel sees it: plain text, UTF-8. M0 (Mac
// viewer): the channel itself is the same on Windows and macOS; Windows
// implements this with the Win32 clipboard (clipboard_win.hpp), the Mac
// with NSPasteboard (M5). Called from the channel's worker thread only.
class TextClipboard {
public:
    virtual ~TextClipboard() = default;
    // Changes whenever the clipboard's content does (any app, or writeText).
    virtual uint64_t changeCount() = 0;
    // The text on the clipboard. False when there is no text, or it cannot
    // be read or converted to UTF-8; empty text is true with "".
    virtual bool readText(std::string& utf8) = 0;
    enum class Write { Applied, BadText, Failed };
    // Puts text on the clipboard. BadText: not valid UTF-8, nothing written.
    // Failed: the clipboard would not take it.
    virtual Write writeText(const std::string& utf8) = 0;
};

class ClipboardChannel {
public:
    using LogFn = std::function<void(const std::string&)>;

    ClipboardChannel(std::string localIp, std::string remoteIp, uint16_t port, std::shared_ptr<TextClipboard> clipboard,
                     LogFn logFn);
    ~ClipboardChannel();

    ClipboardChannel(const ClipboardChannel&) = delete;
    ClipboardChannel& operator=(const ClipboardChannel&) = delete;

    void start();
    void stop();
    // Send the current clipboard text again, even if it was sent before
    // (the Mac pasteboard was overwritten since). Any thread.
    void resendCurrent() { resendRequested_ = true; }

    uint64_t sent() const { return sent_.load(); }
    uint64_t received() const { return received_.load(); }
    uint64_t reconnects() const { return reconnects_.load(); }
    uint64_t skippedOversize() const { return skippedOversize_.load(); }

private:
    static constexpr uint8_t kClipboardHello = 0x30;
    static constexpr uint8_t kClipboardText = 0x31;
    static constexpr size_t kMaxClipboardBytes = 60 * 1024;

    void run();
    jl::net::Socket connectSocket();
    bool sendPacket(jl::net::Socket s, uint8_t type, const std::string& payload);
    bool recvPacket(jl::net::Socket s, uint8_t& type, std::string& payload);

    void log(const std::string& message) const;

    std::string localIp_;
    std::string remoteIp_;
    uint16_t port_ = 0;
    std::shared_ptr<TextClipboard> clipboard_;
    LogFn logFn_;
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> resendRequested_{false};
    std::thread worker_;
    std::atomic<uint64_t> sent_{0};
    std::atomic<uint64_t> received_{0};
    std::atomic<uint64_t> reconnects_{0};
    std::atomic<uint64_t> skippedOversize_{0};
};
