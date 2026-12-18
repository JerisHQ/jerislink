#include "clipboard_channel.hpp"
#include "conn_auth.hpp"
#include "../core/session_socket.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

namespace session = jl::session;
using jl::net::Socket;
using jl::net::kInvalidSocket;

ClipboardChannel::ClipboardChannel(std::string localIp, std::string remoteIp, uint16_t port,
                                   std::shared_ptr<TextClipboard> clipboard, LogFn logFn)
    : localIp_(std::move(localIp)),
      remoteIp_(std::move(remoteIp)),
      port_(port),
      clipboard_(std::move(clipboard)),
      logFn_(std::move(logFn)) {}

ClipboardChannel::~ClipboardChannel() {
    stop();
}

void ClipboardChannel::start() {
    if (worker_.joinable()) return;
    stopRequested_ = false;
    worker_ = std::thread([this] { run(); });
}

void ClipboardChannel::stop() {
    stopRequested_ = true;
    if (worker_.joinable()) worker_.join();
}

void ClipboardChannel::log(const std::string& message) const {
    if (logFn_) logFn_(message);
}

// Send and receive timeouts of 500 ms; the connect may take 250 ms.
Socket ClipboardChannel::connectSocket() {
    return session::connectBound(localIp_, remoteIp_, port_, 500, 250);
}

bool ClipboardChannel::sendPacket(Socket s, uint8_t type, const std::string& payload) {
    return session::sendPacket(s, type, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
                               session::kMaxFramePayload);
}

bool ClipboardChannel::recvPacket(Socket s, uint8_t& type, std::string& payload) {
    return session::recvPacket(s, type, payload, kMaxClipboardBytes);
}

void ClipboardChannel::run() {
    Socket s = kInvalidSocket;
    uint64_t lastSequence = clipboard_->changeCount();
    std::string lastSent;
    std::string lastRemoteApplied;
    bool everConnected = false;
    // r5: a background NoChallenge is retried on this channel only (0.5, 1,
    // 2, 4 s); after that the clipboard pauses for the session. Video,
    // audio and control are not touched.
    jl::auth::NoChallengeRetry noChallenge(jl::auth::Channel::Clipboard);
    const auto pauseFor = [this](int ms) {
        for (int left = ms; left > 0 && !stopRequested_; left -= 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(left < 50 ? left : 50));
    };

    while (!stopRequested_) {
        if (s == kInvalidSocket) {
            bool authed = false;
            {
                // One connection at a time may answer a challenge, so
                // background channels never spend tries together.
                const auto slot = jl::auth::connectSlot();
                if (jl::auth::mayConnect()) {
                    const auto connectStart = jl::auth::Clock::now();
                    s = connectSocket();
                    // v0.4.0: AUTH for the clipboard channel before CLIPBOARD_HELLO.
                    if (s != kInvalidSocket) {
                        authed = jl::auth::gate(s, jl::auth::Channel::Clipboard, jl::auth::msSince(connectStart));
                        if (!authed) session::closeBoth(s);
                    }
                }
            }
            if (!authed) {
                const int wait = noChallenge.afterFailure();
                if (wait < 0) {
                    log("clipboard.paused reason=no_challenge");
                    break;
                }
                pauseFor(wait > 0 ? wait : 500);
                continue;
            }
            noChallenge.reset();
            if (!sendPacket(s, kClipboardHello, {})) {
                session::closeBoth(s);
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                continue;
            }
            if (everConnected) ++reconnects_;
            everConnected = true;
            lastSequence = clipboard_->changeCount();
            lastRemoteApplied.clear();
            log("clipboard.connected");
        }

        const jl::net::Wait ready = jl::net::waitReadableMs(s, 100);
        if (ready == jl::net::Wait::Error) {
            log("clipboard.disconnected select_error");
            session::closeBoth(s);
            continue;
        }
        if (ready == jl::net::Wait::Ready) {
            uint8_t type = 0;
            std::string payload;
            if (!recvPacket(s, type, payload)) {
                log("clipboard.disconnected recv_error");
                session::closeBoth(s);
                continue;
            }
            if (type == kClipboardText) {
                const TextClipboard::Write w = clipboard_->writeText(payload);
                if (w == TextClipboard::Write::BadText) {
                    log("clipboard.remote_invalid_utf8");
                } else if (w == TextClipboard::Write::Applied) {
                    lastRemoteApplied = payload;
                    lastSent = payload;
                    lastSequence = clipboard_->changeCount();
                    ++received_;
                    log("clipboard.rx bytes=" + std::to_string(payload.size()));
                } else {
                    log("clipboard.remote_apply_failed");
                }
            }
        }

        const uint64_t sequence = clipboard_->changeCount();
        const bool resend = resendRequested_.exchange(false);
        if (sequence != lastSequence || resend) {
            lastSequence = sequence;
            std::string utf8;
            if (!clipboard_->readText(utf8)) continue;
            if (utf8.size() > kMaxClipboardBytes) {
                ++skippedOversize_;
                log("clipboard.skip_oversize bytes=" + std::to_string(utf8.size()));
                continue;
            }
            if (!resend && utf8 == lastRemoteApplied) {
                lastRemoteApplied.clear();
                lastSent = utf8;
                continue;
            }
            if (!resend && utf8 == lastSent) continue;
            if (!sendPacket(s, kClipboardText, utf8)) {
                log("clipboard.disconnected send_error");
                session::closeBoth(s);
                continue;
            }
            lastSent = utf8;
            ++sent_;
            log(std::string(resend ? "clipboard.tx_resend" : "clipboard.tx") + " bytes=" + std::to_string(utf8.size()));
        }
    }

    session::closeBoth(s);
    log("clipboard.stopped");
}
