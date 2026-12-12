// The viewer window before its first picture (viewer.cpp, waitStatus*):
// instead of a plain black window, it says what is going on. Pure, so the
// tests can check it.
//   - connecting: no control connection yet, for at most
//     kUnreachableAfterMs after the window opened;
//   - unreachable: the start-up could not reach the host, or there is still
//     no control connection after that (the background reconnect keeps
//     trying, so the window says so);
//   - waiting_picture: control is up, no picture has come yet (the video,
//     sent over UDP, is not getting through, or the host has nothing to
//     show yet);
//   - none: a picture has been shown (the status goes for good).
#pragma once

#include <cstdint>

namespace jl::viewer {

enum class WaitStatus { none, connecting, waiting_picture, unreachable };

constexpr double kUnreachableAfterMs = 5000;

inline WaitStatus waitStatusFor(uint64_t presentedFrames, bool controlUp, bool startupFailed, double waitedMs) {
    if (presentedFrames > 0) return WaitStatus::none;
    if (controlUp) return WaitStatus::waiting_picture;
    if (startupFailed || waitedMs >= kUnreachableAfterMs) return WaitStatus::unreachable;
    return WaitStatus::connecting;
}

inline const char* waitStatusName(WaitStatus s) {
    switch (s) {
    case WaitStatus::none: return "none";
    case WaitStatus::connecting: return "connecting";
    case WaitStatus::waiting_picture: return "waiting_picture";
    case WaitStatus::unreachable: return "unreachable";
    }
    return "none";
}

}  // namespace jl::viewer
