// JerisLink Windows host: the INPUT a key starts as, and what kind of press
// a batch of INPUTs is, for the desktop gate's log (host_service.hpp,
// SecureInputLog). In a header so host_test.cpp checks the same code
// input_win.cpp runs.
#pragma once

#include "host_protocol.hpp"
#include "host_service.hpp"

#include <windows.h>

namespace jlh {

// A key event with its VK and its up flag in from the start (keyInject with
// no scan code yet). What reads the INPUT before it goes out, sentInputKind
// below, then sees an up as an up. sendKeyVk's prepare step fills in the
// scan code of the receiving window's layout right before SendInput, and
// writes the VK and flags again (host_protocol.hpp, TypedKeys::plan: the
// same keyInject, or on the secure desktop a character with no VK).
// Review of e7647b3 (item 1): the INPUT used to start empty (flags 0), so
// every key up went down as a press and a release logged
// "desktop.input sent=key".
inline INPUT keyInput(uint16_t v, bool down) {
    const KeyInject k = keyInject(v, down, 0);
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = k.vk;
    in.ki.wScan = k.scan;
    in.ki.dwFlags = k.flags;
    return in;
}

// A mouse button down makes the batch a button press, else a key down makes
// it a key press, else (moves, wheel turns, releases) it is neither.
inline service::SentInput sentInputKind(const INPUT* in, UINT n) {
    service::SentInput kind = service::SentInput::other;
    for (UINT i = 0; i < n; ++i) {
        if (in[i].type == INPUT_MOUSE &&
            (in[i].mi.dwFlags & (MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_RIGHTDOWN | MOUSEEVENTF_MIDDLEDOWN)))
            kind = service::SentInput::button;
        else if (in[i].type == INPUT_KEYBOARD && !(in[i].ki.dwFlags & KEYEVENTF_KEYUP) &&
                 kind == service::SentInput::other)
            kind = service::SentInput::key;
    }
    return kind;
}

}  // namespace jlh
