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
// follows: liveGeneration(), the control connection live now (#106 r13).
// afterCheck: tests only, runs between the check and the generation.
inline udptag::Verdict checkVideoDatagram(udptag::View& tag, VideoReceiver& receiver, uint8_t* p, int& n,
                                          const std::function<uint64_t()>& liveGeneration,
                                          const std::function<void()>& afterCheck = {}) {
    const udptag::Verdict v = tag.open(p, n);
    if (v != udptag::Verdict::Ok) return v;
    if (afterCheck) afterCheck();
    receiver.setStreamGeneration(liveGeneration ? liveGeneration() : 0);
    return v;
}

}  // namespace jl
