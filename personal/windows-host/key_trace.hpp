// JerisLink Windows host: a short trace of the keys this host sends, for a
// typing self-test with public test text on the sign-in or lock screen.
//
// PR #106 hand test (r13): public text typed on the lock screen came out
// right except one key, Shift+'=' ('+'), which showed as '-', every time.
// The stats line says how many keys went in, not which or in what order, so
// it cannot tell whether that key left this host as Shift+'=' or as
// something else. This trace can.
//
// It is off unless an administrator arms it (input_win.hpp, setKeyTrace;
// host_main.cpp takes the arm from the host's own registry key and deletes
// it there, so one arm is one trace), and it ends by itself after kMaxKeys
// keys or kMaxMs, whichever comes first. A letter, digit, space or any other
// key is written as its class only, never its VK or scan code. Punctuation
// keys and modifiers carry VK, scan code and flags: those are what tell
// Shift+'=' from '-'. A typed word never shows in it; the hand-test runbook
// still checks the trace is off before anything secret is typed.
#pragma once

#include "host_protocol.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

namespace jlh {

enum class KeyClass : char {
    letter = 'L',
    digit = 'D',
    space = 'S',
    punct = 'P',     // the OEM punctuation keys, the numpad operators
    modifier = 'M',  // Shift, Ctrl, Alt, Win, Caps Lock
    other = 'X',     // Enter, Tab, arrows, F keys, ...
};

inline KeyClass keyClass(uint16_t v) {
    if (v >= 'A' && v <= 'Z') return KeyClass::letter;
    if ((v >= '0' && v <= '9') || (v >= vk::Numpad0 && v <= vk::Numpad9)) return KeyClass::digit;
    switch (v) {
    case vk::Space: return KeyClass::space;
    case vk::Oem1: case vk::OemPlus: case vk::OemComma: case vk::OemMinus: case vk::OemPeriod:
    case vk::Oem2: case vk::Oem3: case vk::Oem4: case vk::Oem5: case vk::Oem6: case vk::Oem7:
    case vk::Multiply: case vk::Add: case vk::Subtract: case vk::Decimal: case vk::Divide:
        return KeyClass::punct;
    case vk::LShift: case vk::RShift: case vk::LControl: case vk::RControl: case vk::LMenu: case vk::RMenu:
    case vk::LWin: case vk::RWin: case vk::Capital:
        return KeyClass::modifier;
    default:
        return KeyClass::other;
    }
}

// Whether a trace line may carry the key itself (VK, scan code, flags).
inline bool keyTraceShowsKey(KeyClass c) { return c == KeyClass::punct || c == KeyClass::modifier; }

class KeyTrace {
public:
    static constexpr uint32_t kMaxKeys = 64;
    static constexpr uint64_t kMaxMs = 90000;
    static constexpr uint64_t kAskGapMs = 1000;

    // Whether a thread whose clock read is nowMs may ask for an arm now: at
    // most once every kAskGapMs. Two threads ask (a key going out, the
    // stats line), each with a clock read taken before it got here, so a
    // read older than the last ask can come in after it: that one never
    // asks, whatever the gap would say in unsigned arithmetic.
    static bool askDue(std::atomic<uint64_t>& lastAsk, uint64_t nowMs) {
        uint64_t last = lastAsk.load();
        if (last && (nowMs <= last || nowMs - last < kAskGapMs)) return false;
        return lastAsk.compare_exchange_strong(last, nowMs);
    }

    // One key event this host sent, or tried to: the VK, the scan code and
    // flags it went with, whether Left or Right Shift was down on the input
    // desktop right before it (GetAsyncKeyState), the layout of the window
    // that got it, and whether Windows took it (false: the desktop gate or
    // SendInput refused it; scan and layout are then 0).
    struct Event {
        uint16_t vk = 0;
        uint16_t scan = 0;
        uint32_t flags = 0;
        bool down = false;
        bool lshift = false;
        bool rshift = false;
        uint64_t hkl = 0;
        bool sent = false;
    };

    // Arms the trace at nowMs (again, when it already ran): the line to log.
    std::string arm(uint64_t nowMs) {
        std::lock_guard<std::mutex> g(m_);
        on_ = true;
        armedAt_ = nowMs;
        n_ = 0;
        char line[96];
        std::snprintf(line, sizeof(line), "key_trace.armed max_keys=%u max_ms=%llu", unsigned(kMaxKeys),
                      (unsigned long long)kMaxMs);
        return line;
    }

    // The line for one key event at nowMs; "" when the trace is off.
    std::string record(const Event& e, uint64_t nowMs) {
        std::lock_guard<std::mutex> g(m_);
        if (!liveLocked(nowMs)) return {};
        ++n_;
        const KeyClass c = keyClass(e.vk);
        char key[64] = "";
        if (keyTraceShowsKey(c))
            std::snprintf(key, sizeof(key), " vk=0x%02x scan=0x%02x flags=0x%x", unsigned(e.vk), unsigned(e.scan),
                          unsigned(e.flags));
        char line[192];
        std::snprintf(line, sizeof(line), "key_trace n=%u ms=%llu %s cls=%c%s shift=%s hkl=0x%llx sent=%d",
                      unsigned(n_), (unsigned long long)sinceArmLocked(nowMs), e.down ? "down" : "up", char(c), key,
                      e.lshift ? (e.rshift ? "LR" : "L") : (e.rshift ? "R" : "-"), (unsigned long long)e.hkl,
                      e.sent ? 1 : 0);
        return line;
    }

    // Turns a used-up or timed-out trace off: the line saying so, once; ""
    // while it is still on or was off already.
    std::string expire(uint64_t nowMs) {
        std::lock_guard<std::mutex> g(m_);
        if (!on_ || liveLocked(nowMs)) return {};
        on_ = false;
        char line[80];
        std::snprintf(line, sizeof(line), "key_trace.off reason=%s n=%u", n_ >= kMaxKeys ? "keys" : "time",
                      unsigned(n_));
        return line;
    }

    // Whether a key at nowMs goes in the trace.
    bool live(uint64_t nowMs) {
        std::lock_guard<std::mutex> g(m_);
        return liveLocked(nowMs);
    }
    // For the stats line: "on" while keys still go in the trace, else "off".
    const char* state(uint64_t nowMs) { return live(nowMs) ? "on" : "off"; }

private:
    // The clock is read outside the lock, on more than one thread, so a time
    // read just before another thread armed can come in after the arm. It
    // counts as the arm's own time (0 ms), not as nearly 2^64 ms later, which
    // would end a trace that just started.
    uint64_t sinceArmLocked(uint64_t nowMs) const { return nowMs < armedAt_ ? 0 : nowMs - armedAt_; }
    bool liveLocked(uint64_t nowMs) const { return on_ && n_ < kMaxKeys && sinceArmLocked(nowMs) < kMaxMs; }

    std::mutex m_;
    bool on_ = false;
    uint64_t armedAt_ = 0;
    uint32_t n_ = 0;
};

}  // namespace jlh
