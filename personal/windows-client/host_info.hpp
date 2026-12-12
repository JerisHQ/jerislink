#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// MRC1 0x06 HOST_INFO (design D10, Windows host H2): what kind of host this
// is. Pure, so the host's unit test decodes what the host encodes
// (windows-host/host_protocol.hpp hostInfoPayload).
//
// A Windows host sends it right behind a 0x41 VIDEO_CONFIG ACK, only when
// the VIDEO_CONFIG said this viewer reads it (caps kViewerCapHostInfo), and
// says so in the ACK (an 11th byte, kAckExtHostInfo): the viewer reads it
// there and then (control_channel.hpp exchangeVideoConfig). The macOS host
// never sends it: no HOST_INFO means a Mac, and everything stays as it was.
//   [0] format (1 so far)   [1] platform (1 macOS, 2 Windows)
//   [2..5] capability bits, big-endian   [6] monitors   [7] version length n
//   [8..8+n) version, ASCII
// Later formats append fields; this reads the ones it knows.
namespace jl::hostinfo {

inline constexpr uint8_t kType = 0x06;
inline constexpr size_t kHeaderBytes = 8;   // MRC1 header
inline constexpr size_t kMinPayload = 8;
inline constexpr size_t kMaxPayload = 512;  // larger is not HOST_INFO: left alone
inline constexpr size_t kMaxFrameBytes = kHeaderBytes + kMaxPayload;

inline constexpr uint8_t kPlatformMac = 1, kPlatformWindows = 2;
inline constexpr uint32_t kCapKeyboard = 0x01, kCapPointer = 0x02, kCapCursorShape = 0x04, kCapTaskManager = 0x08;
// The host takes MRC1 0x27 POINTER_SYNC in front of a button frame:
// [nx BE16, ny BE16, MRM1 seq BE32, MRM1 UDP source port BE16].
inline constexpr uint32_t kCapPointerSync = 0x20;
inline constexpr uint16_t kPointerSyncBytes = 10;
// VIDEO_CONFIG caps bit: "this viewer reads HOST_INFO". ACK payload [10]
// bit kAckExtHostInfo: one HOST_INFO frame follows the ACK.
inline constexpr uint8_t kViewerCapHostInfo = 0x08;
inline constexpr uint8_t kAckExtHostInfo = 0x01;
// 2026-11-30: VIDEO_CONFIG caps bit "this viewer reads MR02 capture times"
// (flag 0x08 on the video packets, video_receiver.hpp). A Windows host
// with the feature stamps the video of the session that asked; the macOS
// host and older Windows hosts ignore the bit and send plain MR02.
inline constexpr uint8_t kViewerCapCaptureTime = 0x10;
// H7b (review of #106 r1, item 2): VIDEO_CONFIG caps bit "this viewer
// sends MRC1 0x28 FRAME_SHOWN", and the HOST_INFO cap of a Windows host
// that reads it. The viewer sends FRAME_SHOWN [frame id BE64], the MR02
// frame id of the newest frame it has put on screen, on its control
// connection (the one its keys and clicks go on), only to a host with
// kCapFrameShown (frameShownFor). Such a host lets input onto a desktop
// it has just switched to (a UAC prompt, the sign-in screen) only once
// the viewer has shown a frame of it.
inline constexpr uint8_t kViewerCapFrameShown = 0x20;
inline constexpr uint32_t kCapFrameShown = 0x40;
inline constexpr uint8_t kFrameShownType = 0x28;
inline constexpr uint16_t kFrameShownBytes = 8;

inline std::vector<uint8_t> frameShownPayload(uint64_t frameId) {
    std::vector<uint8_t> p(kFrameShownBytes);
    for (size_t i = 0; i < kFrameShownBytes; ++i) p[i] = uint8_t(frameId >> (8 * (kFrameShownBytes - 1 - i)));
    return p;
}

// The decoders stamp frame `frameId` (from 1) with the sample time
// (frameId - 1) * 10^7 / fps, in 100 ns units, rounded down
// (hardware_video_pipeline.cpp, viewer.cpp MfCpuDecoder::submit); the MF
// H.264 decoder hands the picture back with the same time. This gives the
// frame id back from it (0: none), for FRAME_SHOWN.
inline int64_t frameSampleTime(uint64_t frameId, uint32_t fps) {
    if (frameId == 0 || fps == 0) return 0;
    return int64_t((frameId - 1) * 10000000ULL / fps);
}
inline uint64_t frameIdFromSampleTime(int64_t sampleTime, uint32_t fps) {
    if (sampleTime < 0 || fps == 0 || fps > 10000000) return 0;
    return (uint64_t(sampleTime) * fps + 10000000ULL - 1) / 10000000ULL + 1;
}

struct Info {
    uint8_t format = 0;
    uint8_t platform = 0;
    uint32_t caps = 0;
    uint8_t monitors = 0;
    std::string version;  // printable ASCII; anything else became '?'
    bool windows() const { return platform == kPlatformWindows; }
};

inline std::optional<Info> decode(const uint8_t* p, size_t n) {
    if (n < kMinPayload || n > kMaxPayload || p[0] < 1) return std::nullopt;
    const size_t vlen = p[7];
    if (kMinPayload + vlen > n) return std::nullopt;
    Info i;
    i.format = p[0];
    i.platform = p[1];
    i.caps = (uint32_t(p[2]) << 24) | (uint32_t(p[3]) << 16) | (uint32_t(p[4]) << 8) | p[5];
    i.monitors = p[6];
    for (size_t k = 0; k < vlen; ++k) {
        const uint8_t c = p[kMinPayload + k];
        i.version.push_back(c >= 0x20 && c < 0x7F ? char(c) : '?');
    }
    return i;
}

// Buttons carry POINTER_SYNC only to a Windows host that said it takes it.
inline bool pointerSyncFor(const std::optional<Info>& i) {
    return i && i->windows() && (i->caps & kCapPointerSync) != 0;
}

// H2 r9 (Pepper's review of 0d74abe, item 1): a Windows host gets the
// liveness pings (control_channel.hpp livenessTick): the existing MRC1 ping,
// no cap bit. One that does not time out only answers them. A macOS host
// gets none, so its control connection carries what it did before.
inline bool livenessFor(const std::optional<Info>& i) { return i && i->windows(); }

// H7b: FRAME_SHOWN goes only to a Windows host that said it reads it.
inline bool frameShownFor(const std::optional<Info>& i) {
    return i && i->windows() && (i->caps & kCapFrameShown) != 0;
}

// Hand test of #106 at b3e19f5: a viewer that connects again on its own
// (its control connection dropped; a new AUTH on the reconnect worker)
// starts a new session generation on the host, and a Windows host reads
// FRAME_SHOWN only in a generation whose VIDEO_CONFIG said caps 0x20.
// Without one it keeps H7a's rule (no input while the sign-in screen is
// up), so the keys of a viewer that came back to a locked host were all
// refused. The reconnect worker therefore sends VIDEO_CONFIG again on each
// new control session: always for a read-only view (PR-C r5), for an
// interactive view until an ACK says what the host is (H2), and for one
// whose host reads FRAME_SHOWN. An interactive view of a macOS host, or
// of a Windows host without the cap, sends none, as before.
inline bool renegotiateOnReconnect(bool controlEnabled, bool hostPlatformKnown, bool hostReadsFrameShown) {
    return !controlEnabled || !hostPlatformKnown || hostReadsFrameShown;
}

// Which frame on screen the viewer tells the host in FRAME_SHOWN
// (control_channel.hpp frameShownTick): any on a new control connection,
// then one whose id differs from the one last told. Frame ids count up
// within one host process; an id that went down means the host started
// again (its frames count from 1) while the viewer stayed, and the id told
// before was the old process's, one the new host never sent and does not
// take as proof. Telling only newer ids would then keep quiet until the
// new ids passed the old one, minutes on a still lock screen, and the host
// would refuse all input meanwhile. 0: nothing on screen yet.
//
// Review of #106 r13 (item 1) and r15: and only a frame of the live
// connection's UDP session. shownGen is the session of the frame on screen
// (present_confirm.hpp StreamFrame: the one its first datagram was checked
// against), liveGen the session the live connection is bound to
// (ControlChannel; 0: none, nothing is told), toldGen the one the last
// FRAME_SHOWN went out for. A frame of an older session may be the old
// host process's, and its id may equal one the new process sent (both
// count from 1), so the host could take it as proof while the viewer still
// shows the old picture. Such a frame is never told; the first frame of
// the new session on screen is (the host sends one at least every
// second).
inline bool frameShownDue(uint64_t shownFid, uint64_t shownGen, uint64_t liveGen, uint64_t toldFid,
                          uint64_t toldGen) {
    if (shownFid == 0 || liveGen == 0 || shownGen != liveGen) return false;
    return toldGen != liveGen || shownFid != toldFid;
}

// The first n bytes waiting on the socket could be a HOST_INFO frame: the
// header so far matches MRC1 v1 type 0x06 and, once the length is there, it
// is one HOST_INFO can have.
inline bool isFramePrefix(const uint8_t* b, size_t n) {
    static const uint8_t want[6] = {'M', 'R', 'C', '1', 1, kType};
    if (n == 0) return false;
    for (size_t i = 0; i < n && i < 6; ++i)
        if (b[i] != want[i]) return false;
    if (n < kHeaderBytes) return true;
    const size_t len = (size_t(b[6]) << 8) | b[7];
    return len >= kMinPayload && len <= kMaxPayload;
}

// Bytes of the whole frame when all of it is in b[0..n); 0 otherwise.
inline size_t completeFrameBytes(const uint8_t* b, size_t n) {
    if (n < kHeaderBytes || !isFramePrefix(b, n)) return 0;
    const size_t total = kHeaderBytes + ((size_t(b[6]) << 8) | b[7]);
    return n >= total ? total : 0;
}

}  // namespace jl::hostinfo
