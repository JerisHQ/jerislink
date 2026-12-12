#pragma once
// The viewer's first step for a video datagram from the host's address
// (viewer.cpp onDatagram), here so the tests run it on the real UDP tags
// and receiver (control_reconnect_test.cpp).

#include "udp_tag.hpp"
#include "video_receiver.hpp"

#include <cstdint>
#include <functional>

namespace jl {

// Checks the datagram's UDP tag (udptag::View::open; on Ok the tag is gone
// and n is the length without it). Anything but Ok: dropped, the receiver
// untouched. On Ok the receiver takes the stream generation the datagram
// belongs to (VideoReceiver::setStreamGeneration) for the onPacket that
// follows: the UDP session whose key checked it, as the check returned it,
// never a value read after the check (review of #106 r15). A control
// reconnect that completes in between binds the new connection to a newer
// session (ControlChannel), so the frame is never told on it.
// afterCheck: tests only, runs between the check and the generation.
inline udptag::Verdict checkVideoDatagram(udptag::View& tag, VideoReceiver& receiver, uint8_t* p, int& n,
                                          const std::function<void()>& afterCheck = {}) {
    uint64_t session = 0;
    const udptag::Verdict v = tag.open(p, n, &session);
    if (v != udptag::Verdict::Ok) return v;
    if (afterCheck) afterCheck();
    // Red run only, undone in the next commit: the generation read after the check.
    receiver.setStreamGeneration(udptag::generation());
    return v;
}

}  // namespace jl
