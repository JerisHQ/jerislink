// JerisLink Windows host, H1 to H6 tests.
//
// Wire formats against the viewer's own parsers (video_receiver.hpp,
// h264_nal_summary.hpp, host_info.hpp, H4: audio_jitter.hpp) and key codes
// (keymap.hpp), colour conversion values, H4: captured sound through the
// Opus pipeline into the viewer's jitter buffer, which decodes it, and on
// Windows a loopback: synthetic frames -> the real MF software encoder ->
// MR02 -> jl::VideoReceiver -> an IDR access unit with SPS of the right
// size. 2026-11-29: the capture pipeline's one-frame hand-off (LatestSlot),
// its takeover rule (SessionFeed) and the percentile its stats use; DDA's
// output choice (--capture-output), the DXGI error names, the wait before
// capture opens again, and the repeat of a still desktop for a new session.
// H6: the NACK cache, retransmit budget, ABR (the shared golden trace) and
// test link (host_netq.hpp), and a simulated link between the host sender
// and the viewer's own receiver: NACK repair and ABR down and up.
// H7a: the service's restart policy, the options it refuses, command-line
// quoting (against CommandLineToArgvW on Windows) and who may change the
// exe and the folders above it.
// Nothing here injects input, captures the screen or opens a sound device.

#include "color_convert.hpp"
#include "host_protocol.hpp"
#include "control_read.hpp"  // r10; its Winsock headers before any windows.h
#include "frame_slot.hpp"     // 2026-11-29: the capture pipeline's one-frame hand-off
#include "capture_output.hpp" // 2026-11-29: --capture-output and its pin, DXGI error names, reopen backoff
#include "host_netq.hpp"      // H6: NACK cache, retransmit budget, ABR, test link
#include "host_auth.hpp"      // H6: kTagBytes, the tag each MR02 datagram carries
#include "host_service.hpp"   // H7a: the service's restart policy, option refusal, quoting, exe path trust

#include "../windows-client/h264_nal_summary.hpp"
#include "../windows-client/host_info.hpp"
#include "../windows-client/keymap.hpp"
#include "../windows-client/video_receiver.hpp"
// H4
#include "audio_core.hpp"
#include "../windows-client/audio_jitter.hpp"

#ifdef _WIN32
#include "encoder_mf.hpp"
#include <windows.h>
#include <mfapi.h>
#include <objbase.h>
#include <shellapi.h>  // H7a: CommandLineToArgvW
#include "input_kind_win.hpp"  // review of e7647b3: a key's INPUT and the kind the gate logs
#include "service_autostart_win.hpp"  // H8: the service's start type (開機自動啟動)
#endif
#include "keep_display.hpp"  // H7b: --keep-display

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

static int gFailures = 0;
#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            ++gFailures;                                                   \
        }                                                                  \
    } while (0)

struct Collected {
    std::vector<std::vector<uint8_t>> frames;
    std::vector<uint64_t> ids;
    std::vector<bool> keys;
    std::vector<uint64_t> captureUs;  // hooks.captureTime, per submitted frame
    int keyframeRequests = 0;
};

static jl::VideoReceiver makeReceiver(Collected& c) {
    jl::ReceiverHooks h;
    h.submit = [&c](uint64_t fid, const std::vector<uint8_t>& f, bool, bool key) {
        c.ids.push_back(fid);
        c.frames.push_back(f);
        c.keys.push_back(key);
    };
    h.captureTime = [&c](uint64_t, uint64_t us) { c.captureUs.push_back(us); };
    h.resetForNewStream = [] {};
    h.requestKeyframe = [&c] { ++c.keyframeRequests; };
    h.sendNack = [](uint64_t, const std::vector<jl::NackRange>&) {};
    h.log = [](const std::string&) {};
    return jl::VideoReceiver(jl::ReceiverConfig{}, h);
}

static void testPacketizeRoundTrip() {
    std::vector<uint8_t> au(5000);
    for (size_t i = 0; i < au.size(); ++i) au[i] = uint8_t(i * 7 + 3);
    const auto packets = jlh::packetizeMr02(42, au.data(), au.size(), true, 1200);
    CHECK(packets.size() == 5);  // 1180-byte payloads
    for (size_t i = 0; i < packets.size(); ++i) {
        CHECK(packets[i].size() <= 1200);
        CHECK((packets[i][5] & 0x01) == 0x01);
        CHECK(((packets[i][5] & 0x02) != 0) == (i + 1 == packets.size()));
    }
    // The viewer's receiver puts it back together, in order or not.
    Collected c;
    auto rx = makeReceiver(c);
    rx.start();
    for (size_t i = packets.size(); i-- > 0;) rx.onPacket(packets[i].data(), packets[i].size(), 1.0, 0);
    CHECK(rx.stats().bad == 0);
    CHECK(c.frames.size() == 1);
    if (!c.frames.empty()) {
        CHECK(c.frames[0] == au);
        CHECK(c.ids[0] == 42);
        CHECK(c.keys[0]);
    }
    CHECK(jlh::packetizeMr02(1, au.data(), 0, false).empty());
    const auto one = jlh::packetizeMr02(7, au.data(), 10, false);
    CHECK(one.size() == 1 && one[0].size() == 30 && one[0][5] == 0x02);
}

static void testPacer() {
    jlh::Pacer p(25);  // 4 x 25 = 100 Mbit/s = 12.5 bytes/us
    CHECK(p.mbps() > 99.9 && p.mbps() < 100.1);
    int64_t t = 1000;
    size_t sent = 0;
    while (p.waitUs(t, 1200) == 0) { p.spend(t, 1200); sent += 1200; }
    CHECK(sent >= 32 * 1024 - 1200 && sent <= 32 * 1024);  // the burst
    const int64_t w = p.waitUs(t, 1200);
    CHECK(w > 0 && w <= 100);
    jlh::Pacer lo(4), hi(200);
    CHECK(lo.mbps() > 39.9 && lo.mbps() < 40.1);    // floor 40
    CHECK(hi.mbps() > 399.9 && hi.mbps() < 400.1);  // cap 400
}

static void testControlFrames() {
    const auto f = jlh::mrc1Frame(0x02, std::vector<uint8_t>{1, 2, 3, 4});
    CHECK(f.size() == 12 && f[0] == 'M' && f[3] == '1' && f[4] == 1 && f[5] == 0x02 && f[6] == 0 && f[7] == 4);
    auto h = jlh::parseMrc1Header(f.data());
    CHECK(h && h->type == 0x02 && h->length == 4);
    uint8_t bad[8] = {'M', 'R', 'C', '2', 1, 1, 0, 0};
    CHECK(!jlh::parseMrc1Header(bad));

    // PING is answered only at the viewer's 4-byte size.
    CHECK(jlh::isValidPing(jlh::Mrc1Header{0x01, 4}));
    CHECK(!jlh::isValidPing(jlh::Mrc1Header{0x01, 0}));
    CHECK(!jlh::isValidPing(jlh::Mrc1Header{0x01, 5}));
    CHECK(!jlh::isValidPing(jlh::Mrc1Header{0x01, 0xFFFF}));
    CHECK(!jlh::isValidPing(jlh::Mrc1Header{0x02, 4}));
}

static void testConnectionSlots() {
    using Taken = jlh::ConnectionSlots::Taken;
    constexpr uint32_t A = 0x0100007F, B = 0x0200007F, C = 0x0300007F;  // 127.0.0.1/2/3, network order
    // H3 r2 (Pepper's review r1, item 1): one address holds at most
    // kMaxHandshakesPerSource handshakes; the rest of the handshake places
    // stay for other addresses.
    jlh::ConnectionSlots slots;
    int taken = 0;
    for (int i = 0; i < 20; ++i) taken += slots.tryAcquire(A) == Taken::Ok ? 1 : 0;
    CHECK(taken == jlh::kMaxHandshakesPerSource && slots.handshakesFrom(A) == jlh::kMaxHandshakesPerSource);
    CHECK(slots.tryAcquire(A) == Taken::SourceFull);
    for (int i = 0; i < jlh::kMaxHandshakesPerSource; ++i) CHECK(slots.tryAcquire(B) == Taken::Ok);
    CHECK(slots.handshakes() == jlh::kMaxHandshakes);
    CHECK(slots.tryAcquire(C) == Taken::HandshakesFull);
    // A handshake that matched gives its handshake place back, not its
    // connection place.
    for (int i = 0; i < jlh::kMaxHandshakesPerSource; ++i) slots.authenticated(B);
    CHECK(slots.handshakesFrom(B) == 0 && slots.handshakes() == jlh::kMaxHandshakesPerSource);
    CHECK(slots.inUse() == jlh::kMaxHandshakes);
    CHECK(slots.tryAcquire(C) == Taken::Ok);
    // Connection places cap everything.
    for (int i = 0; i < jlh::kMaxControlConnections; ++i)
        if (slots.tryAcquire(B) == Taken::Ok) slots.authenticated(B);
    CHECK(slots.inUse() == jlh::kMaxControlConnections);
    CHECK(slots.tryAcquire(0x0400007F) == Taken::Full);
    // Released: A's four still in the handshake, C's one, the rest past it.
    for (int i = 0; i < jlh::kMaxHandshakesPerSource; ++i) slots.release(A, true);
    slots.release(C, true);
    while (slots.inUse() > 0) slots.release(B, false);
    CHECK(slots.handshakes() == 0 && slots.handshakesFrom(A) == 0 && slots.handshakesFrom(C) == 0);
    CHECK(slots.tryAcquire(A) == Taken::Ok);
    slots.release(A, true);
    CHECK(slots.inUse() == 0 && slots.handshakes() == 0);
}

static void testVideoConfig() {
    // auto codec, viewer h264+hevc, default bitrate
    const uint8_t autoReq[6] = {1, 0, 0x03, 0, 0, 0};
    auto d = jlh::decideVideoConfig(autoReq, 6, 25, 1920, 1080);
    CHECK(d.accepted && d.ack.size() == 10);
    CHECK(d.ack[0] == 1 && d.ack[1] == 0 && d.ack[2] == 1);  // status ok, h264
    CHECK(d.ack[3] == 0x08);                                 // size only: no HEVC/NACK/ABR/audio
    CHECK(d.ack[4] == 0 && d.ack[5] == 25 && !d.bitrateChanged);
    CHECK(d.ack[6] == (1920 >> 8) && d.ack[7] == (1920 & 0xff) && d.ack[8] == (1080 >> 8) && d.ack[9] == (1080 & 0xff));
    // HEVC asked: H.264 with the fallback flag
    const uint8_t hevc[6] = {1, 2, 0x03, 0, 0, 40};
    d = jlh::decideVideoConfig(hevc, 6, 25, 0, 0);
    CHECK(d.accepted && d.ack[2] == 1 && (d.ack[3] & 0x04) && (d.ack[3] & 0x01) && !(d.ack[3] & 0x08));
    CHECK(d.bitrateMbps == 40 && d.bitrateChanged && d.ack[5] == 40);
    // refusals: no h264 decoder, bad codec, bitrate out of range, wrong shape
    const uint8_t noH264[6] = {1, 0, 0x02, 0, 0, 0};
    const uint8_t badCodec[6] = {1, 3, 0x01, 0, 0, 0};
    const uint8_t badRate[6] = {1, 1, 0x01, 0, 0, 101};
    const uint8_t badVer[6] = {2, 1, 0x01, 0, 0, 0};
    for (const uint8_t* p : {noH264, badCodec, badRate, badVer}) {
        d = jlh::decideVideoConfig(p, 6, 25, 1920, 1080);
        CHECK(!d.accepted && d.ack.size() == 10 && d.ack[1] == 1 && d.bitrateMbps == 25);
    }
    d = jlh::decideVideoConfig(autoReq, 5, 25, 1920, 1080);
    CHECK(!d.accepted);
    // H4: with audio on, an accepted ACK says so (0x80, which the viewer
    // reads as hostSupportsAudio); a refusal never does, and --no-audio
    // (audio false) leaves it as before.
    d = jlh::decideVideoConfig(autoReq, 6, 25, 1920, 1080, true);
    CHECK(d.accepted && d.ack[3] == (0x08 | 0x80));
    d = jlh::decideVideoConfig(hevc, 6, 25, 0, 0, true);
    CHECK(d.accepted && d.ack[3] == (0x04 | 0x01 | 0x80));
    for (const uint8_t* p : {noH264, badCodec, badRate, badVer}) {
        d = jlh::decideVideoConfig(p, 6, 25, 1920, 1080, true);
        CHECK(!d.accepted && !(d.ack[3] & 0x80));
    }
    d = jlh::decideVideoConfig(autoReq, 6, 25, 1920, 1080, false);
    CHECK(d.accepted && d.ack[3] == 0x08);
}

static void testMrm1() {
    const uint8_t kf[10] = {'M', 'R', 'M', '1', 1, 0x40, 0, 0, 1, 2};
    auto m = jlh::parseMrm1(kf, 10);
    CHECK(m && m->type == 0x40 && m->seq == 0x102);
    CHECK(!jlh::parseMrm1(kf, 9));
    uint8_t ping[18] = {'M', 'R', 'M', '1', 1, 0x43, 0, 0, 0, 9, 1, 2, 3, 4, 5, 6, 7, 8};
    m = jlh::parseMrm1(ping, 18);
    CHECK(m && m->type == 0x43);
    CHECK(!jlh::parseMrm1(ping, 17));
    // Types the host does not handle never reach host state, whatever their
    // size; nor do H6's 0x41 and 0x42 with an empty body (no range, window
    // 0: testNetqWire).
    for (uint8_t type : {uint8_t(0x41), uint8_t(0x42), uint8_t(0x44), uint8_t(0x99)}) {
        uint8_t other[32] = {'M', 'R', 'M', '1', 1, type, 0, 0, 0, 1};
        for (size_t n : {size_t(10), size_t(18), size_t(32)}) CHECK(!jlh::parseMrm1(other, n));
    }
    uint8_t kfLong[11] = {'M', 'R', 'M', '1', 1, 0x40, 0, 0, 1, 2, 0};
    CHECK(!jlh::parseMrm1(kfLong, 11));
    // H2: 0x24 pointer, exactly 14 bytes (seq, then nx, ny big-endian).
    const uint8_t ptr[14] = {'M', 'R', 'M', '1', 1, 0x24, 0x80, 0, 0, 5, 0x12, 0x34, 0xFF, 0xFF};
    m = jlh::parseMrm1(ptr, 14);
    CHECK(m && m->type == 0x24 && m->seq == 0x80000005u && m->nx == 0x1234 && m->ny == 0xFFFF);
    for (size_t n : {size_t(10), size_t(13), size_t(18)}) {
        uint8_t other[18] = {'M', 'R', 'M', '1', 1, 0x24, 0, 0, 0, 1};
        CHECK(!jlh::parseMrm1(other, n));
    }
    // H4: 0x45 audio request, exactly 13 bytes: flags, then the viewer's
    // audio port big-endian (the Mac parseAudioRequest). Asking for audio
    // to port 0 is malformed; flags 0 (stop) carries port 0.
    const uint8_t aud[13] = {'M', 'R', 'M', '1', 1, 0x45, 0, 0, 0, 7, 0x03, 0x9C, 0x41};
    m = jlh::parseMrm1(aud, 13);
    CHECK(m && m->type == 0x45 && m->seq == 7 && m->audioFlags == 0x03 && m->audioPort == 0x9C41);
    const uint8_t audStop[13] = {'M', 'R', 'M', '1', 1, 0x45, 0, 0, 0, 8, 0x00, 0, 0};
    m = jlh::parseMrm1(audStop, 13);
    CHECK(m && m->type == 0x45 && m->audioFlags == 0 && m->audioPort == 0);
    const uint8_t audPort0[13] = {'M', 'R', 'M', '1', 1, 0x45, 0, 0, 0, 9, 0x03, 0, 0};
    CHECK(!jlh::parseMrm1(audPort0, 13));
    const uint8_t audNoOpus[13] = {'M', 'R', 'M', '1', 1, 0x45, 0, 0, 0, 10, 0x01, 0x9C, 0x41};
    m = jlh::parseMrm1(audNoOpus, 13);  // parses; RequestState ignores it
    CHECK(m && m->audioFlags == 0x01);
    for (size_t n : {size_t(10), size_t(12), size_t(14), size_t(18)}) {
        uint8_t other[18] = {'M', 'R', 'M', '1', 1, 0x45, 0, 0, 0, 1, 0x03, 0x9C, 0x41};
        CHECK(!jlh::parseMrm1(other, n));
    }
    const auto pong = jlh::mrm1Pong(ping, 18);
    CHECK(pong.size() == 18 && pong[5] == 0x44);
    for (int i = 0; i < 18; ++i)
        if (i != 5) CHECK(pong[size_t(i)] == ping[i]);
}

// ------------------------------------------------------------------ H2

static jlh::Mrc1Header hdr(uint8_t type, uint16_t len) { return jlh::Mrc1Header{type, len}; }

static void testHostInfo() {
    // What the host sends, read by the viewer's own decoder.
    const auto p = jlh::hostInfoPayload(jlh::kPlatformWindows, 0x0F, 2, "0.4.1-h2dev");
    CHECK(p.size() == 8 + 11);
    auto info = jl::hostinfo::decode(p.data(), p.size());
    CHECK(info && info->format == 1 && info->windows() && info->caps == 0x0F && info->monitors == 2 &&
          info->version == "0.4.1-h2dev");
    CHECK(jlh::kHostCapKeyboard == jl::hostinfo::kCapKeyboard && jlh::kHostCapPointer == jl::hostinfo::kCapPointer &&
          jlh::kHostCapCursorShape == jl::hostinfo::kCapCursorShape &&
          jlh::kHostCapTaskManager == jl::hostinfo::kCapTaskManager &&
          jlh::kHostCapPointerSync == jl::hostinfo::kCapPointerSync);
    CHECK(jlh::kMsgHostInfo == jl::hostinfo::kType);
    // The frame the host puts behind the ACK is one the viewer recognises.
    auto frame = jlh::mrc1Frame(jlh::kMsgHostInfo, p);
    CHECK(jl::hostinfo::isFramePrefix(frame.data(), frame.size()));
    CHECK(jl::hostinfo::completeFrameBytes(frame.data(), frame.size()) == frame.size());
    for (size_t n = 1; n < frame.size(); ++n) {
        CHECK(jl::hostinfo::isFramePrefix(frame.data(), n));
        CHECK(jl::hostinfo::completeFrameBytes(frame.data(), n) == 0);
    }
    auto twice = frame;
    twice.insert(twice.end(), frame.begin(), frame.end());
    CHECK(jl::hostinfo::completeFrameBytes(twice.data(), twice.size()) == frame.size());
    // The "replaced" notice (MRC1 0x04) and an ACK are not HOST_INFO.
    const uint8_t notice[9] = {'M', 'R', 'C', '1', 1, 0x04, 0, 1, 6};
    CHECK(!jl::hostinfo::isFramePrefix(notice, 9));
    auto ack = jlh::mrc1Frame(0x41, {1, 0, 1, 0x48, 0, 25});
    CHECK(!jl::hostinfo::isFramePrefix(ack.data(), ack.size()));
    // Version: capped at 64, non-printable bytes made '?'.
    const auto longV = jlh::hostInfoPayload(jlh::kPlatformWindows, 0, 1, std::string(100, 'v') + "\x01");
    CHECK(longV.size() == 8 + 64 && longV[7] == 64);
    const auto odd = jlh::hostInfoPayload(jlh::kPlatformWindows, 0, 1, std::string("a\x01\x7f"));
    info = jl::hostinfo::decode(odd.data(), odd.size());
    CHECK(info && info->version == "a??");
    // Malformed: short, format 0, a version longer than the payload.
    CHECK(!jl::hostinfo::decode(p.data(), 7));
    auto bad = p;
    bad[0] = 0;
    CHECK(!jl::hostinfo::decode(bad.data(), bad.size()));
    bad = p;
    bad[7] = 12;
    CHECK(!jl::hostinfo::decode(bad.data(), bad.size()));
    // A later format with more fields: the known ones still read.
    auto later = p;
    later[0] = 2;
    later.push_back(0xAA);
    info = jl::hostinfo::decode(later.data(), later.size());
    CHECK(info && info->format == 2 && info->windows() && info->version == "0.4.1-h2dev");
    // Header length outside 8..512: not HOST_INFO, left alone.
    const uint8_t tiny[8] = {'M', 'R', 'C', '1', 1, 0x06, 0, 7};
    const uint8_t huge[8] = {'M', 'R', 'C', '1', 1, 0x06, 0x02, 0x01};
    CHECK(!jl::hostinfo::isFramePrefix(tiny, 8) && !jl::hostinfo::isFramePrefix(huge, 8));
}

// 2026-11-30, MR02 capture time (flag 0x08): the 28-byte header with the
// same big-endian time on every packet of a frame, payloads of 1172 in the
// same 1200-byte datagram, and the viewer's receiver hands the time back
// with the frame. captureUs 0 is the MR02 of before, byte for byte. A
// viewer that reads a 20-byte header drops a stamped packet as malformed.
static void testCaptureTimePackets() {
    std::vector<uint8_t> au(3000);
    for (size_t i = 0; i < au.size(); ++i) au[i] = uint8_t(i * 13 + 1);
    const uint64_t cap = 0x0102030405060708ull;
    const auto packets = jlh::packetizeMr02(9, au.data(), au.size(), true, 1200, cap);
    CHECK(packets.size() == 3);  // 1172 + 1172 + 656
    size_t total = 0;
    for (size_t i = 0; i < packets.size(); ++i) {
        const auto& p = packets[i];
        CHECK(p.size() <= 1200 && p.size() > 28);
        CHECK(p[4] == 1);
        CHECK((p[5] & jlh::kMr02CaptureTime) != 0 && (p[5] & jlh::kMr02Key) != 0);
        CHECK(((p[5] & jlh::kMr02Last) != 0) == (i + 1 == packets.size()));
        const size_t len = (size_t(p[18]) << 8) | p[19];
        CHECK(len == p.size() - 28);
        for (int b = 0; b < 8; ++b) CHECK(p[20 + size_t(b)] == uint8_t(b + 1));
        if (total + len <= au.size()) CHECK(std::memcmp(p.data() + 28, au.data() + total, len) == 0);
        total += len;
    }
    CHECK(total == au.size());
    CHECK(packets.size() == 3 && packets[0].size() == 1200 && packets[2].size() == 28 + 656);
    CHECK(jlh::packetizeMr02(9, au.data(), au.size(), true, 1200, 0) ==
          jlh::packetizeMr02(9, au.data(), au.size(), true, 1200));
    CHECK(jlh::packetizeMr02(9, au.data(), 10, false, 28, cap).empty());  // no room for a payload
    CHECK(jlh::packetizeMr02(9, au.data(), 10, false, 29, cap).size() == 10);

    // Through the viewer's receiver, packets reversed, then a plain frame.
    Collected c;
    auto rx = makeReceiver(c);
    rx.start();
    for (size_t i = packets.size(); i-- > 0;) rx.onPacket(packets[i].data(), packets[i].size(), 1.0, 0);
    const auto plain = jlh::packetizeMr02(10, au.data(), 100, false);
    CHECK(plain.size() == 1 && plain[0].size() == 120 && (plain[0][5] & jlh::kMr02CaptureTime) == 0);
    rx.onPacket(plain[0].data(), plain[0].size(), 17.0, 0);
    CHECK(rx.stats().bad == 0);
    CHECK(c.frames.size() == 2 && c.captureUs.size() == 2);
    if (c.frames.size() == 2 && c.captureUs.size() == 2) {
        CHECK(c.frames[0] == au && c.ids[0] == 9 && c.captureUs[0] == cap);
        CHECK(c.ids[1] == 10 && c.captureUs[1] == 0);
    }
    CHECK(rx.stats().framesCaptureTimed == 1);
    // The same bytes read with a 20-byte header (a viewer that never asked):
    // len != n - 20, dropped as malformed, never taken as payload.
    auto asOld = packets[0];
    asOld[5] = uint8_t(asOld[5] & ~jlh::kMr02CaptureTime);
    Collected c2;
    auto rx2 = makeReceiver(c2);
    rx2.start();
    rx2.onPacket(asOld.data(), asOld.size(), 1.0, 0);
    CHECK(rx2.stats().bad == 1 && c2.frames.empty());
}

// Caps 0x10 asks for capture times; only an accepted VIDEO_CONFIG grants
// it, and the ACK bytes do not change.
static void testCaptureTimeConfig() {
    const uint8_t plain[6] = {1, 0, 0x05, 0, 0, 0};
    const uint8_t asks[6] = {1, 0, 0x15, 0, 0, 0};
    const auto d0 = jlh::decideVideoConfig(plain, 6, 25, 1920, 1080, true);
    const auto d1 = jlh::decideVideoConfig(asks, 6, 25, 1920, 1080, true);
    CHECK(d0.accepted && !d0.captureTime);
    CHECK(d1.accepted && d1.captureTime && !d1.hostInfo);
    CHECK(d1.ack == d0.ack && d1.ack.size() == 10);
    const uint8_t withInfo[6] = {1, 0, 0x1D, 0, 0, 0};
    const auto d2 = jlh::decideVideoConfig(withInfo, 6, 25, 1920, 1080);
    CHECK(d2.accepted && d2.captureTime && d2.hostInfo && d2.ack.size() == 11);
    const uint8_t refused[6] = {1, 3, 0x11, 0, 0, 0};
    CHECK(!jlh::decideVideoConfig(refused, 6, 25, 1920, 1080).captureTime);
    CHECK(!jlh::decideVideoConfig(asks, 5, 25, 1920, 1080).captureTime);  // malformed
}

// H7b (review of #106 r1, item 2): FRAME_SHOWN on both sides. Caps 0x20
// on an accepted VIDEO_CONFIG says the viewer sends it; the viewer sends
// it only to a Windows host with HOST_INFO cap 0x40; the host reads back
// the frame id the viewer wrote, and the viewer gets the frame id back
// from the sample time its decoders stamp.
static void testFrameShownProtocol() {
    CHECK(jlh::kMsgFrameShown == jl::hostinfo::kFrameShownType && jlh::kFrameShownBytes == jl::hostinfo::kFrameShownBytes);
    CHECK(jlh::kViewerCapFrameShown == jl::hostinfo::kViewerCapFrameShown);
    CHECK(jlh::kHostCapFrameShown == jl::hostinfo::kCapFrameShown);
    const uint8_t plain[6] = {1, 0, 0x1D, 0, 0, 0};
    const uint8_t shows[6] = {1, 0, 0x3D, 0, 0, 0};
    const auto d0 = jlh::decideVideoConfig(plain, 6, 25, 1920, 1080);
    const auto d1 = jlh::decideVideoConfig(shows, 6, 25, 1920, 1080);
    CHECK(d0.accepted && !d0.frameShown);
    CHECK(d1.accepted && d1.frameShown && d1.captureTime && d1.hostInfo);
    CHECK(d1.ack == d0.ack);  // the ACK does not change
    const uint8_t refused[6] = {1, 3, 0x21, 0, 0, 0};
    CHECK(!jlh::decideVideoConfig(refused, 6, 25, 1920, 1080).frameShown);
    CHECK(!jlh::decideVideoConfig(shows, 5, 25, 1920, 1080).frameShown);  // malformed
    // #107 hand test: the caps byte as sent, for the video.config log (a
    // refused one too, so the log tells an old viewer apart), 0 when the
    // shape is wrong.
    CHECK(d0.viewerCaps == 0x1D && d1.viewerCaps == 0x3D);
    CHECK(jlh::decideVideoConfig(refused, 6, 25, 1920, 1080).viewerCaps == 0x21);
    CHECK(jlh::decideVideoConfig(shows, 5, 25, 1920, 1080).viewerCaps == 0);

    for (const uint64_t fid : {uint64_t(1), uint64_t(2), uint64_t(0x0102030405060708), ~uint64_t(0)}) {
        const auto p = jl::hostinfo::frameShownPayload(fid);
        CHECK(p.size() == 8);
        CHECK(jlh::frameShownId(p.data(), p.size()) == fid);
    }
    const auto five = jl::hostinfo::frameShownPayload(5);
    CHECK(five == (std::vector<uint8_t>{0, 0, 0, 0, 0, 0, 0, 5}));
    CHECK(!jlh::frameShownId(five.data(), 7));
    CHECK(!jlh::frameShownId(five.data(), 0));
    const auto zero = jl::hostinfo::frameShownPayload(0);
    CHECK(!jlh::frameShownId(zero.data(), zero.size()));  // MR02 frame ids start at 1
    const uint8_t nine[9] = {0, 0, 0, 0, 0, 0, 0, 1, 0};
    CHECK(!jlh::frameShownId(nine, sizeof(nine)));

    // Sample time and back, at the rates the viewer runs.
    for (const uint32_t fps : {24u, 25u, 30u, 50u, 59u, 60u, 75u, 90u, 120u, 144u, 165u, 240u}) {
        bool ok = true;
        for (uint64_t fid = 1; fid < 20000; ++fid)
            if (jl::hostinfo::frameIdFromSampleTime(jl::hostinfo::frameSampleTime(fid, fps), fps) != fid) ok = false;
        const uint64_t late = 60ull * 60 * 24 * 30 * fps;  // a month of frames
        if (jl::hostinfo::frameIdFromSampleTime(jl::hostinfo::frameSampleTime(late, fps), fps) != late) ok = false;
        CHECK(ok);
    }
    CHECK(jl::hostinfo::frameSampleTime(1, 60) == 0);
    CHECK(jl::hostinfo::frameIdFromSampleTime(-1, 60) == 0);
    CHECK(jl::hostinfo::frameIdFromSampleTime(0, 0) == 0);

    jl::hostinfo::Info win;
    win.format = 1;
    win.platform = jl::hostinfo::kPlatformWindows;
    win.caps = 0x6F;
    CHECK(jl::hostinfo::frameShownFor(win));
    win.caps = 0x2F;  // a host before H7b r1
    CHECK(!jl::hostinfo::frameShownFor(win));
    jl::hostinfo::Info mac = win;
    mac.platform = jl::hostinfo::kPlatformMac;
    mac.caps = 0x6F;
    CHECK(!jl::hostinfo::frameShownFor(mac));
    CHECK(!jl::hostinfo::frameShownFor(std::nullopt));
}

// The opt-in follows the session generation: a takeover (admission of the
// next generation) turns it off, and a VIDEO_CONFIG of the old viewer that
// raced the takeover cannot turn it on for the new one.
static void testCaptureTimeOptIn() {
    jlh::CaptureTimeOptIn opt;
    CHECK(!opt.reads(0) && !opt.reads(1));
    opt.note(1, false);
    CHECK(!opt.reads(1));
    opt.note(1, true);
    CHECK(opt.reads(1) && !opt.reads(2));
    opt.note(2, false);  // next viewer admitted
    CHECK(!opt.reads(1) && !opt.reads(2));
    opt.note(1, true);   // the old viewer's late VIDEO_CONFIG
    CHECK(!opt.reads(1) && !opt.reads(2));
    opt.note(2, true);
    CHECK(opt.reads(2) && !opt.reads(3));
}

// Encoder output back to its picture's capture time by sample time.
static void testCaptureTimeQueue() {
    jlh::CaptureTimeQueue q;
    q.push(0, 100);
    q.push(166666, 200);
    q.push(333333, 0);  // an old picture encoded again: no time
    q.push(500000, 400);
    CHECK(q.take(166666) == 200);  // and forgets 0
    CHECK(q.size() == 2);
    CHECK(q.take(250000) == 0);    // never pushed: none, not a neighbour's
    CHECK(q.size() == 2);
    CHECK(q.take(333333) == 0);
    CHECK(q.take(500000) == 400 && q.size() == 0);
    for (int i = 0; i < 40; ++i) q.push(i, uint64_t(i + 1));
    CHECK(q.size() == jlh::CaptureTimeQueue::kMax);
    CHECK(q.take(3) == 0);  // pushed out by the cap
    CHECK(q.take(39) == 40 && q.size() == 0);
    q.push(1, 1);
    q.clear();
    CHECK(q.size() == 0 && q.take(1) == 0);
}

// QPC ticks to us: the audio clock's formula, no overflow after weeks.
static void testQpcTicksToUs() {
    CHECK(jlh::qpcTicksToUs(0, 10000000) == 0);
    CHECK(jlh::qpcTicksToUs(10000000, 10000000) == 1000000);
    CHECK(jlh::qpcTicksToUs(15, 10000000) == 1);
    CHECK(jlh::qpcTicksToUs(123456789, 10000000) == 123456789 / 10);  // WASAPI's 100 ns QPC position / 10
    CHECK(jlh::qpcTicksToUs(3000001, 3000000) == 1000000);
    CHECK(jlh::qpcTicksToUs(5, 0) == 0);
    const uint64_t days30 = 30ull * 86400;
    CHECK(jlh::qpcTicksToUs(days30 * 10000000, 10000000) == days30 * 1000000);  // ticks * 1e6 would overflow
}

// Pepper's H2 review, item 1: HOST_INFO goes only to a viewer that asks for
// it in VIDEO_CONFIG (caps 0x08). An older viewer reads exactly the ACK and
// nothing is left unread on its socket.
static void testHostInfoOnlyWhenAsked() {
    const auto hi = jlh::hostInfoPayload(jlh::kPlatformWindows, 0x2F, 1, "0.4.1-h2dev");
    // 0.4.x viewer: h264 + audio, no 0x08.
    const uint8_t oldViewer[6] = {1, 0, 0x05, 0, 0, 0};
    auto d = jlh::decideVideoConfig(oldViewer, 6, 25, 1920, 1080);
    CHECK(d.accepted && !d.hostInfo && d.ack.size() == 10);
    auto reply = jlh::videoConfigReply(d, hi);
    CHECK(reply.size() == 8 + 10);
    CHECK(reply[5] == jlh::kMsgVideoConfigAck && reply[6] == 0 && reply[7] == 10);
    // H2 viewer: 0x08 set. ACK of 11 bytes, [10] = 0x01, then HOST_INFO.
    const uint8_t newViewer[6] = {1, 0, 0x0D, 0, 0, 0};
    d = jlh::decideVideoConfig(newViewer, 6, 25, 1920, 1080);
    CHECK(d.accepted && d.hostInfo && d.ack.size() == 11 && d.ack[10] == jlh::kAckExtHostInfo);
    CHECK(d.ack[1] == 0 && d.ack[2] == 1 && d.ack[3] == 0x08);  // the first ten as before
    reply = jlh::videoConfigReply(d, hi);
    CHECK(reply.size() == 8 + 11 + 8 + hi.size());
    CHECK(reply[5] == jlh::kMsgVideoConfigAck && reply[7] == 11 && reply[8 + 10] == 0x01);
    const uint8_t* f = reply.data() + 8 + 11;
    const size_t fn = reply.size() - (8 + 11);
    CHECK(jl::hostinfo::isFramePrefix(f, fn) && jl::hostinfo::completeFrameBytes(f, fn) == fn);
    const auto info = jl::hostinfo::decode(f + 8, fn - 8);
    CHECK(info && info->windows() && info->caps == 0x2F && info->version == "0.4.1-h2dev");
    // A refusal answers the same way: the viewer asked, so HOST_INFO follows.
    const uint8_t refused[6] = {1, 3, 0x09, 0, 0, 0};
    d = jlh::decideVideoConfig(refused, 6, 25, 1920, 1080);
    CHECK(!d.accepted && d.hostInfo && d.ack.size() == 11);
    // A malformed request never gets HOST_INFO.
    d = jlh::decideVideoConfig(newViewer, 5, 25, 1920, 1080);
    CHECK(!d.accepted && !d.hostInfo && d.ack.size() == 10);
}

static void testDecodeInput() {
    const uint8_t key[3] = {1, 0, 'A'};
    auto e = jlh::decodeInput(hdr(0x10, 3), key);
    CHECK(e && e->kind == jlh::InputEvent::Kind::Key && e->down && e->semantic == 'A');
    CHECK(!jlh::decodeInput(hdr(0x10, 2), key) && !jlh::decodeInput(hdr(0x10, 4), key));
    const uint8_t rel[4] = {0xFF, 0xFE, 0x00, 0x03};
    e = jlh::decodeInput(hdr(0x20, 4), rel);
    CHECK(e && e->kind == jlh::InputEvent::Kind::MoveRel && e->x == -2 && e->y == 3);
    e = jlh::decodeInput(hdr(0x22, 4), rel);
    CHECK(e && e->kind == jlh::InputEvent::Kind::Scroll && e->x == -2 && e->y == 3);
    const uint8_t abs[4] = {0xFF, 0xFF, 0x80, 0x00};
    e = jlh::decodeInput(hdr(0x23, 4), abs);
    CHECK(e && e->kind == jlh::InputEvent::Kind::MoveAbsPixels && e->x == 65535 && e->y == 32768);
    e = jlh::decodeInput(hdr(0x24, 4), abs);
    CHECK(e && e->kind == jlh::InputEvent::Kind::MoveNorm && e->x == 65535 && e->y == 32768);
    for (uint8_t t : {uint8_t(0x20), uint8_t(0x22), uint8_t(0x23), uint8_t(0x24)})
        CHECK(!jlh::decodeInput(hdr(t, 3), abs) && !jlh::decodeInput(hdr(t, 5), abs));
    const uint8_t btn[3] = {1, 1, 2};
    e = jlh::decodeInput(hdr(0x21, 2), btn);
    CHECK(e && e->kind == jlh::InputEvent::Kind::Button && e->button == 1 && e->down);
    e = jlh::decodeInput(hdr(0x25, 3), btn);
    CHECK(e && e->kind == jlh::InputEvent::Kind::Button && e->button == 1 && e->down);
    CHECK(!jlh::decodeInput(hdr(0x21, 3), btn) && !jlh::decodeInput(hdr(0x25, 2), btn));
    const uint8_t btn3[2] = {3, 1};
    CHECK(!jlh::decodeInput(hdr(0x21, 2), btn3));
    e = jlh::decodeInput(hdr(0x60, 0), key);
    CHECK(e && e->kind == jlh::InputEvent::Kind::TaskManager);
    CHECK(!jlh::decodeInput(hdr(0x60, 1), key));
    // POINTER_SYNC: [nx BE16, ny BE16, seq BE32, port BE16], 10 bytes and
    // no other size (8f8a33b's 8-byte form is not taken).
    const uint8_t sync[11] = {0x12, 0x34, 0xFF, 0xFF, 0x80, 0x00, 0x00, 0x05, 0xC3, 0x51, 0};
    e = jlh::decodeInput(hdr(0x27, 10), sync);
    CHECK(e && e->kind == jlh::InputEvent::Kind::PointerSync && e->x == 0x1234 && e->y == 65535 &&
          e->seq == 0x80000005u && e->port == 50001);
    CHECK(jlh::kPointerSyncBytes == 10 && jlh::kPointerSyncBytes == jl::hostinfo::kPointerSyncBytes);
    CHECK(!jlh::decodeInput(hdr(0x27, 8), sync) && !jlh::decodeInput(hdr(0x27, 9), sync) &&
          !jlh::decodeInput(hdr(0x27, 11), sync));
    // Not input: the host's other frames and unknown types. 0x28 (r5's
    // VIEWER_ID, dropped in r6) is one of them.
    for (uint8_t t : {uint8_t(0x01), uint8_t(0x30), uint8_t(0x40), uint8_t(0x26), uint8_t(0x28), uint8_t(0x61)})
        CHECK(!jlh::decodeInput(hdr(t, 3), key));
}

static void testKeysAgainstViewer() {
    namespace km = jl::keymap;
    // Every key the viewer forwards (pass-through to a Windows host sends
    // the Mac preset's codes) is one this host presses; non-modifiers are
    // the same VK, modifiers the left-hand key.
    int forwarded = 0;
    for (uint32_t key = 0; key < 256; ++key) {
        const uint16_t sem = km::semanticKey(key, km::Preset::Mac);
        if (!sem) continue;
        ++forwarded;
        const uint16_t v = jlh::semanticToVk(sem);
        CHECK(v != 0);
        if (sem > 4) CHECK(v == key);
    }
    CHECK(forwarded > 90);
    CHECK(jlh::semanticToVk(km::kCtrl) == jlh::vk::LControl && jlh::semanticToVk(km::kAlt) == jlh::vk::LMenu &&
          jlh::semanticToVk(km::kWin) == jlh::vk::LWin && jlh::semanticToVk(km::kShift) == jlh::vk::LShift);
    // Nothing the viewer never sends is pressed.
    for (uint32_t s = 5; s < 0x10000; ++s) {
        if (!jlh::semanticToVk(uint16_t(s))) continue;
        CHECK(s < 256 && km::semanticKey(s, km::Preset::Mac) == s);
    }
    CHECK(jlh::semanticToVk(0) == 0);
    CHECK(jlh::isExtendedVk(jlh::vk::Left) && jlh::isExtendedVk(jlh::vk::Delete) && jlh::isExtendedVk(jlh::vk::LWin) &&
          jlh::isExtendedVk(jlh::vk::Divide));
    CHECK(!jlh::isExtendedVk('A') && !jlh::isExtendedVk(jlh::vk::LControl) && !jlh::isExtendedVk(jlh::vk::Return) &&
          !jlh::isExtendedVk(jlh::vk::Numpad0));
}

template <class T>
static bool same(const std::vector<T>& v, std::initializer_list<T> want) {
    return v == std::vector<T>(want);
}

// Symbols typed the way a type-in tool types them (VkKeyScanW on a US
// layout; per character Shift down, key down, key up, Shift up), through the
// viewer's translator (Windows host: pass-through), the MRC1 key frame and the
// host's decode, to the KEYBDINPUT the host sends. Every event carries its VK
// and never KEYEVENTF_SCANCODE, so the receiving desktop does not work the key
// out again from a scan code; Shift is down for exactly the characters that
// need it; and a US layout reading those events types the same text back. A
// hand test on the sign-in screen typed "_+-=" and got '-' for the '+'.
static void testTypedSymbolsAsVk() {
    namespace km = jl::keymap;
    struct UsKey {
        uint16_t vk;
        bool shift;
    };
    static const char kShiftedDigits[] = ")!@#$%^&*(";
    auto usKey = [](char c) -> UsKey {
        if (c >= '0' && c <= '9') return {uint16_t(c), false};
        const char* at = c ? std::strchr(kShiftedDigits, c) : nullptr;
        if (at) return {uint16_t('0' + (at - kShiftedDigits)), true};
        switch (c) {
        case '-': return {jlh::vk::OemMinus, false};
        case '_': return {jlh::vk::OemMinus, true};
        case '=': return {jlh::vk::OemPlus, false};
        case '+': return {jlh::vk::OemPlus, true};
        default: CHECK(false); return {0, false};
        }
    };
    auto usChar = [](uint16_t v, bool shift) -> char {
        if (v >= '0' && v <= '9') return shift ? kShiftedDigits[v - '0'] : char(v);
        if (v == jlh::vk::OemMinus) return shift ? '_' : '-';
        if (v == jlh::vk::OemPlus) return shift ? '+' : '=';
        return '?';
    };
    // What MapVirtualKeyExW gives on a US layout, for these keys.
    auto usScan = [](uint16_t v) -> uint16_t {
        if (v >= '1' && v <= '9') return uint16_t(0x02 + (v - '1'));
        switch (v) {
        case '0': return 0x0B;
        case jlh::vk::OemMinus: return 0x0C;
        case jlh::vk::OemPlus: return 0x0D;
        case jlh::vk::LShift: return 0x2A;
        default: return 0;
        }
    };
    auto pack = [](bool down, uint16_t v) { return (uint32_t(down) << 16) | v; };

    for (const char* text : {"_+-=", "!@#$%^&*()_+-=", "+_=-+", "-=_+", "++--==__", "0123456789"}) {
        km::Translator t;
        t.setPassthrough(true);
        km::Held held;
        std::vector<km::KeyEvent> wire;
        auto viewerKey = [&](uint32_t key, bool down) {
            if (key == km::vk::Shift) held.shift = down;
            const km::Output out = down ? t.keyDown(key, false, held) : t.keyUp(key, held);
            CHECK(out.handled && out.events.size() == 1);
            wire.insert(wire.end(), out.events.begin(), out.events.end());
        };
        size_t shiftedChars = 0;
        for (const char* c = text; *c; ++c) {
            const UsKey k = usKey(*c);
            if (k.shift) {
                ++shiftedChars;
                viewerKey(km::vk::Shift, true);
            }
            viewerKey(k.vk, true);
            viewerKey(k.vk, false);
            if (k.shift) viewerKey(km::vk::Shift, false);
        }

        std::string typed;
        std::vector<uint32_t> sent;
        bool shift = false;
        for (const km::KeyEvent& ev : wire) {
            const auto f = jlh::mrc1Frame(jlh::kMsgKey, {uint8_t(ev.down ? 1 : 0), uint8_t(ev.semantic >> 8),
                                                         uint8_t(ev.semantic)});
            const auto h = jlh::parseMrc1Header(f.data());
            CHECK(h && f.size() == jlh::kMrc1HeaderBytes + h->length);
            if (!h) continue;
            const auto e = jlh::decodeInput(*h, f.data() + jlh::kMrc1HeaderBytes);
            CHECK(e && e->kind == jlh::InputEvent::Kind::Key && e->down == ev.down && e->semantic == ev.semantic);
            if (!e) continue;
            const uint16_t v = jlh::semanticToVk(e->semantic);
            const jlh::KeyInject in = jlh::keyInject(v, e->down, usScan(v));
            CHECK(v != 0 && in.vk == v && in.scan == usScan(v));
            CHECK(!(in.flags & jlh::keyflag::ScanCode) && !(in.flags & jlh::keyflag::Extended));
            CHECK(bool(in.flags & jlh::keyflag::KeyUp) == !e->down);
            sent.push_back(pack(e->down, in.vk));
            if (in.vk == jlh::vk::LShift)
                shift = e->down;
            else if (e->down)
                typed += usChar(in.vk, shift);
        }
        CHECK(typed == text);
        CHECK(!shift);
        CHECK(sent.size() == 2 * std::strlen(text) + 2 * shiftedChars);
        if (std::strcmp(text, "!@#$%^&*()_+-=") == 0) CHECK(sent.size() == 52);
        if (std::strcmp(text, "_+-=") == 0) {
            const uint16_t S = jlh::vk::LShift, M = jlh::vk::OemMinus, P = jlh::vk::OemPlus;
            CHECK(same(sent, {pack(true, S), pack(true, M), pack(false, M), pack(false, S),    // _
                              pack(true, S), pack(true, P), pack(false, P), pack(false, S),    // +
                              pack(true, M), pack(false, M), pack(true, P), pack(false, P)})); // - =
        }
    }

    // The flags for the other kinds of key: extended keys keep the E0 flag.
    const jlh::KeyInject left = jlh::keyInject(jlh::vk::Left, false, 0x4B);
    CHECK(left.vk == jlh::vk::Left && left.scan == 0x4B && left.flags == (jlh::keyflag::Extended | jlh::keyflag::KeyUp));
    const jlh::KeyInject a = jlh::keyInject('A', true, 0);
    CHECK(a.vk == 'A' && a.scan == 0 && a.flags == 0);
}

static void testHeldInput() {
    using Up = jlh::HeldInput::Up;
    const jlh::HeldInput::Owner A = 1, B = 2, C = 3;
    std::vector<uint16_t> ups;
    std::vector<uint8_t> buttonUps;
    auto upKey = [&](uint16_t v) { ups.push_back(v); return true; };
    auto upButton = [&](uint8_t b) { buttonUps.push_back(b); return true; };
    auto noKey = [](uint16_t) { CHECK(false); return true; };
    auto noButton = [](uint8_t) { CHECK(false); return true; };

    // One connection: what it pressed goes up when it closes, newest key first.
    jlh::HeldInput h;
    CHECK(!h.anyHeld());
    h.pressKey(jlh::vk::LControl, A);
    h.pressKey('C', A);
    h.pressKey('C', A);  // auto-repeat: still one
    h.pressButton(0, A);
    h.pressButton(3, A);  // not a button: ignored
    CHECK(h.anyHeld() && h.keyOwnedBy('C', A) && h.buttonOwnedBy(0, A));
    size_t n = h.releaseOwned(A, upKey, upButton);
    CHECK(n == 3 && same(ups, {uint16_t('C'), jlh::vk::LControl}) && same(buttonUps, {uint8_t(0)}));
    CHECK(!h.anyHeld());
    // Its own ups: sent, and nothing left for the close.
    ups.clear();
    buttonUps.clear();
    h.pressKey('A', A);
    CHECK(h.releaseKey('A', A, upKey) == Up::Sent);
    h.pressButton(1, A);
    CHECK(h.releaseButton(1, A, upButton) == Up::Sent);
    CHECK(!h.anyHeld() && same(ups, {uint16_t('A')}) && same(buttonUps, {uint8_t(1)}));
    CHECK(h.releaseOwned(A, noKey, noButton) == 0);
    // An up for a key nobody holds here goes to Windows as it is.
    ups.clear();
    CHECK(h.releaseKey('Z', B, upKey) == Up::Sent && same(ups, {uint16_t('Z')}) && !h.anyHeld());

    // Pepper's H2 review of a784cd7, item 2. The viewer reconnected: old
    // connection A held Shift when it was lost, new connection B presses
    // the left button, and only then is A seen closed. A's Shift goes up;
    // B's button stays.
    jlh::HeldInput r;
    ups.clear();
    buttonUps.clear();
    r.pressKey(jlh::vk::LShift, A);
    r.pressButton(0, B);
    n = r.releaseOwned(A, upKey, upButton);
    CHECK(n == 1 && same(ups, {jlh::vk::LShift}) && buttonUps.empty());
    CHECK(r.buttonHeld(0) && r.buttonOwnedBy(0, B) && !r.keyHeld(jlh::vk::LShift));
    n = r.releaseOwned(B, upKey, upButton);
    CHECK(n == 1 && same(buttonUps, {uint8_t(0)}) && !r.anyHeld());

    // Pepper's review of 8f8a33b, item 2: an up frame follows the same
    // rule. Old connection A pressed the left button and W, the viewer
    // moved to B and pressed them again there; A's late ups arrive after
    // that. They end A's claims only. Nothing goes up on Windows: B still
    // holds both.
    jlh::HeldInput u;
    ups.clear();
    buttonUps.clear();
    u.pressButton(0, A);
    u.pressKey('W', A);
    u.pressButton(0, B);
    u.pressKey('W', B);
    CHECK(u.releaseButton(0, A, noButton) == Up::Held && u.releaseKey('W', A, noKey) == Up::Held);
    CHECK(u.buttonOwnedBy(0, B) && !u.buttonOwnedBy(0, A) && u.keyOwnedBy('W', B) && !u.keyOwnedBy('W', A));
    // ... and A's late close does not release them either.
    CHECK(u.releaseOwned(A, noKey, noButton) == 0 && u.buttonHeld(0) && u.keyHeld('W'));
    // B's own ups do.
    CHECK(u.releaseButton(0, B, upButton) == Up::Sent && u.releaseKey('W', B, upKey) == Up::Sent);
    CHECK(same(buttonUps, {uint8_t(0)}) && same(ups, {uint16_t('W')}) && !u.anyHeld());
    // The other holder outlives the up whatever the order they pressed in:
    // C pressed first, then B; B's up leaves C's claim.
    buttonUps.clear();
    u.pressButton(2, C);
    u.pressButton(2, B);
    CHECK(u.releaseButton(2, B, noButton) == Up::Held && u.buttonOwnedBy(2, C));
    CHECK(u.releaseButton(2, C, upButton) == Up::Sent && same(buttonUps, {uint8_t(2)}) && !u.anyHeld());

    // Pepper's review of f97ad11, item 1. A and B both hold Shift and the
    // left button; B, the newer connection, closes. A is still open and
    // still holds them: Windows gets no up. A's own up, or its close, lets
    // go.
    jlh::HeldInput p;
    ups.clear();
    buttonUps.clear();
    p.pressKey(jlh::vk::LShift, A);
    p.pressButton(0, A);
    p.pressKey(jlh::vk::LShift, B);
    p.pressButton(0, B);
    CHECK(p.releaseOwned(B, noKey, noButton) == 0);
    CHECK(p.keyOwnedBy(jlh::vk::LShift, A) && p.buttonOwnedBy(0, A) && !p.keyOwnedBy(jlh::vk::LShift, B) &&
          !p.buttonOwnedBy(0, B));
    CHECK(p.releaseButton(0, A, upButton) == Up::Sent && same(buttonUps, {uint8_t(0)}));
    CHECK(p.releaseOwned(A, upKey, upButton) == 1 && same(ups, {jlh::vk::LShift}) && !p.anyHeld());

    // A close lets go of its own claims only, older or newer than the
    // others: a connection still open keeps what it holds.
    jlh::HeldInput c;
    ups.clear();
    buttonUps.clear();
    c.pressKey('W', B);
    c.pressKey('W', C);
    c.pressKey('Q', A);
    n = c.releaseOwned(B, noKey, noButton);  // B closes: C still holds W
    CHECK(n == 0 && c.keyOwnedBy('W', C) && !c.keyOwnedBy('W', B) && c.keyOwnedBy('Q', A));
    const jlh::HeldInput::Owner D = 4;
    c.pressKey('W', D);
    n = c.releaseOwned(D, noKey, noButton);  // D, the newest, closes: C still holds W
    CHECK(n == 0 && c.keyOwnedBy('W', C) && !c.keyOwnedBy('W', D));
    n = c.releaseOwned(A, upKey, upButton);
    CHECK(n == 1 && same(ups, {uint16_t('Q')}) && c.keyOwnedBy('W', C));
    n = c.releaseOwned(C, upKey, upButton);
    CHECK(n == 1 && same(ups, {uint16_t('Q'), uint16_t('W')}) && !c.anyHeld());

    // Pepper's reviews of 04622f0 and c397898, item 1: two live
    // connections (two viewers, or one viewer's old and new connection;
    // the host does not know which) both hold Shift and the left button.
    // B lets go normally: A still holds them and Windows gets no up. A
    // lets go: one up each. Whichever connection is newer.
    for (const bool bNewer : {true, false}) {
        const jlh::HeldInput::Owner a = bNewer ? A : B, b = bNewer ? B : A;
        jlh::HeldInput two;
        ups.clear();
        buttonUps.clear();
        two.pressKey(jlh::vk::LShift, a);
        two.pressButton(0, a);
        two.pressKey(jlh::vk::LShift, b);
        two.pressButton(0, b);
        CHECK(two.releaseKey(jlh::vk::LShift, b, noKey) == Up::Held);
        CHECK(two.releaseButton(0, b, noButton) == Up::Held);
        CHECK(two.keyOwnedBy(jlh::vk::LShift, a) && two.buttonOwnedBy(0, a));
        CHECK(!two.keyOwnedBy(jlh::vk::LShift, b) && !two.buttonOwnedBy(0, b));
        CHECK(ups.empty() && buttonUps.empty());
        // b's up again (a repeat, or an owed up): still nothing.
        CHECK(two.releaseKey(jlh::vk::LShift, b, noKey) == Up::Held && two.keyOwnedBy(jlh::vk::LShift, a));
        CHECK(two.releaseKey(jlh::vk::LShift, a, upKey) == Up::Sent);
        CHECK(two.releaseButton(0, a, upButton) == Up::Sent);
        CHECK(same(ups, {jlh::vk::LShift}) && same(buttonUps, {uint8_t(0)}) && !two.anyHeld());
        // Their closes find nothing left.
        CHECK(two.releaseOwned(b, noKey, noButton) == 0 && two.releaseOwned(a, noKey, noButton) == 0);
    }

    // r6 (Pepper's review of c397898, item 1): one viewer, several old
    // connections still open here. The viewer held Shift and the left
    // button on A, lost A, pressed them again on B, lost B, again on C,
    // lost C; the host has seen none of those closes. On its new connection
    // E it sends the ups it owes (takeOwedLocked): they look the same as a
    // plain up and end E's own claim only, which E does not have. A, B and
    // C keep theirs and Windows gets nothing. Then E presses and lets go
    // of Shift itself: its own claim only. Each old connection's close
    // ends its own claims; the last one sends one up each.
    {
        const jlh::HeldInput::Owner E = 5;
        jlh::HeldInput m;
        ups.clear();
        buttonUps.clear();
        for (const jlh::HeldInput::Owner o : {A, B, C}) {
            m.pressKey(jlh::vk::LShift, o);
            m.pressButton(0, o);
        }
        CHECK(m.releaseKey(jlh::vk::LShift, E, noKey) == Up::Held);
        CHECK(m.releaseButton(0, E, noButton) == Up::Held);
        for (const jlh::HeldInput::Owner o : {A, B, C})
            CHECK(m.keyOwnedBy(jlh::vk::LShift, o) && m.buttonOwnedBy(0, o));
        m.pressKey(jlh::vk::LShift, E);
        m.pressButton(0, E);
        CHECK(m.releaseKey(jlh::vk::LShift, E, noKey) == Up::Held);
        CHECK(m.releaseButton(0, E, noButton) == Up::Held);
        CHECK(!m.keyOwnedBy(jlh::vk::LShift, E) && !m.buttonOwnedBy(0, E));
        for (const jlh::HeldInput::Owner o : {A, B, C})
            CHECK(m.keyOwnedBy(jlh::vk::LShift, o) && m.buttonOwnedBy(0, o));
        CHECK(ups.empty() && buttonUps.empty());
        // A late up of one old connection (B) ends B's claims only.
        CHECK(m.releaseKey(jlh::vk::LShift, B, noKey) == Up::Held && m.releaseButton(0, B, noButton) == Up::Held);
        CHECK(!m.keyOwnedBy(jlh::vk::LShift, B) && !m.buttonOwnedBy(0, B));
        CHECK(m.keyOwnedBy(jlh::vk::LShift, A) && m.keyOwnedBy(jlh::vk::LShift, C) && m.buttonOwnedBy(0, A) &&
              m.buttonOwnedBy(0, C));
        // The closes, oldest first; E's close has nothing to let go of.
        CHECK(m.releaseOwned(E, noKey, noButton) == 0);
        CHECK(m.releaseOwned(B, noKey, noButton) == 0);
        CHECK(m.releaseOwned(A, noKey, noButton) == 0);
        CHECK(m.keyOwnedBy(jlh::vk::LShift, C) && m.buttonOwnedBy(0, C) && ups.empty() && buttonUps.empty());
        CHECK(m.releaseOwned(C, upKey, upButton) == 2);
        CHECK(same(ups, {jlh::vk::LShift}) && same(buttonUps, {uint8_t(0)}) && !m.anyHeld());
        // An owed up that comes after every old close finds nobody holding
        // the key: it goes to Windows as it is, as any such up does.
        CHECK(m.releaseKey(jlh::vk::LShift, E, upKey) == Up::Sent && same(ups, {jlh::vk::LShift, jlh::vk::LShift}));
    }
    // The same, closes newest first, and the middle button on its own: the
    // order of the closes does not matter, only the last one sends the up.
    {
        jlh::HeldInput m;
        buttonUps.clear();
        for (const jlh::HeldInput::Owner o : {A, B, C}) m.pressButton(2, o);
        CHECK(m.releaseButton(2, D, noButton) == Up::Held);
        CHECK(m.releaseOwned(C, noKey, noButton) == 0 && m.releaseOwned(B, noKey, noButton) == 0);
        CHECK(m.buttonOwnedBy(2, A) && buttonUps.empty());
        CHECK(m.releaseOwned(A, noKey, upButton) == 1 && same(buttonUps, {uint8_t(2)}) && !m.anyHeld());
    }

    // An up Windows did not take: the entry stays, and the next release
    // (any connection's close or up) tries it again.
    jlh::HeldInput f;
    ups.clear();
    buttonUps.clear();
    f.pressKey('X', A);
    f.pressButton(1, A);
    n = f.releaseOwned(A, [](uint16_t) { return false; }, [](uint8_t) { return false; });
    CHECK(n == 0 && f.keyHeld('X') && f.buttonHeld(1) && !f.keyOwnedBy('X', A) && !f.buttonOwnedBy(1, A));
    n = f.releaseOwned(B, upKey, upButton);
    CHECK(n == 2 && same(ups, {uint16_t('X')}) && same(buttonUps, {uint8_t(1)}) && !f.anyHeld());
    f.pressKey('Y', A);
    CHECK(f.releaseKey('Y', A, [](uint16_t) { return false; }) == Up::Failed);
    CHECK(f.keyHeld('Y') && !f.keyOwnedBy('Y', A));
    ups.clear();
    CHECK(f.releaseKey('Y', A, upKey) == Up::Sent && same(ups, {uint16_t('Y')}) && !f.anyHeld());
}

// Pepper's H2 review, item 3: Task Manager (MRC1 0x60) releases held keys
// only. A button stays down on Windows, so its record stays too; a key whose
// up Windows did not take stays recorded for a later release.
static void testTaskManagerRelease() {
    const jlh::HeldInput::Owner A = 1;
    jlh::HeldInput t;
    t.pressKey(jlh::vk::LMenu, A);
    t.pressKey('Q', A);
    t.pressButton(0, A);
    std::vector<uint16_t> tried;
    size_t n = t.releaseKeys([&](uint16_t v) {
        tried.push_back(v);
        return v != 'Q';  // Windows refuses Q's up
    });
    CHECK(n == 1 && same(tried, {uint16_t('Q'), jlh::vk::LMenu}));
    CHECK(t.keyHeld('Q') && !t.keyHeld(jlh::vk::LMenu));
    CHECK(t.buttonHeld(0) && t.buttonOwnedBy(0, A));
    // A closes later: the button goes up then, and Q is tried again.
    std::vector<uint16_t> ups;
    std::vector<uint8_t> buttonUps;
    n = t.releaseOwned(
        A, [&](uint16_t v) { ups.push_back(v); return true; },
        [&](uint8_t b) { buttonUps.push_back(b); return true; });
    CHECK(n == 2 && same(ups, {uint16_t('Q')}) && same(buttonUps, {uint8_t(0)}) && !t.anyHeld());
    // Nothing held: nothing sent.
    CHECK(t.releaseKeys([](uint16_t) { CHECK(false); return true; }) == 0);
}

static void testPointerMapping() {
    // Primary 1920x1080 at 0,0; a second monitor at -1280,-200.
    const jlh::DesktopRect primary{0, 0, 1920, 1080};
    int px = -1, py = -1;
    jlh::normToDesktop(0, 0, primary, px, py);
    CHECK(px == 0 && py == 0);
    jlh::normToDesktop(65535, 65535, primary, px, py);
    CHECK(px == 1919 && py == 1079);
    jlh::normToDesktop(32768, 32768, primary, px, py);
    CHECK(px == 960 && py == 540);
    jlh::normToDesktop(-5, 70000, primary, px, py);
    CHECK(px == 0 && py == 1079);
    const jlh::DesktopRect left{-1280, -200, 1280, 1024};
    jlh::normToDesktop(0, 0, left, px, py);
    CHECK(px == -1280 && py == -200);
    jlh::normToDesktop(65535, 65535, left, px, py);
    CHECK(px == -1 && py == 823);
    // Virtual desktop -1280,-200 .. 1920,1080 (3200 x 1280): every pixel a
    // SendInput absolute value lands on is the pixel asked for.
    const int vx = -1280, vw = 3200, vy = -200, vh = 1280;
    for (int x = vx; x < vx + vw; ++x) {
        const int a = jlh::toAbsolute(x, vx, vw);
        CHECK(a >= 0 && a <= 65535);
        CHECK(vx + int((int64_t(a) * vw) / 65536) == x);
    }
    for (int y = vy; y < vy + vh; ++y) {
        const int a = jlh::toAbsolute(y, vy, vh);
        CHECK(vy + int((int64_t(a) * vh) / 65536) == y);
    }
    CHECK(jlh::toAbsolute(-5000, vx, vw) == 0);
    CHECK(jlh::toAbsolute(5000, vx, vw) == jlh::toAbsolute(vx + vw - 1, vx, vw));
    CHECK(jlh::toAbsolute(10, 0, 0) == 0);
}

static void testMrm1SessionAndCursor() {
    jlh::Mrm1Session s;
    CHECK(s.note(0x64400010, 50000, 0));   // first datagram: a session
    CHECK(!s.note(0x64400010, 50000, 0));  // same port: same session
    CHECK(s.takePointer(10));
    CHECK(!s.takePointer(10) && !s.takePointer(9));  // repeat or late: dropped
    CHECK(s.takePointer(11));
    CHECK(s.takePointer(0x7FFFFFFFu + 11));  // newer: just under half the range ahead
    CHECK(s.takePointer(5));                 // wrapped round: newer again
    CHECK(s.note(0x64400010, 50001, 0));     // viewer restarted: new session
    CHECK(s.takePointer(1));                 // its own order, from the start
    CHECK(s.note(0x64400011, 50001, 0));     // another address: new session
    // The cursor packet the viewer reads (viewer.cpp: 11 bytes, seq, shape).
    const auto c = jlh::mrm1Cursor(0x01020304u, jlh::CursorShape::Wait);
    CHECK(c.size() == 11 && c[0] == 'M' && c[3] == '1' && c[4] == 1 && c[5] == 0x31);
    CHECK(c[6] == 1 && c[7] == 2 && c[8] == 3 && c[9] == 4 && c[10] == 12);
    CHECK(uint8_t(jlh::CursorShape::IBeam) == 1 && uint8_t(jlh::CursorShape::PointingHand) == 2 &&
          uint8_t(jlh::CursorShape::NotAllowed) == 10 && uint8_t(jlh::CursorShape::Move) == 14);
    // POINTER_SYNC marks a seq of the current session as taken; it never
    // moves the mark back.
    const uint32_t ip = 0x0A000002;
    jlh::Mrm1Session p;
    CHECK(p.note(ip, 50000, 0));
    p.syncPointer(ip, 50000, 7, 0);  // before any move
    CHECK(!p.takePointer(7) && !p.takePointer(6) && p.takePointer(8));
    p.syncPointer(ip, 50000, 5, 0);  // older than what was taken: no change
    CHECK(!p.takePointer(8) && p.takePointer(9));
    p.syncPointer(ip, 50000, 0xFFFFFFF0u, 0);  // half the range behind 9: older, no change
    CHECK(p.takePointer(10));
    p.syncPointer(ip, 50000, 0x7FFFFFF0u, 0);  // ahead
    CHECK(!p.takePointer(0x7FFFFFEFu) && p.takePointer(0x7FFFFFF1u));
    p.syncPointer(ip, 0, 0x7FFFFFFFu, 0);  // port 0: position only, no mark
    CHECK(p.takePointer(0x7FFFFFF2u));

    // Pepper's review of 8f8a33b, item 5a: the sync is for a viewer socket
    // the host has not heard from yet. Its seq is that socket's (each new
    // socket starts at 1), not the current session's: kept for that
    // socket, and in force when its first datagram arrives.
    jlh::Mrm1Session q;
    CHECK(q.note(ip, 50000, 0) && q.takePointer(5000));
    q.syncPointer(ip, 50001, 2, 0);  // the new socket's move 2 came before the click
    CHECK(q.takePointer(5001));      // the current session is not touched
    CHECK(q.note(ip, 50001, 0));     // the new socket's first datagram, late
    CHECK(!q.takePointer(1) && !q.takePointer(2) && q.takePointer(3));
    // No session at all yet: the same.
    jlh::Mrm1Session r;
    r.syncPointer(ip, 50002, 3, 0);
    CHECK(r.note(ip, 50002, 0) && !r.takePointer(1) && !r.takePointer(3) && r.takePointer(4));
    // A mark only goes to its own socket: not to another port or address.
    jlh::Mrm1Session t;
    t.syncPointer(ip, 50003, 9, 0);
    t.syncPointer(ip, 50003, 4, 0);  // older: the mark stays at 9
    CHECK(t.note(ip, 50004, 0) && t.takePointer(1));
    CHECK(t.note(ip + 1, 50003, 0) && t.takePointer(1));
    CHECK(t.note(ip, 50003, 0) && !t.takePointer(9) && t.takePointer(10));
    CHECK(t.note(ip, 50004, 0) && !t.takePointer(1) && t.takePointer(2));  // 50004 kept its own order
    // Syncs for two sockets that have not sent yet: each keeps its own mark.
    jlh::Mrm1Session u;
    u.syncPointer(ip, 50005, 9, 0);
    u.syncPointer(ip, 50006, 2, 0);
    CHECK(u.note(ip, 50005, 0) && !u.takePointer(9) && u.takePointer(10));
    CHECK(u.note(ip, 50006, 0) && !u.takePointer(2) && u.takePointer(3));

    // Pepper's review of f97ad11, item 3. B (the new socket) got its mark;
    // a late datagram from A (the old socket) makes A current for a
    // moment; when B comes back, its mark is still there, so B's move from
    // before the click stays dropped. A keeps its own order too.
    jlh::Mrm1Session v;
    CHECK(v.note(ip, 50000, 0) && v.takePointer(5000));
    v.syncPointer(ip, 50001, 3, 10);
    CHECK(v.note(ip, 50001, 20) && !v.takePointer(1));     // B, from before the click
    CHECK(v.note(ip, 50000, 30) && v.takePointer(5001));   // A, late
    CHECK(v.note(ip, 50001, 40) && !v.takePointer(2) && !v.takePointer(3) && v.takePointer(4));
    CHECK(v.note(ip, 50000, 50) && !v.takePointer(5001) && !v.takePointer(4999));

    // A socket not heard from (no datagram, no sync) for more than kIdleMs
    // starts over: the viewer sends a keep-alive every second, so that is a
    // new viewer socket that got the same port.
    const int64_t idle = jlh::Mrm1Session::kIdleMs;
    jlh::Mrm1Session w;
    CHECK(w.note(ip, 50000, 0) && w.takePointer(100));
    CHECK(!w.note(ip, 50000, idle) && !w.takePointer(1));        // kIdleMs exactly: same order
    CHECK(!w.note(ip, 50000, 2 * idle + 1) && w.takePointer(1));  // more: starts over
    w.syncPointer(ip, 50000, 50, 3 * idle);                       // a sync counts as heard from
    CHECK(!w.note(ip, 50000, 4 * idle) && !w.takePointer(50) && w.takePointer(51));
    // An idle socket that is not the current one starts over as well.
    CHECK(w.note(ip, 50001, 4 * idle) && w.takePointer(7));
    CHECK(w.note(ip, 50000, 5 * idle + 1) && w.takePointer(1));

    // At most kMaxSockets are kept. The one heard from least recently makes
    // room, never the current one, even when it is the oldest.
    const size_t cap = jlh::Mrm1Session::kMaxSockets;
    jlh::Mrm1Session e;
    CHECK(e.note(ip, 40000, 0) && e.takePointer(7));
    for (size_t i = 1; i <= cap; ++i) e.syncPointer(ip, uint16_t(40000 + i), 5, int64_t(i));
    CHECK(e.socketsKept() == cap);
    CHECK(!e.note(ip, 40000, 100) && !e.takePointer(7) && e.takePointer(8));  // the current one stayed
    CHECK(e.note(ip, uint16_t(40000 + cap), 101) && !e.takePointer(5) && e.takePointer(6));
    CHECK(e.note(ip, 40001, 102) && e.takePointer(1));  // made room first: starts over
    CHECK(e.socketsKept() == cap);
}

// Pepper's H2 review, item 5. The host's pointer and buttons as the real
// steps drive them: UDP moves through Mrm1Session::takePointer, control
// frames (parsed from the viewer's wire bytes) through stepInput, with
// POINTER_SYNC applied as in host_main.cpp's applyPointerSync.
namespace {
struct Press {
    uint8_t button;
    bool down;
    int x, y;
};
constexpr uint32_t kViewerIp = 0x0A000002;
constexpr uint16_t kViewerPort = 50000;
struct FakeDesk {
    jlh::Mrm1Session order;
    int x = -1, y = -1;
    std::vector<Press> presses;
    std::optional<jlh::InputEvent> pending;
    // One MRM1 0x24 from the viewer's UDP socket at port, as mrm1Listener
    // takes it.
    void udp(uint32_t seq, int nx, int ny, uint16_t port = kViewerPort) {
        order.note(kViewerIp, port, 0);
        if (order.takePointer(seq)) {
            x = nx;
            y = ny;
        }
    }
    // One TCP write from the viewer: any number of MRC1 frames.
    void tcp(const std::vector<uint8_t>& bytes) {
        size_t off = 0;
        while (off + jlh::kMrc1HeaderBytes <= bytes.size()) {
            const auto h = jlh::parseMrc1Header(bytes.data() + off);
            CHECK(h.has_value());
            if (!h) return;
            const auto e = jlh::decodeInput(*h, bytes.data() + off + jlh::kMrc1HeaderBytes);
            CHECK(e.has_value());
            off += jlh::kMrc1HeaderBytes + h->length;
            if (!e) continue;
            jlh::stepInput(
                pending, *e,
                [&](const jlh::InputEvent& s, const jlh::InputEvent* b) {
                    order.syncPointer(kViewerIp, s.port, s.seq, 0);
                    x = s.x;
                    y = s.y;
                    if (b) presses.push_back({b->button, b->down, x, y});
                    return true;
                },
                [&](const jlh::InputEvent& ev) {
                    if (ev.kind == jlh::InputEvent::Kind::Button) presses.push_back({ev.button, ev.down, x, y});
                    if (ev.kind == jlh::InputEvent::Kind::MoveNorm) {
                        x = ev.x;
                        y = ev.y;
                    }
                    return true;
                });
        }
        CHECK(off == bytes.size());
    }
};
// What the viewer writes for a click with POINTER_SYNC: 0x27 then 0x25.
std::vector<uint8_t> syncedButton(int nx, int ny, uint32_t seq, uint8_t b, bool down,
                                  uint16_t port = kViewerPort) {
    auto out = jlh::mrc1Frame(jlh::kMsgPointerSync,
                              {uint8_t(nx >> 8), uint8_t(nx), uint8_t(ny >> 8), uint8_t(ny), uint8_t(seq >> 24),
                               uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq), uint8_t(port >> 8),
                               uint8_t(port)});
    const auto btn = jlh::mrc1Frame(jlh::kMsgMouseButtonExt, {b, uint8_t(down ? 1 : 0), 1});
    out.insert(out.end(), btn.begin(), btn.end());
    return out;
}
bool pressedAt(const Press& p, uint8_t b, bool down, int x, int y) {
    return p.button == b && p.down == down && p.x == x && p.y == y;
}
}  // namespace

static void testPointerSyncOrdering() {
    // The move to the click point (seq 2) is late: it arrives after the
    // click, together with an older move (seq 1). Down and up land at the
    // click point, and the late moves are dropped.
    {
        FakeDesk d;
        d.udp(0, 100, 100);
        d.tcp(syncedButton(500, 600, 2, 0, true));
        d.udp(1, 300, 300);
        d.udp(2, 500, 600);
        d.tcp(syncedButton(500, 600, 2, 0, false));
        CHECK(d.presses.size() == 2 && pressedAt(d.presses[0], 0, true, 500, 600) &&
              pressedAt(d.presses[1], 0, false, 500, 600));
        CHECK(d.x == 500 && d.y == 600);
    }
    // The move to the click point is lost: the click still lands there.
    {
        FakeDesk d;
        d.udp(0, 100, 100);
        d.tcp(syncedButton(700, 800, 1, 1, true));
        d.tcp(syncedButton(700, 800, 1, 1, false));
        CHECK(d.presses.size() == 2 && pressedAt(d.presses[0], 1, true, 700, 800) &&
              pressedAt(d.presses[1], 1, false, 700, 800));
    }
    // A drag: down at the start, moves on the way, up at the end even when
    // the last move comes late; a move from before the up that arrives
    // after it does not move the pointer off the drop point.
    {
        FakeDesk d;
        d.tcp(syncedButton(1000, 1000, 5, 0, true));
        d.udp(6, 1500, 1200);
        d.tcp(syncedButton(2000, 1500, 7, 0, false));
        d.udp(7, 2000, 1500);
        d.udp(6, 1500, 1200);
        CHECK(d.presses.size() == 2 && pressedAt(d.presses[0], 0, true, 1000, 1000) &&
              pressedAt(d.presses[1], 0, false, 2000, 1500));
        CHECK(d.x == 2000 && d.y == 1500);
        d.udp(8, 2100, 1600);  // a move after the drop is taken
        CHECK(d.x == 2100 && d.y == 1600);
    }
    // Without POINTER_SYNC (a viewer that does not send it), the same late
    // move puts the press at the old point: what Pepper found.
    {
        FakeDesk d;
        d.udp(0, 100, 100);
        d.tcp(jlh::mrc1Frame(jlh::kMsgMouseButtonExt, {0, 1, 1}));
        d.udp(1, 500, 600);
        CHECK(d.presses.size() == 1 && pressedAt(d.presses[0], 0, true, 100, 100));
    }
    // A sync followed by something other than a button is applied alone
    // first, and a sync after a sync applies the first alone.
    {
        FakeDesk d;
        auto two = syncedButton(10, 20, 3, 0, true);
        two.resize(jlh::kMrc1HeaderBytes + jlh::kPointerSyncBytes);  // the sync only
        const auto key = jlh::mrc1Frame(jlh::kMsgKey, {1, 0, 'A'});
        two.insert(two.end(), key.begin(), key.end());
        d.tcp(two);
        CHECK(d.x == 10 && d.y == 20 && d.presses.empty() && !d.pending);
        d.udp(3, 99, 99);  // covered by that sync
        CHECK(d.x == 10);
        auto s1 = syncedButton(30, 40, 4, 0, true);
        s1.resize(jlh::kMrc1HeaderBytes + jlh::kPointerSyncBytes);
        d.tcp(s1);
        CHECK(d.pending && d.x == 10);
        d.tcp(syncedButton(50, 60, 5, 0, true));
        CHECK(d.presses.size() == 1 && pressedAt(d.presses[0], 0, true, 50, 60));
    }
    // Pepper's review of 8f8a33b, item 5a. The viewer reconnected and
    // opened a new UDP socket (port 50001, seq from 1). The click on the
    // control connection overtakes that socket's first datagram, the move
    // to the click point. The late move is dropped, not taken as the start
    // of a new session, and the press stays where the viewer clicked.
    {
        FakeDesk d;
        d.udp(4999, 100, 100);
        d.udp(5000, 200, 200);  // the old socket's session, far ahead in seq
        d.tcp(syncedButton(500, 600, 1, 0, true, 50001));
        d.udp(1, 300, 300, 50001);  // late, from before the click
        CHECK(d.presses.size() == 1 && pressedAt(d.presses[0], 0, true, 500, 600));
        CHECK(d.x == 500 && d.y == 600);
        d.udp(2, 700, 800, 50001);  // the drag goes on
        CHECK(d.x == 700 && d.y == 800);
        d.tcp(syncedButton(700, 800, 2, 0, false, 50001));
        CHECK(d.presses.size() == 2 && pressedAt(d.presses[1], 0, false, 700, 800));
    }
    // Pepper's review of f97ad11, item 3. As above, and then a late
    // datagram from the old socket arrives after the click. It is newer in
    // the old socket's own order, so it moves the pointer (no button goes
    // down there), and the new socket's move from before the click, seq 2,
    // arriving after it, is still dropped.
    {
        FakeDesk d;
        d.udp(4999, 100, 100);
        d.udp(5000, 200, 200);                             // A, the old socket
        d.tcp(syncedButton(500, 600, 3, 0, true, 50001));  // B's mark: seq 3
        d.udp(1, 300, 300, 50001);                         // B, from before the click
        CHECK(d.x == 500 && d.y == 600);
        d.udp(5001, 250, 250);  // A, late
        CHECK(d.x == 250 && d.y == 250);
        d.udp(2, 400, 400, 50001);  // B, from before the click: dropped
        CHECK(d.x == 250 && d.y == 250);
        d.udp(4, 700, 800, 50001);  // B, after the click
        CHECK(d.x == 700 && d.y == 800);
        d.tcp(syncedButton(700, 800, 4, 0, false, 50001));
        CHECK(d.presses.size() == 2 && pressedAt(d.presses[0], 0, true, 500, 600) &&
              pressedAt(d.presses[1], 0, false, 700, 800));
    }
    // Port 0 (no MRM1 socket known): the click lands at the sync point; no
    // seq is marked.
    {
        FakeDesk d;
        d.udp(1, 100, 100);
        d.tcp(syncedButton(500, 600, 9, 0, true, 0));
        CHECK(d.presses.size() == 1 && pressedAt(d.presses[0], 0, true, 500, 600));
        d.udp(2, 300, 300);
        CHECK(d.x == 300);
    }
}

// r8 (Pepper's review of 6175b5e): one input owner (InputClaims).
// OwnerHost drives InputClaims as host_main.cpp does: an input frame is
// decoded and handed to InputClaims::frame, which admits it (taking over
// when it makes a new owner) and runs the injection, done as
// InputInjector does it, on the HeldInput it passes. Windows is a log and
// can be made to refuse ups. No connection closes unless a test closes it:
// a socket that still answers keep-alive never closes by itself.
// r9: the host's clock (now, ms) drives ping() and expire(); MRM1 moves go
// through InputClaims::udpMove; a frame the host would close the
// connection at (silenced) ends that write.
namespace {
struct OwnerHost {
    using Owner = jlh::HeldInput::Owner;
    jlh::InputClaims claims;
    // What Windows got, in order: "Kd162" key down, "Ku162", "Bd0", "Bu0",
    // "M" a move from a POINTER_SYNC; an up Windows refused ends in "!",
    // and so does a down (refuseDowns).
    std::vector<std::string> win;
    std::vector<uint16_t> keysDown;
    std::vector<uint8_t> buttonsDown;
    bool refuseUps = false;                               // SendInput takes no up
    std::set<uint16_t> refuseDowns;                       // SendInput takes no down for these keys
    size_t udpMoves = 0;                                  // MRM1 0x24 moves that went in
    size_t udpRefused = 0;                                // r9: MRM1 0x24 moves udpMove dropped
    std::vector<std::optional<jlh::InputEvent>> pending;  // serveControl's pendingSync, per connection
    jlh::InputClaims::Frame last;  // the last write, over its input frames: all admitted, any takeover, sums
    size_t replacedTotal = 0;                             // takeovers from an owner still open
    size_t dropped = 0;                                   // input frames dropped: not the owner
    size_t blocked = 0;                                   // r9: input frames dropped: an up still owed
    size_t closedSilenced = 0;                            // r9: frames the host closes a silenced owner at
    int64_t now = 0;                                      // r9: the host's clock, ms
    // r10: where the pointer is (0..65535, -1 never moved), and each button
    // down with the position it went in at: "Bd0@1000,2000".
    int px = -1, py = -1;
    std::vector<std::string> clicks;
    std::vector<std::string> ups;  // r12: each button up the owner sent, where it went in: "Bu0@1000,2000"

    std::map<Owner, uint32_t> ips;  // r11: each connection's peer address
    size_t armedOnes = 0;            // r11: liveness pings that armed a connection (heard)
    Owner open(uint32_t ip = kViewerIp) {
        const Owner o = claims.open();
        ips[o] = ip;
        return o;
    }
    bool sendKey(uint16_t v, bool down) {
        if (!down && refuseUps) {
            win.push_back("Ku" + std::to_string(v) + "!");
            return false;
        }
        if (down && refuseDowns.count(v)) {
            win.push_back("Kd" + std::to_string(v) + "!");
            return false;
        }
        win.push_back(std::string(down ? "Kd" : "Ku") + std::to_string(v));
        const auto it = std::find(keysDown.begin(), keysDown.end(), v);
        if (down && it == keysDown.end()) keysDown.push_back(v);
        if (!down && it != keysDown.end()) keysDown.erase(it);
        return true;
    }
    bool sendButton(uint8_t b, bool down) {
        if (!down && refuseUps) {
            win.push_back("Bu" + std::to_string(b) + "!");
            return false;
        }
        win.push_back(std::string(down ? "Bd" : "Bu") + std::to_string(b));
        const auto it = std::find(buttonsDown.begin(), buttonsDown.end(), b);
        if (down && it == buttonsDown.end()) buttonsDown.push_back(b);
        if (!down && it != buttonsDown.end()) buttonsDown.erase(it);
        return true;
    }
    bool keyDown(uint16_t v) const { return std::find(keysDown.begin(), keysDown.end(), v) != keysDown.end(); }
    bool buttonDown(uint8_t b) const {
        return std::find(buttonsDown.begin(), buttonsDown.end(), b) != buttonsDown.end();
    }
    bool got(std::initializer_list<const char*> want) const {
        if (win.size() != want.size()) return false;
        size_t i = 0;
        for (const char* w : want)
            if (win[i++] != w) return false;
        return true;
    }
    // InputInjector::key / button: a down goes to Windows and is claimed; an
    // up goes through HeldInput.
    bool apply(const jlh::InputEvent& e, Owner o, jlh::HeldInput& held) {
        auto upKey = [this](uint16_t v) { return sendKey(v, false); };
        auto upButton = [this](uint8_t b) { return sendButton(b, false); };
        if (e.kind == jlh::InputEvent::Kind::Key) {
            const uint16_t v = jlh::semanticToVk(e.semantic);
            if (!v) return false;
            if (!e.down) return held.releaseKey(v, o, upKey) != jlh::HeldInput::Up::Failed;
            sendKey(v, true);
            held.pressKey(v, o);
            return true;
        }
        if (e.kind == jlh::InputEvent::Kind::Button) {
            if (!e.down) {
                ups.push_back("Bu" + std::to_string(e.button) + "@" + std::to_string(px) + "," + std::to_string(py));
                return held.releaseButton(e.button, o, upButton) != jlh::HeldInput::Up::Failed;
            }
            clicks.push_back("Bd" + std::to_string(e.button) + "@" + std::to_string(px) + "," + std::to_string(py));
            sendButton(e.button, true);
            held.pressButton(e.button, o);
            return true;
        }
        if (e.kind == jlh::InputEvent::Kind::TaskManager)
            return jlh::taskManagerChord(held, [this](uint16_t v, bool down) { return sendKey(v, down); });
        if (e.kind == jlh::InputEvent::Kind::MoveNorm) {
            px = e.x;
            py = e.y;
        }
        win.push_back("M");
        return true;
    }
    // One TCP write the host reads on connection o: any number of MRC1
    // frames, taken as serveControl takes them.
    void tcp(Owner o, const std::vector<uint8_t>& bytes) {
        last = jlh::InputClaims::Frame{};
        bool any = false, all = true;
        size_t off = 0;
        while (off + jlh::kMrc1HeaderBytes <= bytes.size()) {
            const auto h = jlh::parseMrc1Header(bytes.data() + off);
            CHECK(h.has_value());
            if (!h) return;
            const uint8_t* p = bytes.data() + off + jlh::kMrc1HeaderBytes;
            off += jlh::kMrc1HeaderBytes + h->length;
            // r11: serveControl hands every frame to InputClaims::heard
            // first: the first frame says what the connection is, and a
            // valid ping after it is a liveness ping. VIDEO_CONFIG arms
            // nothing (r10 did).
            const auto hd = claims.heard(o, *h, now);
            if (hd.armed) ++armedOnes;
            if (hd.silenced) {  // a ping from a silenced owner: closed, no pong
                ++closedSilenced;
                last.admitted = false;
                return;
            }
            const auto e = jlh::decodeInput(*h, p);
            if (!e) continue;  // ping, VIDEO_CONFIG, clipboard: no part in input
            if (pending.size() <= o) pending.resize(o + 1);
            const auto f = claims.frame(
                o, ipOf(o), *e,
                [&](jlh::HeldInput& held) {
                    return jlh::stepInput(
                        pending[o], *e,
                        [&](const jlh::InputEvent& sync, const jlh::InputEvent* b) {
                            win.push_back("M");
                            px = sync.x;
                            py = sync.y;
                            return b ? apply(*b, o, held) : true;
                        },
                        [&](const jlh::InputEvent& ev) { return apply(ev, o, held); });
                },
                [this](uint16_t v) { return sendKey(v, false); }, [this](uint8_t b) { return sendButton(b, false); });
            any = true;
            all = all && f.admitted;
            last.tookOver = last.tookOver || f.tookOver;
            last.replaced += f.replaced;
            last.released += f.released;
            last.injected = f.injected;
            last.blocked = last.blocked || f.blocked;
            last.silenced = last.silenced || f.silenced;
            replacedTotal += f.replaced;
            if (f.silenced) {  // serveControl closes the connection here
                ++closedSilenced;
                last.admitted = false;
                return;
            }
            if (!f.admitted) ++dropped;
            if (f.blocked) {
                ++blocked;
                pending[o].reset();
            }
        }
        last.admitted = any && all;
        CHECK(off == bytes.size());
    }
    // r9: a ping on connection o that was not its first frame
    // (serveControl). True: o was silenced, and the host closes it.
    bool ping(Owner o) { return claims.ping(o, now); }
    // r9: one liveness check of inputRetryLoop at now.
    jlh::InputClaims::Expired expire() {
        return claims.expire(now, jlh::kLivenessTimeoutMs, [this](uint16_t v) { return sendKey(v, false); },
                             [this](uint8_t b) { return sendButton(b, false); });
    }
    // A valid MRM1 0x24 move from the viewer's UDP socket at port
    // (mrm1Listener). r9: it goes in only through InputClaims::udpMove.
    uint32_t ipOf(Owner o) const {
        const auto it = ips.find(o);
        return it == ips.end() ? kViewerIp : it->second;
    }
    jlh::InputClaims::Udp pointer(uint16_t port = kViewerPort, uint32_t ip = kViewerIp) {
        const auto r = claims.udpMove(ip, port, [] { return true; });
        if (r == jlh::InputClaims::Udp::Moved) ++udpMoves;
        else ++udpRefused;
        return r;
    }
    // r10: the same, to (nx, ny): the pointer goes there when it goes in.
    jlh::InputClaims::Udp pointerTo(uint16_t port, int nx, int ny, uint32_t ip = kViewerIp) {
        const auto r = claims.udpMove(ip, port, [&] {
            px = nx;
            py = ny;
            return true;
        });
        if (r == jlh::InputClaims::Udp::Moved) ++udpMoves;
        else ++udpRefused;
        return r;
    }
    // r10: where cursorLoop sends the shape now.
    bool cursorTo(uint16_t port, uint32_t ip = kViewerIp) const {
        const auto c = claims.cursorPeer();
        return c.named && c.ip == ip && c.port == port;
    }
    // r11: no socket gets the cursor shape now.
    bool cursorNowhere() const { return !claims.cursorPeer().named; }
    size_t close(Owner o) {
        return claims.close(o, [this](uint16_t v) { return sendKey(v, false); },
                            [this](uint8_t b) { return sendButton(b, false); });
    }
    // One round of inputRetryLoop (every 250 ms).
    size_t retry() {
        return claims.retry([this](uint16_t v) { return sendKey(v, false); },
                            [this](uint8_t b) { return sendButton(b, false); });
    }
};
// Wire semantics (keymap.hpp): 1 Control, 2 Alt, 4 Shift; letters are their own code.
std::vector<uint8_t> keyFrame(uint16_t semantic, bool down) {
    return jlh::mrc1Frame(jlh::kMsgKey, {uint8_t(down ? 1 : 0), uint8_t(semantic >> 8), uint8_t(semantic)});
}
// r11: frames in one TCP write.
std::vector<uint8_t> cat(std::initializer_list<std::vector<uint8_t>> parts) {
    std::vector<uint8_t> out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}
std::vector<uint8_t> pingFrame() { return jlh::mrc1Frame(jlh::kMsgPing, std::vector<uint8_t>(jlh::kPingPayloadBytes, 7)); }
std::vector<uint8_t> clipboardHelloFrame() { return jlh::mrc1Frame(jlh::kMsgClipboardHello, std::vector<uint8_t>{}); }
// r10: a viewer's VIDEO_CONFIG: H.264, 25 Mbit/s; hostInfo sets caps 0x08
// (r9 and later), as 0.4.x never does.
std::vector<uint8_t> videoConfigFrame(bool hostInfo) {
    return jlh::mrc1Frame(jlh::kMsgVideoConfig, {1, 1, uint8_t(hostInfo ? 0x09 : 0x01), 0, 0, 25});
}
// r10: an r9+ viewer's registration on a connection: POINTER_SYNC naming
// its socket at port, then the pointer move.
std::vector<uint8_t> registration(int nx, int ny, uint32_t seq, uint16_t port) {
    auto out = syncedButton(nx, ny, seq, 0, true, port);
    out.resize(jlh::kMrc1HeaderBytes + jlh::kPointerSyncBytes);
    const auto mv = jlh::mrc1Frame(jlh::kMsgMouseMoveNorm, {uint8_t(nx >> 8), uint8_t(nx), uint8_t(ny >> 8), uint8_t(ny)});
    out.insert(out.end(), mv.begin(), mv.end());
    return out;
}
// r10: a 0.4.x click: the button alone (MRC1 0x25), no position.
std::vector<uint8_t> plainButton(uint8_t b, bool down) {
    return jlh::mrc1Frame(jlh::kMsgMouseButtonExt, {b, uint8_t(down ? 1 : 0), 1});
}
// r10: a 0.4.x click queued for a reconnect: 0x24 with its position, then
// the button.
std::vector<uint8_t> tcpPositionedButton(int nx, int ny, uint8_t b, bool down) {
    auto out = jlh::mrc1Frame(jlh::kMsgMouseMoveNorm, {uint8_t(nx >> 8), uint8_t(nx), uint8_t(ny >> 8), uint8_t(ny)});
    const auto btn = plainButton(b, down);
    out.insert(out.end(), btn.begin(), btn.end());
    return out;
}
// r12: a 0.4.x viewer run with --mouse-move-transport tcp (0.4.1
// viewer.cpp, sendAbsolutePointer): each move is MRC1 0x24 on the control
// connection, and a press or release sends 0x24 at its point first, then
// the button: 0x25 for the left one, 0x21 for the right and middle ones.
std::vector<uint8_t> tcpMove(int nx, int ny) {
    return jlh::mrc1Frame(jlh::kMsgMouseMoveNorm, {uint8_t(nx >> 8), uint8_t(nx), uint8_t(ny >> 8), uint8_t(ny)});
}
std::vector<uint8_t> tcpButtonAt(int nx, int ny, uint8_t b, bool down) {
    return cat({tcpMove(nx, ny), b == 0 ? plainButton(0, down)
                                        : jlh::mrc1Frame(jlh::kMsgMouseButton, {b, uint8_t(down ? 1 : 0)})});
}
}  // namespace

// Pepper's review of 6175b5e, item 1, and Morris's PR-C rule (the newer
// connection wins): a newer connection's first input takes over from the
// owner at once, whatever the owner is doing. That the owner is still
// connected, still dragging over MRM1, or only just stopped does not keep
// it: being replaced is the expected outcome, and it reconnects to type
// again.
static void testOwnerTakeover() {
    using jlh::vk::LControl;
    using jlh::vk::LShift;
    {
        // A reconnect while the old connection A is still open on the host,
        // sends nothing and still answers keep-alive. A holds Ctrl and the
        // left button (a Ctrl+drag) when its network goes.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame(1, true));
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true));
        CHECK(h.keyDown(LControl) && h.buttonDown(0) && h.claims.owner() == A);
        // The viewer is on a new connection B. B opening, and a frame on it
        // that is not input, change nothing.
        const auto B = h.open();
        h.tcp(B, pingFrame());
        CHECK(h.keyDown(LControl) && h.buttonDown(0) && h.claims.owner() == A);
        // B's first action, C: Ctrl and the button go up first, so Windows
        // gets a plain C.
        h.win.clear();
        h.tcp(B, keyFrame('C', true));
        CHECK(h.last.admitted && h.last.tookOver && h.last.replaced == 1 && h.last.released == 2);
        CHECK(h.got({"Ku162", "Bu0", "Kd67"}));
        CHECK(h.claims.owner() == B && !h.claims.held().ownsAny(A) && h.claims.held().keyOwnedBy('C', B));
        // A's late frames are dropped: a Ctrl repeat claims nothing, and its
        // button up ends nothing.
        h.win.clear();
        h.tcp(A, keyFrame(1, true));
        h.tcp(A, syncedButton(1200, 1200, 2, 0, false));
        CHECK(h.dropped == 3 && h.win.empty() && !h.keyDown(LControl) && !h.claims.held().ownsAny(A));
        // A's close, whenever it comes, has nothing left to release; B's own
        // up ends B's C.
        CHECK(h.close(A) == 0 && h.win.empty() && h.claims.owner() == B);
        h.tcp(B, keyFrame('C', false));
        CHECK(h.got({"Ku67"}) && !h.claims.anyHeld() && h.retry() == 0);
    }
    {
        // The first action is a click elsewhere (POINTER_SYNC, then the
        // button): A's Ctrl and right button go up before the pointer moves.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame(1, true));
        h.tcp(A, syncedButton(1000, 1000, 1, 1, true));
        const auto B = h.open();
        h.win.clear();
        h.tcp(B, syncedButton(2000, 2000, 1, 0, true));
        CHECK(h.got({"Ku162", "Bu1", "M", "Bd0"}));
        CHECK(!h.keyDown(LControl) && !h.buttonDown(1) && h.buttonDown(0) && h.claims.owner() == B);
    }
    {
        // The viewer sends the up it owes for Ctrl first on the new
        // connection: the takeover has already sent Ctrl's up, and the owed
        // up goes to Windows as it is (nobody holds Ctrl); then V is plain.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame(1, true));
        const auto B = h.open();
        h.win.clear();
        auto both = keyFrame(1, false);
        const auto v = keyFrame('V', true);
        both.insert(both.end(), v.begin(), v.end());
        h.tcp(B, both);
        CHECK(h.got({"Ku162", "Ku162", "Kd86"}) && !h.keyDown(LControl));
    }
    {
        // A is dragging: its button went down on its TCP connection and the
        // moves come over MRM1, so A sends no new TCP frame, before or after
        // B opens. B's first input still takes over: A's button goes up, then
        // B's key goes in.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true));
        CHECK(h.last.tookOver && h.last.replaced == 0 && h.claims.owner() == A);
        for (int i = 0; i < 50; ++i) h.pointer();
        const auto B = h.open();
        for (int i = 0; i < 50; ++i) h.pointer();
        CHECK(h.buttonDown(0) && h.claims.held().buttonOwnedBy(0, A));
        h.win.clear();
        h.tcp(B, keyFrame('C', true));
        CHECK(h.last.admitted && h.last.tookOver && h.last.replaced == 1 && h.last.released == 1);
        CHECK(h.got({"Bu0", "Kd67"}) && h.claims.owner() == B && !h.claims.held().ownsAny(A));
        // A lets go and presses again: dropped. A has to reconnect.
        h.win.clear();
        h.tcp(A, syncedButton(1200, 1200, 60, 0, false));
        h.tcp(A, syncedButton(1300, 1300, 61, 0, true));
        CHECK(h.dropped == 4 && h.win.empty() && !h.buttonDown(0) && h.keyDown('C'));
    }
    {
        // A has only just stopped: it typed after B opened, its last frame a
        // moment before B's first. r7 kept such a connection; now B's first
        // input replaces it.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame(4, true));
        const auto B = h.open();
        h.tcp(A, keyFrame(4, true));  // a repeat after B opened
        h.tcp(A, keyFrame('K', true));
        h.tcp(A, keyFrame('K', false));
        h.win.clear();
        h.tcp(B, keyFrame('L', true));
        CHECK(h.last.replaced == 1 && h.last.released == 1 && h.got({"Ku160", "Kd76"}));
        CHECK(h.claims.owner() == B && !h.keyDown(LShift));
        // A's own Shift up, late: dropped; Windows had Shift's up already.
        h.win.clear();
        h.tcp(A, keyFrame(4, false));
        CHECK(h.win.empty() && h.dropped == 1);
    }
    {
        // An older connection never takes input, before or after the newest
        // owner closes; a newer one does, with nothing to replace. Clipboard
        // and ping connections are never the owner and never replaced.
        OwnerHost h;
        const auto C = h.open();
        h.tcp(C, clipboardHelloFrame());
        const auto P = h.open();
        h.tcp(P, pingFrame());
        const auto O = h.open();  // a control connection that has not sent input yet
        const auto D = h.open();
        h.tcp(D, keyFrame('Q', true));
        CHECK(h.last.tookOver && h.last.replaced == 0 && h.claims.owner() == D);
        h.win.clear();
        h.tcp(O, keyFrame('Z', true));
        CHECK(!h.last.admitted && !h.last.tookOver && h.win.empty() && h.claims.owner() == D && h.keyDown('Q'));
        h.tcp(C, clipboardHelloFrame());
        h.tcp(P, pingFrame());
        CHECK(h.claims.owner() == D && h.dropped == 1);
        CHECK(h.close(D) == 1 && h.got({"Ku81"}) && h.claims.owner() == 0);
        h.win.clear();
        h.tcp(O, keyFrame('Z', true));
        CHECK(!h.last.admitted && h.win.empty() && h.claims.owner() == 0 && h.dropped == 2);
        const auto E = h.open();
        h.tcp(E, keyFrame('E', true));
        CHECK(h.last.tookOver && h.last.replaced == 0 && h.got({"Kd69"}) && h.claims.owner() == E);
    }
    {
        // Each newer connection's first input replaces the one before: never
        // two owners.
        OwnerHost h;
        const auto A1 = h.open();
        const auto A2 = h.open();
        h.tcp(A1, keyFrame(4, true));
        h.tcp(A2, keyFrame(2, true));
        CHECK(h.last.replaced == 1 && h.got({"Kd160", "Ku160", "Kd164"}));
        const auto B = h.open();
        h.win.clear();
        h.tcp(B, keyFrame('Z', true));
        CHECK(h.last.replaced == 1 && h.got({"Ku164", "Kd90"}) && h.replacedTotal == 2);
        CHECK(h.claims.owner() == B && !h.claims.held().ownsAny(A1) && !h.claims.held().ownsAny(A2));
    }
}

// Pepper's review of 6175b5e, item 2: nothing is let go for being still. A
// button and a key held with no move, repeat or frame for 60 s stay down;
// with two connections dragging at once there is one owner, and nothing the
// other one sends cuts the owner's drag.
static void testHoldStill() {
    using jlh::vk::LShift;
    {
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true));
        h.tcp(A, keyFrame(4, true));
        h.win.clear();
        size_t released = 0;
        for (int i = 0; i < 240; ++i) released += h.retry();  // 60 s of 250 ms rounds
        CHECK(released == 0 && h.win.empty() && h.buttonDown(0) && h.keyDown(LShift));
        CHECK(h.claims.held().buttonOwnedBy(0, A) && h.claims.held().keyOwnedBy(LShift, A));
        // Its own ups let go.
        h.tcp(A, syncedButton(1000, 1000, 2, 0, false));
        h.tcp(A, keyFrame(4, false));
        CHECK(h.got({"M", "Bu0", "Ku160"}) && !h.claims.anyHeld());
    }
    {
        // A started dragging first, then B (a second viewer on the same
        // address, or the same viewer's new connection). B's press makes B
        // the owner: A's button goes up just before B's goes down. Both keep
        // moving over MRM1 for 30 s; A then lets go and presses again on its
        // connection: dropped, so B's drag is not cut. B lets go itself.
        OwnerHost h;
        const auto A = h.open();
        const auto B = h.open();
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true));
        h.pointer();
        h.win.clear();
        h.tcp(B, syncedButton(3000, 3000, 1, 0, true));
        CHECK(h.last.tookOver && h.last.replaced == 1 && h.got({"Bu0", "M", "Bd0"}));
        CHECK(h.claims.held().buttonOwnedBy(0, B) && !h.claims.held().ownsAny(A));
        h.win.clear();
        for (int i = 0; i < 120; ++i) {
            h.pointer();
            h.pointer();
            h.retry();
        }
        h.tcp(A, syncedButton(1500, 1500, 90, 0, false));
        h.tcp(A, syncedButton(1600, 1600, 91, 0, true));
        CHECK(h.win.empty() && h.buttonDown(0) && h.claims.held().buttonOwnedBy(0, B) && h.dropped == 4);
        h.tcp(B, syncedButton(3500, 3500, 95, 0, false));
        CHECK(h.got({"M", "Bu0"}) && !h.claims.anyHeld());
    }
    {
        // The other order: B, the newer, drags first; A's press comes later.
        // A opened before the owner, so its press is dropped and B's drag
        // goes on.
        OwnerHost h;
        const auto A = h.open();
        const auto B = h.open();
        h.tcp(B, syncedButton(3000, 3000, 1, 0, true));
        h.win.clear();
        h.tcp(A, syncedButton(1000, 1000, 1, 2, true));
        h.tcp(A, syncedButton(1000, 1000, 2, 0, false));
        CHECK(h.win.empty() && h.dropped == 4 && h.claims.owner() == B && h.buttonDown(0) && !h.buttonDown(2));
        CHECK(h.claims.held().buttonOwnedBy(0, B));
    }
}

// Pepper's review of 6175b5e, item 3: admission, takeover and injection are
// one step (InputClaims::frame). A's frame is admitted while A is the owner
// and is still going in (a slow SendInput) when B's first frame comes on
// another thread. B's takeover waits for A's frame, so it releases what
// A's frame pressed, and nothing of A's is left. In 6175b5e admission and
// injection were apart: B's takeover ran in between, found nothing to
// release, and A's press stayed recorded for a replaced connection.
static void testAdmitInjectOrder() {
    for (int round = 0; round < 2; ++round) {  // a button, then a key
        jlh::InputClaims claims;
        std::mutex winMutex;
        std::vector<std::string> win;
        auto log = [&](const std::string& s) {
            std::lock_guard<std::mutex> g(winMutex);
            win.push_back(s);
        };
        auto upKey = [&](uint16_t v) {
            log("Ku" + std::to_string(v));
            return true;
        };
        auto upButton = [&](uint8_t b) {
            log("Bu" + std::to_string(b));
            return true;
        };
        const auto A = claims.open();
        const auto B = claims.open();
        jlh::InputEvent press;  // a down: no up is owed here, so nothing blocks it
        press.kind = jlh::InputEvent::Kind::Key;
        press.down = true;
        CHECK(claims.frame(A, kViewerIp, press, [](jlh::HeldInput&) { return true; }, upKey, upButton)
                  .tookOver);  // A owns input
        std::atomic<bool> aInside{false}, bCalling{false}, bDone{false};
        bool bDoneDuringA = true;
        jlh::InputClaims::Frame fa, fb;
        std::thread ta([&] {
            fa = claims.frame(
                A, kViewerIp, press,
                [&](jlh::HeldInput& held) {
                    aInside = true;
                    while (!bCalling) std::this_thread::yield();
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // B has every chance to run
                    bDoneDuringA = bDone.load();
                    if (round == 0) {
                        log("Bd0");
                        held.pressButton(0, A);
                    } else {
                        log("Kd162");
                        held.pressKey(jlh::vk::LControl, A);
                    }
                    return true;
                },
                upKey, upButton);
        });
        while (!aInside) std::this_thread::yield();
        std::thread tb([&] {
            bCalling = true;
            fb = claims.frame(
                B, kViewerIp, press,
                [&](jlh::HeldInput& held) {
                    log("Kd67");
                    held.pressKey('C', B);
                    return true;
                },
                upKey, upButton);
            bDone = true;
        });
        ta.join();
        tb.join();
        CHECK(fa.admitted && !fa.tookOver && !bDoneDuringA);
        CHECK(fb.admitted && fb.tookOver && fb.replaced == 1 && fb.released == 1);
        const char* down = round == 0 ? "Bd0" : "Kd162";
        const char* up = round == 0 ? "Bu0" : "Ku162";
        CHECK(win.size() == 3 && win[0] == down && win[1] == up && win[2] == "Kd67");
        const auto held = claims.held();
        CHECK(!held.ownsAny(A) && !held.buttonHeld(0) && !held.keyHeld(jlh::vk::LControl) &&
              held.keyOwnedBy('C', B));
        // A's next frame: dropped before inject.
        bool called = false;
        const auto late = claims.frame(
            A, kViewerIp, press,
            [&](jlh::HeldInput&) {
                called = true;
                return true;
            },
            upKey, upButton);
        CHECK(!late.admitted && !called && claims.owner() == B);
    }
}

// Pepper's review of 6175b5e, item 4: an up Windows did not take stays
// recorded with no owner, and each retry round (every 250 ms) sends it again
// until Windows takes it, however it was let go: a close, a takeover, the
// owner's own up. What a connection holds is left alone.
static void testRetryFailedUp() {
    using jlh::vk::LControl;
    {
        // A closes holding the left button; Windows refuses the up, and
        // again on the next round; the round after, it takes it.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true));
        h.refuseUps = true;
        h.win.clear();
        CHECK(h.close(A) == 0 && h.got({"Bu0!"}) && h.buttonDown(0));
        CHECK(h.claims.held().buttonHeld(0) && !h.claims.held().buttonOwnedBy(0, A));
        CHECK(h.retry() == 0 && h.got({"Bu0!", "Bu0!"}) && h.buttonDown(0));
        h.refuseUps = false;
        h.win.clear();
        CHECK(h.retry() == 1 && h.got({"Bu0"}) && !h.buttonDown(0) && !h.claims.anyHeld());
        CHECK(h.retry() == 0 && h.got({"Bu0"}));  // nothing left to send
    }
    {
        // r9 (Pepper's review of 0d74abe, item 3): a takeover whose ups
        // Windows refuses. B is the owner, but its C does not go in while
        // A's Ctrl may still be down on Windows (r8 put it in: Ctrl+C), nor
        // does anything else of B's but an up. The rounds send A's Ctrl and
        // right button up until Windows takes them; then B's next C goes in.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame(1, true));
        h.tcp(A, syncedButton(1000, 1000, 1, 1, true));
        const auto B = h.open();
        h.refuseUps = true;
        h.win.clear();
        h.tcp(B, keyFrame('C', true));
        CHECK(h.last.tookOver && h.last.replaced == 1 && h.last.released == 0 && h.last.blocked &&
              !h.last.injected);
        CHECK(h.got({"Ku162!", "Bu1!"}) && h.keyDown(LControl) && h.buttonDown(1) && !h.keyDown('C'));
        CHECK(h.claims.owner() == B && !h.claims.held().keyHeld('C'));
        // Still refused: a repeat of C, a click and a move are dropped too.
        h.win.clear();
        CHECK(h.retry() == 0 && h.got({"Ku162!", "Bu1!"}));
        h.win.clear();
        h.tcp(B, keyFrame('C', true));
        h.tcp(B, syncedButton(2000, 2000, 1, 0, true));
        CHECK(h.win.empty() && h.blocked == 4 && !h.keyDown('C') && !h.buttonDown(0));
        h.refuseUps = false;
        h.win.clear();
        CHECK(h.retry() == 2 && h.got({"Ku162", "Bu1"}) && !h.keyDown(LControl) && !h.buttonDown(1));
        CHECK(!h.claims.anyHeld());
        h.win.clear();
        h.tcp(B, keyFrame('C', true));
        CHECK(h.last.injected && !h.last.blocked && h.got({"Kd67"}) && h.claims.held().keyOwnedBy('C', B));
    }
    {
        // The owner's own up, refused: the next round sends it.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame('X', true));
        h.refuseUps = true;
        h.tcp(A, keyFrame('X', false));
        CHECK(h.keyDown('X') && h.claims.held().keyHeld('X') && !h.claims.held().keyOwnedBy('X', A));
        h.refuseUps = false;
        h.win.clear();
        CHECK(h.retry() == 1 && h.got({"Ku88"}) && !h.claims.anyHeld());
        // r9: the same key pressed again before the round is dropped (an up
        // is owed); the round sends the up; the next press goes in.
        h.refuseUps = true;
        h.tcp(A, keyFrame('Y', true));
        h.tcp(A, keyFrame('Y', false));
        h.refuseUps = false;
        h.win.clear();
        h.tcp(A, keyFrame('Y', true));
        CHECK(h.last.blocked && h.win.empty() && h.keyDown('Y') && !h.claims.held().keyOwnedBy('Y', A));
        CHECK(h.retry() == 1 && h.got({"Ku89"}) && !h.keyDown('Y') && !h.claims.anyHeld());
        h.win.clear();
        h.tcp(A, keyFrame('Y', true));
        CHECK(h.got({"Kd89"}) && h.claims.held().keyOwnedBy('Y', A));
    }
}

// r9 (Pepper's review of 0d74abe, item 1): a hung viewer app. Its OS still
// answers keep-alive, so TCP keeps the connection; its UI thread's pings
// stop. An armed owner (one that has sent a ping after its first frame)
// that goes kLivenessTimeoutMs without one loses ownership and what it
// holds; one that keeps pinging while it holds still keeps it; one that
// never pinged (an older viewer) keeps the r8 rules.
static void testLiveness() {
    using jlh::vk::LControl;
    using jlh::vk::LShift;
    const int64_t T = jlh::kLivenessTimeoutMs;
    {
        // A holds Ctrl and the left button (a Ctrl+drag), pinging once a
        // second; at t = 2 s its UI hangs. Nothing goes while 5 s have not
        // passed since the last ping; the first check after that lets go.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, pingFrame());  // the startup ping: the first frame, not counted (no h.ping)
        h.tcp(A, keyFrame(1, true));
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true));
        for (h.now = 0; h.now <= 2000; h.now += 1000) CHECK(!h.ping(A));
        h.win.clear();
        for (h.now = 2250; h.now <= 2000 + T; h.now += 250) CHECK(h.expire().owner == 0);
        CHECK(h.win.empty() && h.keyDown(LControl) && h.buttonDown(0) && h.claims.owner() == A);
        h.now = 2000 + T + 250;
        const auto x = h.expire();
        CHECK(x.owner == A && x.silentMs == T + 250 && x.released == 2);
        CHECK(h.got({"Ku162", "Bu0"}) && !h.keyDown(LControl) && !h.buttonDown(0) && !h.claims.anyHeld());
        CHECK(h.claims.owner() == 0 && h.expire().owner == 0);
        // Its UDP drag no longer moves the pointer.
        CHECK(h.pointer() == jlh::InputClaims::Udp::NotOwner && h.udpMoves == 0);
        // The app comes back: its next frame, input or ping, closes it.
        h.win.clear();
        h.tcp(A, keyFrame('C', true));
        CHECK(h.last.silenced && h.closedSilenced == 1 && h.win.empty() && !h.claims.anyHeld());
        CHECK(h.ping(A));
        // It reconnects: the new connection's first input makes it the
        // owner, with nothing to replace. The old one closes with nothing.
        const auto B = h.open();
        h.tcp(B, keyFrame('C', true));
        CHECK(h.last.tookOver && h.last.replaced == 0 && h.got({"Kd67"}) && h.claims.owner() == B);
        CHECK(h.close(A) == 0 && h.claims.owner() == B && h.got({"Kd67"}));
        // B never pinged: never expires.
        h.now += 60'000;
        CHECK(h.expire().owner == 0 && h.claims.owner() == B && h.keyDown('C'));
    }
    {
        // Still for 60 s, holding Shift and the left button, pinging once a
        // second: nothing is let go (checks every 250 ms).
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true));
        h.tcp(A, keyFrame(4, true));
        h.win.clear();
        for (h.now = 0; h.now <= 60'000; h.now += 250) {
            if (h.now % 1000 == 0) CHECK(!h.ping(A));
            CHECK(h.expire().owner == 0);
            h.retry();
        }
        CHECK(h.win.empty() && h.buttonDown(0) && h.keyDown(LShift) && h.claims.owner() == A);
        CHECK(h.claims.held().buttonOwnedBy(0, A) && h.claims.held().keyOwnedBy(LShift, A));
        // Pings 4.9 s apart (lost and late ones): still kept.
        CHECK(!h.ping(A));
        for (int i = 0; i < 5; ++i) {
            h.now += T - 100;
            CHECK(h.expire().owner == 0);
            CHECK(!h.ping(A));
        }
        CHECK(h.win.empty() && h.claims.owner() == A);
        h.tcp(A, syncedButton(1000, 1000, 2, 0, false));
        h.tcp(A, keyFrame(4, false));
        CHECK(h.got({"M", "Bu0", "Ku160"}) && !h.claims.anyHeld());
    }
    {
        // An older viewer: one ping, its startup ping, as the first frame,
        // and none after. Holding Ctrl for 60 s with no frame at all: kept
        // (the r8 rule). A ping-only connection that pings and stops (the
        // launch screen) changes nothing for the owner either.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, pingFrame());  // first frame: not counted
        h.tcp(A, keyFrame(1, true));
        const auto P = h.open();
        h.tcp(P, pingFrame());
        CHECK(!h.ping(P));  // P's second ping arms P, which is never the owner
        h.win.clear();
        for (h.now = 0; h.now <= 60'000; h.now += 250) CHECK(h.expire().owner == 0);
        CHECK(h.win.empty() && h.keyDown(LControl) && h.claims.owner() == A);
        CHECK(!h.ping(P) && h.claims.owner() == A);
        h.tcp(A, keyFrame(1, false));
        CHECK(h.got({"Ku162"}) && !h.claims.anyHeld());
    }
    {
        // An armed owner whose ups Windows refuses on expiry: they are
        // retried like any other, and nothing new goes in meanwhile.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame(1, true));
        CHECK(!h.ping(A));
        h.refuseUps = true;
        h.now = T + 1;
        h.win.clear();
        CHECK(h.expire().released == 0 && h.got({"Ku162!"}) && h.keyDown(LControl));
        const auto B = h.open();
        h.tcp(B, keyFrame('C', true));
        CHECK(h.last.tookOver && h.last.blocked && h.got({"Ku162!"}) && !h.keyDown('C'));
        h.refuseUps = false;
        CHECK(h.retry() == 1 && !h.keyDown(LControl));
        h.win.clear();
        h.tcp(B, keyFrame('C', true));
        CHECK(h.got({"Kd67"}));
    }
}

// r9 (Pepper's review of 0d74abe, item 2): MRM1 moves go in only from the
// input owner's own UDP socket, the one its POINTER_SYNC named. A replaced
// viewer's late datagrams do not move the pointer; the new owner's drag
// does.
static void testPointerOwner() {
    using Udp = jlh::InputClaims::Udp;
    constexpr uint16_t kA = 50000, kB = 50001;
    {
        OwnerHost h;
        const auto A = h.open();
        // No owner yet: no UDP move, whatever the connection has sent (r14:
        // a 0.4.x viewer's hover neither).
        CHECK(h.pointer(kA) == Udp::NotOwner);
        h.tcp(A, cat({pingFrame(), videoConfigFrame(false)}));
        CHECK(h.pointer(kA) == Udp::NotOwner && h.cursorNowhere());
        // r14: an owner that named no socket (0.4.x) takes no UDP move from
        // any socket.
        h.tcp(A, keyFrame('Q', true));
        CHECK(h.claims.owner() == A && h.pointer(kA) == Udp::LegacyOff && h.pointer(kB) == Udp::LegacyOff);
        CHECK(h.udpMoves == 0 && h.cursorNowhere());
        h.tcp(A, keyFrame('Q', false));
        // A's click names its socket: A drags over MRM1.
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true, kA));
        h.udpMoves = 0;
        CHECK(h.pointer(kA) == Udp::Moved && h.pointer(kA) == Udp::Moved && h.udpMoves == 2);
        CHECK(h.pointer(kB) == Udp::NotOwner);  // another socket: B, not the owner yet
        // B (another viewer, its own socket) takes over with a pointer move:
        // the registration the viewer sends, POINTER_SYNC then the move, on
        // its control connection.
        const auto B = h.open();
        auto reg = syncedButton(3000, 3000, 7, 0, true, kB);
        reg.resize(jlh::kMrc1HeaderBytes + jlh::kPointerSyncBytes);
        const auto mv = jlh::mrc1Frame(jlh::kMsgMouseMoveNorm, {uint8_t(3000 >> 8), uint8_t(3000 & 0xff),
                                                               uint8_t(3000 >> 8), uint8_t(3000 & 0xff)});
        reg.insert(reg.end(), mv.begin(), mv.end());
        h.win.clear();
        h.tcp(B, reg);
        CHECK(h.last.tookOver && h.last.replaced == 1 && h.got({"Bu0", "M", "M"}) && h.claims.owner() == B);
        // A's datagrams, late or still coming: dropped. B's drag goes in.
        h.udpMoves = h.udpRefused = 0;
        for (int i = 0; i < 20; ++i) {
            CHECK(h.pointer(kA) == Udp::NotOwner);
            CHECK(h.pointer(kB) == Udp::Moved);
        }
        CHECK(h.udpMoves == 20 && h.udpRefused == 20);
        h.tcp(B, syncedButton(3100, 3100, 30, 0, true, kB));
        CHECK(h.pointer(kB) == Udp::Moved && h.pointer(kA) == Udp::NotOwner && h.buttonDown(0));
        h.tcp(B, syncedButton(3500, 3500, 31, 0, false, kB));
        // A's frames on its connection are dropped as in r8, and its own
        // POINTER_SYNC does not name its socket again.
        h.tcp(A, syncedButton(1200, 1200, 2, 0, true, kA));
        CHECK(!h.last.admitted && h.pointer(kA) == Udp::NotOwner && h.pointer(kB) == Udp::Moved);
        // B closes: no owner, no UDP move from anyone.
        h.close(B);
        CHECK(h.pointer(kB) == Udp::NotOwner && h.pointer(kA) == Udp::NotOwner);
    }
    {
        // The same viewer reconnects its control connection and keeps its
        // UDP socket: the new connection names it again (its registration)
        // before UDP moves go in; until then they are dropped.
        OwnerHost h;
        const auto A1 = h.open();
        h.tcp(A1, syncedButton(1000, 1000, 1, 0, true, kA));
        h.tcp(A1, syncedButton(1000, 1000, 1, 0, false, kA));
        CHECK(h.pointer(kA) == Udp::Moved);
        const auto A2 = h.open();
        h.tcp(A2, keyFrame('Z', true));  // takes over; names nothing
        CHECK(h.claims.owner() == A2 && h.pointer(kA) == Udp::LegacyOff);
        auto reg = syncedButton(1500, 1500, 9, 0, true, kA);
        reg.resize(jlh::kMrc1HeaderBytes + jlh::kPointerSyncBytes);
        const auto mv = jlh::mrc1Frame(jlh::kMsgMouseMoveNorm, {5, 220, 5, 220});
        reg.insert(reg.end(), mv.begin(), mv.end());
        h.tcp(A2, reg);
        CHECK(h.pointer(kA) == Udp::Moved);
        // Port 0 (a position that went by TCP) names nothing new: the named
        // socket stays.
        h.tcp(A2, syncedButton(1600, 1600, 0, 1, true, 0));
        CHECK(h.pointer(kA) == Udp::Moved && h.pointer(kB) == Udp::NotOwner);
    }
    {
        // While an up is owed, the owner's own UDP moves are dropped too.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true, kA));
        h.refuseUps = true;
        h.tcp(A, syncedButton(1000, 1000, 2, 0, false, kA));
        CHECK(h.pointer(kA) == Udp::UpPending && h.udpMoves == 0);
        h.refuseUps = false;
        CHECK(h.retry() == 1 && h.pointer(kA) == Udp::Moved);
    }
}

// r9 (Pepper's review of 0d74abe, item 3): while an up Windows did not take
// is owed, only key and button ups go in; every other frame is dropped (not
// kept for later), and Task Manager's chord does not go.
static void testUpPending() {
    using jlh::vk::LShift;
    {
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame('X', true));
        h.tcp(A, keyFrame(4, true));
        h.tcp(A, syncedButton(1000, 1000, 1, 1, true));
        h.refuseUps = true;
        h.tcp(A, keyFrame('X', false));  // refused: X's up is owed
        h.refuseUps = false;
        CHECK(h.keyDown('X') && h.claims.held().keyHeld('X') && !h.claims.held().keyOwnedBy('X', A));
        h.win.clear();
        h.tcp(A, keyFrame('Z', true));                                                  // a down
        h.tcp(A, jlh::mrc1Frame(jlh::kMsgMouseMoveNorm, {1, 0, 1, 0}));                 // a move
        h.tcp(A, jlh::mrc1Frame(jlh::kMsgMouseMoveRel, {0, 5, 0, 5}));                  // a relative move
        h.tcp(A, jlh::mrc1Frame(jlh::kMsgMouseScroll, {0, 0, 0, 120}));                 // a wheel
        h.tcp(A, syncedButton(2000, 2000, 2, 0, true));                                 // a click (2 frames)
        h.tcp(A, jlh::mrc1Frame(jlh::kMsgForceQuitOpen, std::vector<uint8_t>{}));       // Task Manager
        CHECK(h.win.empty() && h.blocked == 7 && h.dropped == 0 && !h.pending[A]);
        // Ups go in: they can only let go.
        h.tcp(A, keyFrame(4, false));
        h.tcp(A, syncedButton(1000, 1000, 3, 1, false));
        CHECK(h.got({"Ku160", "Bu1"}) && !h.keyDown(LShift) && !h.buttonDown(1) && h.blocked == 8);
        // (the click up's POINTER_SYNC was dropped: the up goes in where
        // the pointer is)
        h.win.clear();
        CHECK(h.retry() == 1 && h.got({"Ku88"}) && !h.claims.anyHeld());
        h.win.clear();
        h.tcp(A, keyFrame('Z', true));
        CHECK(h.got({"Kd90"}) && h.claims.held().keyOwnedBy('Z', A));
    }
}

// r10 (Pepper's review of f919167, item 1): the liveness timer starts
// before the first input: a viewer that hangs right after start-up with a
// key down loses it 5 s later, and its connection is closed then. r11
// (Pepper's review of 5880264, item 1): the timer starts at the liveness
// ping this viewer sends as its start-up connection is adopted, before any
// input, not at the capability exchange.
static void testStartupHang() {
    using jlh::vk::LControl;
    const int64_t T = jlh::kLivenessTimeoutMs;
    {
        // Hangs right after start-up: this viewer's start-up ping (its first
        // frame, not counted), VIDEO_CONFIG asking for HOST_INFO and the
        // liveness ping as the connection is adopted, at t = 0; Ctrl goes
        // down at once, and the UI hangs.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, pingFrame());
        h.tcp(A, videoConfigFrame(true));
        h.tcp(A, pingFrame());
        CHECK(h.claims.armed(A));
        h.now = 10;
        h.tcp(A, keyFrame(1, true));
        CHECK(h.claims.owner() == A && h.keyDown(LControl));
        h.win.clear();
        for (h.now = 250; h.now <= T; h.now += 250) CHECK(h.expire().owner == 0);
        CHECK(h.win.empty() && h.keyDown(LControl) && !jlh::stopLiveRead(true, h.claims, A));
        h.now = T + 250;
        const auto x = h.expire();
        CHECK(x.owner == A && x.silentMs == T + 250 && x.released == 1);
        CHECK(h.got({"Ku162"}) && !h.keyDown(LControl) && h.claims.owner() == 0);
        // Its reader stops now (serveControl closes it), with no frame from it.
        CHECK(jlh::stopLiveRead(true, h.claims, A));
        CHECK(h.close(A) == 0 && !h.claims.silenced(A));
        const auto B = h.open();
        h.tcp(B, keyFrame('C', true));
        CHECK(h.last.tookOver && h.last.replaced == 0 && h.claims.owner() == B && h.got({"Ku162", "Kd67"}));
    }
    {
        // The same with a press and a drag: the button goes down with its
        // POINTER_SYNC, the drag comes over MRM1, then the hang.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, pingFrame());
        h.tcp(A, videoConfigFrame(true));
        h.tcp(A, pingFrame());
        h.tcp(A, syncedButton(1000, 1000, 1, 0, true));
        CHECK(h.pointer() == jlh::InputClaims::Udp::Moved && h.buttonDown(0));
        h.now = T;
        CHECK(h.expire().owner == 0 && h.buttonDown(0));
        h.now = T + 250;
        CHECK(h.expire().owner == A && !h.buttonDown(0) && jlh::stopLiveRead(true, h.claims, A));
        CHECK(h.pointer() == jlh::InputClaims::Udp::NotOwner);
    }
    {
        // Pings count as before; a later VIDEO_CONFIG does not move the time
        // (the worker sends one on a new connection; it is not the UI).
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, pingFrame());
        h.tcp(A, videoConfigFrame(true));
        h.tcp(A, pingFrame());
        h.tcp(A, keyFrame(1, true));
        h.now = 1000;
        CHECK(!h.ping(A));
        h.now = 1000 + T;
        h.tcp(A, videoConfigFrame(true));
        CHECK(h.expire().owner == 0);
        h.now = 1000 + T + 250;
        CHECK(h.expire().owner == A && !h.keyDown(LControl));
    }
    {
        // 0.4.x: its VIDEO_CONFIG never asks for HOST_INFO and it never
        // pings after start-up: not armed, so Ctrl held for 60 s with no
        // frame stays down and the connection stays open (the r8 rule).
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, pingFrame());
        h.tcp(A, videoConfigFrame(false));
        h.tcp(A, keyFrame(1, true));
        h.win.clear();
        for (h.now = 0; h.now <= 60'000; h.now += 250) CHECK(h.expire().owner == 0);
        CHECK(h.win.empty() && h.keyDown(LControl) && h.claims.owner() == A);
        CHECK(!jlh::stopLiveRead(true, h.claims, A));
    }
    {
        // An armed connection that never sends input (a read-only view) is
        // never the owner: the owner is not touched, and it is not closed for
        // its silence.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame(1, true));
        const auto R = h.open();
        h.tcp(R, pingFrame());
        h.tcp(R, videoConfigFrame(true));
        h.tcp(R, pingFrame());
        CHECK(h.claims.armed(R));
        for (h.now = 0; h.now <= 60'000; h.now += 250) CHECK(h.expire().owner == 0);
        CHECK(h.claims.owner() == A && h.keyDown(LControl) && !jlh::stopLiveRead(true, h.claims, R));
        // The host shutting down stops every reader.
        CHECK(jlh::stopLiveRead(false, h.claims, A));
    }
}

namespace {
void closeHandle(jlh::SocketHandle s) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}
bool sendAllOn(jlh::SocketHandle s, const std::vector<uint8_t>& b) {
    size_t off = 0;
    while (off < b.size()) {
        const auto r = send(s, reinterpret_cast<const char*>(b.data() + off), int(b.size() - off), 0);
        if (r <= 0) return false;
        off += size_t(r);
    }
    return true;
}
template <class Pred>
bool waitFor(Pred&& done, int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}
}  // namespace

// r10 (Pepper's review of f919167, item 1), on a real loopback socket: the
// reader of a live connection as serveControl runs it (readMrc1FrameUntil
// with stopLiveRead) stops as soon as expire silences the owner, though the
// viewer sends nothing more. The connection is closed and its slot comes
// back then, not at a next frame that a hung viewer never sends.
static void testSilencedConnectionCloses() {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        CHECK(false);
        return;
    }
    const jlh::SocketHandle bad = INVALID_SOCKET;
    int len = sizeof(sockaddr_in);
#else
    const jlh::SocketHandle bad = -1;
    socklen_t len = sizeof(sockaddr_in);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const jlh::SocketHandle ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const jlh::SocketHandle cl = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    jlh::SocketHandle sv = bad;
    if (ls != bad && cl != bad && bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && listen(ls, 1) == 0 &&
        getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len) == 0 &&
        connect(cl, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0)
        sv = accept(ls, nullptr, nullptr);
    if (ls != bad) closeHandle(ls);
    CHECK(sv != bad);
    if (sv == bad) {
        if (cl != bad) closeHandle(cl);
        return;
    }
    jlh::ConnectionSlots slots;
    CHECK(slots.tryAcquire(1) == jlh::ConnectionSlots::Taken::Ok);  // the listener took one for this connection
    slots.authenticated(1);
    OwnerHost h;
    const auto A = h.open();
    std::atomic<bool> running{true}, finished{false};
    std::atomic<int> frames{0}, how{-1};
    std::thread reader([&] {
        jlh::Mrc1Header hdr;
        std::vector<uint8_t> payload;
        for (;;) {
            const auto r = jlh::readMrc1FrameUntil(sv, hdr, payload, jlh::kReadSliceMs,
                                                   [&] { return jlh::stopLiveRead(running.load(), h.claims, A); });
            if (r != jlh::ReadResult::Ok) {
                how = int(r);
                break;
            }
            ++frames;
        }
        closeHandle(sv);  // serveControl's Release: the socket, then the place
        slots.release(1, false);
        finished = true;
    });
    // The viewer's start-up (r11: with the liveness ping as the connection
    // is adopted), then Ctrl down; the host's claims take the same bytes.
    const auto startup = cat({pingFrame(), videoConfigFrame(true), pingFrame(), keyFrame(1, true)});
    CHECK(sendAllOn(cl, startup));
    h.tcp(A, startup);
    CHECK(waitFor([&] { return frames.load() == 4; }, 5000));
    // The UI hangs: nothing more comes. Not silenced yet: still open.
    std::this_thread::sleep_for(std::chrono::milliseconds(4 * jlh::kReadSliceMs));
    CHECK(!finished.load() && slots.inUse() == 1);
    h.now = jlh::kLivenessTimeoutMs + 250;
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(h.expire().owner == A && !h.keyDown(jlh::vk::LControl));
    const bool closed = waitFor([&] { return finished.load(); }, 2000);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(closed && how.load() == int(jlh::ReadResult::Stopped) && slots.inUse() == 0);
    if (closed) {
        CHECK(ms < 1000);  // one read slice (50 ms) in practice
        char b = 0;
        CHECK(recv(cl, &b, 1, 0) <= 0);  // the viewer sees the host close
    }
    running = false;  // shutting down stops the reader in any case
    reader.join();
    CHECK(h.close(A) == 0);  // serveControl's done
    closeHandle(cl);
#ifdef _WIN32
    WSACleanup();
#endif
}

// H2 r14 (Pepper's review of 524e4d1): a viewer that sends no POINTER_SYNC
// (0.4.x, or a build with the 8-byte 0x27 of 8f8a33b) moves the pointer by
// TCP only. With no owner no UDP move goes in (NotOwner), an owner that
// named no socket takes none from any socket (LegacyOff), and no cursor
// shape is sent for either. r10 to r13 took such a viewer's UDP moves when
// the host judged the socket to be its own; that rule is gone
// (host_protocol.hpp, InputClaims). An r9+ viewer is not affected.
static void testLegacyUdpOff() {
    using Udp = jlh::InputClaims::Udp;
    using Clicks = std::vector<std::string>;
    constexpr uint16_t kOld = 50000, kNew = 50001, kOther = 50002;
    const auto startup = cat({pingFrame(), videoConfigFrame(false)});  // a 0.4.x viewer's session connection
    {
        // A fresh 0.4.x viewer alone on its PC, run without the tcp flag:
        // its hover and drag move nothing and get no cursor shape; its
        // clicks go in where the host's pointer is.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, startup);
        CHECK(h.pointerTo(kOld, 1000, 2000) == Udp::NotOwner && h.px == -1 && h.cursorNowhere());
        h.tcp(A, plainButton(0, true));
        CHECK(h.last.tookOver && h.claims.owner() == A && h.clicks == Clicks{"Bd0@-1,-1"});
        for (int i = 1; i <= 10; ++i) CHECK(h.pointerTo(kOld, 1000 + 100 * i, 2000) == Udp::LegacyOff);
        CHECK(h.px == -1 && h.udpMoves == 0 && h.buttonDown(0) && h.cursorNowhere());
        h.tcp(A, plainButton(0, false));
        CHECK(!h.claims.anyHeld() && h.pointerTo(kOld, 3000, 3000) == Udp::LegacyOff && h.cursorNowhere());
        // No other socket either, on its address or another one.
        CHECK(h.pointerTo(kOther, 3000, 3000) == Udp::LegacyOff);
        CHECK(h.pointerTo(kOld, 3000, 3000, kViewerIp + 1) == Udp::LegacyOff && h.px == -1);
        // Its clipboard and file connections change nothing (H5: the host
        // serves both apart from InputClaims; here only their first frames).
        const auto C = h.open();
        h.tcp(C, clipboardHelloFrame());
        const auto F = h.open();
        h.tcp(F, jlh::mrc1Frame(jlh::kMsgFileHello, std::vector<uint8_t>{}));
        CHECK(h.claims.owner() == A);
        CHECK(h.pointerTo(kOld, 3100, 3100) == Udp::LegacyOff && h.px == -1 && h.cursorNowhere());
        // 0.4.x is never armed: it keeps the r8 rules.
        h.now = 60'000;
        CHECK(h.expire().owner == 0 && h.claims.owner() == A);
    }
    {
        // Two fresh 0.4.x viewers on two machines hover with no owner:
        // neither moves the pointer or gets the shape (r10 to r13: the
        // latest to move did).
        OwnerHost h;
        const auto A = h.open(kViewerIp);
        h.tcp(A, startup);
        const auto B = h.open(kViewerIp + 1);
        h.tcp(B, startup);
        CHECK(h.pointerTo(kOld, 1000, 1000) == Udp::NotOwner);
        CHECK(h.pointerTo(kOther, 2000, 2000, kViewerIp + 1) == Udp::NotOwner);
        CHECK(h.px == -1 && h.cursorNowhere());
    }
    {
        // An r9+ viewer takes over from a 0.4.x owner on the same PC: the
        // socket it names moves the pointer and gets the shape; the 0.4.x
        // viewer's datagrams, still coming, change neither.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, startup);
        h.tcp(A, plainButton(0, true));
        CHECK(h.pointerTo(kOld, 1000, 1000) == Udp::LegacyOff && h.buttonDown(0));
        const auto B = h.open();
        h.tcp(B, cat({pingFrame(), videoConfigFrame(true)}));
        h.win.clear();
        h.tcp(B, registration(4000, 4000, 5, kNew));
        CHECK(h.last.tookOver && h.last.replaced == 1 && h.got({"Bu0", "M", "M"}) && h.claims.owner() == B);
        CHECK(h.px == 4000 && h.cursorTo(kNew));
        const auto c0 = h.claims.cursorPeer();
        for (int i = 0; i < 20; ++i) {
            CHECK(h.pointerTo(kOld, 1300 + i, 1300) == Udp::NotOwner);
            CHECK(h.pointerTo(kNew, 4000 + i, 4000) == Udp::Moved);
        }
        CHECK(h.px == 4019 && h.cursorTo(kNew) && h.claims.cursorPeer().gen == c0.gen);
        h.tcp(B, syncedButton(4100, 4100, 40, 0, true, kNew));
        CHECK(h.clicks.back() == "Bd0@4100,4100");
        h.tcp(B, syncedButton(4100, 4100, 41, 0, false, kNew));
        h.close(B);
        CHECK(h.pointerTo(kOld, 1400, 1400) == Udp::NotOwner && h.pointerTo(kNew, 4200, 4200) == Udp::NotOwner);
        CHECK(h.px == 4100 && h.cursorNowhere());
    }
    {
        // A 0.4.x viewer takes over from an r9+ owner (here one that went
        // quiet and expired): no socket moves the pointer under it, and no
        // shape is sent.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, cat({pingFrame(), videoConfigFrame(true), pingFrame()}));
        CHECK(h.claims.armed(A));
        h.tcp(A, registration(1000, 1000, 1, kNew));
        CHECK(h.pointerTo(kNew, 1100, 1100) == Udp::Moved && h.cursorTo(kNew));
        h.now = jlh::kLivenessTimeoutMs + 250;
        CHECK(h.expire().owner == A);
        CHECK(h.pointerTo(kNew, 1200, 1200) == Udp::NotOwner && h.cursorNowhere());
        const auto B = h.open();
        h.tcp(B, startup);
        h.tcp(B, plainButton(0, true));
        CHECK(h.claims.owner() == B && h.clicks.back() == "Bd0@1100,1100");
        CHECK(h.pointerTo(kNew, 1300, 1300) == Udp::LegacyOff && h.pointerTo(kOld, 1900, 1900) == Udp::LegacyOff);
        CHECK(h.px == 1100 && h.cursorNowhere());
        h.close(A);
        CHECK(h.pointerTo(kOld, 2000, 2000) == Udp::LegacyOff && h.px == 1100 && h.cursorNowhere());
        h.tcp(B, plainButton(0, false));
        CHECK(!h.claims.anyHeld());
    }
    {
        // A 0.4.x viewer's control connection reconnects, keeping its UDP
        // socket: the click it queued for the reconnect carries its position
        // (by TCP), so it goes in there; the socket moves nothing, before
        // or after the old connection closes.
        OwnerHost h;
        const auto A1 = h.open();
        h.tcp(A1, startup);
        h.tcp(A1, plainButton(0, true));
        h.tcp(A1, plainButton(0, false));
        const auto A2 = h.open();
        h.tcp(A2, tcpPositionedButton(1600, 1600, 0, true));
        CHECK(h.last.tookOver && h.claims.owner() == A2 && h.clicks.back() == "Bd0@1600,1600");
        CHECK(h.pointerTo(kOld, 1700, 1700) == Udp::LegacyOff && h.px == 1600 && h.cursorNowhere());
        CHECK(h.close(A1) == 0);
        CHECK(h.pointerTo(kOld, 1800, 1800) == Udp::LegacyOff && h.px == 1600 && h.cursorNowhere());
        h.tcp(A2, plainButton(0, false));
        CHECK(!h.claims.anyHeld());
    }
    {
        // An r9+ owner whose first POINTER_SYNC named no socket (port 0: a
        // click queued for its reconnect) takes no UDP move until it names
        // one, then only from that one. A closed 0.4.x viewer's socket on
        // the same address moves nothing throughout.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, startup);
        h.tcp(A, plainButton(0, true));
        h.tcp(A, plainButton(0, false));
        h.close(A);
        const auto B = h.open();
        h.tcp(B, syncedButton(2000, 2000, 0, 0, true, 0));
        CHECK(h.claims.owner() == B && h.clicks.back() == "Bd0@2000,2000");
        CHECK(h.pointerTo(kOld, 1100, 1100) == Udp::NotOwner && h.px == 2000 && h.cursorNowhere());
        h.tcp(B, registration(2100, 2100, 1, kNew));
        CHECK(h.pointerTo(kNew, 2200, 2200) == Udp::Moved && h.px == 2200 && h.cursorTo(kNew));
        CHECK(h.pointerTo(kOld, 1200, 1200) == Udp::NotOwner && h.px == 2200 && h.cursorTo(kNew));
        h.tcp(B, syncedButton(2200, 2200, 2, 0, false, kNew));
        CHECK(!h.claims.anyHeld());
    }
    {
        // The 8-byte 0x27 of 8f8a33b (never released) shares cap 0x20 with
        // the 10-byte form. The host drops a 0x27 of any other length whole
        // (decodeInput; serveControl counts it as malformed and reads on),
        // so a viewer built from 8f8a33b is a 0.4.x viewer here: its click
        // goes in where the host's pointer is, and its UDP moves nothing.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, startup);
        CHECK(h.pointerTo(kOld, 1000, 1000) == Udp::NotOwner);
        auto click8 = jlh::mrc1Frame(jlh::kMsgPointerSync, {0x0b, 0xb8, 0x0b, 0xb8, 0, 0, 0, 1});  // 3000,3000 seq 1
        const auto down = plainButton(0, true);
        click8.insert(click8.end(), down.begin(), down.end());
        const auto hd = jlh::parseMrc1Header(click8.data());
        CHECK(hd && hd->length == 8 && !jlh::decodeInput(*hd, click8.data() + jlh::kMrc1HeaderBytes));
        h.tcp(A, click8);
        CHECK(h.claims.owner() == A && h.clicks == Clicks{"Bd0@-1,-1"});
        CHECK(h.pointerTo(kOld, 1100, 1100) == Udp::LegacyOff && h.px == -1 && h.cursorNowhere() && h.buttonDown(0));
        h.tcp(A, plainButton(0, false));
        CHECK(!h.claims.anyHeld());
    }
}

// r10 (Pepper's review of f919167, item 3): the cursor shape goes only to
// the socket the host takes moves from. A replaced viewer's late
// datagrams do not take it: the new owner keeps getting shapes, from the
// same sequence (gen unchanged).
static void testCursorDestination() {
    constexpr uint16_t kOld = 50000, kNew = 50001;
    {
        OwnerHost h;
        CHECK(!h.claims.cursorPeer().named);  // nobody: nothing is sent
        const auto A = h.open();
        h.tcp(A, pingFrame());
        h.pointerTo(kOld, 1000, 1000);
        h.tcp(A, plainButton(0, true));
        h.pointerTo(kOld, 1100, 1100);
        CHECK(h.cursorNowhere());  // r14: a 0.4.x owner (or a hover) gets no shape
        const auto B = h.open();
        h.tcp(B, registration(4000, 4000, 5, kNew));
        const auto c0 = h.claims.cursorPeer();
        CHECK(h.cursorTo(kNew));
        for (int i = 0; i < 10; ++i) h.pointerTo(kOld, 1200 + i, 1200);
        CHECK(h.cursorTo(kNew) && h.claims.cursorPeer().gen == c0.gen);
        h.pointerTo(kNew, 4100, 4100);
        CHECK(h.cursorTo(kNew) && h.claims.cursorPeer().gen == c0.gen);
        // B's click and A's close change nothing either.
        h.tcp(B, syncedButton(4200, 4200, 9, 0, true, kNew));
        h.close(A);
        h.pointerTo(kOld, 1300, 1300);
        CHECK(h.cursorTo(kNew) && h.claims.cursorPeer().gen == c0.gen);
    }
    {
        // An r9+ owner and an older H2 viewer's late datagram from another
        // socket on the same address: the same.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, registration(1000, 1000, 1, kOld));
        const auto B = h.open();
        h.tcp(B, registration(2000, 2000, 1, kNew));
        const auto c0 = h.claims.cursorPeer();
        h.pointerTo(kOld, 1100, 1100);
        CHECK(h.cursorTo(kNew) && h.claims.cursorPeer().gen == c0.gen);
    }
}

// r11 (Pepper's review of 5880264, item 1): only a liveness ping arms a
// connection (a valid 4-byte ping that is not its first frame). The
// current viewer sends one before its first input; 0.4.x never does, and
// neither do the H2 r1-r8 dev viewers, so neither has input released for
// want of pings. VIDEO_CONFIG and its HOST_INFO cap arm nothing.
static void testLivenessOptIn() {
    using jlh::vk::LControl;
    {
        // 0.4.x: its start-up ping (the first frame) and VIDEO_CONFIG, its
        // clipboard connection, then Ctrl and the left button held for
        // 60 s with no ping: nothing is released, and both go up when the
        // viewer lets go.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, cat({pingFrame(), videoConfigFrame(false)}));
        const auto Clip = h.open();
        h.tcp(Clip, clipboardHelloFrame());
        CHECK(!h.claims.armed(A) && h.armedOnes == 0);
        h.tcp(A, keyFrame(1, true));
        h.tcp(A, plainButton(0, true));
        CHECK(h.claims.owner() == A && h.keyDown(LControl) && h.buttonDown(0));
        for (h.now = 250; h.now <= 60'000; h.now += 250) CHECK(h.expire().owner == 0);
        CHECK(h.claims.owner() == A && h.keyDown(LControl) && h.buttonDown(0) && h.closedSilenced == 0);
        h.tcp(A, plainButton(0, false));
        h.tcp(A, keyFrame(1, false));
        CHECK(!h.keyDown(LControl) && !h.buttonDown(0) && !h.claims.anyHeld());
    }
    {
        // A 0.4.x reconnect whose first frame is the queued click, held
        // past the liveness timeout: not released.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, tcpPositionedButton(1000, 1000, 0, true));
        h.now = 3 * jlh::kLivenessTimeoutMs;
        CHECK(h.expire().owner == 0 && h.buttonDown(0) && !h.claims.armed(A));
    }
    {
        // An H2 r1-r8 dev viewer (not released, not supported): HOST_INFO
        // asked for, no liveness ping. r10 armed it and released its held
        // key 5 s in; now it is left alone like 0.4.x.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, cat({pingFrame(), videoConfigFrame(true)}));
        h.tcp(A, keyFrame(1, true));
        CHECK(!h.claims.armed(A));
        h.now = 3 * jlh::kLivenessTimeoutMs;
        CHECK(h.expire().owner == 0 && h.keyDown(LControl));
    }
    {
        // This build's viewer: start-up ping, VIDEO_CONFIG asking for
        // HOST_INFO, the ping as the startup socket is adopted. It is armed
        // before its first input; it holds Ctrl while pinging each second,
        // and Ctrl goes up 5 s after its last ping.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, cat({pingFrame(), videoConfigFrame(true), pingFrame()}));
        CHECK(h.claims.armed(A) && h.armedOnes == 1);
        h.tcp(A, keyFrame(1, true));
        for (h.now = 1000; h.now <= 30'000; h.now += 1000) {
            CHECK(!h.ping(A));
            CHECK(h.expire().owner == 0);
        }
        CHECK(h.keyDown(LControl));
        h.now = 30'000 + jlh::kLivenessTimeoutMs;
        CHECK(h.expire().owner == 0 && h.keyDown(LControl));
        h.now += 1;
        CHECK(h.expire().owner == A && !h.keyDown(LControl));
        CHECK(h.ping(A));  // silenced: the host closes it at its next ping
    }
    {
        // Its reconnect worker: two pings, then the queued input, in one
        // write. The second ping arms the connection before the input.
        OwnerHost h;
        const auto B = h.open();
        h.tcp(B, cat({pingFrame(), pingFrame(), keyFrame(1, true)}));
        CHECK(h.claims.armed(B) && h.armedOnes == 1 && h.keyDown(LControl));
        h.now = jlh::kLivenessTimeoutMs + 1;
        CHECK(h.expire().owner == B && !h.keyDown(LControl));
    }
    {
        // A reconnect that renegotiates: VIDEO_CONFIG first, then the two
        // pings, then input. Both pings count; it is armed once.
        OwnerHost h;
        const auto B = h.open();
        h.tcp(B, cat({videoConfigFrame(true), pingFrame(), pingFrame(), keyFrame(1, true)}));
        CHECK(h.claims.armed(B) && h.armedOnes == 1 && h.keyDown(LControl));
    }
    {
        // A ping of any other size (the Mac host ignores those) arms
        // nothing.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, cat({pingFrame(), jlh::mrc1Frame(jlh::kMsgPing, std::vector<uint8_t>(8, 7)),
                      jlh::mrc1Frame(jlh::kMsgPing, std::vector<uint8_t>{}), keyFrame(1, true)}));
        CHECK(!h.claims.armed(A) && h.armedOnes == 0);
        h.now = 3 * jlh::kLivenessTimeoutMs;
        CHECK(h.expire().owner == 0 && h.keyDown(LControl));
    }
}

// r12 (Pepper's review of 9f803c6, item 1): the host cannot switch a 0.4.x
// viewer to TCP moves; its user starts it with --mouse-move-transport tcp
// (README; r14: always, with this host). Its moves then come on its
// control connection, in order with its clicks, so presses, drags and
// releases go in where they were made, whatever the UDP side does. It
// opens no MRM1 socket then (0.4.1 udp_plan.hpp), so it gets no cursor
// shape.
static void testLegacyTcpMoves() {
    using Udp = jlh::InputClaims::Udp;
    constexpr uint16_t kA = 50000, kC = 50002;
    const auto startup = cat({pingFrame(), videoConfigFrame(false)});
    {
        // Same address: 0.4.x viewer A (no flag) is connected and hovering
        // (r14: its hover moves nothing); viewer B on the same PC runs with
        // tcp.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, startup);
        CHECK(h.pointerTo(kA, 1000, 1000) == Udp::NotOwner && h.px == -1);
        const auto B = h.open();
        h.tcp(B, startup);
        // B's first move takes input (any input frame does) and goes in.
        h.tcp(B, tcpMove(2000, 2000));
        CHECK(h.claims.owner() == B && h.px == 2000 && h.py == 2000);
        CHECK(h.pointerTo(kA, 1100, 1100) == Udp::LegacyOff && h.px == 2000 && h.cursorNowhere());
        // A drag: press, moves (A's hover between them changes nothing),
        // release.
        h.tcp(B, tcpButtonAt(2500, 2600, 0, true));
        CHECK(h.clicks.back() == "Bd0@2500,2600" && h.buttonDown(0));
        CHECK(h.pointerTo(kA, 1200, 1200) == Udp::LegacyOff);
        h.tcp(B, tcpMove(2800, 2900));
        CHECK(h.pointerTo(kA, 1300, 1300) == Udp::LegacyOff && h.px == 2800 && h.py == 2900);
        h.tcp(B, tcpMove(3000, 3100));
        h.tcp(B, tcpButtonAt(3200, 3300, 0, false));
        CHECK(h.ups.back() == "Bu0@3200,3300" && !h.buttonDown(0));
        // A right click (0x21) and a double click.
        h.tcp(B, tcpButtonAt(4000, 4100, 1, true));
        h.tcp(B, tcpButtonAt(4000, 4100, 1, false));
        CHECK(h.clicks.back() == "Bd1@4000,4100" && h.ups.back() == "Bu1@4000,4100");
        h.tcp(B, cat({tcpButtonAt(5000, 5000, 0, true), tcpButtonAt(5000, 5000, 0, false), tcpButtonAt(5000, 5000, 0, true),
                      tcpButtonAt(5000, 5000, 0, false)}));
        CHECK(h.clicks.size() == 4 && h.clicks.back() == "Bd0@5000,5000" && h.ups.back() == "Bu0@5000,5000");
        CHECK(!h.claims.anyHeld() && h.cursorNowhere());
        // A quits: B alone; A's late datagrams still change nothing.
        h.close(A);
        CHECK(h.pointerTo(kA, 1400, 1400) == Udp::LegacyOff && h.px == 5000 && h.cursorNowhere());
        h.tcp(B, tcpButtonAt(6000, 6100, 0, true));
        h.tcp(B, tcpButtonAt(6200, 6300, 0, false));
        CHECK(h.clicks.back() == "Bd0@6000,6100" && h.ups.back() == "Bu0@6200,6300");
    }
    {
        // 0.4.x viewer A run without the flag: its UDP moves nothing (r14).
        // Its user quits it and starts it again with tcp (A2, same address).
        // A's old socket and a stray one (kC) go on sending.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, startup);
        h.tcp(A, plainButton(0, true));
        CHECK(h.pointerTo(kA, 1000, 1000) == Udp::LegacyOff && h.px == -1 && h.cursorNowhere());
        CHECK(h.pointerTo(kC, 5000, 5000) == Udp::LegacyOff && h.px == -1 && h.cursorNowhere());
        h.tcp(A, plainButton(0, false));
        h.close(A);
        const auto A2 = h.open();
        h.tcp(A2, startup);
        h.tcp(A2, tcpMove(1500, 1500));
        CHECK(h.claims.owner() == A2 && h.px == 1500);
        h.tcp(A2, tcpButtonAt(1600, 1700, 0, true));
        CHECK(h.clicks.back() == "Bd0@1600,1700");
        CHECK(h.pointerTo(kC, 5100, 5100) == Udp::LegacyOff && h.pointerTo(kA, 1100, 1100) == Udp::LegacyOff);
        CHECK(h.px == 1600 && h.py == 1700 && h.cursorNowhere());
        h.tcp(A2, tcpMove(2000, 2100));
        CHECK(h.pointerTo(kC, 5200, 5200) == Udp::LegacyOff && h.px == 2000 && h.py == 2100);
        h.tcp(A2, tcpButtonAt(2200, 2300, 0, false));
        CHECK(h.ups.back() == "Bu0@2200,2300" && !h.claims.anyHeld() && h.cursorNowhere());
        // Its control connection reconnects (the old one still open): the
        // click queued for it carries its position, as every tcp click does.
        const auto A3 = h.open();
        h.tcp(A3, tcpButtonAt(3000, 3000, 0, true));
        CHECK(h.claims.owner() == A3 && h.clicks.back() == "Bd0@3000,3000");
        h.close(A2);
        h.tcp(A3, tcpMove(3500, 3600));
        h.tcp(A3, tcpButtonAt(3700, 3800, 0, false));
        CHECK(h.ups.back() == "Bu0@3700,3800" && !h.claims.anyHeld() && h.cursorNowhere());
    }
}

// H2 r14 (Pepper's review of 524e4d1, host_protocol.hpp:1040 and :1246): a
// 0.4.x viewer whose control connection never completed a session with
// this host keeps sending MRM1 from its socket. Its late datagrams, the
// first one above all, never move the pointer and never change where the
// cursor shape goes, whoever is connected from its address then: a viewer
// hovering, a 0.4.x viewer that clicked, one run with tcp, or an r9+
// viewer. r13 took such a first datagram as a lone session connection's
// (its known limit). r13's own case, a session connection that closed, is
// here too.
static void testNoSessionLateUdp() {
    using Udp = jlh::InputClaims::Udp;
    constexpr uint16_t kA = 50000, kB = 50001, kNew = 50002;
    const auto same = [](const jlh::InputClaims::CursorPeer& a, const jlh::InputClaims::CursorPeer& b) {
        return a.named == b.named && a.ip == b.ip && a.port == b.port && a.gen == b.gen;
    };
    {
        // Nothing connected: A's datagram moves nothing.
        OwnerHost h;
        CHECK(h.pointerTo(kA, 1000, 1000) != Udp::Moved && h.px == -1 && h.cursorNowhere());
    }
    // How viewer A's control connection failed: this host never accepted
    // one (A ran before a host restart, or met a full slot table); one was
    // accepted and closed with no frame; one sent its start-up ping and
    // closed; one sent its start-up ping and hangs, still open; (r13's
    // case) a session connection that closed.
    enum { NeverAccepted, NoFrame, PingOnly, PingStillOpen, SessionClosed };
    // Then viewer B starts on the same PC (its preflight: one ping, then
    // closed) and its session connection: still hovering (no input yet), a
    // 0.4.x click, run with tcp (a press at 3000,3000), or an r9+ viewer
    // that names its socket.
    enum { Hover, LegacyClick, TcpFlag, Synced };
    for (int failed = NeverAccepted; failed <= SessionClosed; ++failed) {
        for (int then = Hover; then <= Synced; ++then) {
            const int failuresBefore = gFailures;
            OwnerHost h;
            if (failed != NeverAccepted) {
                const auto A = h.open();
                if (failed == PingOnly || failed == PingStillOpen) h.tcp(A, pingFrame());
                if (failed == SessionClosed) h.tcp(A, cat({pingFrame(), videoConfigFrame(false)}));
                if (failed != PingStillOpen) h.close(A);
            }
            const auto P = h.open();
            h.tcp(P, pingFrame());
            h.close(P);
            const auto B = h.open();
            h.tcp(B, cat({pingFrame(), videoConfigFrame(then == Synced)}));
            if (then == LegacyClick) h.tcp(B, plainButton(0, true));
            if (then == TcpFlag) h.tcp(B, tcpButtonAt(3000, 3000, 0, true));
            if (then == Synced) h.tcp(B, registration(4000, 4000, 1, kNew));
            CHECK(then == Synced ? h.cursorTo(kNew) : h.cursorNowhere());
            const int px = h.px, py = h.py;
            const auto before = h.claims.cursorPeer();
            // A's first datagram comes now, late, then more of them.
            for (int i = 0; i < 5; ++i) {
                CHECK(h.pointerTo(kA, 1000 + i, 1000 + i) != Udp::Moved);
                CHECK(h.px == px && h.py == py && same(h.claims.cursorPeer(), before));
            }
            CHECK(h.udpMoves == 0);
            // B's own socket: only the one an r9+ viewer named moves the
            // pointer. The host cannot tell a 0.4.x viewer's from A's.
            if (then == Synced) {
                CHECK(h.pointerTo(kNew, 4100, 4100) == Udp::Moved && h.px == 4100 && same(h.claims.cursorPeer(), before));
                CHECK(h.pointerTo(kA, 1100, 1100) != Udp::Moved && h.px == 4100 && h.cursorTo(kNew));
            } else {
                CHECK(h.pointerTo(kB, 2000, 2000) != Udp::Moved && h.px == px && same(h.claims.cursorPeer(), before));
            }
            // B's press and release go in where B made them (by TCP), or for
            // a 0.4.x click, where the host's pointer is.
            if (then == LegacyClick) {
                CHECK(h.clicks.back() == "Bd0@-1,-1");
                h.tcp(B, plainButton(0, false));
            }
            if (then == TcpFlag) {
                h.tcp(B, tcpMove(3200, 3300));
                CHECK(h.pointerTo(kA, 1100, 1100) != Udp::Moved && h.px == 3200 && h.py == 3300);
                h.tcp(B, tcpButtonAt(3400, 3500, 0, false));
                CHECK(h.clicks.back() == "Bd0@3000,3000" && h.ups.back() == "Bu0@3400,3500");
            }
            CHECK(h.claims.owner() == (then == Hover ? 0 : B) && !h.claims.anyHeld());
            if (gFailures != failuresBefore) std::printf("  (testNoSessionLateUdp: failed=%d then=%d)\n", failed, then);
        }
    }
}

// r9 (Pepper's review of 0d74abe, item 3): Task Manager's Ctrl+Shift+Esc.
static void testTaskManagerChord() {
    using jlh::vk::Escape;
    using jlh::vk::LControl;
    using jlh::vk::LShift;
    {
        // Clean: the chord down and up, in order.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, jlh::mrc1Frame(jlh::kMsgForceQuitOpen, std::vector<uint8_t>{}));
        CHECK(h.last.injected && h.got({"Kd162", "Kd160", "Kd27", "Ku27", "Ku160", "Ku162"}) && !h.claims.anyHeld());
    }
    {
        // A held key whose up Windows refuses: no chord at all (it would be
        // a different chord); the up is retried.
        OwnerHost h;
        const auto A = h.open();
        h.tcp(A, keyFrame('C', true));
        h.refuseUps = true;
        h.win.clear();
        h.tcp(A, jlh::mrc1Frame(jlh::kMsgForceQuitOpen, std::vector<uint8_t>{}));
        CHECK(!h.last.injected && h.got({"Ku67!"}) && h.keyDown('C'));
        h.refuseUps = false;
        CHECK(h.retry() == 1 && !h.claims.anyHeld());
    }
    {
        // Shift's down refused: Ctrl comes back up and Esc never goes
        // (never Ctrl+Esc).
        OwnerHost h;
        const auto A = h.open();
        h.refuseDowns = {LShift};
        h.tcp(A, jlh::mrc1Frame(jlh::kMsgForceQuitOpen, std::vector<uint8_t>{}));
        CHECK(!h.last.injected && h.got({"Kd162", "Kd160!", "Ku162"}) && !h.keyDown(LControl) && !h.claims.anyHeld());
    }
    {
        // The chord's ups refused: they are owed and retried, and nothing
        // new goes in until they are taken.
        OwnerHost h;
        const auto A = h.open();
        h.refuseUps = true;
        h.tcp(A, jlh::mrc1Frame(jlh::kMsgForceQuitOpen, std::vector<uint8_t>{}));
        CHECK(!h.last.injected && h.got({"Kd162", "Kd160", "Kd27", "Ku27!", "Ku160!", "Ku162!"}));
        const auto held = h.claims.held();
        CHECK(held.keyHeld(Escape) && held.keyHeld(LShift) && held.keyHeld(LControl) && !held.ownsAny(A));
        h.refuseUps = false;
        h.win.clear();
        h.tcp(A, keyFrame('C', true));
        CHECK(h.last.blocked && h.win.empty());
        CHECK(h.retry() == 3 && h.keysDown.empty() && !h.claims.anyHeld());
        h.win.clear();
        h.tcp(A, keyFrame('C', true));
        CHECK(h.got({"Kd67"}));
    }
}

static void testAnnexB() {
    const std::vector<uint8_t> header{0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0xce};
    std::vector<uint8_t> idr{0, 0, 0, 1, 0x65, 0x88, 0x84};
    jlh::ensureParameterSets(idr, header);
    const auto t = jlh::annexBNalTypes(idr.data(), idr.size());
    CHECK(t.size() == 3 && t[0] == 7 && t[1] == 8 && t[2] == 5);
    std::vector<uint8_t> p{0, 0, 1, 0x41, 0x9a};
    jlh::ensureParameterSets(p, header);
    CHECK(p.size() == 5);  // not a keyframe: unchanged
    jlh::ensureParameterSets(idr, header);
    CHECK(jlh::annexBNalTypes(idr.data(), idr.size()).size() == 3);  // already has SPS
}

static void testColor() {
    int w = 0, h = 0;
    jlh::fitEven(3840, 2160, 1920, 1080, w, h);
    CHECK(w == 1920 && h == 1080);
    jlh::fitEven(1366, 768, 1920, 1080, w, h);
    CHECK(w == 1366 && h == 768);
    jlh::fitEven(1025, 767, 1920, 1080, w, h);
    CHECK(w == 1024 && h == 766);
    jlh::fitEven(2560, 1600, 1920, 1080, w, h);
    CHECK(w == 1728 && h == 1080);

    // 2x2 of one colour: BT.709 limited-range values.
    auto one = [](uint8_t r, uint8_t g, uint8_t b, int& y, int& cb, int& cr) {
        std::vector<uint8_t> src(16);
        for (int i = 0; i < 4; ++i) { src[size_t(i) * 4] = b; src[size_t(i) * 4 + 1] = g; src[size_t(i) * 4 + 2] = r; src[size_t(i) * 4 + 3] = 255; }
        uint8_t dst[6];
        jlh::bgraToNv12(src.data(), 2, 2, 8, dst, 2, 2);
        y = dst[0]; cb = dst[4]; cr = dst[5];
        return dst[0] == dst[1] && dst[1] == dst[2] && dst[2] == dst[3];
    };
    int y, cb, cr;
    CHECK(one(255, 255, 255, y, cb, cr) && y == 235 && cb == 128 && cr == 128);
    CHECK(one(0, 0, 0, y, cb, cr) && y == 16 && cb == 128 && cr == 128);
    CHECK(one(255, 0, 0, y, cb, cr) && y == 63 && cb == 102 && cr == 240);
    CHECK(one(0, 255, 0, y, cb, cr) && y == 173 && cb == 42 && cr == 26);
    CHECK(one(0, 0, 255, y, cb, cr) && y == 32 && cb == 240 && cr == 118);

    // Downscale picks pixels from the whole source.
    std::vector<uint8_t> src(size_t(8) * 4 * 4, 0);
    for (int x = 4; x < 8; ++x)
        for (int yy = 0; yy < 4; ++yy) for (int k = 0; k < 3; ++k) src[size_t(yy) * 32 + size_t(x) * 4 + size_t(k)] = 255;
    uint8_t dst[6];
    jlh::bgraToNv12(src.data(), 8, 4, 32, dst, 2, 2);
    CHECK(dst[0] == 16 && dst[1] == 235 && dst[2] == 16 && dst[3] == 235);
}

// ------------------------------------------------------------------ H4 audio

// The host's MRA1 v2 against the viewer's parser and constants.
static void testMra1Layout() {
    namespace ha = jlh::audio;
    namespace va = jl::audio;
    CHECK(ha::kHeaderBytes == va::kHeaderBytes && ha::kMaxOpusPayload == va::kMaxOpusPayload);
    CHECK(ha::kVersionOpus == va::kVersionOpus && ha::kFlagRestart == va::kFlagRestart);
    CHECK(ha::kRequestEnable == va::kRequestEnable && ha::kRequestOpus == va::kRequestOpus);
    CHECK(ha::kFramesPerPacket == va::kOpusFramesPerPacket && ha::kSampleRate == va::kSampleRate &&
          ha::kChannels == va::kChannels);

    const uint8_t opus[3] = {0xF8, 0xFF, 0xFE};
    uint8_t pkt[ha::kMaxPacketBytes];
    size_t n = ha::writeMra1Opus(pkt, sizeof(pkt), 0xA1B2C3D4u, 0x0102030405060708ull, ha::kFlagRestart, 480, opus, 3);
    CHECK(n == 23);
    const uint8_t head[20] = {'M', 'R', 'A', '1', 2, 0x01, 0xA1, 0xB2, 0xC3, 0xD4,
                              1, 2, 3, 4, 5, 6, 7, 8, 0x01, 0xE0};
    CHECK(std::memcmp(pkt, head, 20) == 0 && std::memcmp(pkt + 20, opus, 3) == 0);
    va::Mra1Packet p;
    CHECK(va::parseMra1(pkt, n, p));
    CHECK(p.version == 2 && p.flags == 1 && p.seq == 0xA1B2C3D4u && p.captureUs == 0x0102030405060708ull &&
          p.frames == 480 && p.payloadBytes == 3 && p.payload == pkt + 20);

    // Payload limits: empty and over 1275 bytes are never written; 1275 is.
    std::vector<uint8_t> big(ha::kMaxOpusPayload + 1, 0x55);
    CHECK(ha::writeMra1Opus(pkt, sizeof(pkt), 1, 0, 0, 480, big.data(), 0) == 0);
    CHECK(ha::writeMra1Opus(pkt, sizeof(pkt), 1, 0, 0, 480, big.data(), big.size()) == 0);
    n = ha::writeMra1Opus(pkt, sizeof(pkt), 1, 0, 0, 480, big.data(), ha::kMaxOpusPayload);
    CHECK(n == ha::kMaxPacketBytes && va::parseMra1(pkt, n, p) && p.payloadBytes == ha::kMaxOpusPayload);
    CHECK(ha::writeMra1Opus(pkt, 22, 1, 0, 0, 480, opus, 3) == 0);  // no room
}

// RMS of one channel of interleaved stereo s16, dBFS.
static double channelDb(const std::vector<int16_t>& pcm, size_t fromFrame, size_t toFrame, int ch) {
    double sum = 0;
    for (size_t i = fromFrame; i < toFrame; ++i) {
        const double v = pcm[i * 2 + size_t(ch)] / 32768.0;
        sum += v * v;
    }
    const size_t n = toFrame - fromFrame;
    return jlh::audio::LevelMeter::dbfs(n ? std::sqrt(sum / double(n)) : 0);
}

// Feeds `packets` (MRA1 datagrams) one per 10 ms into the viewer's jitter
// buffer and plays 480 frames after each, as the viewer's output would.
static std::vector<int16_t> playThroughViewer(jl::audio::JitterBuffer& jb,
                                              const std::vector<std::vector<uint8_t>>& packets) {
    std::vector<int16_t> out;
    int16_t buf[480 * 2];
    for (const auto& d : packets) {
        jl::audio::Mra1Packet p;
        CHECK(jl::audio::parseMra1(d.data(), d.size(), p));
        jb.push(p, p.captureUs + 30'000);
        jb.pull(buf, 480);
        out.insert(out.end(), buf, buf + 960);
    }
    return out;
}

// One second of a tone (left 1 kHz at -6 dBFS peak, right 500 Hz at
// -18 dBFS peak), handed over in uneven blocks as WASAPI does, comes out of
// the viewer's Opus decoder at the same level on the same side.
static void testAudioPipelineThroughViewer() {
    namespace ha = jlh::audio;
    const size_t total = 48000;
    std::vector<int16_t> pcm(total * 2);
    const double pi = 3.14159265358979323846;
    for (size_t i = 0; i < total; ++i) {
        pcm[i * 2] = int16_t(std::lround(0.5 * 32767 * std::sin(2 * pi * 1000 * double(i) / 48000)));
        pcm[i * 2 + 1] = int16_t(std::lround(0.125 * 32767 * std::sin(2 * pi * 500 * double(i) / 48000)));
    }
    ha::Pipeline pipe;
    std::string err;
    CHECK(pipe.open(err));
    CHECK(pipe.lookaheadFrames() > 0 && pipe.lookaheadFrames() < 1000);
    pipe.setFirstSeq(0xFFFFFFF0u);  // wraps on the way
    CHECK(pipe.restartPending());
    std::vector<std::vector<uint8_t>> packets;
    const uint64_t t0 = 5'000'000;
    const size_t blocks[] = {441, 97, 1000, 13, 480, 960, 7, 2001};
    size_t done = 0, b = 0;
    uint64_t payload = 0;
    while (done < total) {
        const size_t f = std::min(blocks[b++ % (sizeof(blocks) / sizeof(blocks[0]))], total - done);
        pipe.push(pcm.data() + done * 2, f, t0 + uint64_t(done) * 1'000'000 / 48000, false,
                  [&](const uint8_t* d, size_t m) {
                      packets.emplace_back(d, d + m);
                      payload += m - ha::kHeaderBytes;
                  });
        done += f;
    }
    CHECK(packets.size() == 100 && pipe.packets() == 100 && pipe.encodeErrors() == 0);
    CHECK(pipe.payloadBytes() == payload && pipe.takeWindowPayloadBytes() == payload &&
          pipe.takeWindowPayloadBytes() == 0);
    CHECK(!pipe.restartPending() && pipe.lastSeq() == 0xFFFFFFF0u + 100u);
    for (size_t k = 0; k < packets.size(); ++k) {
        jl::audio::Mra1Packet p;
        const auto& d = packets[k];
        if (!jl::audio::parseMra1(d.data(), d.size(), p)) {
            CHECK(false);
            continue;
        }
        CHECK(p.version == 2 && p.frames == 480);
        CHECK(p.seq == uint32_t(0xFFFFFFF0u + 1u + uint32_t(k)));
        CHECK(p.flags == (k == 0 ? 0x01 : 0x00));
        CHECK(p.captureUs == t0 + uint64_t(k) * 10'000);
        CHECK(opus_packet_get_nb_channels(p.payload) == 2);
        CHECK(opus_packet_get_nb_samples(p.payload, opus_int32(p.payloadBytes), 48000) == 480);
    }
    const auto lvl = pipe.takeLevel();
    CHECK(lvl.frames == total && std::fabs(lvl.peakDb - (-6.02)) < 0.1);
    CHECK(pipe.takeLevel().frames == 0);

    jl::audio::JitterBuffer jb;
    const auto out = playThroughViewer(jb, packets);
    const auto st = jb.stats();
    CHECK(st.codec == 2 && st.packetFrames == 480 && st.packetsRx == 100);
    CHECK(st.decodeErrors == 0 && st.lost == 0 && st.late == 0 && st.underruns == 0 && st.resets == 0 &&
          st.plcFrames == 0);
    // Skip the prebuffer and the codec delay at the start, the buffered tail at the end.
    const double l = channelDb(out, 9600, 43200, 0), r = channelDb(out, 9600, 43200, 1);
    const double wantL = 20 * std::log10(0.5 / std::sqrt(2.0)), wantR = 20 * std::log10(0.125 / std::sqrt(2.0));
    CHECK(std::fabs(l - wantL) < 1.0);
    CHECK(std::fabs(r - wantR) < 1.0);
    std::printf("audio loopback packets=%zu opus_bytes=%llu kbps=%.0f decoded_l=%.2f dBFS (want %.2f) "
                "decoded_r=%.2f dBFS (want %.2f)\n",
                packets.size(), (unsigned long long)payload, double(payload) * 8 / 1000, l, wantL, r, wantR);
}

// A discontinuity drops the partial packet, starts the encoder over and
// flags the next packet, which makes the viewer resync; silence (no
// device) is encoded and plays as silence.
static void testAudioRestart() {
    namespace ha = jlh::audio;
    ha::Pipeline pipe;
    std::string err;
    CHECK(pipe.open(err));
    pipe.setFirstSeq(41);
    std::vector<int16_t> tone(2000 * 2);
    for (size_t i = 0; i < 2000; ++i) tone[i * 2] = tone[i * 2 + 1] = int16_t((i % 48) < 24 ? 8000 : -8000);
    std::vector<std::vector<uint8_t>> packets;
    auto emit = [&](const uint8_t* d, size_t m) { packets.emplace_back(d, d + m); };
    pipe.push(tone.data(), 700, 1'000'000, false, emit);  // one packet, 220 frames left over
    CHECK(packets.size() == 1);
    pipe.push(tone.data(), 300, 2'000'000, true, emit);  // the 220 go; 300 pending from 2 s
    CHECK(packets.size() == 1 && pipe.restartPending());
    pipe.push(tone.data() + 600, 180, 2'006'250, false, emit);
    CHECK(packets.size() == 2);
    pipe.push(tone.data(), 480, 2'010'000, false, emit);
    CHECK(packets.size() == 3);
    std::vector<jl::audio::Mra1Packet> p(packets.size());
    for (size_t k = 0; k < packets.size(); ++k) CHECK(jl::audio::parseMra1(packets[k].data(), packets[k].size(), p[k]));
    CHECK(p[0].seq == 42 && p[0].flags == 1 && p[0].captureUs == 1'000'000);
    CHECK(p[1].seq == 43 && p[1].flags == 1 && p[1].captureUs == 2'000'000);
    CHECK(p[2].seq == 44 && p[2].flags == 0 && p[2].captureUs == 2'010'000);

    // Silence, as the host makes it with no device: still one packet per
    // 10 ms, decoded as silence.
    std::vector<int16_t> zeros(4800 * 2);
    ha::PcmFormat f;
    CHECK(ha::toStereoS16(nullptr, 4800, f, zeros.data()));
    pipe.push(zeros.data(), 4800, 2'020'000, true, emit);
    CHECK(packets.size() == 13 && pipe.encodeErrors() == 0);
    for (size_t k = 3; k < packets.size(); ++k) {
        jl::audio::Mra1Packet q;
        CHECK(jl::audio::parseMra1(packets[k].data(), packets[k].size(), q));
        CHECK(q.flags == (k == 3 ? 1 : 0) && q.captureUs == 2'020'000 + uint64_t(k - 3) * 10'000);
    }
    jl::audio::JitterBuffer jb;
    const auto out = playThroughViewer(jb, packets);
    const auto st = jb.stats();
    CHECK(st.decodeErrors == 0 && st.resets == 2);  // the two restarts after the first packet
    CHECK(channelDb(out, out.size() / 2 - 2400, out.size() / 2, 0) < -60);  // the silent tail
}

static void testAudioLevelMeter() {
    jlh::audio::LevelMeter m;
    auto e = m.take();
    CHECK(e.frames == 0 && e.rmsDb == -120 && e.peakDb == -120);
    std::vector<int16_t> sq(960);
    for (size_t i = 0; i < sq.size(); ++i) sq[i] = (i / 2) % 2 ? int16_t(-16384) : int16_t(16384);
    m.add(sq.data(), 480);
    auto l = m.take();
    CHECK(l.frames == 480 && std::fabs(l.rmsDb - (-6.02)) < 0.01 && std::fabs(l.peakDb - (-6.02)) < 0.01);
    CHECK(m.take().frames == 0);
    CHECK(jlh::audio::LevelMeter::dbfs(1e-9) == -120 && jlh::audio::LevelMeter::dbfs(-1) == -120);
}

static void testAudioConvert() {
    namespace ha = jlh::audio;
    int16_t out[12];
    // 32-bit float stereo (what Windows hands over with AUTOCONVERTPCM).
    const float fs[6] = {0.5f, -0.5f, 1.5f, std::nanf(""), -2.0f, 0.0f};
    ha::PcmFormat f{2, 32, true, 8};
    CHECK(ha::toStereoS16(reinterpret_cast<const uint8_t*>(fs), 3, f, out));
    CHECK(out[0] == 16384 && out[1] == -16384 && out[2] == 32767 && out[3] == 0 && out[4] == -32767 && out[5] == 0);
    // Mono to both sides.
    const float mono[2] = {0.25f, -1.0f};
    CHECK(ha::toStereoS16(reinterpret_cast<const uint8_t*>(mono), 2, ha::PcmFormat{1, 32, true, 4}, out));
    CHECK(out[0] == 8192 && out[1] == 8192 && out[2] == -32767 && out[3] == -32767);
    // 5.1: front left and front right.
    const float six[6] = {0.1f, 0.2f, 0.9f, 0.9f, 0.9f, 0.9f};
    CHECK(ha::toStereoS16(reinterpret_cast<const uint8_t*>(six), 1, ha::PcmFormat{6, 32, true, 24}, out));
    CHECK(out[0] == 3277 && out[1] == 6553);
    // 16-bit, 24-bit and 32-bit integer: the top 16 bits.
    const uint8_t s16[4] = {0x34, 0x12, 0xCC, 0xED};
    CHECK(ha::toStereoS16(s16, 1, ha::PcmFormat{2, 16, false, 4}, out));
    CHECK(out[0] == 0x1234 && out[1] == int16_t(0xEDCC));
    const uint8_t s24[6] = {0x00, 0x34, 0x12, 0xFF, 0x00, 0x80};
    CHECK(ha::toStereoS16(s24, 1, ha::PcmFormat{2, 24, false, 6}, out));
    CHECK(out[0] == 0x1234 && out[1] == -32768);
    const uint8_t s32[8] = {0, 0, 0x34, 0x12, 0xFF, 0xFF, 0xFF, 0x7F};
    CHECK(ha::toStereoS16(s32, 1, ha::PcmFormat{2, 32, false, 8}, out));
    CHECK(out[0] == 0x1234 && out[1] == 32767);
    // No data: silence.
    std::fill(out, out + 12, int16_t(7));
    CHECK(ha::toStereoS16(nullptr, 6, f, out));
    CHECK(std::all_of(out, out + 12, [](int16_t v) { return v == 0; }));
    // Formats it does not take.
    for (const ha::PcmFormat& bad : {ha::PcmFormat{2, 16, true, 4}, ha::PcmFormat{2, 32, true, 6},
                                     ha::PcmFormat{0, 32, true, 0}, ha::PcmFormat{33, 32, true, 132},
                                     ha::PcmFormat{2, 20, false, 5}, ha::PcmFormat{2, 24, false, 8}}) {
        CHECK(!ha::convertible(bad));
        CHECK(!ha::toStereoS16(s16, 1, bad, out));
    }
}

// 0x45 bookkeeping: on, refreshed, moved, timed out, stopped, another session.
static void testAudioRequest() {
    using RS = jlh::audio::RequestState;
    CHECK(jlh::audio::kRequestTimeoutMs == 10'000);
    RS r;
    auto w = r.poll(0, 5);
    CHECK(!w.on && w.why == RS::Off::None);
    CHECK(r.note(0x03, 40001, 5, 1000) == RS::Noted::Started);
    w = r.poll(1500, 5);
    CHECK(w.on && w.port == 40001 && w.gen == 5);
    CHECK(r.note(0x03, 40001, 5, 2000) == RS::Noted::Refreshed);
    CHECK(r.poll(12000, 5).on);  // 10 s after the last request
    w = r.poll(12001, 5);
    CHECK(!w.on && w.why == RS::Off::Timeout);
    CHECK(r.note(0x03, 40001, 5, 13000) == RS::Noted::Started);
    CHECK(r.note(0x03, 40002, 5, 13500) == RS::Noted::Moved);
    CHECK(r.poll(13500, 5).port == 40002);
    CHECK(r.note(0x01, 40003, 5, 14000) == RS::Noted::NotOpus);  // ignored: still Opus to 40002
    w = r.poll(14000, 5);
    CHECK(w.on && w.port == 40002);
    // Another session (or none) ends it; the old session's request does not carry over.
    w = r.poll(14000, 6);
    CHECK(!w.on && w.why == RS::Off::Session);
    CHECK(!r.poll(14001, 5).on);
    CHECK(r.note(0x03, 40002, 6, 15000) == RS::Noted::Started);
    CHECK(r.note(0x03, 40002, 7, 15100) == RS::Noted::Moved);  // a new session asks
    CHECK(r.poll(15100, 7).on);
    CHECK(r.note(0x00, 0, 7, 16000) == RS::Noted::Stopped);
    w = r.poll(16000, 7);
    CHECK(!w.on && w.why == RS::Off::Viewer);
    CHECK(r.poll(30000, 0).why == RS::Off::Viewer);  // nothing new to say
    CHECK(std::string(jlh::audio::offName(RS::Off::Timeout)) == "timeout" &&
          std::string(jlh::audio::offName(RS::Off::Session)) == "session" &&
          std::string(jlh::audio::offName(RS::Off::Viewer)) == "viewer" &&
          std::string(jlh::audio::offName(RS::Off::None)) == "none");
}

static void testSilenceClock() {
    jlh::audio::SilenceClock c;
    uint64_t first = 0;
    CHECK(c.due(1'000'000, first) == 0 && !c.running());
    c.start(1'000'000);
    CHECK(c.running() && c.due(1'000'000, first) == 0);
    CHECK(c.due(1'010'000, first) == 480 && first == 1'000'000);
    CHECK(c.due(1'015'000, first) == 240 && first == 1'010'000);
    CHECK(c.due(1'015'000, first) == 0);
    CHECK(c.due(1'015'010, first) == 0);  // under one frame
    // A stalled thread gets the last 200 ms, ending now.
    CHECK(c.due(3'015'000, first) == 9600 && first == 2'815'000);
    CHECK(c.due(3'025'000, first) == 480 && first == 3'015'000);
    c.stop();
    CHECK(c.due(4'000'000, first) == 0);
    c.start(10'000'000);
    CHECK(c.due(10'010'000, first) == 480 && first == 10'000'000);
}

// Pepper's H4 review, item 1: GapFill's timeline. Loopback delivers, stops
// (the silent render stream broke, nothing plays), comes back early, late,
// all of it already filled, far away; a held-up thread; a new capture.
static void testGapFill() {
    namespace ha = jlh::audio;
    CHECK(ha::GapFill::kStallUs == 30'000 && ha::GapFill::kLagUs == 20'000 && ha::GapFill::kJoinMaxUs == 200'000);
    ha::GapFill g;
    uint64_t first = 0;
    bool restart = true;
    g.reset(1'000'000);
    auto j = g.captured(1'000'000, 480, 1'010'000);
    CHECK(j.silence == 0 && j.skip == 0 && !j.restart && g.endUs() == 1'010'000);
    CHECK(g.due(1'020'000, first, restart) == 0 && !restart && !g.filling());
    CHECK(g.due(1'039'999, first, restart) == 0 && !g.filling());  // 30 ms since the block came: not yet
    // Nothing for 30 ms: silence from the timeline's end to 20 ms before now.
    CHECK(g.due(1'040'000, first, restart) == 480 && first == 1'010'000 && !restart);
    CHECK(g.filling() && g.spans() == 1);
    CHECK(g.due(1'045'000, first, restart) == 240 && first == 1'020'000);  // every pump while it lasts
    CHECK(g.due(1'045'000, first, restart) == 0 && g.endUs() == 1'025'000);
    // Back 5 ms after the filled end: 5 ms of silence first, then the block.
    j = g.captured(1'030'000, 480, 1'050'000);
    CHECK(j.silence == 240 && j.silenceUs == 1'025'000 && j.skip == 0 && !j.restart);
    CHECK(!g.filling() && g.endUs() == 1'040'000);
    // Stalls again; a block that starts 5 ms inside the fill loses those 5 ms.
    CHECK(g.due(1'079'999, first, restart) == 0);
    CHECK(g.due(1'080'000, first, restart) == 960 && first == 1'040'000 && g.spans() == 2);
    j = g.captured(1'055'000, 480, 1'085'000);
    CHECK(j.skip == 240 && j.silence == 0 && !j.restart && g.endUs() == 1'065'000);
    // A block wholly inside the fill is dropped; the timeline stays and the
    // fill goes on (Pepper's second review: it used to stop here).
    CHECK(g.due(1'115'000, first, restart) == 1440 && first == 1'065'000 && g.spans() == 3);
    j = g.captured(1'070'000, 240, 1'116'000);
    CHECK(j.skip == 240 && j.silence == 0 && !j.restart && g.filling() && g.endUs() == 1'095'000);
    CHECK(g.due(1'120'000, first, restart) == 240 && first == 1'095'000 && g.spans() == 3);
    CHECK(g.due(1'146'000, first, restart) == 1248 && first == 1'100'000 && g.endUs() == 1'126'000);
    CHECK(g.spans() == 3);
    // Back more than 200 ms after the filled end: a restart, not 274 ms of silence.
    j = g.captured(1'400'000, 480, 1'400'000);
    CHECK(j.restart && j.silence == 0 && j.skip == 0 && g.endUs() == 1'410'000);
    j = g.captured(1'410'000, 480, 1'410'000);  // not after a fill: as it is
    CHECK(!j.restart && j.silence == 0 && j.skip == 0);
    // A held-up thread: the last 200 ms, ending 20 ms before now, as a restart.
    CHECK(g.due(3'000'000, first, restart) == 9600 && restart && first == 2'780'000);
    // Stamps far behind the fill are dropped too while the fill goes on;
    // only when such blocks keep coming, with no stall between them, for
    // more than kJoinMaxUs (a clock that disagrees, not loopback catching
    // up) does the stream restart on them.
    j = g.captured(1'000'000, 480, 3'001'000);
    CHECK(j.skip == 480 && !j.restart && j.silence == 0 && g.filling() && g.endUs() == 2'980'000);
    for (uint64_t k = 1; k <= 20; ++k) {  // every 10 ms; the last 200 ms after the first: still dropped
        const uint64_t now = 3'001'000 + k * 10'000;
        j = g.captured(1'000'000 + k * 10'000, 480, now);
        CHECK(j.skip == 480 && !j.restart && j.silence == 0 && g.filling());
        CHECK(g.due(now + 5'000, first, restart) > 0 && !restart && g.endUs() == now + 5'000 - 20'000);
    }
    j = g.captured(1'210'000, 480, 3'201'001);
    CHECK(j.restart && j.skip == 0 && j.silence == 0 && !g.filling() && g.endUs() == 1'220'000);
    j = g.captured(1'220'000, 480, 3'211'000);  // then on as it comes
    CHECK(!j.restart && j.skip == 0 && j.silence == 0);
    CHECK(g.due(3'241'000, first, restart) == 9600 && restart && g.endUs() == 3'221'000);
    j = g.captured(1'230'000, 480, 3'242'000);  // a new fill counts afresh
    CHECK(j.skip == 480 && !j.restart && g.filling());
    // Pepper's third H4 review: stale blocks that come now and then, with
    // the fill going on between them (loopback stalled again), are not a
    // clock running behind. Each one after a stall counts afresh, so blocks
    // 400 ms apart are dropped for good and never restart.
    uint64_t at = 3'242'000;
    for (uint64_t k = 1; k <= 3; ++k) {
        const uint64_t now = 3'242'000 + k * 400'000;
        bool anyRestart = false;
        for (; at < now; at += 5'000) {  // the fill, pumped every 5 ms
            g.due(at, first, restart);
            anyRestart = anyRestart || restart;
        }
        CHECK(!anyRestart && g.endUs() == now - 25'000);
        j = g.captured(1'230'000 + k * 10'000, 480, now);
        CHECK(j.skip == 480 && !j.restart && j.silence == 0 && g.filling() && g.endUs() == now - 25'000);
    }
    // A stall is kStallUs without a block, as for starting the fill: blocks
    // exactly 30 ms apart count afresh each time, over 300 ms.
    for (uint64_t k = 1; k <= 10; ++k) {
        const uint64_t now = 4'442'000 + k * 30'000;
        j = g.captured(1'300'000 + k * 10'000, 480, now);
        CHECK(j.skip == 480 && !j.restart && g.filling());
    }
    // Then a run of them with no stall between: after 200 ms of those, a
    // restart.
    for (uint64_t k = 1; k <= 20; ++k) {
        j = g.captured(1'500'000 + k * 10'000, 480, 4'742'000 + k * 10'000);
        CHECK(j.skip == 480 && !j.restart && g.filling());
    }
    j = g.captured(1'710'000, 480, 4'942'001);
    CHECK(j.restart && j.skip == 0 && !g.filling() && g.endUs() == 1'720'000);
    // A new capture that hands over nothing at all.
    g.reset(5'000'000);
    CHECK(!g.filling() && g.due(5'029'999, first, restart) == 0);
    CHECK(g.due(5'030'000, first, restart) == 480 && first == 5'000'000 && !restart);
    // Its fill counts stale blocks afresh too.
    j = g.captured(5'000'000, 240, 5'031'000);
    CHECK(j.skip == 240 && !j.restart && g.filling() && g.endUs() == 5'010'000);
}

// Pepper's second H4 review: GapFill on 2713821 left the fill at the first
// block wholly inside it, so the next such block went out as it was, 10 to
// 20 ms back. Here three blocks in a row come back wholly inside the fill
// (loopback catching up), then one reaching 6 ms past it, then sound as it
// comes. Through GapFill as LoopbackSource does and the pipeline: what is
// handed on never goes back, the fill goes on until a block reaches past
// it, only that block's new part is used, and the packets stay one run,
// 10 ms apart.
static void testGapFillStaleBlocks() {
    namespace ha = jlh::audio;
    const uint64_t t0 = 2'000'000;
    ha::Pipeline pipe;
    std::string err;
    CHECK(pipe.open(err));
    pipe.setFirstSeq(0);
    ha::GapFill g;
    g.reset(t0);
    bool disc = true, backwards = false;
    uint64_t handedEnd = 0, fillFrames = 0, dropped = 0, sound = 0;
    std::vector<std::vector<uint8_t>> packets;
    const auto emit = [&](const uint8_t* d, size_t m) { packets.emplace_back(d, d + m); };
    std::vector<int16_t> pcm;
    const auto handOn = [&](size_t n, uint64_t us, int16_t v) {
        if (handedEnd && us < handedEnd) backwards = true;
        handedEnd = us + ha::Chunker::framesToUs(n);
        pcm.assign(n * 2, v);
        pipe.push(pcm.data(), n, us, disc, emit);
        disc = false;
    };
    const auto block = [&](uint64_t us, uint64_t now) {
        const auto j = g.captured(us, 480, now);
        if (j.restart) disc = true;
        if (j.silence) {
            fillFrames += j.silence;
            handOn(j.silence, j.silenceUs, 0);
        }
        dropped += j.skip;
        if (j.skip < 480) {
            sound += 480 - j.skip;
            handOn(480 - j.skip, us + ha::Chunker::framesToUs(j.skip), 8000);
        }
        return j;
    };
    uint64_t first = 0;
    bool restart = false;
    const auto fill = [&](uint64_t now) {
        const size_t n = g.due(now, first, restart);
        if (restart) disc = true;
        if (n) {
            fillFrames += n;
            handOn(n, first, 0);
        }
        return n;
    };
    block(t0, t0 + 13'000);
    CHECK(fill(t0 + 60'000) == 1440 && first == t0 + 10'000 && g.filling() && g.endUs() == t0 + 40'000);
    auto j = block(t0 + 10'000, t0 + 61'000);  // wholly inside
    CHECK(j.skip == 480 && !j.restart && g.filling() && g.endUs() == t0 + 40'000);
    j = block(t0 + 20'000, t0 + 62'000);  // wholly inside: on 2713821 this one went out
    CHECK(j.skip == 480 && !j.restart && g.filling() && g.endUs() == t0 + 40'000);
    j = block(t0 + 30'000, t0 + 63'000);  // ends where the fill ends: nothing new
    CHECK(j.skip == 480 && !j.restart && g.filling() && g.endUs() == t0 + 40'000);
    CHECK(fill(t0 + 64'000) == 192 && first == t0 + 40'000 && g.endUs() == t0 + 44'000);
    j = block(t0 + 40'000, t0 + 65'000);  // reaches 6 ms past the fill: those 6 ms
    CHECK(j.skip == 192 && j.silence == 0 && !j.restart && !g.filling() && g.endUs() == t0 + 50'000);
    for (uint64_t k = 1; k <= 5; ++k) {  // then as it comes
        j = block(t0 + 40'000 + k * 10'000, t0 + 63'000 + k * 10'000);
        CHECK(j.skip == 0 && j.silence == 0 && !j.restart);
        CHECK(fill(t0 + 65'000 + k * 10'000) == 0 && !g.filling());
    }
    CHECK(!backwards && handedEnd == t0 + 100'000 && g.endUs() == t0 + 100'000);
    CHECK(fillFrames == 1632 && dropped == 1632 && sound == 480 + 288 + 5 * 480);
    CHECK(g.spans() == 1);
    // 100 ms handed on: ten packets 10 ms apart, one run.
    CHECK(packets.size() == 10);
    for (size_t k = 0; k < packets.size(); ++k) {
        jl::audio::Mra1Packet p;
        CHECK(jl::audio::parseMra1(packets[k].data(), packets[k].size(), p));
        CHECK(p.seq == 1 + uint32_t(k) && p.flags == (k == 0 ? 1 : 0) && p.captureUs == t0 + k * 10'000);
    }
    std::printf("gap fill stale blocks: packets=%zu fill_frames=%llu dropped=%llu backwards=%s\n", packets.size(),
                (unsigned long long)fillFrames, (unsigned long long)dropped, backwards ? "yes" : "no");
}

// Pepper's third H4 review: on a3f6639 the 200 ms limit on stale stamps
// counted from the first stale block, through the time no block came at
// all, so a second stale block 400 ms later restarted the stream and the
// timeline went 20 ms back. Here, pumped every 5 ms like the audio thread:
// sound, then loopback stalls and the fill runs; three stale blocks come
// 400 ms apart with the fill going on between them; then loopback catches
// up with three stale blocks in a row and one reaching 6 ms past the fill;
// then sound as it comes. What is handed on never goes back, nothing
// restarts, and the packets stay one run, 10 ms apart.
static void testGapFillIntermittentStale() {
    namespace ha = jlh::audio;
    const uint64_t t0 = 4'000'000;
    ha::Pipeline pipe;
    std::string err;
    CHECK(pipe.open(err));
    pipe.setFirstSeq(0);
    ha::GapFill g;
    g.reset(t0);
    bool disc = true, backwards = false;
    uint64_t handedEnd = 0, restarts = 0, dropped = 0;
    std::vector<std::vector<uint8_t>> packets;
    const auto emit = [&](const uint8_t* d, size_t m) { packets.emplace_back(d, d + m); };
    std::vector<int16_t> pcm;
    const auto handOn = [&](size_t n, uint64_t us, int16_t v) {
        if (handedEnd && us < handedEnd) backwards = true;
        handedEnd = us + ha::Chunker::framesToUs(n);
        pcm.assign(n * 2, v);
        pipe.push(pcm.data(), n, us, disc, emit);
        disc = false;
    };
    const auto block = [&](uint64_t us, uint64_t now) {
        const auto j = g.captured(us, 480, now);
        if (j.restart) {
            disc = true;
            ++restarts;
        }
        if (j.silence) handOn(j.silence, j.silenceUs, 0);
        dropped += j.skip;
        if (j.skip < 480) handOn(480 - j.skip, us + ha::Chunker::framesToUs(j.skip), 8000);
        return j;
    };
    uint64_t now = t0 + 13'000;
    const auto pumpTo = [&](uint64_t until) {
        for (; now < until; now += 5'000) {
            uint64_t first = 0;
            bool restart = false;
            const size_t n = g.due(now, first, restart);
            if (restart) {
                disc = true;
                ++restarts;
            }
            if (n) handOn(n, first, 0);
        }
    };
    block(t0, now);  // sound, then loopback stalls
    pumpTo(t0 + 400'000);
    CHECK(g.filling() && g.spans() == 1);
    for (int k = 0; k < 3; ++k) {  // stale blocks 400 ms apart: 300 ms behind the fill
        const auto j = block(g.endUs() - 300'000, now);
        CHECK(j.skip == 480 && !j.restart && j.silence == 0 && g.filling());
        pumpTo(now + 400'000);
    }
    // Loopback catches up: three blocks in a row wholly inside the fill,
    // the last ending where it ends, then one reaching 6 ms past it.
    for (uint64_t k = 3; k >= 1; --k) {
        const auto j = block(g.endUs() - k * 10'000, now);
        CHECK(j.skip == 480 && !j.restart && g.filling());
        now += 1'000;
    }
    const uint64_t e = g.endUs();
    auto j = block(e - 4'000, now);
    CHECK(j.skip == 192 && j.silence == 0 && !j.restart && !g.filling() && g.endUs() == e + 6'000);
    for (uint64_t k = 1; k <= 10; ++k) {  // then as it comes
        j = block(e + 6'000 + (k - 1) * 10'000, now + k * 10'000);
        CHECK(j.skip == 0 && j.silence == 0 && !j.restart);
        uint64_t first = 0;
        bool restart = false;
        CHECK(g.due(now + k * 10'000 + 5'000, first, restart) == 0 && !g.filling());
    }
    CHECK(!backwards && restarts == 0 && g.spans() == 1);
    CHECK(handedEnd == g.endUs() && handedEnd == e + 106'000);
    CHECK(dropped == 3 * 480 + 3 * 480 + 192);
    // All of it one run: a packet every 10 ms from t0, the restart flag on
    // the first only.
    CHECK((handedEnd - t0) / 10'000 == packets.size() && packets.size() > 150);
    bool oneRun = true;
    for (size_t k = 0; k < packets.size(); ++k) {
        jl::audio::Mra1Packet p;
        CHECK(jl::audio::parseMra1(packets[k].data(), packets[k].size(), p));
        if (p.seq != 1 + uint32_t(k) || p.flags != (k == 0 ? 1 : 0) || p.captureUs != t0 + k * 10'000) oneRun = false;
    }
    CHECK(oneRun);
    std::printf("gap fill intermittent stale: packets=%zu dropped=%llu restarts=%llu backwards=%s\n", packets.size(),
                (unsigned long long)dropped, (unsigned long long)restarts, backwards ? "yes" : "no");
}

// Pepper's H4 review, item 1, end to end on a simulated clock: the device
// stays, its silent render stream runs, breaks (nothing plays, so loopback
// goes quiet), a sound plays while it is down, and it comes back. Pumped
// every 5 ms like the audio thread, through GapFill as LoopbackSource
// does, the Opus pipeline and the viewer's jitter buffer pulling 10 ms
// every 10 ms: the packets never stop, stay one run (no restart flag, no
// viewer reset), the tone comes through and the quiet parts are silent.
static void testGapFillKeepsPackets() {
    namespace ha = jlh::audio;
    const uint64_t t0 = 10'000'000, len = 3'000'000;
    const uint64_t breakAt = t0 + 500'000, backAt = t0 + 2'000'000;  // the silent stream's life
    const uint64_t toneFrom = t0 + 1'200'000, toneTo = t0 + 1'400'000;
    const double pi = 3.14159265358979323846;
    ha::Pipeline pipe;
    std::string err;
    CHECK(pipe.open(err));
    pipe.setFirstSeq(7);
    ha::GapFill gap;
    gap.reset(t0);
    bool disc = true;
    uint64_t fillFrames = 0, dropped = 0, nowUs = t0;
    std::vector<std::vector<uint8_t>> packets;
    std::vector<uint64_t> sentAt;
    const auto emit = [&](const uint8_t* d, size_t m) {
        packets.emplace_back(d, d + m);
        sentAt.push_back(nowUs);
    };
    std::vector<int16_t> zeros, block(480 * 2);
    const auto silence = [&](size_t n, uint64_t us) {
        zeros.assign(n * 2, 0);
        pipe.push(zeros.data(), n, us, disc, emit);
        disc = false;
        fillFrames += n;
    };
    // Loopback's 10 ms blocks while the mix runs, each readable 13 ms after
    // its first frame.
    uint64_t nextBlock = t0;
    for (nowUs = t0; nowUs < t0 + len; nowUs += 5'000) {
        for (; nextBlock + 13'000 <= nowUs; nextBlock += 10'000) {
            const bool tone = nextBlock >= toneFrom && nextBlock < toneTo;
            if (!(nextBlock < breakAt || nextBlock >= backAt || tone)) continue;
            for (size_t i = 0; i < 480; ++i) {
                const double s = tone ? 0.5 * std::sin(2 * pi * 1000 * double(nextBlock - t0 + i * 1'000'000 / 48000) / 1e6) : 0;
                block[i * 2] = block[i * 2 + 1] = int16_t(std::lround(s * 32767));
            }
            const auto j = gap.captured(nextBlock, 480, nowUs);
            if (j.restart) disc = true;
            if (j.silence) silence(j.silence, j.silenceUs);
            dropped += j.skip;
            if (j.skip < 480) {
                pipe.push(block.data() + j.skip * 2, 480 - j.skip, nextBlock + ha::Chunker::framesToUs(j.skip), disc,
                          emit);
                disc = false;
            }
        }
        uint64_t first = 0;
        bool restart = false;
        if (const size_t n = gap.due(nowUs, first, restart)) {
            if (restart) disc = true;
            silence(n, first);
        }
    }
    CHECK(gap.spans() == 2);              // after the break, after the tone
    CHECK(fillFrames > 48000 && fillFrames < 72000);  // about 1.3 s of the 1.5 s down
    CHECK(dropped < 480);
    CHECK(packets.size() >= 296 && packets.size() <= 300);
    uint64_t maxGap = 0;
    for (size_t k = 1; k < sentAt.size(); ++k) maxGap = std::max(maxGap, sentAt[k] - sentAt[k - 1]);
    CHECK(sentAt.front() <= t0 + 20'000 && maxGap <= 40'000);
    // One run: consecutive sequence numbers, the restart flag only first.
    for (size_t k = 0; k < packets.size(); ++k) {
        jl::audio::Mra1Packet p;
        CHECK(jl::audio::parseMra1(packets[k].data(), packets[k].size(), p));
        CHECK(p.seq == 8 + uint32_t(k) && p.flags == (k == 0 ? 1 : 0));
    }
    // The viewer, 1 ms after each send, pulling 10 ms every 10 ms.
    jl::audio::JitterBuffer jb;
    std::vector<int16_t> out;
    int16_t buf[480 * 2];
    size_t next = 0;
    for (uint64_t t = t0 + 10'000; t <= t0 + len; t += 10'000) {
        for (; next < packets.size() && sentAt[next] + 1'000 <= t; ++next) {
            jl::audio::Mra1Packet p;
            CHECK(jl::audio::parseMra1(packets[next].data(), packets[next].size(), p));
            jb.push(p, sentAt[next] + 1'000);
        }
        jb.pull(buf, 480);
        out.insert(out.end(), buf, buf + 960);
    }
    const auto st = jb.stats();
    CHECK(st.resets == 0 && st.lost == 0 && st.late == 0 && st.decodeErrors == 0);
    CHECK(st.underruns <= 2);  // at most one as each fill begins
    const auto at = [&](uint64_t us) { return size_t((us - t0) * 48 / 1000); };
    const double toneDb = channelDb(out, at(toneFrom + 60'000), at(toneTo - 20'000), 0);
    CHECK(std::fabs(toneDb - 20 * std::log10(0.5 / std::sqrt(2.0))) < 1.5);
    CHECK(channelDb(out, at(t0 + 700'000), at(t0 + 1'100'000), 0) < -60);
    CHECK(channelDb(out, at(t0 + 1'600'000), at(t0 + 2'900'000), 0) < -60);
    std::printf("gap fill: packets=%zu max_gap_ms=%.1f fill_frames=%llu dropped=%llu underruns=%llu tone=%.2f dBFS\n",
                packets.size(), maxGap / 1000.0, (unsigned long long)fillFrames, (unsigned long long)dropped,
                (unsigned long long)st.underruns, toneDb);
}

// Pepper's H4 review, item 2: the MRM1 thread counts, the audio thread logs
// one line a second at most with the counts since the last.
static void testAudioRequestLog() {
    using RS = jlh::audio::RequestState;
    jlh::audio::RequestLog log;
    jlh::audio::RequestLog::Line l;
    CHECK(jlh::audio::RequestLog::kIntervalMs == 1000);
    CHECK(!log.take(0, l));
    log.note(RS::Noted::Refreshed, 9, 0x03, 40001, 5, 1);
    CHECK(!log.take(0, l));  // a repeat is not a line
    log.note(RS::Noted::Started, 0x0100007fu, 0x03, 40001, 5, 2);
    CHECK(log.take(0, l) && l.started == 1 && l.moved == 0 && l.stopped == 0 && l.notOpus == 0);
    CHECK(l.last == RS::Noted::Started && l.peer == 0x0100007fu && l.port == 40001 && l.gen == 5 &&
          l.flags == 0x03 && l.total == 2);
    // A viewer toggling sound fast: no line before the second is up, then
    // one with all of it.
    for (uint64_t i = 0; i < 50; ++i) {
        log.note(RS::Noted::Stopped, 9, 0x00, 0, 5, 3 + 2 * i);
        log.note(RS::Noted::Started, 9, 0x03, 40001, 5, 4 + 2 * i);
    }
    log.note(RS::Noted::Moved, 9, 0x03, 40002, 6, 103);
    log.note(RS::Noted::NotOpus, 9, 0x01, 40003, 6, 104);
    CHECK(!log.take(10, l) && !log.take(999, l));
    CHECK(log.take(1000, l) && l.started == 50 && l.stopped == 50 && l.moved == 1 && l.notOpus == 1);
    CHECK(l.last == RS::Noted::NotOpus && l.port == 40003 && l.gen == 6 && l.flags == 0x01 && l.total == 104);
    CHECK(!log.take(5000, l));  // nothing new
    log.note(RS::Noted::Stopped, 9, 0x00, 0, 6, 105);
    CHECK(log.take(5000, l) && l.stopped == 1 && l.started == 0 && l.last == RS::Noted::Stopped);
    CHECK(std::string(jlh::audio::notedName(RS::Noted::Started)) == "start" &&
          std::string(jlh::audio::notedName(RS::Noted::Moved)) == "moved" &&
          std::string(jlh::audio::notedName(RS::Noted::Stopped)) == "stop" &&
          std::string(jlh::audio::notedName(RS::Noted::NotOpus)) == "not_opus" &&
          std::string(jlh::audio::notedName(RS::Noted::Refreshed)) == "refresh");

    // The audio thread's own start and stop lines: the first at once, the
    // rest folded into one line a second.
    using K = jlh::audio::StreamLog::Kind;
    jlh::audio::StreamLog sl;
    jlh::audio::StreamLog::Folded fo;
    CHECK(jlh::audio::StreamLog::kIntervalMs == 1000);
    CHECK(!sl.take(0, fo));
    CHECK(sl.note(K::Start, 100));                  // written
    CHECK(!sl.take(1200, fo));                      // nothing folded
    CHECK(sl.note(K::Stop, 1200));                  // a second on: written
    for (int i = 0; i < 100; ++i) CHECK(!sl.note(K::Moved, 1300 + i));  // a port per request
    CHECK(!sl.note(K::Stop, 1500) && !sl.note(K::Start, 1600));
    CHECK(!sl.take(2199, fo));
    CHECK(sl.take(2200, fo) && fo.moves == 100 && fo.stops == 1 && fo.starts == 1 && fo.last == K::Start);
    CHECK(!sl.note(K::Stop, 2300));                 // within the second after the folded line
    CHECK(!sl.take(3199, fo) && sl.take(3200, fo) && fo.stops == 1 && fo.starts == 0 && fo.last == K::Stop);
    CHECK(!sl.take(9000, fo) && sl.note(K::Start, 9000));  // quiet since: at once again
    CHECK(std::string(jlh::audio::streamKindName(K::Start)) == "start" &&
          std::string(jlh::audio::streamKindName(K::Moved)) == "moved" &&
          std::string(jlh::audio::streamKindName(K::Stop)) == "stop");
}

// 2026-11-29, the GDI pipeline's hand-off: one slot, the newest item wins,
// buffers are swapped round and never copied or reallocated, take() waits
// for an item, its deadline or close().
static void testLatestSlot() {
    using Ms = std::chrono::milliseconds;
    using SC = std::chrono::steady_clock;
    {
        jlh::LatestSlot<std::vector<int>> s;
        std::vector<int> got;
        CHECK(!s.take(got, SC::now()));  // empty, deadline passed
        std::vector<int> a{1};
        CHECK(!s.put(a));  // nothing replaced
        CHECK(a.empty());  // a holds what the slot held
        CHECK(s.take(got, SC::now()) && got == std::vector<int>{1});
        CHECK(!s.take(got, SC::now()));  // taken once only
        std::vector<int> b{2}, c{3};
        CHECK(!s.put(b));
        CHECK(s.put(c));  // 2 was never taken: dropped
        CHECK(b.empty() && c == std::vector<int>{2});  // the dropped item comes back to the producer
        CHECK(s.take(got, SC::now()) && got == std::vector<int>{3});
        CHECK(s.puts() == 3 && s.takes() == 2 && s.dropped() == 1);
    }
    {
        // Three buffers go round: no allocation once they have grown.
        jlh::LatestSlot<std::vector<uint8_t>> s;
        std::vector<uint8_t> work(4096), mine(4096);
        std::set<const uint8_t*> seen{work.data(), mine.data()};
        for (int i = 0; i < 50; ++i) {
            work.resize(4096);
            work[0] = uint8_t(i);
            s.put(work);
            if (!work.empty()) seen.insert(work.data());
            if (i % 3 != 2) {  // some untaken: dropped, and the producer keeps going
                CHECK(s.take(mine, SC::now()) && mine.size() == 4096 && mine[0] == uint8_t(i));
                seen.insert(mine.data());
            }
        }
        CHECK(seen.size() <= 3);
    }
    {
        // A deadline with nothing put: false once it has passed.
        jlh::LatestSlot<int> s;
        int v = 0;
        const auto t0 = SC::now();
        CHECK(!s.take(v, t0 + Ms(30)));
        CHECK(SC::now() - t0 >= Ms(25));
    }
    {
        // close(): an item put before it is still handed out, then false at
        // once, whatever the deadline.
        jlh::LatestSlot<int> s;
        int v = 7;
        s.put(v);
        s.close();
        CHECK(s.take(v, SC::now() + Ms(5000)) && v == 7);
        const auto t0 = SC::now();
        CHECK(!s.take(v, SC::now() + Ms(5000)));
        CHECK(SC::now() - t0 < Ms(1000));
    }
    {
        // close() wakes a take() that is waiting.
        jlh::LatestSlot<int> s;
        std::atomic<bool> returned{false};
        bool got = true;
        const auto t0 = SC::now();
        std::thread w([&] {
            int v = 0;
            got = s.take(v, SC::now() + Ms(5000));
            returned = true;
        });
        std::this_thread::sleep_for(Ms(20));
        s.close();
        w.join();
        CHECK(returned && !got);
        CHECK(SC::now() - t0 < Ms(2000));
    }
    {
        // A fast producer and a slow consumer: every item taken is newer
        // than the last one, its buffer is whole, and taken + dropped is
        // what was put.
        struct Item {
            uint64_t seq = 0;
            std::vector<uint8_t> buf;
        };
        jlh::LatestSlot<Item> s;
        constexpr uint64_t kPuts = 20000;
        std::thread producer([&] {
            Item it;
            for (uint64_t i = 1; i <= kPuts; ++i) {
                it.seq = i;
                it.buf.assign(256, uint8_t(i));
                s.put(it);
            }
            s.close();
        });
        Item got;
        uint64_t last = 0, taken = 0, bad = 0;
        while (s.take(got, SC::now() + Ms(5000))) {
            if (got.seq <= last) ++bad;
            if (got.buf.size() != 256 || got.buf.front() != uint8_t(got.seq) || got.buf.back() != uint8_t(got.seq))
                ++bad;
            last = got.seq;
            ++taken;
            if (taken % 64 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        producer.join();
        CHECK(bad == 0);
        CHECK(last == kPuts);  // the last put is never lost
        CHECK(taken + s.dropped() == kPuts && s.puts() == kPuts && s.takes() == taken);
    }
}

// Regression (review of #85, 2026-11-29): the capture has not returned when
// the takeover is done. The GDI path drives these two the same way: the
// capture thread reads epoch() before each grab and puts with it; the encode
// thread calls newSession() on a takeover, takes, and encodes only while
// picture() is true. Neither the grab begun before the takeover nor the
// picture converted for the old viewer may reach the new one: the new
// viewer's first IDR is from a grab begun after the takeover.
static void testSessionFeedTakeover() {
    using Ms = std::chrono::milliseconds;
    using SC = std::chrono::steady_clock;
    {
        jlh::LatestSlot<std::vector<int>> slot;
        jlh::SessionFeed<std::vector<int>> feed(slot);
        std::vector<int> picture;  // what the encode thread converted last
        CHECK(!feed.picture());
        {
            std::vector<int> g{1};  // the old viewer's grab
            CHECK(!slot.put(g, slot.epoch()));
        }
        CHECK(feed.take(picture, SC::now()) && picture == std::vector<int>{1} && feed.picture());

        std::promise<void> grabBegun, takeoverDone;
        std::future<void> begun = grabBegun.get_future();
        std::shared_future<void> done = takeoverDone.get_future().share();
        bool stalePut = true, staleKept = false, freshPut = true;
        std::thread capture([&] {
            std::vector<int> g;
            const uint64_t e = slot.epoch();  // grab 2 begins
            grabBegun.set_value();
            done.wait();  // and returns after the takeover
            g.assign(1, 2);
            stalePut = slot.put(g, e);
            staleKept = g == std::vector<int>{2};  // not put: the producer keeps it
            const uint64_t e2 = slot.epoch();  // grab 3 begins after the takeover
            g.assign(1, 3);
            freshPut = slot.put(g, e2);
        });
        begun.wait();
        feed.newSession();  // the takeover, with grab 2 still in BitBlt
        CHECK(!feed.picture());  // no IDR from the old viewer's picture
        CHECK(!feed.take(picture, SC::now() + Ms(30)));  // the take times out
        CHECK(!feed.picture() && picture == std::vector<int>{1});  // and still nothing to encode
        takeoverDone.set_value();
        CHECK(feed.take(picture, SC::now() + Ms(5000)));
        CHECK(picture == std::vector<int>{3} && feed.picture());  // the new viewer's first picture
        capture.join();
        CHECK(!stalePut && staleKept && !freshPut);
        CHECK(!feed.take(picture, SC::now()));  // grab 2 never comes later either
        CHECK(slot.stale() == 1 && slot.dropped() == 1 && slot.puts() == 3 && slot.takes() == 2);
    }
    {
        // A grab waiting in the slot when the takeover comes is dropped too.
        jlh::LatestSlot<std::vector<int>> slot;
        jlh::SessionFeed<std::vector<int>> feed(slot);
        std::vector<int> picture, g{1};
        slot.put(g, slot.epoch());  // grab 1, not taken yet
        feed.newSession();
        CHECK(!feed.take(picture, SC::now() + Ms(20)) && !feed.picture() && picture.empty());
        g.assign(1, 2);
        CHECK(!slot.put(g, slot.epoch()));  // begun after the takeover
        CHECK(g == std::vector<int>{1});    // the dropped grab's buffer comes back to the producer
        CHECK(feed.take(picture, SC::now()) && picture == std::vector<int>{2} && feed.picture());
        CHECK(slot.stale() == 1 && slot.dropped() == 1 && slot.puts() == 2 && slot.takes() == 1);
    }
    {
        // Takeovers while a producer runs flat out: every grab taken began in
        // the session it is taken in, and taken + dropped is what was put.
        // The producer runs until the consumer has had kSessions sessions
        // (a fixed number of puts can all be done before the consumer has
        // taken 7, and then no takeover happens).
        struct Item {
            uint64_t epoch = 0, seq = 0;
        };
        jlh::LatestSlot<Item> slot;
        jlh::SessionFeed<Item> feed(slot);
        constexpr uint64_t kMinPuts = 20000, kSessions = 200;
        std::atomic<uint64_t> sessionsDone{0};
        uint64_t produced = 0;  // the producer's; read after join()
        std::thread producer([&] {
            Item it;
            while (produced < kMinPuts || sessionsDone.load() < kSessions) {
                const uint64_t e = slot.epoch();
                it.epoch = e;
                it.seq = ++produced;
                slot.put(it, e);
            }
            slot.close();
        });
        Item got;
        uint64_t taken = 0, wrong = 0, sessions = 0, current = slot.epoch();
        while (feed.take(got, SC::now() + Ms(5000))) {
            if (got.epoch != current) ++wrong;
            ++taken;
            if (taken % 7 == 0) {
                feed.newSession();
                current = slot.epoch();  // only this thread moves it
                sessionsDone.store(++sessions);
                if (feed.picture()) ++wrong;
            }
        }
        producer.join();
        CHECK(wrong == 0);
        CHECK(sessions >= kSessions && produced >= kMinPuts);
        CHECK(taken + slot.dropped() == produced && slot.puts() == produced);
    }
}

static void testPercentile() {
    std::vector<double> v;
    CHECK(jlh::percentile(v, 0.5) == 0.0);
    v = {4, 1, 3, 2};
    CHECK(jlh::percentile(v, 0.5) == 2 && jlh::percentile(v, 0.9) == 4);
    CHECK(jlh::percentile(v, 0.0) == 1 && jlh::percentile(v, 1.0) == 4);
    CHECK(jlh::percentile(v, -1) == 1 && jlh::percentile(v, 2) == 4);  // clamped
    v = {5};
    CHECK(jlh::percentile(v, 0.1) == 5 && jlh::percentile(v, 0.9) == 5);
    v.clear();
    for (int i = 100; i >= 1; --i) v.push_back(i);
    CHECK(jlh::percentile(v, 0.5) == 50 && jlh::percentile(v, 0.9) == 90 && jlh::percentile(v, 0.99) == 99);
    v = {10, 20, 30};
    CHECK(jlh::percentile(v, 0.5) == 20 && jlh::percentile(v, 0.9) == 30);
}

// 2026-11-29, --capture-output: what it takes, which output it picks, and
// what the log and dda.no_output say.
static void testCaptureOutputSpec() {
    using K = jlh::OutputSpec::Kind;
    jlh::OutputSpec s;
    CHECK(jlh::parseOutputSpec("0", s) && s.kind == K::Index && s.index == 0);
    CHECK(jlh::parseOutputSpec("1", s) && s.kind == K::Index && s.index == 1);
    CHECK(jlh::parseOutputSpec("63", s) && s.kind == K::Index && s.index == 63);
    CHECK(jlh::parseOutputSpec("\\\\.\\DISPLAY2", s) && s.kind == K::Name && s.name == "\\\\.\\DISPLAY2");
    CHECK(jlh::parseOutputSpec("display2", s) && s.kind == K::Name && s.name == "\\\\.\\DISPLAY2");
    CHECK(jlh::parseOutputSpec("\\\\.\\Display10", s) && s.kind == K::Name && s.name == "\\\\.\\DISPLAY10");
    const jlh::OutputSpec before = s;
    for (const char* bad : {"", "-1", "64", "100", "1000", "01", "00", "+1", " 1", "1 ", "1.5", "0x1", "DISPLAY",
                            "DISPLAY0", "DISPLAY01", "DISPLAY2x", "\\\\.\\", "\\\\.\\DISPLAY", "\\\\?\\DISPLAY2",
                            ".\\DISPLAY2", "\\\\.\\\\DISPLAY2", "MONITOR2", "DISPLAY-1", "DISPLAY1000"}) {
        if (jlh::parseOutputSpec(bad, s)) {
            std::printf("FAIL parseOutputSpec took [%s]\n", bad);
            ++gFailures;
        }
    }
    CHECK(s.kind == before.kind && s.name == before.name);  // a refused spec leaves it as it was

    // win01 with the virtual display (c3-223414vdd): two adapters, one output each.
    std::vector<jlh::OutputEntry> outs = {
        {"Microsoft Basic Render Driver", "\\\\.\\DISPLAY1", true, 0, 0, 1920, 1080, 0xa1b2},
        {"Microsoft Basic Render Driver", "\\\\.\\DISPLAY2", true, 1920, 0, 1920, 1080, 0x1c3d4},
    };
    CHECK(jlh::matchOutput(outs, jlh::OutputSpec{}) == 0);  // no --capture-output: the first, as before
    CHECK(jlh::parseOutputSpec("1", s) && jlh::matchOutput(outs, s) == 1);
    CHECK(jlh::parseOutputSpec("2", s) && jlh::matchOutput(outs, s) == -1);
    CHECK(jlh::parseOutputSpec("display2", s) && jlh::matchOutput(outs, s) == 1);
    CHECK(jlh::parseOutputSpec("\\\\.\\DISPLAY1", s) && jlh::matchOutput(outs, s) == 0);
    CHECK(jlh::parseOutputSpec("DISPLAY3", s) && jlh::matchOutput(outs, s) == -1);  // the output is gone
    CHECK(jlh::parseOutputSpec("DISPLAY1", s) && jlh::matchOutput({}, s) == -1);
    CHECK(jlh::matchOutput({}, jlh::OutputSpec{}) == -1);
    std::vector<jlh::OutputEntry> lower = {{"x", "\\\\.\\display7", true, 0, 0, 8, 8}};  // DXGI's own case is not ours
    CHECK(jlh::parseOutputSpec("DISPLAY7", s) && jlh::matchOutput(lower, s) == 0);
    std::vector<jlh::OutputEntry> odd = {{"x", "", false, 0, 0, 0, 0}, {"x", "WINDISC", true, 0, 0, 8, 8}};
    CHECK(jlh::parseOutputSpec("DISPLAY1", s) && jlh::matchOutput(odd, s) == -1);  // names that are no DISPLAYn

    CHECK(jlh::describeOutputs({}) == "none");
    CHECK(jlh::describeOutputs(outs) ==
          "0=\\\\.\\DISPLAY1 \"Microsoft Basic Render Driver\" 0,0 1920x1080 luid=0xa1b2 target=none; "
          "1=\\\\.\\DISPLAY2 \"Microsoft Basic Render Driver\" 1920,0 1920x1080 luid=0x1c3d4 target=none");
    outs[1].attached = false;
    outs[1].left = -1920;
    CHECK(jlh::describeOutputs(outs).find("1=\\\\.\\DISPLAY2 \"Microsoft Basic Render Driver\" -1920,0 1920x1080 "
                                          "luid=0x1c3d4 target=none detached") != std::string::npos);

    // 2026-11-30, review of #86 r2: each output's monitors, from the active
    // display paths (QueryDisplayConfig), by GDI source name.
    const jlh::DisplayTarget mon1{0xa1b2, 4352,
                                  "\\\\?\\DISPLAY#MSH062E#5&1a2b&0&UID4352#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"};
    const jlh::DisplayTarget mon2{0x1c3d4, 4357,
                                  "\\\\?\\DISPLAY#PSCCDD0#4&2c3d&0&UID4357#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"};
    const jlh::DisplayTarget mon3{0x1c3d4, 4358,
                                  "\\\\?\\DISPLAY#PSCCDD0#4&2c3d&0&UID4358#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"};
    CHECK(jlh::targetText(mon2) ==
          "0x1c3d4:4357 monitor=\"\\\\?\\DISPLAY#PSCCDD0#4&2c3d&0&UID4357#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}\" edid=none");
    CHECK(jlh::sameTarget(mon2, mon2) && !jlh::sameTarget(mon2, mon3) && !jlh::sameTarget(mon1, mon2));
    jlh::DisplayTarget t = mon2;
    t.monitor = "\\\\?\\display#psccdd0#4&2c3d&0&uid4357#{E6F07B5F-EE97-4A90-B076-33F57BF4EAA7}";
    CHECK(jlh::sameTarget(mon2, t));  // a device path is case-blind
    t = mon2;
    t.adapterLuid = 0x2e5f6;
    CHECK(!jlh::sameTarget(mon2, t));  // the same target id on another adapter
    t = mon2;
    t.id = 4358;
    CHECK(!jlh::sameTarget(mon2, t));  // the same monitor path on another target id
    t = mon2;
    t.monitor = "\\\\?\\DISPLAY#DEL4321#5&9f&0&UID4357#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
    CHECK(!jlh::sameTarget(mon2, t));  // another monitor on the same connector

    // 2026-11-30, reviews of #86 r3 and r4: the target LUID and id name a
    // connector, and the EDID manufacturer and product codes a model. Only
    // the device path says which monitor is on it; without one, any monitor
    // of that model, or any monitor, could be.
    const jlh::DisplayTarget bare{0x1c3d4, 4357, ""};
    const jlh::DisplayTarget edid{0x1c3d4, 4357, "", true, 0x6342, 0xcdd0};  // "PSC" 0xCDD0, no path
    const jlh::DisplayTarget both{0x1c3d4, 4357, mon2.monitor, true, 0x6342, 0xcdd0};
    CHECK(jlh::identifiesMonitor(mon2) && jlh::identifiesMonitor(both));
    CHECK(!jlh::identifiesMonitor(bare) && !jlh::identifiesMonitor(edid));
    t = bare;
    t.edidManufacturer = 0x6342;
    t.edidProduct = 0xcdd0;
    CHECK(!jlh::identifiesMonitor(t));
    CHECK(!jlh::sameTarget(bare, bare));  // the same connector, the monitor not known: not the same monitor
    CHECK(!jlh::sameTarget(t, t));
    // Another monitor of the same model on the same connector, neither with
    // a path, gives the same codes: not the same monitor.
    CHECK(!jlh::sameTarget(edid, edid));
    CHECK(!jlh::sameTarget(edid, bare) && !jlh::sameTarget(bare, edid));
    CHECK(!jlh::sameTarget(both, edid) && !jlh::sameTarget(edid, both));  // the path gone, the model the same
    CHECK(jlh::sameTarget(both, both));
    t = both;
    t.edidProduct = 0xcdd1;
    CHECK(!jlh::sameTarget(both, t));  // the same path, another model's codes
    t = both;
    t.edidManufacturer = 0x10ac;
    CHECK(!jlh::sameTarget(both, t));
    t = both;
    t.id = 4358;
    CHECK(!jlh::sameTarget(both, t));
    t = both;
    t.adapterLuid = 0x2e5f6;
    CHECK(!jlh::sameTarget(both, t));
    CHECK(!jlh::sameTarget(both, mon2) && !jlh::sameTarget(mon2, both));  // codes now, none before
    t = mon2;
    t.edidIds = true;  // codes now that happen to be 0:0
    CHECK(!jlh::sameTarget(mon2, t) && !jlh::sameTarget(t, mon2));
    CHECK(jlh::targetText(edid) == "0x1c3d4:4357 monitor=\"\" edid=0x6342:0xcdd0 target_identity=none");
    CHECK(jlh::targetText(bare) == "0x1c3d4:4357 monitor=\"\" edid=none target_identity=none");
    CHECK(jlh::targetText(both) == "0x1c3d4:4357 monitor=\"" + mon2.monitor + "\" edid=0x6342:0xcdd0");
    outs[1].attached = true;
    outs[1].left = 1920;
    outs[1].targets = {mon3};
    jlh::attachTargets(outs, {{"\\\\.\\DISPLAY1", mon1}, {"\\\\.\\display2", mon2}, {"\\\\.\\DISPLAY9", mon3}});
    CHECK(outs[0].targets.size() == 1 && jlh::sameTarget(outs[0].targets[0], mon1));
    CHECK(outs[1].targets.size() == 1 && jlh::sameTarget(outs[1].targets[0], mon2));  // the old one is gone, case-blind
    CHECK(jlh::describeOutputs(outs) ==
          "0=\\\\.\\DISPLAY1 \"Microsoft Basic Render Driver\" 0,0 1920x1080 luid=0xa1b2 target=0xa1b2:4352 "
          "monitor=\"\\\\?\\DISPLAY#MSH062E#5&1a2b&0&UID4352#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}\" edid=none; "
          "1=\\\\.\\DISPLAY2 \"Microsoft Basic Render Driver\" 1920,0 1920x1080 luid=0x1c3d4 target=0x1c3d4:4357 "
          "monitor=\"\\\\?\\DISPLAY#PSCCDD0#4&2c3d&0&UID4357#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}\" edid=none");
    jlh::attachTargets(outs, {{"\\\\.\\DISPLAY2", mon2}, {"\\\\.\\DISPLAY2", mon3}});  // cloned onto two
    CHECK(outs[0].targets.empty() && outs[1].targets.size() == 2);
    CHECK(jlh::describeOutputs(outs).find("luid=0x1c3d4 target=0x1c3d4:4357 monitor=") != std::string::npos &&
          jlh::describeOutputs(outs).find("UID4357#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}\" edid=none target=0x1c3d4:4358") !=
              std::string::npos);
    jlh::attachTargets(outs, {});  // no paths (or they could not be read)
    CHECK(outs[0].targets.empty() && outs[1].targets.empty());
    jlh::attachTargets(odd, {{"", mon1}});  // an output without a name gets no path without one
    CHECK(odd[0].targets.empty() && odd[1].targets.empty());
    CHECK(jlh::luidText(0) == "0x0" && jlh::luidText(0x1c3d4) == "0x1c3d4" &&
          jlh::luidText(0xffffffff00000001ull) == "0xffffffff00000001");
    CHECK(jlh::outputSpecText(jlh::OutputSpec{}) == "first");
    CHECK(jlh::parseOutputSpec("3", s) && jlh::outputSpecText(s) == "index 3");
    CHECK(jlh::parseOutputSpec("display2", s) && jlh::outputSpecText(s) == "\\\\.\\DISPLAY2");

    CHECK(std::string(jlh::dxgiErrorName(0x887A0026u)) == "access_lost");
    CHECK(std::string(jlh::dxgiErrorName(0x887A0027u)) == "wait_timeout");
    CHECK(std::string(jlh::dxgiErrorName(0x887A0005u)) == "device_removed");
    CHECK(std::string(jlh::dxgiErrorName(0x887A0007u)) == "device_reset");
    CHECK(std::string(jlh::dxgiErrorName(0x887A0022u)) == "not_currently_available");
    CHECK(std::string(jlh::dxgiErrorName(0x887A0028u)) == "session_disconnected");
    CHECK(std::string(jlh::dxgiErrorName(0x80070005u)) == "access_denied");
    CHECK(jlh::dxgiErrorName(0) == nullptr && jlh::dxgiErrorName(0x887A0003u) == nullptr);
#ifdef _WIN32
    // The names against the SDK's own values.
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_ACCESS_LOST))) == "access_lost");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_WAIT_TIMEOUT))) == "wait_timeout");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_DEVICE_REMOVED))) == "device_removed");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_DEVICE_RESET))) == "device_reset");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_DEVICE_HUNG))) == "device_hung");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_INVALID_CALL))) == "invalid_call");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_NOT_FOUND))) == "not_found");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_UNSUPPORTED))) == "unsupported");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE))) == "not_currently_available");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(DXGI_ERROR_SESSION_DISCONNECTED))) == "session_disconnected");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(E_ACCESSDENIED))) == "access_denied");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(E_INVALIDARG))) == "invalid_arg");
    CHECK(std::string(jlh::dxgiErrorName(uint32_t(E_OUTOFMEMORY))) == "out_of_memory");
#endif
}

// 2026-11-29: after capture failed to open or was lost, the wait before it
// opens again (100 ms doubling to 1 s, back to 100 ms once a frame came),
// and which failures reach the log.
static void testReopenBackoff() {
    using Ms = std::chrono::milliseconds;
    jlh::ReopenBackoff b;
    const long long want[] = {100, 200, 400, 800, 1000, 1000, 1000};
    std::vector<uint64_t> logged;
    for (int i = 0; i < 7; ++i) {
        CHECK(b.failed("dda.no_output") == Ms(want[i]));
        if (b.shouldLog()) logged.push_back(b.failures());
    }
    for (int i = 7; i < 70; ++i) {
        CHECK(b.failed("dda.no_output") == Ms(1000));  // never longer: the output may come back any time
        if (b.shouldLog()) logged.push_back(b.failures());
    }
    CHECK((logged == std::vector<uint64_t>{1, 2, 4, 8, 16, 32, 64}));
    CHECK(b.failed("dda.duplicate hr=0x80070005 (access_denied)") == Ms(1000) && b.shouldLog());  // another error
    CHECK(b.failed("dda.duplicate hr=0x80070005 (access_denied)") == Ms(1000) && !b.shouldLog());
    CHECK(b.failures() == 72);
    b.succeeded();
    CHECK(b.failures() == 0);
    CHECK(b.failed("dda.acquire hr=0x887a0026 (access_lost)") == Ms(100) && b.shouldLog());
    CHECK(b.failed("dda.acquire hr=0x887a0026 (access_lost)") == Ms(200) && b.shouldLog());
    b.succeeded();
    CHECK(b.failed("dda.acquire hr=0x887a0026 (access_lost)") == Ms(100) && b.shouldLog());  // logged again after a frame
    for (int i = 0; i < 100000; ++i) b.failed("x");  // no overflow in the doubling
    CHECK(b.failed("x") == Ms(1000));
}

// 2026-11-29, DDA on the capture thread: duplication hands out a frame only
// when the desktop changed. A new session on a still desktop gets the frame
// the capture holds, put again under the new epoch, as the capture thread
// does it (epoch() before the acquire; acquire times out; RepeatOnNewSession
// says whether to put the held frame). A grab put under the epoch is not
// repeated; a repeat begun before a takeover is stale and is asked again.
static void testRepeatOnNewSession() {
    using Ms = std::chrono::milliseconds;
    using SC = std::chrono::steady_clock;
    jlh::LatestSlot<std::vector<int>> slot;
    jlh::SessionFeed<std::vector<int>> feed(slot);
    jlh::RepeatOnNewSession rep;
    std::vector<int> held{1}, work, picture;  // `held`: what duplication handed out last
    // One pass of the capture thread with a desktop that does not change
    // (acquire times out), or with a new frame `changed`.
    auto pass = [&](int changed) {
        const uint64_t e = slot.epoch();
        bool put = false;
        if (changed) {
            held.assign(1, changed);
            put = true;
        } else if (rep.wanted(e)) {
            put = true;
        }
        if (put) {
            work = held;
            slot.put(work, e);
            rep.put(e);
        }
        return put;
    };
    CHECK(rep.wanted(slot.epoch()));  // nothing put yet
    CHECK(pass(1));                   // the first frame after open
    CHECK(feed.take(picture, SC::now()) && picture == std::vector<int>{1});
    CHECK(!pass(0) && !pass(0));  // still desktop, same session: nothing again
    CHECK(!feed.take(picture, SC::now()));

    feed.newSession();  // a takeover; the desktop stays still
    CHECK(!feed.picture());
    CHECK(pass(0));  // the held frame, under the new epoch
    CHECK(feed.take(picture, SC::now() + Ms(100)) && picture == std::vector<int>{1} && feed.picture());
    CHECK(!pass(0));  // once only

    // A takeover between the epoch read and the put: the repeat is stale,
    // and the next pass repeats under the newer epoch.
    {
        const uint64_t e = slot.epoch();
        feed.newSession();
        work = held;
        slot.put(work, e);  // stale: dropped
        rep.put(e);
    }
    CHECK(!feed.take(picture, SC::now() + Ms(20)) && !feed.picture());
    CHECK(pass(0));
    CHECK(feed.take(picture, SC::now() + Ms(100)) && picture == std::vector<int>{1} && feed.picture());

    // A change after the takeover: that frame, no repeat needed after it.
    feed.newSession();
    CHECK(pass(2) && !pass(0));
    CHECK(feed.take(picture, SC::now() + Ms(100)) && picture == std::vector<int>{2} && feed.picture());
    CHECK(slot.stale() == 1);
}

// 2026-11-29, review of #86: --capture-output picks its output once and
// keeps to it. Before, every reopen took the index again: with
// --capture-output 1, once \\.\DISPLAY2 was removed \\.\DISPLAY3 took
// index 1 and was streamed (and the pointer mapped to it). Now the output
// found first is pinned by device name and adapter LUID, and only that one
// is opened again: removed (none), reordered and plugged back (found where
// it is now). 2026-11-30, review of #86 r2: and only while it is shown on
// the same monitor (target LUID, target id, monitor device path) as when it
// was pinned: the same name on the same adapter on another target or
// another monitor is refused, so are no monitor and two (cloned).
static void testOutputPin() {
    using E = jlh::OutputEntry;
    using T = jlh::DisplayTarget;
    const uint64_t basic = 0xa1b2, vdd = 0x1c3d4, other = 0x2e5f6;
    const std::string guid = "#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
    const T m1{basic, 4352, "\\\\?\\DISPLAY#MSH062E#5&1a2b&0&UID4352" + guid};
    const T m2{vdd, 4357, "\\\\?\\DISPLAY#PSCCDD0#4&2c3d&0&UID4357" + guid};
    const T m3{other, 4360, "\\\\?\\DISPLAY#XYZ0001#4&3e4f&0&UID4360" + guid};
    const T m2OtherTarget{vdd, 4358, "\\\\?\\DISPLAY#PSCCDD0#4&2c3d&0&UID4358" + guid};  // same adapter
    const T m2OtherMonitor{vdd, 4357, "\\\\?\\DISPLAY#DEL4321#5&9f&0&UID4357" + guid};   // same connector
    const E d1{"Microsoft Basic Render Driver", "\\\\.\\DISPLAY1", true, 0, 0, 1920, 1080, basic, {m1}};
    const E d2{"Microsoft Basic Render Driver", "\\\\.\\DISPLAY2", true, 1920, 0, 1920, 1080, vdd, {m2}};
    const E d3{"Another virtual display", "\\\\.\\DISPLAY3", true, 1920, 0, 2560, 1440, other, {m3}};
    auto on = [](E e, std::vector<T> targets) {
        e.targets = std::move(targets);
        return e;
    };
    const std::string d1Text = "0=\\\\.\\DISPLAY1 \"Microsoft Basic Render Driver\" 0,0 1920x1080 luid=0xa1b2 "
                               "target=0xa1b2:4352 monitor=\"\\\\?\\DISPLAY#MSH062E#5&1a2b&0&UID4352" + guid + "\" edid=none";
    const std::string pin2 =
        "\\\\.\\DISPLAY2 luid=0x1c3d4 target=0x1c3d4:4357 monitor=\"\\\\?\\DISPLAY#PSCCDD0#4&2c3d&0&UID4357" + guid +
        "\" edid=none";
    jlh::OutputSpec s;
    jlh::OutputChoice c;
    CHECK(jlh::parseOutputSpec("1", s));
    CHECK(jlh::matchOutput({d1, d3}, s) == 1);  // the index alone: the wrong output, what reopen did before
    c.set(s);
    CHECK(!c.pinned() && c.pinText().empty());
    CHECK(c.pick({d1}) == -1 && !c.pinned());  // not there yet: nothing pinned, the next open looks again
    CHECK(c.missing({d1}) == "dda.no_output want=index 1 have=" + d1Text);
    // There, but on no monitor, or on two: which monitor is not clear, so
    // nothing is pinned and the next open looks again.
    CHECK(c.pick({d1, on(d2, {})}) == -1 && !c.pinned());
    CHECK(c.missing({d1, on(d2, {})}).find("dda.no_output want=index 1 targets=0 have=") == 0);
    CHECK(c.pick({d1, on(d2, {m2, m2OtherTarget})}) == -1 && !c.pinned());
    CHECK(c.missing({d1, on(d2, {m2, m2OtherTarget})}).find("dda.no_output want=index 1 targets=2 have=") == 0);
    CHECK(c.pick({d1, d2}) == 1 && c.pinned());  // the first open that finds it on one monitor
    CHECK(c.pinText() == pin2);
    CHECK(c.pick({d1, d2}) == 1);  // a reopen, nothing changed
    // Removed, and another output takes index 1: not that one.
    CHECK(c.pick({d1, d3}) == -1);
    CHECK(c.missing({d1, d3}) ==
          "dda.no_output want=index 1 pinned=" + pin2 + " have=" + d1Text +
              "; 1=\\\\.\\DISPLAY3 \"Another virtual display\" 1920,0 2560x1440 luid=0x2e5f6 target=0x2e5f6:4360 "
              "monitor=\"\\\\?\\DISPLAY#XYZ0001#4&3e4f&0&UID4360" + guid + "\" edid=none");
    CHECK(c.pick({d1}) == -1 && c.pick({}) == -1);
    CHECK(c.pick({d2, d1}) == 0);      // reordered: where it is now
    CHECK(c.pick({d1, d3, d2}) == 2);  // plugged back after another one
    E sameNameOtherAdapter = d2;
    sameNameOtherAdapter.adapterLuid = other;
    CHECK(c.pick({d1, sameNameOtherAdapter}) == -1);  // the name on another adapter is another output
    // The same GDI name on the same adapter, put on another monitor: not
    // the output that was pinned.
    CHECK(c.pick({d1, on(d2, {m2OtherTarget})}) == -1);   // another target (connector) of that adapter
    CHECK(c.pick({d1, on(d2, {m2OtherMonitor})}) == -1);  // another monitor on the same target
    CHECK(c.pick({d1, on(d2, {m3})}) == -1);              // a target of another adapter
    CHECK(c.pick({d1, on(d2, {T{vdd, 4358, m2.monitor}})}) == -1);  // its monitor path on another target id
    CHECK(c.pick({d1, on(d2, {T{other, 4357, m2.monitor}})}) == -1);  // ... on another adapter
    CHECK(c.pick({d1, on(d2, {})}) == -1);                // on no monitor (or the monitors could not be read)
    CHECK(c.pick({d1, on(d2, {m2, m2OtherTarget})}) == -1);  // cloned onto a second one: not clear
    CHECK(c.pick({d1, on(d2, {m2OtherTarget, m2})}) == -1);
    CHECK(c.missing({d1, on(d2, {m2OtherTarget})}).find("dda.no_output want=index 1 pinned=" + pin2 + " have=") == 0);
    CHECK(c.pick({d1, d2}) == 1);  // back on its monitor
    E lower = d2;
    lower.device = "\\\\.\\display2";
    lower.targets[0].monitor = "\\\\?\\display#psccdd0#4&2c3d&0&uid4357" + guid;
    CHECK(c.pick({d1, lower}) == 1);  // DXGI's and the device path's case are not ours
    CHECK(c.pinText() == pin2);       // still the first one found

    // By name: the same.
    CHECK(jlh::parseOutputSpec("display2", s));
    c.set(s);  // a new spec forgets the pin
    CHECK(!c.pinned() && c.pinText().empty());
    CHECK(c.pick({on(d2, {m2, m2OtherTarget}), d1}) == -1 && !c.pinned());
    CHECK(c.missing({on(d2, {}), d1}).find("dda.no_output want=\\\\.\\DISPLAY2 targets=0 have=") == 0);
    CHECK(c.pick({d2, d1}) == 0 && c.pinned());
    CHECK(c.pick({d1, d3}) == -1);
    CHECK(c.pick({d1, sameNameOtherAdapter}) == -1);
    CHECK(c.pick({d1, on(d2, {m2OtherTarget})}) == -1);
    CHECK(c.pick({d1, on(d2, {m2OtherMonitor})}) == -1);
    CHECK(c.pick({d3, d1, d2}) == 2);

    // Pinned on another monitor: m2OtherTarget is now the one.
    c.set(s);
    CHECK(c.pick({d1, on(d2, {m2OtherTarget})}) == 1 && c.pinned());
    CHECK(c.pick({d1, d2}) == -1 && c.pick({d1, on(d2, {m2OtherTarget})}) == 1);

    // 2026-11-30, reviews of #86 r3 and r4: a target with an empty device
    // path names a connector, not the monitor on it, and its EDID codes
    // name only a model: another monitor of that model could be there. So
    // with no path nothing is pinned or opened again (dda.no_output ...
    // target_identity=none) and the next open looks again, as for an
    // output on no monitor.
    const T bare{vdd, 4357, ""};
    const T edid{vdd, 4357, "", true, 0x6342, 0xcdd0};  // "PSC" 0xCDD0, no path
    const T both{vdd, 4357, m2.monitor, true, 0x6342, 0xcdd0};
    T bothOtherModel = both;
    bothOtherModel.edidProduct = 0xcdd1;
    T bothOtherMaker = both;
    bothOtherMaker.edidManufacturer = 0x10ac;
    const std::string out2 = "1=\\\\.\\DISPLAY2 \"Microsoft Basic Render Driver\" 1920,0 1920x1080 luid=0x1c3d4 ";
    const std::string bare2 = out2 + "target=0x1c3d4:4357 monitor=\"\" edid=none target_identity=none";
    const std::string edid2 = out2 + "target=0x1c3d4:4357 monitor=\"\" edid=0x6342:0xcdd0 target_identity=none";
    CHECK(jlh::parseOutputSpec("1", s));
    c.set(s);
    CHECK(c.pick({d1, on(d2, {bare})}) == -1 && !c.pinned());  // first pin: no path, no codes
    CHECK(c.missing({d1, on(d2, {bare})}) ==
          "dda.no_output want=index 1 targets=1 target_identity=none have=" + d1Text + "; " + bare2);
    CHECK(c.pick({d1, on(d2, {edid})}) == -1 && !c.pinned());  // first pin: no path, a model's codes
    CHECK(c.missing({d1, on(d2, {edid})}) ==
          "dda.no_output want=index 1 targets=1 target_identity=none have=" + d1Text + "; " + edid2);
    CHECK(c.pick({d1, on(d2, {edid})}) == -1 && !c.pinned());  // and on the next open: still not
    CHECK(c.missing({d1, on(d2, {edid, edid})}).find("dda.no_output want=index 1 targets=2 have=") == 0);
    CHECK(c.pick({d1, on(d2, {both})}) == 1 && c.pinned());  // its path can be read: pinned then
    CHECK(c.pinText() == "\\\\.\\DISPLAY2 luid=0x1c3d4 target=0x1c3d4:4357 monitor=\"" + m2.monitor +
                             "\" edid=0x6342:0xcdd0");
    CHECK(c.pick({d1, on(d2, {both})}) == 1);  // reopen: the same path and codes
    CHECK(c.pick({on(d2, {both}), d1}) == 0);
    // Reopen after another monitor of the same model was put on that
    // connector, with no path: the same codes, refused.
    CHECK(c.pick({d1, on(d2, {edid})}) == -1);
    CHECK(c.missing({d1, on(d2, {edid})}) ==
          "dda.no_output want=index 1 pinned=" + c.pinText() + " have=" + d1Text + "; " + edid2);
    CHECK(c.pick({d1, on(d2, {bare})}) == -1);
    CHECK(c.pick({d1, on(d2, {bothOtherModel})}) == -1);  // the same path, another model's codes
    CHECK(c.pick({d1, on(d2, {bothOtherMaker})}) == -1);
    CHECK(c.pick({d1, on(d2, {T{vdd, 4358, m2OtherTarget.monitor, true, 0x6342, 0xcdd0}})}) == -1);  // another connector
    CHECK(c.pick({d1, on(d2, {m2})}) == -1);  // the path, no codes now: not what was pinned
    CHECK(c.pick({d1, on(d2, {both, both})}) == -1);
    CHECK(c.pick({d1, on(d2, {both})}) == 1);  // back
    // Pinned by its path alone: a reopen whose target has lost the path,
    // with or without the codes, is refused; so is one with codes now.
    c.set(s);
    CHECK(c.pick({d1, d2}) == 1 && c.pinned() && c.pinText() == pin2);
    CHECK(c.pick({d1, on(d2, {bare})}) == -1);
    CHECK(c.pick({d1, on(d2, {edid})}) == -1);
    CHECK(c.pick({d1, on(d2, {both})}) == -1);
    CHECK(c.pick({d1, d2}) == 1);
    // By name: the same.
    CHECK(jlh::parseOutputSpec("display2", s));
    c.set(s);
    CHECK(c.pick({on(d2, {bare}), d1}) == -1 && !c.pinned());
    CHECK(c.pick({on(d2, {edid}), d1}) == -1 && !c.pinned());
    CHECK(c.missing({on(d2, {edid}), d1}).find("dda.no_output want=\\\\.\\DISPLAY2 targets=1 target_identity=none have=") == 0);
    CHECK(c.pick({on(d2, {both}), d1}) == 0 && c.pinned());
    CHECK(c.pick({d1, on(d2, {edid})}) == -1 && c.pick({d1, on(d2, {bothOtherModel})}) == -1);
    CHECK(c.pick({d1, on(d2, {both})}) == 1);

    // No --capture-output: nothing pinned and no monitor checked, the first
    // output on every open, as before.
    c.set(jlh::OutputSpec{});
    CHECK(c.pick({d1, d2}) == 0 && !c.pinned());
    CHECK(c.pick({d3, d1}) == 0 && !c.pinned());
    CHECK(c.pick({on(d1, {}), d2}) == 0 && !c.pinned());
    CHECK(c.pick({on(d1, {m1, m2}), d2}) == 0 && !c.pinned());
    CHECK(c.pick({on(d1, {bare}), d2}) == 0 && !c.pinned());
    CHECK(c.pick({}) == -1 && c.missing({}) == "dda.no_output");
}

// 2026-11-29, review of #86: the capture thread's waits end at stop(). Its
// pacing wait (StopFlag::waitUntil, one --fps interval: 1 s at --fps 1) and
// DDA's readback (pollUntil around Map with DO_NOT_WAIT) used to be a plain
// sleep and a blocking Map, so stop() waited for them. Each wait here would
// last 3 s without the stop; stop() must end it within 500 ms.
static void testCaptureStop() {
    using SC = std::chrono::steady_clock;
    using Ms = std::chrono::milliseconds;
    const auto msSince = [](SC::time_point t) {
        return std::chrono::duration_cast<Ms>(SC::now() - t).count();
    };
    const auto bound = 500;
    {
        jlh::StopFlag f;
        CHECK(!f.stopped() && !f.waitUntil(SC::now()));  // a deadline that has passed: at once
        bool stopped = false;
        std::thread t([&] { stopped = f.waitUntil(SC::now() + std::chrono::seconds(3)); });
        std::this_thread::sleep_for(Ms(50));  // waiting now
        const auto t0 = SC::now();
        f.stop();
        t.join();
        const auto took = msSince(t0);
        CHECK(stopped && took < bound);
        std::printf("  (pacing wait: stop() returned in %lld ms)\n", (long long)took);
        const auto t1 = SC::now();
        CHECK(f.stopped() && f.waitUntil(SC::now() + std::chrono::seconds(3)) && msSince(t1) < bound);
    }
    // A readback that does not finish: tried again until stop(), first
    // spinning, then napping (stopped in each phase).
    for (const auto spin : {Ms(10), Ms(3000)}) {
        jlh::StopFlag f;
        std::atomic<int> tries{0};
        const auto valve = SC::now() + std::chrono::seconds(3);  // ends the poll if stop() did not
        bool done = true;
        std::thread t([&] {
            done = jlh::pollUntil([&] { ++tries; return SC::now() > valve; }, &f, spin, Ms(1));
        });
        std::this_thread::sleep_for(Ms(60));  // past a 10 ms spin: napping; within a 3 s one: spinning
        const auto t0 = SC::now();
        f.stop();
        t.join();
        const auto took = msSince(t0);
        CHECK(!done && took < bound && tries.load() > 1);
        std::printf("  (readback poll, spin %lld ms: stop() returned in %lld ms after %d tries)\n",
                    (long long)spin.count(), (long long)took, tries.load());
    }
    int n = 0;
    CHECK(jlh::pollUntil([&] { return ++n == 3; }, nullptr, Ms(20), Ms(1)) && n == 3);  // ready on the third try
    n = 0;
    CHECK(jlh::pollUntil([&] { return ++n == 3; }, nullptr, Ms(0), Ms(1)) && n == 3);  // napping, no stop flag
    jlh::StopFlag stopped;
    stopped.stop();
    n = 0;
    CHECK(jlh::pollUntil([&] { ++n; return true; }, &stopped, Ms(20), Ms(1)) && n == 1);  // done wins: a Map that worked is used
    n = 0;
    const auto valve = SC::now() + std::chrono::seconds(2);  // ends the poll if the stop is not seen
    CHECK(!jlh::pollUntil([&] { ++n; return SC::now() > valve; }, &stopped, Ms(20), Ms(1)) &&
          n == 1);  // stopped: one try, no wait
}

// ------------------------------------------------------------------- H6
// NACK retransmit cache, ABR and the pacing that follows it
// (host_netq.hpp), against the viewer's own NACK and report encoders
// (video_receiver.hpp encodeNack, abr.hpp encodeReceiverReport) and its
// receiver (jl::VideoReceiver, strict + NACK as Store v0.4.1 runs it).

static std::vector<uint8_t> h6Frame(uint64_t fid, size_t n) {
    std::vector<uint8_t> au(n);
    for (size_t i = 0; i < n; ++i) au[i] = uint8_t(fid * 31 + i * 7 + 1);
    return au;
}
static std::shared_ptr<const jlh::netq::Packets> h6Packets(uint64_t fid, size_t n, bool key, uint64_t captureUs = 0) {
    const auto au = h6Frame(fid, n);
    return std::make_shared<const jlh::netq::Packets>(
        jlh::packetizeMr02ToSeal(fid, au.data(), au.size(), key, jlh::auth::kTagBytes, captureUs));
}

// 0x41 and 0x42 as the viewer writes them, read by the host's parser.
static void testNetqWire() {
    using jlh::NackRange;
    // NACK: the viewer's encoder, the host's parser (the Mac's checks).
    const std::vector<jl::NackRange> vr{{0, 1}, {5, 3}};
    auto p = jl::encodeNack(7, 0x0102030405060708ULL, vr);
    auto m = jlh::parseMrm1(p.data(), p.size());
    CHECK(m && m->type == jlh::kMrm1Nack && m->seq == 7 && m->nackFrameId == 0x0102030405060708ULL);
    CHECK(m && m->nackRanges.size() == 2 && m->nackRanges[0] == (NackRange{0, 1}) && m->nackRanges[1] == (NackRange{5, 3}));
    p = jl::encodeNack(8, 42, {{0, 0xFFFF}});
    m = jlh::parseMrm1(p.data(), p.size());
    CHECK(m && m->nackRanges.size() == 1 && m->nackRanges[0].wholeFrame());
    std::vector<jl::NackRange> many;
    for (uint16_t i = 0; i < 32; ++i) many.push_back({uint16_t(i * 2), 1});
    p = jl::encodeNack(9, 43, many);
    m = jlh::parseMrm1(p.data(), p.size());
    CHECK(m && m->nackRanges.size() == 32 && p.size() == 19 + 4 * 32);
    // Malformed: no range, 33 ranges, a byte too many or too few, an empty range.
    auto bad = jl::encodeNack(1, 2, {{1, 1}});
    bad[18] = 0;
    CHECK(!jlh::parseMrm1(bad.data(), 19));
    bad = jl::encodeNack(1, 2, many);
    bad[18] = 33;
    bad.insert(bad.end(), {0, 70, 0, 1});
    CHECK(!jlh::parseMrm1(bad.data(), bad.size()));
    bad = jl::encodeNack(1, 2, {{1, 1}});
    bad.push_back(0);
    CHECK(!jlh::parseMrm1(bad.data(), bad.size()));
    CHECK(!jlh::parseMrm1(bad.data(), bad.size() - 2));
    bad = jl::encodeNack(1, 2, {{1, 0}});
    CHECK(!jlh::parseMrm1(bad.data(), bad.size()));
    uint64_t fid = 0;
    std::vector<NackRange> ranges;
    p = jl::encodeNack(1, 2, {{1, 1}});
    p[5] = 0x42;
    CHECK(!jlh::parseNack(p.data(), p.size(), fid, ranges));

    // Receiver report: every field through, and the Mac's refusals.
    jl::ReceiverReport r;
    r.slopeValid = true;
    r.windowMs = 250;
    r.expected = 400;
    r.lostRaw = 12;
    r.lostAfterNack = 3;
    r.slope01Ms = -25;
    r.rttMs = 18;
    p = jl::encodeReceiverReport(9, r);
    CHECK(p.size() == jl::kReceiverReportBytes);
    m = jlh::parseMrm1(p.data(), p.size());
    CHECK(m && m->type == jlh::kMrm1ReceiverReport && m->seq == 9);
    if (m) {
        const auto& g = m->report;
        CHECK(g.slopeValid && g.windowMs == 250 && g.expected == 400 && g.lostRaw == 12 && g.lostAfterNack == 3 &&
              g.slope01Ms == -25 && g.rttMs == 18);
    }
    auto longer = p;
    longer.push_back(0xAA);  // trailing bytes: ignored, as the Mac
    CHECK(jlh::parseMrm1(longer.data(), longer.size()));
    CHECK(!jlh::parseMrm1(p.data(), p.size() - 1));
    auto r2 = r;
    r2.windowMs = 0;
    p = jl::encodeReceiverReport(1, r2);
    CHECK(!jlh::parseMrm1(p.data(), p.size()));
    r2 = r;
    r2.lostAfterNack = 13;  // more than lost_raw
    p = jl::encodeReceiverReport(1, r2);
    CHECK(!jlh::parseMrm1(p.data(), p.size()));
    r2 = r;
    r2.lostRaw = 401;  // more than expected
    r2.lostAfterNack = 0;
    p = jl::encodeReceiverReport(1, r2);
    CHECK(!jlh::parseMrm1(p.data(), p.size()));
}

static void testNetqHelpers() {
    using jlh::NackRange;
    using jlh::netq::packetIndices;
    CHECK(packetIndices({{2, 3}}, 10) == (std::vector<size_t>{2, 3, 4}));
    CHECK(packetIndices({{1, 2}, {2, 2}}, 10) == (std::vector<size_t>{1, 2, 3}));
    CHECK(packetIndices({{5, 1}, {0, 1}}, 10) == (std::vector<size_t>{0, 5}));
    CHECK(packetIndices({{8, 5}}, 10) == (std::vector<size_t>{8, 9}));
    CHECK(packetIndices({{12, 1}}, 10).empty());
    CHECK(packetIndices({{0, 0xFFFF}}, 4) == (std::vector<size_t>{0, 1, 2, 3}));
    CHECK(packetIndices({{3, 1}, {0, 0xFFFF}}, 4).size() == 4);
    CHECK(packetIndices({{0, 0xFFFF}}, 0).empty());

    // The resent copy: byte for byte the original, flag 0x04 added; the
    // key, last and capture-time flags and the capture time stay.
    const auto pk = h6Packets(77, 3000, true, 123456789);
    CHECK(pk->size() == 3);
    for (const auto& o : *pk) {
        const auto c = jlh::netq::retransmitCopy(o);
        CHECK(c.size() == o.size());
        CHECK(c[5] == (o[5] | 0x04) && (o[5] & 0x04) == 0 && (c[5] & 0x09) == 0x09);
        CHECK(std::equal(c.begin() + 6, c.end(), o.begin() + 6) && std::equal(c.begin(), c.begin() + 5, o.begin()));
    }
    CHECK(jlh::netq::kMr02Retransmit == 0x04);

    // Audio reserve and pacing (the Mac's videoBps and udpPaceAuto).
    using jlh::netq::videoKbps;
    CHECK(videoKbps(18000, true) == 17830 && videoKbps(18000, false) == 18000);
    CHECK(videoKbps(6000, true) == 5830);
    CHECK(videoKbps(200, true) == 100 && videoKbps(0, true) == 0);
    using jlh::netq::paceBitrateMbps;
    CHECK(paceBitrateMbps(18000) == 18 && paceBitrateMbps(17001) == 18 && paceBitrateMbps(6000) == 6);
    CHECK(paceBitrateMbps(0) == 1 && paceBitrateMbps(1) == 1);
    CHECK(jlh::Pacer(paceBitrateMbps(18000)).mbps() > 71.9 && jlh::Pacer(paceBitrateMbps(18000)).mbps() < 72.1);
    CHECK(jlh::Pacer(paceBitrateMbps(6000)).mbps() > 39.9 && jlh::Pacer(paceBitrateMbps(6000)).mbps() < 40.1);

    // VIDEO_CONFIG: 0x20 and 0x40 only when on, only when accepted; the
    // viewer reads them as hostSupportsNack / hostSupportsAbr
    // (control_channel.hpp).
    const uint8_t autoReq[6] = {1, 0, 0x03, 0, 0, 0};
    auto d = jlh::decideVideoConfig(autoReq, 6, 25, 1920, 1080);
    CHECK(d.accepted && d.ack[3] == 0x08);
    d = jlh::decideVideoConfig(autoReq, 6, 25, 1920, 1080, true, true, true);
    CHECK(d.accepted && d.ack[3] == (0x08 | 0x20 | 0x40 | 0x80));
    d = jlh::decideVideoConfig(autoReq, 6, 25, 1920, 1080, false, true, false);
    CHECK(d.accepted && d.ack[3] == (0x08 | 0x20));
    d = jlh::decideVideoConfig(autoReq, 6, 25, 1920, 1080, false, false, true);
    CHECK(d.accepted && d.ack[3] == (0x08 | 0x40));
    const uint8_t badRate[6] = {1, 1, 0x01, 0, 0, 101};
    d = jlh::decideVideoConfig(badRate, 6, 25, 1920, 1080, true, true, true);
    CHECK(!d.accepted && d.ack[3] == 0);
}

static void testRetransmitCache() {
    using jlh::netq::RetransmitCache;
    RetransmitCache c;
    c.insert(1, 1, h6Packets(1, 2000, true), 0);
    c.insert(1, 2, h6Packets(2, 2000, false), 100'000);
    c.insert(1, 3, h6Packets(3, 2000, false), 200'000);
    CHECK(c.frames() == 3 && c.bytes() == 3 * (2000 + 2 * 20));
    CHECK(c.lookup(1, 2, 200'000) != nullptr);
    CHECK(c.lookup(2, 2, 200'000) == nullptr);  // another session's frame 2
    CHECK(c.lookup(1, 9, 200'000) == nullptr);
    // 250 ms: still there at exactly 250 ms, gone after.
    CHECK(c.lookup(1, 1, 250'000) != nullptr);
    CHECK(c.lookup(1, 1, 250'001) == nullptr);
    c.evict(250'001);
    CHECK(c.frames() == 2 && c.lookup(1, 2, 250'001) != nullptr);
    // A frame id that goes backwards (another stream) empties it.
    c.insert(1, 2, h6Packets(2, 500, true), 260'000);
    CHECK(c.resets() == 1 && c.frames() == 1 && c.bytes() == 520);
    const auto* e = c.lookup(1, 2, 260'000);
    CHECK(e && e->packets->size() == 1 && e->bytes == 520);
    // 32 frames at most, oldest out first.
    RetransmitCache n;
    for (uint64_t f = 1; f <= 40; ++f) n.insert(3, f, h6Packets(f, 100, false), 1000);
    CHECK(n.frames() == 32 && !n.lookup(3, 8, 1000) && n.lookup(3, 9, 1000) && n.lookup(3, 40, 1000));
    // 4 MiB at most.
    RetransmitCache b;
    auto big = std::make_shared<jlh::netq::Packets>(600, std::vector<uint8_t>(1024, 0x5A));
    for (uint64_t f = 1; f <= 8; ++f) b.insert(4, f, big, 1000);
    CHECK(b.frames() == 6 && b.bytes() == 6 * 600 * 1024 && b.bytes() <= RetransmitCache::kMaxBytes);
    CHECK(!b.lookup(4, 2, 1000) && b.lookup(4, 3, 1000));
    b.clear();
    CHECK(b.frames() == 0 && b.bytes() == 0);
    b.insert(4, 1, nullptr, 0);
    CHECK(b.frames() == 0);
}

static void testRetransmitBudget() {
    jlh::netq::RetransmitBudget b(18000);
    CHECK(b.bytesPerWindow() == 45000);  // 18 Mbit/s: 225 kB per 100 ms, 20% of that
    CHECK(b.take(40000, 0));
    CHECK(!b.take(6000, 1000));
    CHECK(b.take(5000, 1000) && b.used() == 45000);
    CHECK(!b.take(1, 50'000));
    CHECK(b.take(40000, 100'000));  // the send at 0 left the window
    CHECK(!b.take(1, 100'500));
    CHECK(b.take(1, 10));  // clock went backwards: window emptied
    b.setKbps(6000);
    CHECK(b.bytesPerWindow() == 15000);
    b.setKbps(0);
    CHECK(b.bytesPerWindow() >= 1);
}

static void testRetransmitter() {
    using jlh::netq::NackResult;
    using jlh::netq::Resend;
    const double T = 1000.0 / 60;
    {
        jlh::netq::Retransmitter off(false, 18000, T);
        off.noteFrame(1, 1, h6Packets(1, 3000, true), 0);
        size_t n = 9;
        CHECK(off.onNack(1, 1, {{0, 1}}, 1000, false, &n) == NackResult::Disabled && n == 0);
        const auto s = off.stats();
        CHECK(s.nackRx == 1 && s.disabled == 1 && s.cacheFrames == 0 && s.pending == 0);
        CHECK(!off.enabled());
    }
    jlh::netq::Retransmitter r(true, 18000, T);
    CHECK(r.enabled());
    const auto pk = h6Packets(10, 5000, false, 4242);
    CHECK(pk->size() == 5);
    r.noteFrame(5, 10, pk, 0);
    size_t n = 0;
    CHECK(r.onNack(5, 10, {{1, 2}}, 1000, false, &n) == NackResult::Sent && n == 2);
    Resend out;
    CHECK(r.takeResend(out, 1000) && out.gen == 5 && out.packet == jlh::netq::retransmitCopy((*pk)[1]));
    CHECK(out.queuedUs == 1000);
    CHECK(r.takeResend(out, 1000) && out.gen == 5 && out.packet == jlh::netq::retransmitCopy((*pk)[2]));
    CHECK(!r.takeResend(out, 1000));
    auto s = r.stats();
    CHECK(s.nackRx == 1 && s.packetsResent == 2 && s.bytesResent == (*pk)[1].size() + (*pk)[2].size());
    CHECK(s.cacheFrames == 1 && s.budgetBytes == 45000);
    // Misses: another session, an unknown frame, an expired one. Held: nothing goes.
    CHECK(r.onNack(6, 10, {{0, 1}}, 2000, false, &n) == NackResult::Miss && n == 0);
    CHECK(r.onNack(5, 11, {{0, 1}}, 2000) == NackResult::Miss);
    CHECK(r.onNack(5, 10, {{0, 1}}, 2000, true) == NackResult::Held);
    CHECK(r.onNack(5, 10, {{0, 0xFFFF}}, 3000, false, &n) == NackResult::Sent && n == 5);
    CHECK(r.stats().pending == 5);
    CHECK(r.waitResend(out, std::chrono::milliseconds(0), [] { return uint64_t(3000); }) &&
          out.packet == jlh::netq::retransmitCopy((*pk)[0]));
    CHECK(r.onNack(5, 10, {{0, 1}}, 300'000) == NackResult::Miss);  // past 250 ms
    s = r.stats();
    CHECK(s.miss == 3 && s.held == 1 && s.nackRx == 6 && s.cacheFrames == 0);
    // The 4 of session 5 still waiting were queued at 3 ms: 398 ms later the
    // next NACK finds them past 250 ms, and they go (Pepper's r1 item 3).
    r.noteFrame(7, 20, h6Packets(20, 3000, false), 400'000);
    r.noteFrame(5, 21, h6Packets(21, 3000, false), 400'000);
    CHECK(r.onNack(7, 20, {{0, 2}}, 401'000) == NackResult::Sent);
    s = r.stats();
    CHECK(s.pending == 2 && s.pendingExpired == 4 && s.pendingDropped == 0);
    // A session that went away: its waiting resends go with it.
    CHECK(r.onNack(5, 21, {{0, 3}}, 401'000) == NackResult::Sent && r.stats().pending == 5);
    r.dropSession(5);  // the 3 of session 5 still waiting, and the one in hand
    s = r.stats();
    CHECK(s.pending == 2 && s.pendingDropped == 4);
    CHECK(r.takeResend(out, 401'000) && out.gen == 7);
    r.clear();
    CHECK(r.stats().pending == 0 && r.stats().pendingBytes == 0 && r.stats().cacheFrames == 0);
    CHECK(!r.waitResend(out, std::chrono::milliseconds(0), [] { return uint64_t(401'000); }));

    // Over budget: the whole NACK is refused (the caller asks for a keyframe).
    jlh::netq::Retransmitter tight(true, 600, T);  // 1500 bytes per 100 ms
    tight.noteFrame(1, 1, h6Packets(1, 5000, false), 0);
    CHECK(tight.onNack(1, 1, {{0, 2}}, 1000, false, &n) == NackResult::OverBudget && n == 0);
    CHECK(tight.stats().pending == 0 && tight.abrWindow().overBudgetTotal == 1);
    CHECK(tight.onNack(1, 1, {{0, 1}}, 1000) == NackResult::Sent);
    tight.setTotalKbps(18000);
    CHECK(tight.stats().budgetBytes == 45000);
    CHECK(tight.onNack(1, 1, {{1, 2}}, 2000) == NackResult::Sent);

    // The send cadence ABR compensates for: on time, then slow (20 ms at 60 fps).
    jlh::netq::Retransmitter cad(true, 18000, T);
    for (uint64_t f = 1; f <= 16; ++f) cad.noteFrameCadence(f, double(f) * T);
    auto w = cad.abrWindow();
    CHECK(w.queueMax == 0 && w.sendSlope.valid && std::fabs(w.sendSlope.slopeMs) < 0.01);
    for (uint64_t f = 17; f <= 32; ++f) cad.noteFrameCadence(f, 16 * T + double(f - 16) * 20.0);
    w = cad.abrWindow();
    CHECK(w.sendSlope.valid && w.sendSlope.slopeMs > 49 && w.sendSlope.slopeMs < 51);
    cad.captureRestarted();
    for (uint64_t f = 1; f <= 3; ++f) cad.noteFrameCadence(f, 1000 + double(f) * T);
    CHECK(!cad.abrWindow().sendSlope.valid);
}

// H7b r3 (review of #106 r3, item 1): a frame counts as sent (and so may
// prove its desktop visit) only once each of its packets went at least
// once, in its own send or in a NACK repair; a frame none of whose packets
// went never counts.
static void testSentFramesWhole() {
    jlh::netq::SentFrames f;
    f.begin(1, 10, 7, 0);  // no packets: not kept
    CHECK(f.size() == 0 && !f.sent(1, 10, 0));
    // Nothing went (sent == 0): never complete.
    f.begin(1, 11, 7, 3);
    CHECK(f.size() == 1);
    // All of it in its own send: once, with its visit.
    f.begin(1, 12, 7, 2);
    CHECK(!f.sent(1, 12, 0));
    const auto whole = f.sent(1, 12, 1);
    CHECK(whole && *whole == 7);
    CHECK(!f.sent(1, 12, 1) && !f.sent(1, 12, 0));  // again: not twice
    // Part in its own send, the rest by repair (any order, duplicates).
    f.begin(1, 13, 8, 3);
    CHECK(!f.sent(1, 13, 0) && !f.sent(1, 13, 2));
    CHECK(!f.sent(1, 13, 0));       // a repair of a packet that went
    CHECK(!f.sent(1, 13, 3));       // past the frame
    CHECK(!f.sent(2, 13, 1));       // another session's frame 13
    const auto repaired = f.sent(1, 13, 1);
    CHECK(repaired && *repaired == 8);
    // Frame 11 is still not complete.
    CHECK(!f.sent(1, 11, 0) && !f.sent(1, 11, 1));
    // Kept: the newest kKept frames only; an older one never completes.
    for (uint64_t i = 0; i < jlh::netq::SentFrames::kKept; ++i) f.begin(1, 100 + i, 9, 1);
    CHECK(f.size() == jlh::netq::SentFrames::kKept);
    CHECK(!f.sent(1, 11, 2));
    const auto last = f.sent(1, 100 + jlh::netq::SentFrames::kKept - 1, 0);
    CHECK(last && *last == 9);
}

// H7b r4 (review of #106 r4, item 1): only a packet the socket took counts
// toward its frame (netq::sendCounted); one the test link lost before the
// socket, or one the socket refused, never does, so the frame proves its
// visit only once a repair of that packet is taken.
static void testSendCounted() {
    using jlh::netq::sendCounted;
    jlh::netq::SentFrames f;
    f.begin(1, 20, 5, 3);
    int writes = 0;
    const auto pass = [] { return true; };
    const auto lose = [] { return false; };
    const auto take = [&] { ++writes; return true; };
    const auto refuse = [&] { ++writes; return false; };
    auto r = sendCounted(f, 1, 20, 0, pass, take);
    CHECK(r.took && !r.lost && !r.whole && writes == 1);
    r = sendCounted(f, 1, 20, 1, lose, take);  // the test link lost it
    CHECK(r.lost && !r.took && !r.whole && writes == 1);  // the socket never saw it
    r = sendCounted(f, 1, 20, 2, pass, refuse);  // the socket refused it
    CHECK(!r.lost && !r.took && !r.whole && writes == 2);
    // Packets 1 and 2 never reached the socket: their repairs complete it.
    r = sendCounted(f, 1, 20, 1, lose, take);  // a repair the link lost too
    CHECK(r.lost && !r.whole);
    r = sendCounted(f, 1, 20, 1, pass, take);
    CHECK(r.took && !r.whole);
    r = sendCounted(f, 1, 20, 2, pass, take);
    CHECK(r.took && r.whole && *r.whole == 5);
    // Every packet lost by the link: the frame never counts.
    f.begin(1, 21, 6, 2);
    CHECK(!sendCounted(f, 1, 21, 0, lose, take).whole && !sendCounted(f, 1, 21, 1, lose, take).whole);
    CHECK(!f.sent(1, 21, 0));  // packet 1 still missing
}

// H7b r3 (review of #106 r3, item 2): a resend carries its frame, its
// index and its desktop visit; once the visit is over its waiting resends
// and cached frames go (dropVisit), and a NACK of one then misses.
static void testRetransmitVisit() {
    using jlh::netq::NackResult;
    using jlh::netq::Resend;
    const double T = 1000.0 / 60;
    jlh::netq::Retransmitter r(true, 18000, T);
    const auto a = h6Packets(30, 3000, true);
    const auto b = h6Packets(31, 3000, false);
    const auto c = h6Packets(32, 3000, false);
    CHECK(a->size() >= 3 && b->size() >= 2 && c->size() >= 2);
    r.noteFrame(5, 30, a, 0, 4);  // visit 4
    r.noteFrame(5, 31, b, 0, 4);
    r.noteFrame(5, 32, c, 0, 6);  // visit 6
    size_t n = 0;
    CHECK(r.onNack(5, 30, {{1, 2}}, 1000, false, &n) == NackResult::Sent && n == 2);
    CHECK(r.onNack(5, 32, {{0, 1}}, 1000, false, &n) == NackResult::Sent && n == 1);
    Resend out;
    CHECK(r.takeResend(out, 1000) && out.frameId == 30 && out.index == 1 && out.visit == 4);
    // Visit 4 is over: the one in hand, the one waiting and frames 30, 31
    // go; visit 6's resend and frame stay.
    CHECK(r.dropVisit(5, 4, true) == 2);
    auto s = r.stats();
    CHECK(s.pending == 1 && s.pendingOldVisit == 2 && s.cacheFrames == 1);
    CHECK(r.onNack(5, 31, {{0, 1}}, 2000) == NackResult::Miss);
    CHECK(r.takeResend(out, 2000) && out.frameId == 32 && out.index == 0 && out.visit == 6);
    CHECK(r.onNack(5, 32, {{1, 1}}, 2000) == NackResult::Sent);
    // Another session's visit 6 is not this one's.
    CHECK(r.dropVisit(9, 6, false) == 0 && r.stats().pending == 1);
    CHECK(r.dropVisit(5, 6, false) == 1);
    s = r.stats();
    CHECK(s.pending == 0 && s.pendingBytes == 0 && s.pendingOldVisit == 3 && s.cacheFrames == 0);
    CHECK(!r.takeResend(out, 2000));
}

// Pepper's H6 r1 review, item 3: a sender that stalls (nothing taken) does
// not pile up repairs. A resend queued more than 250 ms ago (the cache's
// age) is dropped at dequeue (takeResend, waitResend) and when the next
// NACK comes; the queue holds at most 2048 packets and 2 MiB, and a NACK
// past either is refused whole (QueueFull: the caller asks for a keyframe)
// without taking budget.
static void testResendQueueLimits() {
    using jlh::netq::NackResult;
    using jlh::netq::Resend;
    using jlh::netq::Retransmitter;
    const double T = 1000.0 / 60;
    Resend out;
    {
        // Age at dequeue: 250 ms old still goes, a microsecond more does not.
        Retransmitter r(true, 18000, T);
        r.noteFrame(1, 1, h6Packets(1, 5000, false), 0);
        CHECK(r.onNack(1, 1, {{0, 2}}, 10'000) == NackResult::Sent);
        CHECK(r.takeResend(out, 10'000 + 250'000) && out.queuedUs == 10'000);
        CHECK(!r.takeResend(out, 10'000 + 250'001));
        auto s = r.stats();
        CHECK(s.pending == 0 && s.pendingBytes == 0 && s.pendingExpired == 1);
        // The resend thread's wait drops them the same way.
        CHECK(r.onNack(1, 1, {{0, 3}}, 20'000) == NackResult::Sent);
        CHECK(r.stats().pending == 3 && r.stats().pendingBytes > 3000);
        CHECK(!r.waitResend(out, std::chrono::milliseconds(0), [] { return uint64_t(20'000 + 250'001); }));
        s = r.stats();
        CHECK(s.pending == 0 && s.pendingBytes == 0 && s.pendingExpired == 4);
        // A fresh one behind stale ones: the stale go, the fresh one is taken.
        r.noteFrame(1, 2, h6Packets(2, 5000, false), 200'000);
        CHECK(r.onNack(1, 2, {{0, 2}}, 200'000) == NackResult::Sent);
        CHECK(r.onNack(1, 2, {{3, 1}}, 400'000) == NackResult::Sent);
        CHECK(r.takeResend(out, 460'000) && out.queuedUs == 400'000 && r.stats().pendingExpired == 6);
    }
    {
        // Packets: 1500 of 100 bytes in one frame; the cap is 2048.
        Retransmitter r(true, 400'000, T);
        auto tiny = std::make_shared<jlh::netq::Packets>(1500, std::vector<uint8_t>(100, 0x55));
        r.noteFrame(1, 1, tiny, 0);
        r.noteFrame(1, 2, tiny, 0);
        size_t n = 0;
        CHECK(r.onNack(1, 1, {{0, 0xFFFF}}, 1000, false, &n) == NackResult::Sent && n == 1500);
        CHECK(r.onNack(1, 2, {{0, 0xFFFF}}, 1000, false, &n) == NackResult::QueueFull && n == 0);
        CHECK(r.onNack(1, 2, {{0, 548}}, 1000) == NackResult::Sent);  // exactly 2048
        CHECK(r.onNack(1, 2, {{600, 1}}, 1000) == NackResult::QueueFull);
        auto s = r.stats();
        CHECK(s.pending == 2048 && s.queueFull == 2 && s.overBudget == 0 && s.packetsResent == 2048);
        CHECK(r.takeResend(out, 2000) && r.onNack(1, 2, {{600, 1}}, 2000) == NackResult::Sent);
    }
    {
        // Bytes: at 400 Mbit/s the budget is 1 MB per 100 ms, so the cap is
        // what stops it. Two NACKs of ~900 kB fit (under 2 MiB), a third does
        // not, and takes no budget: a small one right after still goes.
        Retransmitter r(true, 400'000, T);
        for (uint64_t f = 1; f <= 3; ++f) r.noteFrame(1, f, h6Packets(f, 900'000, false), 0);
        CHECK(r.onNack(1, 1, {{0, 0xFFFF}}, 1000) == NackResult::Sent);
        CHECK(r.onNack(1, 2, {{0, 0xFFFF}}, 101'000) == NackResult::Sent);
        CHECK(r.onNack(1, 3, {{0, 0xFFFF}}, 201'000) == NackResult::QueueFull);
        auto s = r.stats();
        CHECK(s.pendingBytes > 1'800'000 && s.pendingBytes <= Retransmitter::kMaxPendingBytes && s.queueFull == 1);
        CHECK(r.onNack(1, 3, {{0, 10}}, 201'000) == NackResult::Sent);
        // 250 ms after the first: it ages out when the next NACK comes, and
        // that one fits again.
        r.noteFrame(1, 4, h6Packets(4, 900'000, false), 252'000);
        CHECK(r.onNack(1, 4, {{0, 0xFFFF}}, 252'000) == NackResult::Sent);
        s = r.stats();
        CHECK(s.pendingExpired > 700 && s.pendingBytes <= Retransmitter::kMaxPendingBytes);
    }
    {
        // A sender stalled for 10 s while a NACK of a whole 300 kB frame comes
        // every 20 ms (the budget allows 1 MB per 100 ms): the queue stays
        // within both caps, nothing older than 250 ms is ever handed out,
        // and the NACKs the cap refuses ask for keyframes.
        Retransmitter r(true, 400'000, T);
        size_t maxPending = 0, maxBytes = 0;
        uint64_t full = 0;
        for (uint64_t k = 1; k <= 500; ++k) {
            const uint64_t now = k * 20'000;
            r.noteFrame(1, k, h6Packets(k, 300'000, false), now);
            if (r.onNack(1, k, {{0, 0xFFFF}}, now) == NackResult::QueueFull) ++full;
            const auto s = r.stats();
            maxPending = std::max(maxPending, s.pending);
            maxBytes = std::max(maxBytes, s.pendingBytes);
        }
        CHECK(maxPending <= Retransmitter::kMaxPendingPackets && maxBytes <= Retransmitter::kMaxPendingBytes);
        CHECK(full > 0 && r.stats().queueFull == full);
        const uint64_t end = 500 * 20'000 + 1000;
        size_t taken = 0;
        while (r.takeResend(out, end)) {
            CHECK(end - out.queuedUs <= Retransmitter::kMaxPendingAgeUs);
            ++taken;
        }
        CHECK(taken > 0 && taken <= Retransmitter::kMaxPendingPackets && r.stats().pendingBytes == 0);
        std::printf("H6 resend queue, sender stalled 10 s: max_waiting=%zu max_bytes=%zu queue_full=%llu expired=%llu\n",
                    maxPending, maxBytes, (unsigned long long)full, (unsigned long long)r.stats().pendingExpired);
    }
}

// Pepper's H6 r1 review, item 2 (the Mac's drainRetransmits): a resend is
// asked about again after its pacing wait, right before it leaves. A block
// that lands while it waits at the pacer stops it, and every resend of that
// session still queued; another session's go on. A NACK from a refused
// viewer (held) drops that session's waiting resends as well.
static void testResendRefusal() {
    using jlh::netq::NackResult;
    using jlh::netq::Resend;
    jlh::netq::Retransmitter r(true, 18000, 1000.0 / 60);
    r.noteFrame(5, 10, h6Packets(10, 5000, false), 0);
    r.noteFrame(6, 11, h6Packets(11, 3000, false), 0);
    CHECK(r.onNack(5, 10, {{0, 4}}, 1000) == NackResult::Sent);
    CHECK(r.onNack(6, 11, {{0, 2}}, 1000) == NackResult::Sent);
    std::set<uint64_t> blocked;  // the guard: sessions whose viewer is refused now
    std::vector<std::string> steps;
    std::vector<uint64_t> sent;
    auto one = [&](uint64_t blockDuringWait) {
        Resend rs;
        if (!r.takeResend(rs, 2000)) return false;
        return jlh::netq::paceThenSend(
            r, rs,
            [&](size_t) {
                steps.push_back("pace");
                if (blockDuringWait) blocked.insert(blockDuringWait);
            },
            [&] {
                steps.push_back("ask");
                return blocked.count(rs.gen) > 0;
            },
            [&](const Resend& x) {
                steps.push_back("send");
                sent.push_back(x.gen);
            });
    };
    // Session 5's first resend: the viewer is blocked during the wait.
    CHECK(!one(5));
    CHECK(sent.empty() && (steps == std::vector<std::string>{"pace", "ask"}));
    auto s = r.stats();
    CHECK(s.pendingRefused == 4 && s.pending == 2);  // the one in hand and its 3 behind; session 6's stay
    steps.clear();
    CHECK(one(0) && one(0) && !one(0));
    CHECK((sent == std::vector<uint64_t>{6, 6}));
    CHECK((steps == std::vector<std::string>{"pace", "ask", "send", "pace", "ask", "send"}));
    // A held NACK (the viewer refused when it asked) drops the waiting ones.
    CHECK(r.onNack(6, 11, {{0, 2}}, 3000) == NackResult::Sent && r.stats().pending == 2);
    CHECK(r.onNack(6, 11, {{0, 1}}, 3000, true) == NackResult::Held);
    s = r.stats();
    CHECK(s.pending == 0 && s.pendingBytes == 0 && s.held == 1 && s.pendingRefused == 6);
}

// The ABR golden trace (video_receiver_test.cpp kAbrGolden, the same rows
// AbrSelfTest.swift runs): the host runs the same controller.
struct H6AbrGolden { jl::AbrInput in; uint32_t kbps; };
static const H6AbrGolden kH6AbrGolden[] = {
    {{250, 400, 0, 0, true, 0, 0, 0}, 18000},
    {{500, 400, 12, 12, true, 0, 0, 0}, 14400},
    {{750, 400, 12, 12, true, 0, 0, 0}, 14400},
    {{1000, 400, 50, 50, true, 0, 0, 0}, 7200},
    {{1250, 400, 0, 0, true, 0, 0, 3}, 7200},
    {{1500, 400, 0, 0, true, 0, 0, 3}, 6000},
    {{1750, 400, 0, 0, true, 50, 0, 0}, 6000},
    {{2000, 400, 0, 0, true, 50, 0, 0}, 6000},
    {{2250, 400, 0, 0, true, 0, 0, 0}, 6000},
    {{5250, 400, 0, 0, true, 0, 0, 0}, 6900},
    {{5750, 400, 0, 0, true, 0, 0, 0}, 6900},
    {{6250, 400, 0, 0, true, 0, 0, 0}, 7800},
    {{6500, 400, 0, 0, true, 0, 1, 0}, 7800},
    {{6750, 400, 0, 0, true, 0, 1, 0}, 6000},
    {{7000, 400, 24, 0, true, 0, 0, 0}, 6000},
    {{7250, 20, 10, 10, false, 0, 0, 0, true}, 6000},
    {{10250, 400, 0, 0, false, 0, 0, 0, true}, 6000},
    {{10500, 400, 0, 0, false, 0, 0, 0, true}, 6000},
    {{13500, 400, 0, 0, false, 0, 0, 0, true}, 6900},
    {{13750, 400, 0, 0, true, 50, 0, 0}, 6900},
    {{14000, 400, 0, 0, false, 0, 0, 0}, 6900},
    {{17000, 400, 0, 0, false, 0, 0, 0}, 6900},
    {{17250, 400, 0, 0, false, 0, 0, 0, true}, 6900},
    {{20250, 400, 0, 0, false, 0, 0, 0, true}, 7800},
};

static void testAbrGoldenOnHost() {
    jl::AbrController c(18000);
    CHECK(c.current() == 18000 && c.floor() == 6000);
    for (const auto& g : kH6AbrGolden) {
        jl::AbrChange ch;
        const uint32_t before = c.current();
        const bool changed = c.onReport(g.in, ch);
        CHECK(c.current() == g.kbps);
        CHECK(changed == (before != g.kbps));
    }
    CHECK(c.downs() == 4 && c.ups() == 4);

    // The same rows through the host's AbrHost, each one as the viewer's
    // 0x42 on the wire, read by the host's parser. Rows 1 to 15: the rest
    // need the jitter gate's "flat", which only the host's slope filter
    // gives (testAbrHostSlopeGate). The NACK over-budget count is the
    // sender's running total, as Retransmitter::abrWindow gives it.
    jlh::netq::AbrHost abr(true, 18000);
    CHECK(abr.currentKbps() == 18000 && abr.ceilingKbps() == 18000);
    uint64_t overBudgetTotal = 0;
    uint32_t seq = 0;
    for (size_t k = 0; k < 15; ++k) {
        const auto& g = kH6AbrGolden[k];
        jl::ReceiverReport r;
        r.slopeValid = g.in.slopeValid;
        r.slope01Ms = int16_t(g.in.slope01Ms);
        r.windowMs = 250;
        r.expected = g.in.expected;
        r.lostRaw = g.in.lostRaw;
        r.lostAfterNack = g.in.lostAfterNack;
        const auto wire = jl::encodeReceiverReport(++seq, r);
        const auto m = jlh::parseMrm1(wire.data(), wire.size());
        CHECK(m && m->type == jlh::kMrm1ReceiverReport);
        if (!m) continue;
        overBudgetTotal += g.in.overBudgetDelta;
        jl::AbrChange ch;
        const uint32_t before = abr.currentKbps();
        bool reset = false;
        const bool changed =
            abr.onReport(1, m->report, overBudgetTotal, g.in.queueMax, std::nullopt, g.in.nowMs, ch, &reset);
        CHECK(abr.currentKbps() == g.kbps);
        CHECK(changed == (before != g.kbps));
        if (changed) CHECK(ch.fromKbps == before && ch.toKbps == g.kbps && !ch.reason.empty());
        CHECK(!reset);
    }
    CHECK(abr.downs() == 4 && abr.ups() == 2 && abr.reports() == 15);
    const auto f = abr.statsFields();
    CHECK(f.find("abr=on abr_bitrate=6000kbps abr_ceiling=18000kbps abr_down=4 abr_up=2 abr_reports=15") == 0);
    CHECK(f.find("abr_slope_eff") == std::string::npos);  // no sender slope given

    // Ceiling under the 6 Mbit/s floor: nothing moves.
    jlh::netq::AbrHost low(true, 4000);
    jl::ReceiverReport heavy;
    heavy.windowMs = 250;
    heavy.expected = 400;
    heavy.lostRaw = heavy.lostAfterNack = 100;
    heavy.slopeValid = true;
    jl::AbrChange ch;
    CHECK(!low.onReport(1, heavy, 0, 0, std::nullopt, 500, ch) && low.currentKbps() == 4000);
}

// AbrHost per session, ceiling and off.
static void testAbrHostSessions() {
    jl::ReceiverReport clean, light, heavy;
    for (auto* r : {&clean, &light, &heavy}) {
        r->windowMs = 250;
        r->expected = 400;
        r->slopeValid = true;
    }
    light.lostRaw = light.lostAfterNack = 12;
    heavy.lostRaw = heavy.lostAfterNack = 50;
    jlh::netq::AbrHost abr(true, 18000);
    jl::AbrChange ch;
    CHECK(!abr.onReport(1, clean, 0, 0, std::nullopt, 250, ch));
    CHECK(abr.onReport(1, heavy, 0, 0, std::nullopt, 500, ch) && abr.currentKbps() == 9000);
    // The encode thread's newSession for the session it has: nothing.
    CHECK(!abr.newSession(1, ch) && abr.currentKbps() == 9000);
    // A new session: back to the ceiling.
    CHECK(abr.newSession(2, ch) && ch.fromKbps == 9000 && ch.toKbps == 18000 && ch.reason == "new_session");
    CHECK(abr.currentKbps() == 18000);
    CHECK(!abr.newSession(2, ch));
    CHECK(abr.onReport(2, light, 0, 0, std::nullopt, 1000, ch) && abr.currentKbps() == 14400);
    // The first report of a new session comes before the encode thread saw it.
    bool reset = false;
    jl::AbrChange rc;
    CHECK(!abr.onReport(3, clean, 0, 0, std::nullopt, 1250, ch, &reset, &rc));
    CHECK(reset && rc.fromKbps == 14400 && rc.toKbps == 18000 && abr.currentKbps() == 18000);
    CHECK(!abr.newSession(3, ch));
    CHECK(abr.downs() == 2 && abr.ups() == 0 && abr.reports() == 4);
    // VIDEO_CONFIG moves the ceiling: a new controller there; counts stay.
    CHECK(abr.setCeiling(10000, ch) && ch.fromKbps == 18000 && ch.toKbps == 10000 && ch.reason == "ceiling");
    CHECK(abr.ceilingKbps() == 10000 && abr.currentKbps() == 10000 && abr.downs() == 2);
    CHECK(!abr.setCeiling(10000, ch));
    CHECK(abr.onReport(3, heavy, 0, 0, std::nullopt, 1500, ch) && abr.currentKbps() == 6000 && abr.downs() == 3);
    // Off: the reports change nothing.
    jlh::netq::AbrHost off(false, 18000);
    CHECK(!off.onReport(1, heavy, 0, 0, std::nullopt, 500, ch) && off.currentKbps() == 18000);
    CHECK(off.statsFields() == "abr=off" && off.reports() == 0 && !off.enabled());
}

// The relay jitter gate (abr.hpp SlopeFilter): a viewer slope that swings
// +-3 ms each report while the sender's cadence is even is "flat", which
// counts as clear, so the bitrate climbs back. Without the sender's window
// (nullopt) the same reports keep it down.
static void testAbrHostSlopeGate() {
    jl::ReceiverReport r;
    r.windowMs = 250;
    r.expected = 400;
    r.slopeValid = true;
    jl::ArrivalSlope::Window even;
    even.valid = true;
    even.samples = 15;
    for (int gated = 1; gated >= 0; --gated) {
        jlh::netq::AbrHost abr(true, 18000);
        jl::AbrChange ch;
        auto lossy = r;
        lossy.lostRaw = lossy.lostAfterNack = 12;
        CHECK(abr.onReport(1, lossy, 0, 0, gated ? std::optional(even) : std::nullopt, 250, ch));
        CHECK(abr.currentKbps() == 14400);
        for (int k = 0; k < 24; ++k) {
            auto x = r;
            x.slope01Ms = int16_t(k % 2 ? -30 : 30);
            abr.onReport(1, x, 0, 0, gated ? std::optional(even) : std::nullopt, uint64_t(500 + 250 * k), ch);
        }
        const auto f = abr.statsFields();
        if (gated) {
            CHECK(abr.ups() >= 1 && abr.currentKbps() > 14400);
            CHECK(f.find("abr_slope_host=0.0ms abr_slope_eff=flat abr_slope_noise=6.0ms") != std::string::npos);
        } else {
            CHECK(abr.ups() == 0 && abr.currentKbps() == 14400);
        }
        CHECK(abr.downs() == 1);
    }
}

// The viewer's rtt_ms as viewer.cpp keeps it: a 0x43 ping each second, the
// RTT of its 0x44 echo smoothed by 1/8 (the first one as it is), the report
// carrying it rounded, 0 before the first echo.
struct H6ViewerRtt {
    double ewma = 0;
    uint64_t pongs = 0;
    void pong(double rttMs) {
        ewma = pongs++ == 0 ? rttMs : ewma + (rttMs - ewma) / 8.0;
    }
    uint16_t report() const { return pongs ? uint16_t(std::min(65535.0, ewma + 0.5)) : 0; }
};

// The Windows default (--fps 30) against the default viewer (--fps 60,
// gaps counted up to 29.2 ms): the viewer's slope is unknown on every
// report, so the delay evidence is the viewer's rtt_ms (RttTrend; Pepper's
// H6 r1 review, item 1). After a loss step (18000 -> 14400) and with zero
// loss from then on:
//   flat RTT, pings echoed: climbs back;
//   rtt_ms 0, or pings not echoed (stale), or reports from a new session
//   before its first echo: unknown, stays down (the Mac's unknown slope);
//   RTT rising 8 ms/s (2 ms a report): never climbs, and no step down (the
//   Mac's viewer slope would be 2 ms per 250 ms: not clear, under 4 ms);
//   RTT rising 24 ms/s (6 ms a report): steps down ("delay"), never climbs;
//   RTT 300 ms for 3 s, then 20: the smoothed RTT falls for tens of
//   seconds (it could hide a new build-up): no climb while it falls, a
//   climb once it holds still.
// A host at 35 fps or more keeps the Mac's rule: unknown stays unknown and
// rtt_ms is not looked at.
static void testAbrHostSlowHost() {
    struct Case {
        const char* name;
        double fps;
        bool slow;
        bool echo;            // the host echoes the pings (notePing)
        bool reportRtt;       // the viewer has an RTT (pongs reach it)
        double (*trueRtt)(double tMs);
        int reports;
        bool climbs;
        bool delayDown;
        const char* trend;    // abr_rtt_trend at the end
    };
    auto flat = [](double) { return 20.0; };
    auto ramp8 = [](double t) { return 20.0 + 8.0 * t / 1000.0; };
    auto ramp24 = [](double t) { return 20.0 + 24.0 * t / 1000.0; };
    auto drained = [](double t) { return t < 3000 ? 300.0 : 20.0; };
    const Case cases[] = {
        {"flat", 30, true, true, true, flat, 40, true, false, "flat"},
        {"flat_34fps", 34, true, true, true, flat, 40, true, false, "flat"},
        {"rtt_0", 30, true, true, false, flat, 40, false, false, "unknown"},
        {"not_echoed", 30, true, false, true, flat, 40, false, false, "unknown"},
        {"rising_8ms_per_s", 30, true, true, true, ramp8, 120, false, false, "rising"},
        {"rising_24ms_per_s", 30, true, true, true, ramp24, 80, false, true, "rising"},
        {"falling", 30, true, true, true, drained, 120, false, false, "falling"},
        {"falling_then_still", 30, true, true, true, drained, 240, true, false, "flat"},
        {"mac_rule_35fps", 35, false, true, true, flat, 40, false, false, nullptr},
        {"mac_rule_60fps", 60, false, true, true, flat, 40, false, false, nullptr},
    };
    jl::ArrivalSlope::Window w;
    w.valid = true;
    w.samples = 7;
    for (const Case& c : cases) {
        jlh::netq::AbrHost abr(true, 18000, 1000.0 / c.fps);
        CHECK(abr.slowHost() == c.slow);
        H6ViewerRtt v;
        uint64_t delayDowns = 0;
        auto report = [&](uint64_t t, bool lossy, uint64_t gen = 1) {
            if (t % 1000 == 0) {
                if (c.echo) abr.notePing(gen, t);
                if (c.reportRtt) v.pong(c.trueRtt(double(t)));
            }
            jl::ReceiverReport r;
            r.windowMs = 250;
            r.expected = 400;
            r.slopeValid = false;
            r.lostRaw = r.lostAfterNack = lossy ? 12 : 0;
            r.rttMs = v.report();
            jl::AbrChange ch;
            const bool changed = abr.onReport(gen, r, 0, 0, std::optional(w), t, ch);
            if (changed && ch.reason == "delay") ++delayDowns;
            return changed;
        };
        CHECK(!report(0, false) && report(250, true) && abr.currentKbps() == 14400);
        for (int k = 0; k < c.reports; ++k) report(uint64_t(500 + 250 * k), false);
        const auto f = abr.statsFields();
        if (c.climbs) {
            CHECK(abr.ups() >= 1 && abr.currentKbps() > 14400);
            CHECK(f.find("abr_slope_eff=flat") != std::string::npos);
        } else {
            CHECK(abr.ups() == 0 && abr.currentKbps() <= 14400);
        }
        CHECK((delayDowns > 0) == c.delayDown && abr.downs() == 1 + delayDowns);
        if (c.trend) {
            CHECK(f.find(std::string("abr_rtt_trend=") + c.trend) != std::string::npos);
            CHECK(f.find("abr_slope_viewer_unmeasured=" + std::to_string(c.reports + 2)) != std::string::npos);
        } else {
            CHECK(f.find("abr_rtt") == std::string::npos && f.find("abr_slope_eff=na") != std::string::npos);
        }
        std::printf("H6 ABR slow host %s: downs=%llu (delay %llu) ups=%llu final=%ukbps %s\n", c.name,
                    (unsigned long long)abr.downs(), (unsigned long long)delayDowns, (unsigned long long)abr.ups(),
                    abr.currentKbps(), f.c_str());
        if (std::string(c.name) == "flat") {
            // A new session: its reports are unknown until one of its pings
            // is echoed and 3 s of its RTT are in.
            jl::AbrChange ch;
            const uint64_t t0 = uint64_t(500 + 250 * c.reports);
            report(t0 + 250, true, 2);
            CHECK(abr.currentKbps() == 14400);
            CHECK(abr.statsFields().find("abr_rtt_trend=unknown") != std::string::npos);
            const uint64_t upsBefore = abr.ups();
            for (uint64_t t = t0 + 500; t < t0 + 3000; t += 250) {
                jl::ReceiverReport r;
                r.windowMs = 250;
                r.expected = 400;
                r.rttMs = v.report();
                abr.onReport(2, r, 0, 0, std::optional(w), t, ch);  // no echo for session 2 yet
            }
            CHECK(abr.ups() == upsBefore && abr.statsFields().find("abr_rtt_trend=unknown") != std::string::npos);
        }
    }
}

static void testTestLink() {
    jlh::netq::TestLink none(0, 0, 1);
    CHECK(!none.enabled());
    for (int i = 0; i < 1000; ++i) CHECK(none.pass(i, 1200));
    CHECK(none.passed() == 1000 && none.dropped() == 0 && none.policed() == 0);

    jlh::netq::TestLink drop(10, 0, 42);
    CHECK(drop.enabled() && drop.dropPct() == 10);
    for (int i = 0; i < 100000; ++i) drop.pass(i, 1200);
    CHECK(drop.dropped() > 9000 && drop.dropped() < 11000 && drop.passed() + drop.dropped() == 100000);

    // 8 Mbit/s: 1 byte per us, 100 kB of burst.
    jlh::netq::TestLink link(0, 8, 1);
    CHECK(link.enabled() && link.linkMbps() == 8);
    size_t passed = 0;
    for (int i = 0; i < 100; ++i) passed += link.pass(0, 1200) ? 1200 : 0;
    CHECK(passed == 83 * 1200 && link.policed() == 17);
    // 9.6 Mbit/s offered for 1 s: about 8 Mbit/s goes through.
    size_t second = 0;
    for (int i = 1; i <= 1000; ++i) second += link.pass(int64_t(i) * 1000, 1200) ? 1200 : 0;
    CHECK(second <= 1'000'000 + 400 && second > 950'000);

    jlh::netq::TestLink clamp(150, -5, 1);
    CHECK(clamp.dropPct() == 100 && clamp.linkMbps() == 0);
    CHECK(!clamp.pass(0, 10) && !clamp.pass(1, 10));
}

// A simulated link between the host's sender (Retransmitter, AbrHost, the
// MR02 packetizer) and the viewer's own receiver code: VideoReceiver in
// strict + NACK mode, its NACKs (encodeNack) and 250 ms receiver reports
// (encodeReceiverReport, ArrivalSlope, as viewer.cpp builds them) going
// back over MRM1 and through the host's parser. Simulated time on a 1 ms
// tick plus the exact event times; one-way delay 5 ms each way. With ABR on
// the viewer also pings each second (0x43, as viewer.cpp with keepAlive);
// the host echoes it (0x44) on the video's path and notes it (notePing), and
// the viewer's smoothed RTT goes in each report's rtt_ms. The host -> viewer
// path can hold a bottleneck (a FIFO that drops nothing) and a growing delay.
struct H6Loop {
    struct Ev {
        int kind = 0;  // 0 MR02 to the viewer, 1 MRM1 to the host, 2 0x44 pong to the viewer
        std::vector<uint8_t> bytes;
    };
    struct Result {
        std::vector<uint64_t> ids;
        bool contentOk = true;
        bool captureOk = true;
        int viewerKeyframeRequests = 0;
        int hostKeyframesSent = 0;
        uint64_t resendsDelivered = 0, originalsLost = 0, nackParsed = 0, mrm1Rejected = 0;
        uint64_t nackMissOrBudget = 0;
        jl::ReceiverStats rx;
        jlh::netq::Retransmitter::Stats host;
        // ABR
        uint64_t reports = 0, downs = 0, ups = 0;
        uint32_t minKbps = 0, kbpsAt = 0, finalKbps = 0;
        std::vector<std::pair<double, uint32_t>> trace;
        std::vector<std::string> reasons;  // of each change in trace
        // The bottleneck: the longest a packet waited, and the wait at the end.
        double maxQueueMs = 0, endQueueMs = 0;
        uint64_t pongs = 0;
        int lastRttMs = 0;
        std::string abrFields;
    };

    int frames = 60;
    // The host's frame rate (its frames, Retransmitter and AbrHost) and the
    // viewer's --fps (its ArrivalSlope nominal; 60 by default).
    double hostFps = 60, viewerFps = 60;
    double oneWayMs = 5;
    bool hostNack = true;
    bool abr = false;
    double abrCheckAtMs = 0;  // kbpsAt: the bitrate at this time
    // Lost on the link: frame, index, a resend, and which send of that
    // packet it is (0 the original, 1 the first resend ...).
    std::function<bool(uint64_t fid, uint16_t idx, bool resend, int nth, double nowMs, const std::vector<uint8_t>& p)> lose;
    // Bytes of frame fid's access unit at `kbps` (ABR: the video share).
    std::function<size_t(uint64_t fid, uint32_t videoKbps)> frameBytes;
    // Host -> viewer (video and pongs): a bottleneck in Mbit/s from that
    // time (0 or unset: none), and a one-way delay on top of oneWayMs.
    std::function<double(double atMs)> bottleneckMbps;
    std::function<double(double atMs)> extraDelayMs;

    Result run() {
        Result res;
        const double T = 1000.0 / hostFps;
        jlh::netq::Retransmitter netq(hostNack, 18000, T);
        jlh::netq::AbrHost abrHost(abr, 18000, T);
        const uint64_t gen = 1;
        std::multimap<double, Ev> q;
        std::map<uint64_t, std::vector<uint8_t>> sentAu;
        std::map<std::pair<uint64_t, uint16_t>, int> sends;
        bool hostKey = true;
        double now = 0;
        uint32_t mrm1Seq = 0;

        auto toHost = [&](std::vector<uint8_t> b) { q.emplace(now + oneWayMs, Ev{1, std::move(b)}); };
        jl::ReceiverHooks h;

        h.submit = [&](uint64_t fid, const std::vector<uint8_t>& f, bool, bool) {
            res.ids.push_back(fid);
            auto it = sentAu.find(fid);
            if (it == sentAu.end() || it->second != f) res.contentOk = false;

        };
        h.captureTime = [&](uint64_t fid, uint64_t us) {
            if (us != fid * 1000) res.captureOk = false;
        };
        h.resetForNewStream = [] {};
        h.requestKeyframe = [&] {
            ++res.viewerKeyframeRequests;
            const uint8_t kf[10] = {'M', 'R', 'M', '1', 1, 0x40, 0, 0, 0, uint8_t(++mrm1Seq)};
            toHost(std::vector<uint8_t>(kf, kf + 10));
        };
        h.sendNack = [&](uint64_t fid, const std::vector<jl::NackRange>& ranges) {
            toHost(jl::encodeNack(++mrm1Seq, fid, ranges));
        };
        h.log = [](const std::string&) {};
        jl::ReceiverConfig cfg;
        cfg.strict = true;
        cfg.nack = true;
        jl::VideoReceiver rx(cfg, h);
        rx.setRttMs(2 * oneWayMs);
        jl::ArrivalSlope arrival(1000.0 / viewerFps);
        uint64_t repExpected = 0, repRaw = 0, repAfter = 0;
        double lastReport = 0;
        double lastPing = -1000;
        H6ViewerRtt viewerRtt;
        res.minKbps = abrHost.currentKbps();

        double linkFreeAt = 0;
        auto toViewer = [&](Ev e, double at) {
            double out = at;
            const double mbps = bottleneckMbps ? bottleneckMbps(at) : 0;
            if (mbps > 0) {
                const double start = std::max(at, linkFreeAt);
                res.maxQueueMs = std::max(res.maxQueueMs, start - at);
                linkFreeAt = start + double(e.bytes.size() + jlh::auth::kTagBytes) * 8.0 / (mbps * 1000.0);
                out = linkFreeAt;
            }
            if (extraDelayMs) out += extraDelayMs(at);
            q.emplace(out + oneWayMs, std::move(e));
        };
        auto wire = [&](uint64_t fid, uint16_t idx, bool resend, const std::vector<uint8_t>& p, double at) {
            const int nth = sends[{fid, idx}]++;
            if (lose && lose(fid, idx, resend, nth, at, p)) {
                if (!resend) ++res.originalsLost;
                return;
            }
            if (resend) ++res.resendsDelivered;
            toViewer(Ev{0, p}, at);
        };
        auto packetOf = [](const std::vector<uint8_t>& p, uint64_t& fid, uint16_t& idx) {
            fid = jl::receiverBe64(p.data() + 6);
            idx = jl::receiverBe16(p.data() + 14);
        };
        auto hostMrm1 = [&](const std::vector<uint8_t>& b) {
            const auto m = jlh::parseMrm1(b.data(), b.size());
            if (!m) { ++res.mrm1Rejected; return; }
            if (m->type == jlh::kMrm1KeyframeRequest) { hostKey = true; return; }
            if (m->type == jlh::kMrm1Ping) {
                // host_main: the echo, then notePing.
                toViewer(Ev{2, jlh::mrm1Pong(b.data(), b.size())}, now);
                abrHost.notePing(gen, uint64_t(now));
                ++res.pongs;
                return;
            }
            if (m->type == jlh::kMrm1Nack) {
                ++res.nackParsed;
                const auto r = netq.onNack(gen, m->nackFrameId, m->nackRanges, uint64_t(now * 1000));
                if (r == jlh::netq::NackResult::Miss || r == jlh::netq::NackResult::OverBudget ||
                    r == jlh::netq::NackResult::QueueFull) {
                    ++res.nackMissOrBudget;
                    hostKey = true;  // as host_main: the fallback is a keyframe
                }
                jlh::netq::Resend rs;
                double at = now;
                while (netq.takeResend(rs, uint64_t(now * 1000))) {
                    uint64_t fid;
                    uint16_t idx;
                    packetOf(rs.packet, fid, idx);
                    wire(fid, idx, true, rs.packet, at);
                    at += 0.02;
                }
                return;
            }
            if (m->type == jlh::kMrm1ReceiverReport) {
                ++res.reports;
                const auto w = netq.abrWindow();
                jl::AbrChange ch;
                if (abrHost.onReport(gen, m->report, w.overBudgetTotal, w.queueMax, w.sendSlope, uint64_t(now), ch)) {
                    netq.setTotalKbps(abrHost.currentKbps());
                    res.trace.emplace_back(now, abrHost.currentKbps());
                    res.reasons.push_back(ch.reason);
                }
                res.minKbps = std::min(res.minKbps, abrHost.currentKbps());
            }
        };

        rx.start();
        uint64_t nextFid = 1;
        double nextFrameAt = 0, nextTick = 0;
        const double endAt = (frames - 1) * T + 300;
        bool checked = false;
        while (now <= endAt) {
            double t = nextTick;
            if (nextFid <= uint64_t(frames)) t = std::min(t, nextFrameAt);
            if (!q.empty()) t = std::min(t, q.begin()->first);
            now = t;
            if (!checked && abrCheckAtMs > 0 && now >= abrCheckAtMs) {
                res.kbpsAt = abrHost.currentKbps();
                checked = true;
            }
            if (!q.empty() && q.begin()->first <= now) {
                Ev e = std::move(q.begin()->second);
                q.erase(q.begin());
                if (e.kind == 1) {
                    hostMrm1(e.bytes);
                } else if (e.kind == 2) {
                    // viewer.cpp: the echo's send time back, an RTT sample.
                    uint64_t sentUs = 0;
                    for (int i = 0; i < 8; ++i) sentUs = (sentUs << 8) | e.bytes[10 + i];
                    viewerRtt.pong(now - double(sentUs) / 1000.0);
                    rx.setRttMs(viewerRtt.ewma);
                } else {
                    uint64_t fid;
                    uint16_t idx;
                    packetOf(e.bytes, fid, idx);
                    arrival.onPacket(fid, (e.bytes[5] & 0x04) != 0, now);
                    rx.onPacket(e.bytes.data(), e.bytes.size(), now, 0);
                }
                continue;
            }
            if (nextFid <= uint64_t(frames) && nextFrameAt <= now) {
                const uint64_t fid = nextFid++;
                nextFrameAt = double(fid) * T;
                const uint32_t total = abrHost.currentKbps();
                const auto au = h6Frame(fid, frameBytes(fid, jlh::netq::videoKbps(total, true)));
                sentAu[fid] = au;
                const bool key = hostKey;
                if (key) ++res.hostKeyframesSent;
                hostKey = false;
                auto kept = std::make_shared<jlh::netq::Packets>(
                    jlh::packetizeMr02ToSeal(fid, au.data(), au.size(), key, jlh::auth::kTagBytes, fid * 1000));
                netq.noteFrameCadence(fid, now);
                netq.noteFrame(gen, fid, kept, uint64_t(now * 1000));
                // The pacer at 4x the bitrate (at least 40 Mbit/s).
                const double usPerByte = 8.0 / jlh::Pacer(jlh::netq::paceBitrateMbps(total)).mbps();
                double at = now;
                for (size_t i = 0; i < kept->size(); ++i) {
                    wire(fid, uint16_t(i), false, (*kept)[i], at);
                    at += ((*kept)[i].size() + jlh::auth::kTagBytes) * usPerByte / 1000.0;
                }
                continue;
            }
            // 1 ms tick: the viewer's timers, and its 250 ms report.
            nextTick = now + 1;
            rx.tick(now);
            if (abr && now - lastPing >= 1000) {
                const uint32_t seq = ++mrm1Seq;
                const uint64_t sentUs = uint64_t(now * 1000);
                std::vector<uint8_t> p{'M', 'R', 'M', '1', 1, 0x43, uint8_t(seq >> 24), uint8_t(seq >> 16),
                                       uint8_t(seq >> 8), uint8_t(seq)};
                for (int i = 0; i < 8; ++i) p.push_back(uint8_t(sentUs >> (56 - 8 * i)));
                toHost(std::move(p));
                lastPing = now;
            }
            if (abr && now - lastReport >= 250) {
                const auto& st = rx.stats();
                const auto w = arrival.take();
                jl::ReceiverReport r;
                r.slopeValid = w.valid;
                r.slope01Ms = w.valid ? jl::abrSlopeTo01Ms(w.slopeMs) : 0;
                r.windowMs = uint16_t(now - lastReport);
                r.expected = uint32_t(st.lossExpected - repExpected);
                r.lostRaw = uint32_t(st.lossRaw - repRaw);
                r.lostAfterNack = uint32_t(st.lossAfterNack - repAfter);
                r.rttMs = viewerRtt.report();
                toHost(jl::encodeReceiverReport(++mrm1Seq, r));
                repExpected = st.lossExpected;
                repRaw = st.lossRaw;
                repAfter = st.lossAfterNack;
                lastReport = now;
            }
        }
        rx.flushLoss();
        res.rx = rx.stats();
        res.host = netq.stats();
        res.downs = abrHost.downs();
        res.ups = abrHost.ups();
        res.finalKbps = abrHost.currentKbps();
        res.endQueueMs = std::max(0.0, linkFreeAt - now);
        res.lastRttMs = viewerRtt.report();
        res.abrFields = abrHost.statsFields();
        return res;
    }
};

static size_t h6SmallFrame(uint64_t fid, uint32_t) { return 2500 + size_t((fid * 977) % 6000); }

// Single packets, a frame's tail, a whole frame, a packet whose first
// resend is lost too, two packets in a row, holes in two frames in a row:
// the viewer gets every frame back, in order, byte for byte, with no
// keyframe past the startup ones. With the host's NACK off the same loss
// costs keyframes.
static void testNackLoopback() {
    const std::set<std::pair<uint64_t, uint16_t>> lostOriginals = {{5, 1}, {20, 0}, {27, 0}, {27, 1}, {40, 1}, {41, 1}};
    auto lose = [&](uint64_t fid, uint16_t idx, bool resend, int nth, double, const std::vector<uint8_t>& p) {
        if (fid == 14) return nth == 0;             // every original of the frame
        if (fid == 20 && idx == 0) return nth <= 1;  // the original and its first resend
        if (resend) return false;
        if (fid == 9) return (p[5] & 0x02) != 0;    // the frame's last packet
        return lostOriginals.count({fid, idx}) > 0;
    };
    H6Loop on;
    on.lose = lose;
    on.frameBytes = h6SmallFrame;
    const auto r = on.run();
    std::vector<uint64_t> all;
    for (uint64_t f = 1; f <= 60; ++f) all.push_back(f);
    CHECK(r.ids == all);
    CHECK(r.contentOk && r.captureOk);
    // The viewer's startup request only; the host's first frame and the
    // one that request asked for are the only keyframes.
    CHECK(r.viewerKeyframeRequests == 1 && r.hostKeyframesSent == 2);
    CHECK(r.rx.nackDeadlineMiss == 0 && r.rx.strictRecoveryEvents == 0);
    CHECK(r.rx.framesRepaired == 7 && r.rx.nackWholeFrames == 1);
    CHECK(r.rx.nackTx == 8);  // frame 20 asked twice
    CHECK(r.nackParsed == r.rx.nackTx && r.mrm1Rejected == 0 && r.nackMissOrBudget == 0);
    CHECK(r.host.miss == 0 && r.host.overBudget == 0 && r.host.nackRx == r.rx.nackTx);
    CHECK(r.rx.retransmitRx == r.resendsDelivered && r.resendsDelivered + 1 == r.host.packetsResent);
    CHECK(r.rx.lossRaw == r.originalsLost && r.rx.lossAfterNack == 0);
    std::printf("H6 NACK loopback: frames=%zu nack_tx=%llu resent=%llu repaired=%llu lost_raw=%llu "
                "lost_after_nack=%llu deadline_miss=%llu keyframe_requests=%d\n",
                r.ids.size(), (unsigned long long)r.rx.nackTx, (unsigned long long)r.host.packetsResent,
                (unsigned long long)r.rx.framesRepaired, (unsigned long long)r.rx.lossRaw,
                (unsigned long long)r.rx.lossAfterNack, (unsigned long long)r.rx.nackDeadlineMiss,
                r.viewerKeyframeRequests);

    // Control: the same loss with the host's NACK off.
    H6Loop off;
    off.hostNack = false;
    off.lose = lose;
    off.frameBytes = h6SmallFrame;
    const auto o = off.run();
    CHECK(o.rx.nackDeadlineMiss > 0 && o.viewerKeyframeRequests > 1 && o.ids.size() < 60);
    CHECK(o.rx.retransmitRx == 0 && o.host.disabled == o.host.nackRx && o.host.nackRx > 0);
    std::printf("H6 NACK loopback, host NACK off: frames=%zu deadline_miss=%llu keyframe_requests=%d\n", o.ids.size(),
                (unsigned long long)o.rx.nackDeadlineMiss, o.viewerKeyframeRequests);
}

// 3% random loss on every MR02 packet (originals and resends) for 10 s:
// almost all of it repaired.
static void testNackLoopbackRandomLoss() {
    jlh::netq::TestLink link(3.0, 0, 20261202);
    H6Loop l;
    l.frames = 600;
    l.frameBytes = h6SmallFrame;
    l.lose = [&](uint64_t, uint16_t, bool, int, double at, const std::vector<uint8_t>& p) {
        return !link.pass(int64_t(at * 1000), p.size() + jlh::auth::kTagBytes);
    };
    const auto r = l.run();
    CHECK(r.rx.lossRaw > 50);
    CHECK(r.rx.lossAfterNack * 20 <= r.rx.lossRaw);
    CHECK(r.ids.size() >= 590 && r.contentOk && r.captureOk);
    CHECK(r.host.miss == 0 && r.mrm1Rejected == 0);
    std::printf("H6 NACK loopback, 3%% loss: frames=%zu/600 expected=%llu lost_raw=%llu lost_after_nack=%llu "
                "resent=%llu deadline_miss=%llu keyframe_requests=%d\n",
                r.ids.size(), (unsigned long long)r.rx.lossExpected, (unsigned long long)r.rx.lossRaw,
                (unsigned long long)r.rx.lossAfterNack, (unsigned long long)r.host.packetsResent,
                (unsigned long long)r.rx.nackDeadlineMiss, r.viewerKeyframeRequests);
}

// ABR through the same loop: 18 Mbit/s ceiling, 10 s behind an 8 Mbit/s
// policer (TestLink, as --test-link-mbps 8), then 25 s without it. The
// bitrate steps down under the limit and climbs back to the ceiling. At a
// 60 fps host, and at the Windows default 30 fps against the default viewer
// (--fps 60, its slope unknown: AbrHost slow-host rule) or a --fps 30 one.
static void abrLoopbackLimit(int hostFps, int viewerFps) {
    jlh::netq::TestLink limit(0, 8, 7);
    H6Loop l;
    l.hostFps = hostFps;
    l.viewerFps = viewerFps;
    l.frames = 35 * hostFps;
    l.abr = true;
    l.abrCheckAtMs = 10'000;
    l.frameBytes = [hostFps](uint64_t, uint32_t videoKbps) { return size_t(videoKbps) * 1000 / 8 / size_t(hostFps); };
    l.lose = [&](uint64_t, uint16_t, bool, int, double at, const std::vector<uint8_t>& p) {
        return at < 10'000 && !limit.pass(int64_t(at * 1000), p.size() + jlh::auth::kTagBytes);
    };
    const auto r = l.run();
    uint64_t downsPhase1 = 0, upsPhase2 = 0;
    uint32_t prev = 18000;
    for (const auto& [t, k] : r.trace) {
        if (t < 10'000 && k < prev) ++downsPhase1;
        if (t >= 10'000 && k > prev) ++upsPhase2;
        prev = k;
    }
    CHECK(r.mrm1Rejected == 0 && r.reports > 130);
    CHECK(downsPhase1 >= 1 && r.minKbps <= 9000 && r.kbpsAt < 18000);
    CHECK(upsPhase2 >= 1 && r.finalKbps == 18000);
    CHECK(limit.policed() > 0);
    std::printf("H6 ABR loopback, host %d fps, viewer --fps %d, 8 Mbit/s for 10 s: reports=%llu downs=%llu ups=%llu "
                "min=%ukbps at_10s=%ukbps final=%ukbps policed=%llu\n  trace (s:kbps):",
                hostFps, viewerFps, (unsigned long long)r.reports, (unsigned long long)r.downs, (unsigned long long)r.ups, r.minKbps,
                r.kbpsAt, r.finalKbps, (unsigned long long)limit.policed());
    for (const auto& [t, k] : r.trace) std::printf(" %.2f:%u", t / 1000.0, k);
    std::printf("\n");
}
static void testAbrLoopbackLimit() {
    abrLoopbackLimit(60, 60);
    abrLoopbackLimit(30, 60);
    abrLoopbackLimit(30, 30);
}

static void h6PrintTrace(const H6Loop::Result& r) {
    std::printf("  trace (s:kbps:reason):");
    for (size_t i = 0; i < r.trace.size(); ++i)
        std::printf(" %.2f:%u:%s", r.trace[i].first / 1000.0, r.trace[i].second, r.reasons[i].c_str());
    std::printf("\n");
}

// Pepper's H6 r1 review, item 1, through the loop: delay that builds with
// zero loss. The 8 Mbit/s policer for the first 10 s takes the bitrate
// down; from then on nothing is lost, but the host -> viewer one-way delay
// grows 8 ms a second the whole run (2 ms a 250 ms report: the 60 fps
// viewer's slope reads 2.0 ms, not clear, under the 4 ms step down). The
// bitrate must not climb back: at 60/60 by the Mac's rule, at 30/60 by
// RttTrend (rising). 7701843 climbed at 30/60 (the host's cadence as flat).
static void abrLoopbackDelayRamp(int hostFps, int viewerFps) {
    jlh::netq::TestLink limit(0, 8, 7);
    H6Loop l;
    l.hostFps = hostFps;
    l.viewerFps = viewerFps;
    l.frames = 35 * hostFps;
    l.abr = true;
    l.frameBytes = [hostFps](uint64_t, uint32_t videoKbps) { return size_t(videoKbps) * 1000 / 8 / size_t(hostFps); };
    l.lose = [&](uint64_t, uint16_t, bool, int, double at, const std::vector<uint8_t>& p) {
        return at < 10'000 && !limit.pass(int64_t(at * 1000), p.size() + jlh::auth::kTagBytes);
    };
    l.extraDelayMs = [](double at) { return at * 0.008; };
    const auto r = l.run();
    uint64_t downsPhase1 = 0, upsPhase2 = 0;
    uint32_t prev = 18000;
    for (const auto& [t, k] : r.trace) {
        if (t < 10'000 && k < prev) ++downsPhase1;
        if (t >= 10'000 && k > prev) ++upsPhase2;
        prev = k;
    }
    CHECK(r.mrm1Rejected == 0 && r.reports > 130 && r.pongs >= 34);
    CHECK(downsPhase1 >= 1 && r.finalKbps < 18000);
    CHECK(r.ups == 0 && upsPhase2 == 0);
    if (hostFps < 35 && viewerFps == 60) CHECK(r.abrFields.find("abr_rtt_trend=rising") != std::string::npos);
    std::printf("H6 ABR loopback, delay +8 ms/s, host %d fps, viewer --fps %d: reports=%llu downs=%llu ups=%llu "
                "min=%ukbps final=%ukbps rtt=%dms\n  %s\n",
                hostFps, viewerFps, (unsigned long long)r.reports, (unsigned long long)r.downs,
                (unsigned long long)r.ups, r.minKbps, r.finalKbps, r.lastRttMs, r.abrFields.c_str());
    h6PrintTrace(r);
}

// The same, as a queue: an 18 Mbit/s ceiling into a 12 Mbit/s bottleneck
// that drops nothing, from the start, 25 s, zero loss. The queue (and the
// RTT) grows about half a second a second until the bitrate is under 12
// Mbit/s. At 60/60 the viewer's slope steps it down ("delay") within half a
// second, as the Mac, and then it climbs and steps down around the
// bottleneck. While the queue builds, a 30 fps host's frames leave the
// bottleneck 50 ms apart: under 6 gaps a report, no slope for either
// viewer. At 30/60 and 30/30 the RTT steps it down, after its first 3 s of
// history: the queue gets to about 2 s before it drains. Then the 30/30
// viewer measures its slope again and goes on as at 60/60; at 30/60 the
// smoothed RTT is still coming down at the end of the run (falling:
// unknown), so it stays at the floor. 7701843 at 30 fps never stepped down
// and the queue grew all run.
static void abrLoopbackQueue(int hostFps, int viewerFps, double maxQueueMs) {
    H6Loop l;
    l.hostFps = hostFps;
    l.viewerFps = viewerFps;
    l.frames = 25 * hostFps;
    l.abr = true;
    l.frameBytes = [hostFps](uint64_t, uint32_t videoKbps) { return size_t(videoKbps) * 1000 / 8 / size_t(hostFps); };
    l.bottleneckMbps = [](double) { return 12.0; };
    const auto r = l.run();
    uint64_t delayDowns = 0, firstDelayMs = 0;
    for (size_t i = 0; i < r.trace.size(); ++i)
        if (r.reasons[i] == "delay" && delayDowns++ == 0) firstDelayMs = uint64_t(r.trace[i].first);
    // Packets still queued when the run stops count as lost in the viewer's
    // last report; the path itself dropped none.
    CHECK(r.mrm1Rejected == 0 && r.reports > 90 && r.originalsLost == 0 && r.pongs >= 24);
    CHECK(delayDowns >= 1 && r.minKbps < 12000);
    CHECK(r.maxQueueMs < maxQueueMs && r.endQueueMs < maxQueueMs);
    std::printf("H6 ABR loopback, 12 Mbit/s queue, host %d fps, viewer --fps %d: reports=%llu downs=%llu (delay %llu, "
                "first at %.2fs) ups=%llu min=%ukbps final=%ukbps max_queue=%.0fms end_queue=%.0fms lost=%llu\n  %s\n",
                hostFps, viewerFps, (unsigned long long)r.reports, (unsigned long long)r.downs,
                (unsigned long long)delayDowns, firstDelayMs / 1000.0, (unsigned long long)r.ups, r.minKbps,
                r.finalKbps, r.maxQueueMs, r.endQueueMs, (unsigned long long)r.rx.lossRaw, r.abrFields.c_str());
    h6PrintTrace(r);
}
static void testAbrLoopbackDelay() {
    abrLoopbackDelayRamp(60, 60);
    abrLoopbackDelayRamp(30, 60);
    abrLoopbackQueue(60, 60, 1000);
    abrLoopbackQueue(30, 60, 3000);
    abrLoopbackQueue(30, 30, 3000);
}

#ifdef _WIN32
// The real encoder, the real packetizer and the viewer's receiver.
static void testEncoderLoopback() {
    const int w = 640, h = 360, fps = 30;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    jlh::MfH264Encoder enc;
    std::string err;
    if (!enc.open(jlh::EncoderConfig{w, h, fps, 8, fps}, err)) {
        std::printf("FAIL encoder.open %s\n", err.c_str());
        ++gFailures;
        MFShutdown();
        return;
    }
    Collected c;
    auto rx = makeReceiver(c);
    rx.start();
    std::vector<uint8_t> bgra(size_t(w) * h * 4), nv12(size_t(w) * h * 3 / 2), au;
    int keys = 0;
    for (int i = 0; i < 12; ++i) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                uint8_t* p = &bgra[(size_t(y) * w + x) * 4];
                p[0] = uint8_t(x + i * 8); p[1] = uint8_t(y * 2); p[2] = uint8_t((x ^ y) + i); p[3] = 255;
            }
        jlh::bgraToNv12(bgra.data(), w, h, size_t(w) * 4, nv12.data(), w, h);
        bool key = false;
        if (!enc.encode(nv12.data(), int64_t(i) * 10'000'000 / fps, i == 0 || i == 8, au, key, err)) {
            std::printf("FAIL encoder.encode frame=%d %s\n", i, err.c_str());
            ++gFailures;
            break;
        }
        if (au.empty()) continue;
        if (key) ++keys;
        for (const auto& p : jlh::packetizeMr02(uint64_t(100 + i), au.data(), au.size(), key))
            rx.onPacket(p.data(), p.size(), double(i), 0);
    }
    enc.close();
    MFShutdown();
    CHECK(keys >= 2);  // the first frame and the forced one
    CHECK(c.frames.size() == 12);
    CHECK(rx.stats().bad == 0);
    if (!c.frames.empty()) {
        const auto s = jl::h264::summarizeAnnexB(c.frames[0].data(), c.frames[0].size());
        CHECK(c.keys[0] && s.idr());
        CHECK(s.spsWidth == w && s.spsHeight == h);
        std::printf("loopback first=%zu bytes idr=%d sps=%dx%d frames=%zu keys=%d\n", c.frames[0].size(),
                    int(s.idr()), s.spsWidth, s.spsHeight, c.frames.size(), keys);
    }
    for (size_t i = 1; i < c.frames.size(); ++i) {
        const auto s = jl::h264::summarizeAnnexB(c.frames[i].data(), c.frames[i].size());
        CHECK(s.idr() == c.keys[i]);
        for (int t : s.nalTypes) CHECK(t == 1 || t == 5 || t == 6 || t == 7 || t == 8 || t == 9);
        if (s.idr()) CHECK(s.spsWidth == w);  // every keyframe carries its SPS
    }
}

// H6: ABR's rate change on the real MF encoder (setBitrateKbps, CODECAPI_
// AVEncCommonMeanBitRate while open). A noisy picture the encoder cannot
// fit at either rate, 16 Mbit/s for 45 frames, then 4 Mbit/s: the P-frames
// after the change must be clearly smaller, with no IDR until the GOP's own.
static void testEncoderLiveBitrate() {
    const int w = 640, h = 360, fps = 30;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    jlh::MfH264Encoder enc;
    std::string err;
    if (!enc.open(jlh::EncoderConfig{w, h, fps, 16, fps}, err)) {
        std::printf("FAIL encoder.open %s\n", err.c_str());
        ++gFailures;
        MFShutdown();
        return;
    }
    std::vector<uint8_t> bgra(size_t(w) * h * 4), nv12(size_t(w) * h * 3 / 2), au;
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    double beforeSum = 0, afterSum = 0;
    int beforeN = 0, afterN = 0, idrAfterChange = 0, empty = 0;
    bool setOk = false;
    for (int i = 0; i < 90; ++i) {
        if (i == 45) {
            setOk = enc.setBitrateKbps(4000, err);
            if (!setOk) std::printf("FAIL encoder.setBitrateKbps %s\n", err.c_str());
        }
        for (size_t k = 0; k < bgra.size(); k += 4) {
            rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
            const uint64_t v = rng * 0x2545F4914F6CDD1DULL;
            bgra[k] = uint8_t(v); bgra[k + 1] = uint8_t(v >> 8); bgra[k + 2] = uint8_t(v >> 16); bgra[k + 3] = 255;
        }
        jlh::bgraToNv12(bgra.data(), w, h, size_t(w) * 4, nv12.data(), w, h);
        bool key = false;
        if (!enc.encode(nv12.data(), int64_t(i) * 10'000'000 / fps, i == 0, au, key, err)) {
            std::printf("FAIL encoder.encode frame=%d %s\n", i, err.c_str());
            ++gFailures;
            break;
        }
        if (au.empty()) { ++empty; continue; }
        if (key && i >= 45 && i < 60) ++idrAfterChange;
        if (key) continue;
        if (i >= 15 && i < 45) { beforeSum += double(au.size()); ++beforeN; }
        if (i >= 55) { afterSum += double(au.size()); ++afterN; }
    }
    const int cfgKbps = enc.config().bitrateKbps;
    enc.close();
    MFShutdown();
    const double before = beforeN ? beforeSum / beforeN : 0, after = afterN ? afterSum / afterN : 0;
    std::printf("H6 encoder live bitrate: p_frame_bytes_avg 16000kbps=%.0f (n=%d) 4000kbps=%.0f (n=%d) "
                "idr_after_change=%d empty=%d\n", before, beforeN, after, afterN, idrAfterChange, empty);
    CHECK(setOk);
    CHECK(cfgKbps == 4000);
    CHECK(idrAfterChange == 0);  // the change itself makes no IDR
    CHECK(beforeN >= 20 && afterN >= 20);
    CHECK(after > 0 && after * 10 < before * 6);  // well under the old rate's frames
}
#endif

// ---- H7a: the service's decisions (host_service.hpp)

static void testServiceExitKind() {
    using namespace jlh::service;
    CHECK(exitKind(64) == ExitKind::Config);
    CHECK(exitKind(77) == ExitKind::Config);
    CHECK(exitKind(78) == ExitKind::Config);
    for (uint32_t c : {0u, 1u, 2u, 3u, 63u, 65u, 76u, 79u, 0xC0000005u, 0x4A4C0001u, 0xFFFFFFFFu, 0x40010003u,
                       0x40010005u, 0xC0010004u})
        CHECK(exitKind(c) == ExitKind::Crash);
    // DBG_TERMINATE_PROCESS: Windows ends a signed-out session's processes
    // with it, but so may anything else. Review of #102 r6 (item 1): not a
    // sign-out by the code alone; SignOutCheck decides (never exitKind).
    CHECK(exitKind(0x40010004u) == ExitKind::MaybeSignOut);
    CHECK(exitKind(1073807364u) == ExitKind::MaybeSignOut);
    for (uint32_t c : {0u, 1u, 2u, 64u, 77u, 78u, 0xC0000005u, 0x40010004u, 0xFFFFFFFFu}) {
        CHECK(exitKind(c) != ExitKind::SessionEnd);
        CHECK(exitKind(c) != ExitKind::IdentityChanged);
    }
    CHECK(std::string(exitKindName(ExitKind::Config)) == "config");
    CHECK(std::string(exitKindName(ExitKind::Crash)) == "crash");
    CHECK(std::string(exitKindName(ExitKind::MaybeSignOut)) == "pending");
    CHECK(std::string(exitKindName(ExitKind::SessionEnd)) == "session_end");
    CHECK(std::string(exitKindName(ExitKind::IdentityChanged)) == "identity_changed");
}

static void testServiceSupervisor() {
    using jlh::service::Supervisor;
    {
        // A crash backs off 1, 2, 4 ... and stays at 60 s.
        Supervisor s;
        const uint64_t want[] = {1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000, 60000};
        for (uint64_t w : want) CHECK(s.exited(2, 0) == w);
        CHECK(s.crashes() == 9);
    }
    {
        // A settings exit waits 30 s and leaves the crash backoff alone.
        Supervisor s;
        CHECK(s.exited(78, 0) == 30000);
        CHECK(s.exited(64, 0) == 30000);
        CHECK(s.exited(77, 0) == 30000);
        CHECK(s.crashes() == 0);
        CHECK(s.exited(1, 0) == 1000);
        CHECK(s.exited(1, 0) == 2000);
        CHECK(s.exited(78, 0) == 30000);
        CHECK(s.crashes() == 2);
        CHECK(s.exited(1, 0) == 4000);
    }
    {
        // An agent that ran 60 s resets the backoff; 59.999 s does not.
        Supervisor s;
        s.exited(1, 0);
        s.exited(1, 0);
        CHECK(s.exited(1, 59999) == 4000);
        CHECK(s.exited(1, 60000) == 1000);
        CHECK(s.exited(1, 0) == 2000);
        CHECK(s.exited(78, 60000) == 30000);
        CHECK(s.crashes() == 0);
    }
    {
        // A new session or user starts the next agent with a fresh backoff.
        Supervisor s;
        for (int i = 0; i < 5; ++i) s.exited(2, 0);
        s.sessionChanged();
        CHECK(s.crashes() == 0);
        CHECK(s.exited(2, 0) == 1000);
    }
    {
        // An exit with 0x40010004: the 10 s SignOutCheck waits for proof,
        // and the backoff waits for its decision (not counted yet).
        Supervisor s;
        CHECK(s.exited(0x40010004u, 82047) == 10000);
        CHECK(s.crashes() == 0);
        CHECK(s.exited(0x40010004u, 0) == 10000);
        CHECK(s.crashes() == 0);
        CHECK(s.exited(2, 0) == 1000);
    }
    {
        // Proof of a sign-out leaves an earlier crash backoff where it was
        // (nothing more is called).
        Supervisor s;
        s.exited(2, 0);
        s.exited(2, 0);
        CHECK(s.exited(0x40010004u, 0) == 10000);
        CHECK(s.crashes() == 2);
        CHECK(s.exited(2, 0) == 4000);
        // An agent that ran 60 s before such an exit still resets it.
        CHECK(s.exited(0x40010004u, 60000) == 10000);
        CHECK(s.crashes() == 0);
        CHECK(s.exited(2, 0) == 1000);
    }
    {
        // Review of #102 r6 (item 1): no proof by the deadline: a crash,
        // counted and backed off like any other (1, 2, 4 ... 60 s).
        Supervisor s;
        const uint64_t want[] = {1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000};
        for (uint64_t w : want) {
            CHECK(s.exited(0x40010004u, 0) == 10000);
            CHECK(s.notSignedOut() == w);
        }
        CHECK(s.crashes() == 8);
        // ... and it shares the backoff with the other crashes.
        CHECK(s.exited(0xC0000005u, 0) == 60000);
        s.sessionChanged();
        CHECK(s.exited(0x40010004u, 0) == 10000);
        CHECK(s.notSignedOut() == 1000);
        CHECK(s.exited(2, 0) == 2000);
        // An agent that ran 60 s, then such an exit without proof: from 1 s.
        CHECK(s.exited(0x40010004u, 60000) == 10000);
        CHECK(s.notSignedOut() == 1000);
    }
}

static void testServiceLogExit() {
    using jlh::service::Supervisor;
    Supervisor s;
    // A crash is always logged.
    CHECK(s.logExit(2, 0));
    CHECK(s.logExit(2, 1));
    // A settings exit: once, then again only every 10 minutes.
    CHECK(s.logExit(78, 1000));
    CHECK(!s.logExit(78, 31000));
    CHECK(!s.logExit(78, 600999));
    CHECK(s.logExit(78, 601000));
    CHECK(!s.logExit(78, 631000));
    // Another settings code is logged at once, and so is the first again.
    CHECK(s.logExit(64, 632000));
    CHECK(s.logExit(78, 633000));
    // A crash between two settings exits: the next one is logged.
    CHECK(s.logExit(0xC0000005u, 634000));
    CHECK(s.logExit(78, 635000));
    CHECK(!s.logExit(78, 636000));
    // An exit with 0x40010004 (a sign-out or not, decided later) is always
    // logged, and counts as a break like a crash.
    CHECK(s.logExit(0x40010004u, 637000));
    CHECK(s.logExit(0x40010004u, 637001));
    CHECK(s.logExit(78, 638000));
    CHECK(!s.logExit(78, 639000));
}

static void testServiceSessionKey() {
    using namespace jlh::service;
    CHECK(!runnable(SessionKey{}));
    CHECK(!runnable(SessionKey{kNoSession, 0}));
    CHECK(!runnable(SessionKey{0, 0}));
    CHECK(!runnable(SessionKey{0, 7}));
    CHECK(runnable(SessionKey{1, 0}));   // the sign-in screen: an agent, with no user
    CHECK(runnable(SessionKey{2, 7}));
    CHECK((SessionKey{1, 5} == SessionKey{1, 5}));
    CHECK((SessionKey{1, 5} != SessionKey{1, 6}));   // another user (or logon) in the same session
    CHECK((SessionKey{1, 5} != SessionKey{2, 5}));
    CHECK((SessionKey{1, 0} != SessionKey{1, 5}));   // a logon at the sign-in screen
}

// Review of #102 r6 (items 1 and 2) and r7 (items 1 and 2): an exit with
// 0x40010004 is a sign-out only with proof that happened within 10 s (a
// logoff of that session heard after the agent started, or that session
// now with nobody, as Windows says); another logon in that session is an
// identity change, logged apart; else a crash at the deadline. After
// either, the logon that ended gets no agent again, and its session none
// for a user the service could not read until that session shows nobody,
// as Windows says, or a new logon.
static void testServiceSignOutCheck() {
    using namespace jlh::service;
    using O = SignOutCheck::Outcome;
    using W = SignOutCheck::Why;
    using H = SignOutCheck::Hold;
    const SessionKey user{1, 0x3E7A1};      // the user's logon in session 1
    const SessionKey none1{1, 0};           // session 1, no user read
    const SessionKey gone{kNoSession, 0};   // no console session
    const SessionKey none2{2, 0};           // the new sign-in screen
    CHECK(SignOutCheck::kWaitMs == 10000);
    {
        // Nothing to decide: none, and nothing held.
        SignOutCheck c;
        CHECK(c.step(user, false, 1000) == O::none);
        CHECK(c.hold(user, false) == H::none);
        CHECK(!c.pending());
    }
    {
        // Step 3.4 as a test host logged it: the agent (started at 5000)
        // ends at 82000; the logoff comes 1 s later while the user's token
        // can still be read; the console then has no session, then session
        // 2 with nobody signed in.
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        CHECK(c.pending());
        CHECK(c.deadline() == 92000);
        CHECK(c.step(user, false, 82000) == O::pending);
        CHECK(c.hold(user, false) == H::pending);
        CHECK(c.hold(none2, true) == H::pending);   // nothing starts while it waits
        CHECK(c.step(user, false, 82900) == O::pending);
        c.logoff(1, 83010);
        CHECK(c.step(user, false, 83011) == O::signedOut);
        CHECK(c.why() == W::logoff);
        CHECK(c.waitedMs() == 1010);   // up to the logoff, not to the step
        CHECK(!c.pending());
        // Decided once.
        CHECK(c.step(user, false, 83012) == O::none);
        CHECK(c.step(user, false, 99000) == O::none);
        // The logon that ended: never again, also past the deadline.
        CHECK(c.hold(user, false) == H::signed_out);
        // Session 1 with a user the service could not read: not a new user.
        CHECK(c.hold(none1, false) == H::user_unknown);
        // Session 1 with nobody, as Windows says: the sign-in screen.
        CHECK(c.hold(none1, true) == H::none);
        // Another user in session 1.
        CHECK(c.hold(SessionKey{1, 0x3E7B2}, false) == H::none);
        // The console leaves session 1: the logon that ended is held
        // anywhere, and session 1 stays held (r7 item 2) ...
        CHECK(c.step(gone, false, 84000) == O::none);
        CHECK(c.step(none2, true, 85000) == O::none);
        CHECK(c.hold(none2, true) == H::none);
        CHECK(c.hold(none2, false) == H::none);
        CHECK(c.hold(SessionKey{2, 0x3E7A1}, false) == H::signed_out);
        CHECK(c.step(none1, false, 86000) == O::none);
        CHECK(c.hold(none1, false) == H::user_unknown);
        // ... until it shows nobody there, as Windows says.
        CHECK(c.step(none1, true, 87000) == O::none);
        CHECK(c.hold(none1, false) == H::none);
    }
    {
        // The logoff came before the service saw the exit: it counts.
        SignOutCheck c;
        c.logoff(1, 81990);
        c.begin(user, 5000, 82000);
        CHECK(c.step(user, false, 82000) == O::signedOut);
        CHECK(c.why() == W::logoff);
        CHECK(c.waitedMs() == 0);
    }
    {
        // A logoff of an earlier session 1, heard before this agent started,
        // and a logoff of another session: no proof. 10 s later, a crash,
        // and nothing held: the agent starts again for the same user.
        SignOutCheck c;
        c.logoff(1, 4999);
        c.logoff(2, 82500);
        c.begin(user, 5000, 82000);
        CHECK(c.step(user, false, 82000) == O::pending);
        CHECK(c.step(user, false, 91999) == O::pending);
        CHECK(c.step(user, false, 92000) == O::notSignedOut);
        CHECK(c.why() == W::not_confirmed);
        CHECK(c.waitedMs() == 10000);
        CHECK(c.step(user, false, 92001) == O::none);
        CHECK(c.hold(user, false) == H::none);
        CHECK(c.hold(none1, false) == H::none);
    }
    {
        // Review of #102 r7 (item 1): judged by when the proof happened,
        // not by when step() runs. A logoff heard at the deadline is no
        // proof, even when step() first runs after it: a crash, nothing
        // held ...
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        CHECK(c.step(user, false, 85000) == O::pending);
        c.logoff(1, 92000);
        CHECK(c.step(user, false, 92001) == O::notSignedOut);
        CHECK(c.why() == W::not_confirmed);
        CHECK(c.waitedMs() == 10001);
        CHECK(c.hold(user, false) == H::none);
        // ... and one heard just before it is, even when step() first runs
        // long after: waited up to the logoff, below 10 s.
        SignOutCheck d;
        d.begin(user, 5000, 82000);
        CHECK(d.step(user, false, 85000) == O::pending);
        d.logoff(1, 91999);
        CHECK(d.step(user, false, 95000) == O::signedOut);
        CHECK(d.why() == W::logoff);
        CHECK(d.waitedMs() == 9999);
    }
    {
        // Review of #102 r7 (item 1): what the console shows happened, as
        // far as the service can tell, when step() saw it: at the deadline
        // that is too late (a crash), just before it in time.
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        CHECK(c.step(none1, true, 92000) == O::notSignedOut);
        CHECK(c.why() == W::not_confirmed);
        CHECK(c.hold(none1, false) == H::none);
        SignOutCheck d;
        d.begin(user, 5000, 82000);
        CHECK(d.step(none1, true, 91999) == O::signedOut);
        CHECK(d.why() == W::no_user);
        CHECK(d.waitedMs() == 9999);
        SignOutCheck e;
        e.begin(user, 5000, 82000);
        CHECK(e.step(SessionKey{1, 0x3E7B2}, false, 92000) == O::notSignedOut);
    }
    {
        // Review of #102 r8: a console query that begins before the
        // deadline (92000) and returns after it gives its answer too late,
        // timed when it returned (seeConsole): not_confirmed, a crash, for
        // nobody signed in as for another logon. One that returns in time
        // is a proof.
        uint64_t t = 91990;
        auto clock = [&] { return t; };
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        const ConsoleSeen late = seeConsole(
            [&](bool& nu) {
                t = 92010;
                nu = true;
                return none1;
            },
            clock);
        CHECK(late.atMs == 92010);
        CHECK(c.step(late) == O::notSignedOut);
        CHECK(c.why() == W::not_confirmed);
        CHECK(c.waitedMs() == 10010);
        t = 91990;
        SignOutCheck d;
        d.begin(user, 5000, 82000);
        const ConsoleSeen other = seeConsole(
            [&](bool& nu) {
                t = 92010;
                nu = false;
                return SessionKey{1, 0x3E7B2};
            },
            clock);
        CHECK(d.step(other) == O::notSignedOut);
        CHECK(d.why() == W::not_confirmed);
        t = 91990;
        SignOutCheck e;
        e.begin(user, 5000, 82000);
        const ConsoleSeen inTime = seeConsole(
            [&](bool& nu) {
                t = 91999;
                nu = true;
                return none1;
            },
            clock);
        CHECK(e.step(inTime) == O::signedOut);
        CHECK(e.why() == W::no_user);
        CHECK(e.waitedMs() == 9999);
    }
    {
        // A logoff exactly when the agent started counts (heard after it
        // started, to the millisecond).
        SignOutCheck c;
        c.logoff(1, 5000);
        c.begin(user, 5000, 6000);
        CHECK(c.step(user, false, 6000) == O::signedOut);
    }
    {
        // Review of #102 r7 (item 1): another user's logon now in session 1
        // is an identity change, not a sign-out (it does not say why the
        // agent ended). The old logon still gets no agent again; the new
        // one may start, and as a new logon it frees session 1.
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        CHECK(c.step(SessionKey{1, 0x3E7B2}, false, 83000) == O::identityChanged);
        CHECK(c.why() == W::new_logon);
        CHECK(c.waitedMs() == 1000);
        CHECK(c.hold(SessionKey{1, 0x3E7B2}, false) == H::none);
        CHECK(c.hold(user, false) == H::signed_out);
        CHECK(c.hold(none1, false) == H::none);
    }
    {
        // Nobody signed in to session 1, as Windows says: proof (no_user).
        // A token that could not be read for another reason is not.
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        CHECK(c.step(none1, false, 82500) == O::pending);
        CHECK(c.hold(none1, false) == H::pending);
        CHECK(c.step(none1, true, 83000) == O::signedOut);
        CHECK(c.why() == W::no_user);
        CHECK(c.waitedMs() == 1000);
        CHECK(c.hold(none1, true) == H::none);
        // Nobody there, as Windows says, is what frees session 1 (r7 item
        // 2): a user it cannot read there later is a new one.
        CHECK(c.hold(none1, false) == H::none);
        CHECK(c.hold(user, false) == H::signed_out);
    }
    {
        // The console in another session (a user switch, a remote session):
        // no proof, whoever is there.
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        CHECK(c.step(none2, true, 83000) == O::pending);
        CHECK(c.step(SessionKey{2, 0x3E7B2}, false, 84000) == O::pending);
        CHECK(c.step(gone, false, 85000) == O::pending);
        CHECK(c.step(SessionKey{2, 0x3E7B2}, false, 92000) == O::notSignedOut);
        CHECK(c.hold(SessionKey{2, 0x3E7B2}, false) == H::none);
        CHECK(c.hold(user, false) == H::none);
    }
    {
        // An agent that ran for nobody (the sign-in screen): only a logoff
        // proves it; nobody or another user in that session does not.
        SignOutCheck c;
        c.begin(none1, 5000, 82000);
        CHECK(c.step(none1, true, 83000) == O::pending);
        CHECK(c.step(SessionKey{1, 0x3E7B2}, false, 84000) == O::pending);
        c.logoff(1, 85000);
        CHECK(c.step(none1, false, 85001) == O::signedOut);
        CHECK(c.why() == W::logoff);
        // No logon ended; session 1 with nobody as Windows says may start,
        // with a user the service cannot read not (held).
        CHECK(c.hold(none1, true) == H::none);
        CHECK(c.hold(none1, false) == H::user_unknown);
    }
    {
        // Review of #102 r7 (item 2): decided while the console is away
        // from session 1 (no session, then the sign-in screen in session
        // 2). Back in session 1 with a token the service cannot read, as
        // often as it comes back: still held. The logon that ended does not
        // free it, nobody in session 2 does not; nobody there, as Windows
        // says, does.
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        c.logoff(1, 83000);
        CHECK(c.step(gone, false, 83001) == O::signedOut);
        CHECK(c.hold(user, false) == H::signed_out);
        CHECK(c.step(none2, true, 84000) == O::none);
        CHECK(c.hold(none2, true) == H::none);
        CHECK(c.step(none1, false, 85000) == O::none);
        CHECK(c.hold(none1, false) == H::user_unknown);
        CHECK(c.step(gone, false, 86000) == O::none);
        CHECK(c.step(none1, false, 87000) == O::none);
        CHECK(c.hold(none1, false) == H::user_unknown);
        CHECK(c.step(user, false, 88000) == O::none);
        CHECK(c.hold(user, false) == H::signed_out);
        CHECK(c.hold(none1, false) == H::user_unknown);
        CHECK(c.step(none1, true, 89000) == O::none);
        CHECK(c.hold(none1, false) == H::none);
    }
    {
        // ... and a new logon in session 1 frees it too.
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        c.logoff(1, 83000);
        CHECK(c.step(none2, true, 83001) == O::signedOut);
        CHECK(c.step(none1, false, 85000) == O::none);
        CHECK(c.hold(none1, false) == H::user_unknown);
        CHECK(c.step(SessionKey{2, 0x3E7B2}, false, 86000) == O::none);   // in session 2: not
        CHECK(c.step(none1, false, 87000) == O::none);
        CHECK(c.hold(none1, false) == H::user_unknown);
        CHECK(c.step(SessionKey{1, 0x3E7B2}, false, 88000) == O::none);
        CHECK(c.step(none1, false, 89000) == O::none);
        CHECK(c.hold(none1, false) == H::none);
    }
    {
        // A second exit after a sign-out: a logoff from before the new
        // agent started is no proof for it.
        SignOutCheck c;
        c.begin(user, 5000, 82000);
        c.logoff(1, 83000);
        CHECK(c.step(none1, true, 83001) == O::signedOut);
        c.begin(none1, 84000, 90000);   // the sign-in-screen agent, started in session 1
        CHECK(c.step(none1, true, 90000) == O::pending);
        CHECK(c.step(none1, true, 100000) == O::notSignedOut);
        // The first sign-out's hold stays.
        CHECK(c.hold(user, false) == H::signed_out);
    }
    {
        // The logoffs kept are bounded; the newest count.
        SignOutCheck c;
        for (uint32_t i = 0; i < 40; ++i) c.logoff(100 + i, 1000 + i);
        c.logoff(1, 83000);
        c.begin(user, 5000, 82000);
        CHECK(c.step(user, false, 83001) == O::signedOut);
        SignOutCheck d;
        d.logoff(1, 83000);
        for (uint32_t i = 0; i < SignOutCheck::kKeepLogoffs; ++i) d.logoff(100 + i, 84000 + i);
        d.begin(user, 5000, 82000);
        CHECK(d.step(user, false, 85000) == O::pending);   // pushed out
    }
    CHECK(std::string(signOutWhyName(W::logoff)) == "logoff");
    CHECK(std::string(signOutWhyName(W::new_logon)) == "new_logon");
    CHECK(std::string(signOutWhyName(W::no_user)) == "no_user");
    CHECK(std::string(signOutWhyName(W::not_confirmed)) == "not_confirmed");
    CHECK(std::string(signOutHoldName(H::signed_out)) == "signed_out");
    CHECK(std::string(signOutHoldName(H::user_unknown)) == "user_unknown");
    CHECK(std::string(signOutHoldName(H::pending)) == "pending");
}

static void testServiceOptionRefusal() {
    using jlh::service::serviceOptionRefusal;
    CHECK(!serviceOptionRefusal({}));
    CHECK(!serviceOptionRefusal({"--bind", "100.64.0.1", "--fps", "60", "--log", "C:\\x\\host.log", "--no-audio"}));
    CHECK(!serviceOptionRefusal({"--capture", "dda", "--capture-output", "0", "--nack", "off"}));
    CHECK(!serviceOptionRefusal({"--keep-display", "off"}));  // H7b: the service passes it on to the agent
    const char* refused[] = {"--probe",       "--connection-settings", "--audio-probe",
                             "--video-bench", "--snapshot",            "--seconds",
                             "--send-to",     "--send-to-too-many",    "--install-send-to",
                             "--service",     "--agent",               "--audio-probe-keepalive-fault",
                             "--check-service-path", "--check-service-folder", "--autostart"};
    for (const char* r : refused) {
        const auto why = serviceOptionRefusal({"--fps", "30", r, "1"});
        CHECK(why && why->find(r) == 0);
    }
    CHECK(!serviceOptionRefusal({"--probes"}));   // exact names only; the host's parser refuses the rest
}

#ifdef _WIN32
// H8 (design D12): the service's start type as --autostart and the
// 開機自動啟動 toggle read it; a driver's start types are not a service's.
static void testAutostartStartType() {
    using jlh::autostart::fromStartType;
    using jlh::autostart::State;
    CHECK(fromStartType(SERVICE_AUTO_START) == State::on);
    CHECK(fromStartType(SERVICE_DEMAND_START) == State::off);
    CHECK(fromStartType(SERVICE_DISABLED) == State::disabled);
    CHECK(fromStartType(SERVICE_BOOT_START) == State::unknown);
    CHECK(fromStartType(SERVICE_SYSTEM_START) == State::unknown);
    CHECK(std::string(jlh::autostart::name(State::on)) == "on");
    CHECK(std::string(jlh::autostart::name(State::off)) == "off");
    CHECK(std::string(jlh::autostart::name(State::disabled)) == "disabled");
    CHECK(std::string(jlh::autostart::name(State::no_service)) == "no_service");
    CHECK(std::string(jlh::autostart::name(State::unknown)) == "unknown");
}
#endif

// Review of #102 (item 4): the agent shows and drives only the user's own
// desktop; the UAC prompt, lock and sign-in screens ("Winlogon"), a screen
// saver and a desktop it cannot name are not.
static void testServiceNormalDesktop() {
    using jlh::service::normalDesktop;
    CHECK(normalDesktop(L"Default"));
    CHECK(normalDesktop(L"default"));
    CHECK(normalDesktop(L"DEFAULT"));
    CHECK(!normalDesktop(L"Winlogon"));
    CHECK(!normalDesktop(L"Screen-saver"));
    CHECK(!normalDesktop(L"Disconnect"));
    CHECK(!normalDesktop(L""));
    CHECK(!normalDesktop(L"Default2"));
    CHECK(!normalDesktop(L"Defaul"));
}

// Lock screen on Windows 11: after the lock, the input desktop is
// "Default" again (it shows the lock screen) while the session stays
// locked. Review of #102 r2: the gate (LockGate) fails closed. Driven here
// as desktop_gate_win.hpp drives it: open() asks the session when askDue()
// says so, then check() with the input desktop's name; a session event
// goes to event(), and the session is asked again after any but a lock.
static void testServiceGateLock() {
    using namespace jlh::service;
    CHECK(sessionLockFromFlags(0) == SessionLock::locked);     // WTS_SESSIONSTATE_LOCK
    CHECK(sessionLockFromFlags(1) == SessionLock::unlocked);   // WTS_SESSIONSTATE_UNLOCK
    CHECK(sessionLockFromFlags(-1) == SessionLock::unknown);   // WTS_SESSIONSTATE_UNKNOWN
    CHECK(sessionLockFromFlags(2) == SessionLock::unknown);
    CHECK(std::string(sessionLockName(SessionLock::locked)) == "1");
    CHECK(std::string(sessionLockName(SessionLock::unlocked)) == "0");
    CHECK(std::string(sessionLockName(SessionLock::unknown)) == "unknown");
    CHECK(kWtsSessionLock == 7 && kWtsSessionUnlock == 8);

    CHECK(std::string(gateWhyName(GateWhy::open)) == "open");
    CHECK(std::string(gateWhyName(GateWhy::events_pending)) == "events_pending");
    CHECK(std::string(gateWhyName(GateWhy::events_off)) == "events_off");
    CHECK(std::string(gateWhyName(GateWhy::lock_event)) == "lock_event");
    CHECK(std::string(gateWhyName(GateWhy::not_asked)) == "not_asked");
    CHECK(std::string(gateWhyName(GateWhy::locked)) == "locked");
    CHECK(std::string(gateWhyName(GateWhy::unknown)) == "unknown");
    CHECK(std::string(gateWhyName(GateWhy::desktop)) == "desktop");
    CHECK(std::string(gateWhyName(GateWhy::settle)) == "settle");
    CHECK(std::string(gateWhyName(GateWhy::lock_screen)) == "lock_screen");
    CHECK(std::string(gateWhyName(GateWhy::lock_screen_unknown)) == "lock_screen_unknown");
    CHECK(std::string(lockScreenName(LockScreen::shown)) == "1");
    CHECK(std::string(lockScreenName(LockScreen::absent)) == "0");
    CHECK(std::string(lockScreenName(LockScreen::unknown)) == "unknown");
    // The lock screen of a session: LogonUI.exe in that session, any case.
    CHECK(lockScreenProcess(3, L"LogonUI.exe", 3));
    CHECK(lockScreenProcess(3, L"LOGONUI.EXE", 3));
    CHECK(lockScreenProcess(3, L"logonui.exe", 3));
    CHECK(!lockScreenProcess(2, L"LogonUI.exe", 3));  // another session's
    CHECK(!lockScreenProcess(3, L"LogonUI.ex", 3));
    CHECK(!lockScreenProcess(3, L"LogonUI.exe2", 3));
    CHECK(!lockScreenProcess(3, L"xLogonUI.exe", 3));
    CHECK(!lockScreenProcess(3, L"consent.exe", 3));  // the UAC prompt
    CHECK(!lockScreenProcess(3, L"LockApp.exe", 3));
    CHECK(!lockScreenProcess(3, L"", 3));
    CHECK(!lockScreenProcess(3, nullptr, 3));

    // A gate as the agent has it once the lock watch is registered and the
    // session said unlocked, on the user's own desktop.
    auto opened = [](LockGate& g, uint64_t now) {
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, now);
        return g.check(L"Default", now);
    };

    // The table: only unlocked on "Default" opens it.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        CHECK(g.shown() == SessionLock::unlocked);
        CHECK(g.closings() == 0);
        g.answer(SessionLock::locked, LockScreen::absent, 10);  // the lock screen on "Default"
        CHECK(g.check(L"Default", 10) == GateWhy::locked);
        g.answer(SessionLock::unknown, LockScreen::absent, 20);  // the session could not be asked
        CHECK(g.check(L"Default", 20) == GateWhy::unknown);
        CHECK(g.shown() == SessionLock::unknown);
        g.answer(SessionLock::unlocked, LockScreen::absent, 30);
        CHECK(g.check(L"Default", 30) == GateWhy::open);
        CHECK(g.check(L"Winlogon", 40) == GateWhy::desktop);  // UAC prompt, sign-in screen
        CHECK(g.check(L"", 50) == GateWhy::desktop);          // could not be named
        CHECK(g.check(L"Screen-saver", 60) == GateWhy::desktop);
        CHECK(g.check(L"default", 70) == GateWhy::settle);
        CHECK(g.check(L"default", 1069) == GateWhy::settle);
        CHECK(g.check(L"default", 1070) == GateWhy::open);
    }

    // Registering fails (no WM_WTSSESSION_CHANGE): closed before the watch
    // is registered whatever the session says, and closed for good once it
    // failed, after an unlock event and an unlocked answer too.
    {
        LockGate g;
        CHECK(g.check(L"Default", 0) == GateWhy::events_pending);
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
        CHECK(g.check(L"Default", 5000) == GateWhy::events_pending);
        g.eventsOff();
        CHECK(g.check(L"Default", 5000) == GateWhy::events_off);
        g.event(kWtsSessionUnlock);
        g.answer(SessionLock::unlocked, LockScreen::absent, 5100);
        CHECK(g.check(L"Default", 60000) == GateWhy::events_off);
        g.eventsOn();  // too late: stays off
        g.answer(SessionLock::unlocked, LockScreen::absent, 60000);
        CHECK(g.check(L"Default", 60000) == GateWhy::events_off);
    }
    // The watch's message loop ends: closed at once, and the count moves.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const uint64_t c = g.closings();
        g.eventsOff();
        CHECK(g.closings() > c);
        g.answer(SessionLock::unlocked, LockScreen::absent, 100);
        CHECK(g.check(L"Default", 100) == GateWhy::events_off);
    }
    // An answer from before the watch was registered does not count.
    {
        LockGate g;
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
        g.eventsOn();
        CHECK(g.check(L"Default", 0) == GateWhy::not_asked);
        CHECK(g.shown() == SessionLock::unknown);
        CHECK(g.askDue(false, 0));
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
        CHECK(g.check(L"Default", 0) == GateWhy::open);
    }

    // When the session is asked again: never asked, any event since the
    // answer, a change of the input desktop, an answer kLockAskMs old.
    {
        LockGate g;
        CHECK(g.askDue(false, 0));
        CHECK(opened(g, 1000) == GateWhy::open);
        CHECK(!g.askDue(false, 1000));
        CHECK(!g.askDue(false, 1000 + kLockAskMs - 1));
        CHECK(g.askDue(false, 1000 + kLockAskMs));
        CHECK(g.askDue(true, 1001));
        g.event(5);  // WTS_SESSION_LOGON, any event
        CHECK(g.askDue(false, 1001));
    }

    // Notice late, the query behind: the sequence seen on a Windows 11 test
    // host (locked, "Winlogon" for about 0.6 s, "Default" again while
    // locked), with the lock event 1.5 s after the switch and the session
    // still answering "unlocked" all the while.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const uint64_t c0 = g.closings();
        CHECK(g.askDue(true, 1000));
        g.answer(SessionLock::unlocked, LockScreen::absent, 1000);  // the query behind
        CHECK(g.check(L"Winlogon", 1000) == GateWhy::desktop);
        CHECK(g.closings() == c0 + 1);
        g.answer(SessionLock::unlocked, LockScreen::absent, 1600);
        CHECK(g.check(L"Default", 1600) == GateWhy::settle);  // the lock screen, on "Default"
        g.answer(SessionLock::unlocked, LockScreen::absent, 2000);
        CHECK(g.check(L"Default", 2000) == GateWhy::settle);
        CHECK(g.check(L"Default", 2499) == GateWhy::settle);
        g.event(kWtsSessionLock);  // 2.5 s: the lock event, 1.5 s late
        CHECK(g.closings() > c0 + 1);
        CHECK(g.shown() == SessionLock::locked);
        CHECK(g.check(L"Default", 2500) == GateWhy::lock_event);
        g.answer(SessionLock::unlocked, LockScreen::absent, 2600);  // still behind: does not open it
        CHECK(g.check(L"Default", 2600) == GateWhy::lock_event);
        CHECK(g.check(L"Default", 30000) == GateWhy::lock_event);
        CHECK(g.shown() == SessionLock::locked);
        // Signing in: "Winlogon", then "Default"; the unlock event.
        CHECK(g.check(L"Winlogon", 40000) == GateWhy::lock_event);
        CHECK(g.check(L"Default", 40500) == GateWhy::lock_event);
        g.event(kWtsSessionUnlock);
        CHECK(g.shown() == SessionLock::unknown);
        CHECK(g.check(L"Default", 40600) == GateWhy::not_asked);  // the answer before the event
        g.answer(SessionLock::locked, LockScreen::absent, 40600);  // the query behind the other way
        CHECK(g.check(L"Default", 40600) == GateWhy::locked);
        CHECK(g.askDue(false, 40600 + kLockAskMs));
        g.answer(SessionLock::unlocked, LockScreen::absent, 40850);
        CHECK(g.check(L"Default", 40850) == GateWhy::settle);  // "Default" only since 40500
        g.answer(SessionLock::unlocked, LockScreen::absent, 41499);
        CHECK(g.check(L"Default", 41499) == GateWhy::settle);
        CHECK(g.check(L"Default", 41500) == GateWhy::open);
    }

    // Review of #102 r3: the lock event comes after the settle window and
    // the session still answers "unlocked" all the while. The lock screen
    // (LogonUI.exe in the session) keeps the gate closed until the lock
    // event, and after the unlock until it is gone. (r2 opened the gate at
    // 2.6 s here: "Default" had held for kDesktopSettleMs.)
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        CHECK(g.screen() == LockScreen::absent);
        const uint64_t c0 = g.closings();
        // 1 s: the lock. "Winlogon", the query behind, LogonUI.exe up.
        CHECK(g.askDue(true, 1000));
        g.answer(SessionLock::unlocked, LockScreen::shown, 1000);
        CHECK(g.check(L"Winlogon", 1000) == GateWhy::lock_screen);
        CHECK(g.closings() == c0 + 1);
        // 1.6 s: "Default" again, behind the lock screen.
        CHECK(g.askDue(true, 1600));
        g.answer(SessionLock::unlocked, LockScreen::shown, 1600);
        CHECK(g.check(L"Default", 1600) == GateWhy::lock_screen);
        // From 2.6 s ("Default" for kDesktopSettleMs) to 12 s: no lock event,
        // the session asked every kLockAskMs and still saying "unlocked".
        for (uint64_t t = 1600 + kDesktopSettleMs; t < 12000; t += kLockAskMs) {
            CHECK(g.askDue(false, t));
            g.answer(SessionLock::unlocked, LockScreen::shown, t);
            CHECK(g.check(L"Default", t) == GateWhy::lock_screen);
            CHECK(g.shown() == SessionLock::unlocked);  // as the log shows it: locked=0
            CHECK(g.screen() == LockScreen::shown);     // lock_screen=1
        }
        CHECK(g.closings() == c0 + 1);  // closed all the while, never open in between
        // 12 s: the lock event, 11 s late.
        g.event(kWtsSessionLock);
        CHECK(g.check(L"Default", 12000) == GateWhy::lock_event);
        CHECK(g.screen() == LockScreen::unknown);  // the answer before the event
        // Signing in: "Winlogon", "Default", the unlock event; LogonUI.exe
        // still there at the first answer after it.
        CHECK(g.check(L"Winlogon", 40000) == GateWhy::lock_event);
        CHECK(g.check(L"Default", 40500) == GateWhy::lock_event);
        g.event(kWtsSessionUnlock);
        g.answer(SessionLock::unlocked, LockScreen::shown, 40600);
        CHECK(g.check(L"Default", 40600) == GateWhy::lock_screen);
        g.answer(SessionLock::unlocked, LockScreen::absent, 40850);
        CHECK(g.check(L"Default", 40850) == GateWhy::settle);  // "Default" only since 40500
        CHECK(g.check(L"Default", 41500) == GateWhy::open);
    }

    // The lock screen while the gate is open (no event, the query behind):
    // closed at once, the count moves. A list of processes that could not
    // be had keeps it closed too.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const uint64_t c0 = g.closings();
        g.answer(SessionLock::unlocked, LockScreen::shown, 300);
        CHECK(g.check(L"Default", 300) == GateWhy::lock_screen);
        CHECK(g.closings() == c0 + 1);
        g.answer(SessionLock::unlocked, LockScreen::unknown, 600);
        CHECK(g.check(L"Default", 600) == GateWhy::lock_screen_unknown);
        CHECK(g.check(L"Default", 60000) == GateWhy::lock_screen_unknown);
        CHECK(g.screen() == LockScreen::unknown);
        g.answer(SessionLock::unlocked, LockScreen::absent, 60000);
        CHECK(g.check(L"Default", 60000) == GateWhy::open);
        CHECK(g.closings() == c0 + 1);
    }
    // Never asked: the lock screen counts as up.
    {
        LockGate g;
        g.eventsOn();
        CHECK(g.screen() == LockScreen::unknown);
        CHECK(g.check(L"Default", 0) == GateWhy::not_asked);
    }

    // A lock event while the gate is open closes it at once, before the
    // desktop changes and whatever the last answer said; the count moves.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const uint64_t c0 = g.closings();
        g.event(kWtsSessionLock);
        CHECK(g.closings() > c0);
        CHECK(g.check(L"Default", 10) == GateWhy::lock_event);
        // The session is not asked after a lock event (desktop_gate_win.hpp);
        // asked anyway and still behind, it changes nothing.
        g.answer(SessionLock::unlocked, LockScreen::absent, 10);
        CHECK(g.check(L"Default", 2000) == GateWhy::lock_event);
    }

    // The query behind across events other than lock and unlock: an answer
    // from before any event does not count until the session is asked again.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        for (unsigned long e : {1ul, 2ul, 3ul, 4ul, 5ul, 6ul, 9ul, 10ul, 11ul, 99ul}) {
            g.event(e);
            CHECK(g.check(L"Default", 0) == GateWhy::not_asked);
            CHECK(g.shown() == SessionLock::unknown);
            g.answer(SessionLock::unlocked, LockScreen::absent, 0);
            CHECK(g.check(L"Default", 0) == GateWhy::open);
        }
        // An unlock event with no lock before it does not open anything.
        g.answer(SessionLock::locked, LockScreen::absent, 100);
        CHECK(g.check(L"Default", 100) == GateWhy::locked);
        g.event(kWtsSessionUnlock);
        CHECK(g.check(L"Default", 100) == GateWhy::not_asked);
        g.answer(SessionLock::locked, LockScreen::absent, 110);
        CHECK(g.check(L"Default", 110) == GateWhy::locked);
    }

    // The count of closings: one at each open-to-closed change, at each
    // lock event and at eventsOff; never while it stays closed or open.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        CHECK(g.check(L"Default", 10) == GateWhy::open && g.closings() == 0);
        CHECK(g.check(L"Winlogon", 20) == GateWhy::desktop && g.closings() == 1);
        CHECK(g.check(L"Winlogon", 30) == GateWhy::desktop && g.closings() == 1);
        CHECK(g.check(L"Default", 40) == GateWhy::settle && g.closings() == 1);
        CHECK(g.check(L"Default", 1040) == GateWhy::open && g.closings() == 1);
        g.event(kWtsSessionLock);
        CHECK(g.closings() == 2);
        CHECK(g.check(L"Default", 1050) == GateWhy::lock_event && g.closings() == 3);
        CHECK(g.check(L"Default", 1060) == GateWhy::lock_event && g.closings() == 3);
    }
}

// H7b: --keep-display. ES_DISPLAY_REQUIRED is asked once when a session
// holds the stream (on only), given back once when none does or the host
// stops; a takeover keeps it; a hold Windows refused is asked again only
// in the next session.
static void testKeepDisplay() {
    using namespace jlh::display;
    {
        KeepDisplay k(true);  // the default
        CHECK(k.on() && !k.held());
        CHECK(k.update(false) == Request::none);
        CHECK(k.update(true) == Request::hold);
        k.applied(Request::hold, true);
        CHECK(k.held());
        CHECK(k.update(true) == Request::none);  // the same session, or a takeover
        CHECK(k.update(true) == Request::none);
        CHECK(k.update(false) == Request::release);
        k.applied(Request::release, true);
        CHECK(!k.held());
        CHECK(k.update(false) == Request::none);
        CHECK(k.update(true) == Request::hold);  // the next session
        k.applied(Request::hold, true);
        CHECK(k.stop() == Request::release);     // the host stops while one streams
        k.applied(Request::release, true);
        CHECK(!k.held() && k.stop() == Request::none);
    }
    {
        KeepDisplay k(false);  // --keep-display off: never asks
        CHECK(!k.on());
        CHECK(k.update(true) == Request::none);
        CHECK(k.update(false) == Request::none);
        CHECK(k.update(true) == Request::none);
        CHECK(!k.held() && k.stop() == Request::none);
    }
    {
        KeepDisplay k(true);  // Windows refused the hold
        CHECK(k.update(true) == Request::hold);
        k.applied(Request::hold, false);
        CHECK(!k.held());
        CHECK(k.update(true) == Request::none);   // not asked again in this session
        CHECK(k.update(false) == Request::none);  // nothing to give back
        CHECK(k.update(true) == Request::hold);   // asked again in the next
        k.applied(Request::hold, true);
        CHECK(k.held());
        // A release Windows refused still counts as given back: the thread
        // asks nothing more of it.
        CHECK(k.update(false) == Request::release);
        k.applied(Request::release, false);
        CHECK(!k.held() && k.stop() == Request::none);
    }
    CHECK(std::string(requestName(Request::hold)) == "hold");
    CHECK(std::string(requestName(Request::release)) == "release");
    CHECK(std::string(requestName(Request::none)) == "none");
}

#ifdef _WIN32
// The real call on this thread: SetThreadExecutionState answers with the
// thread's state before, so a hold then a release show what each set.
static void testKeepDisplayWindows() {
    using namespace jlh::display;
    SetThreadExecutionState(ES_CONTINUOUS);  // nothing asked on this thread
    CHECK(apply(Request::hold) == ES_CONTINUOUS);
    CHECK(apply(Request::hold) == (ES_CONTINUOUS | ES_DISPLAY_REQUIRED));  // held
    CHECK(apply(Request::release) == (ES_CONTINUOUS | ES_DISPLAY_REQUIRED));
    CHECK(apply(Request::release) == ES_CONTINUOUS);  // given back
    CHECK(apply(Request::none) == 0);
    // The loop's own order on this thread, as videoLoop drives it.
    KeepDisplay k(true);
    Request r = k.update(true);
    k.applied(r, apply(r) != 0);
    CHECK(k.held());
    r = k.update(false);
    CHECK(r == Request::release);
    const EXECUTION_STATE before = apply(r);
    k.applied(r, before != 0);
    CHECK(before == (ES_CONTINUOUS | ES_DISPLAY_REQUIRED) && !k.held());
    CHECK(SetThreadExecutionState(ES_CONTINUOUS) == ES_CONTINUOUS);
}
#endif

// H7b: SecureDesktop's value (secureDesktopModeFrom), and follow mode's input
// (LockGate::followInput). Review of #106 r1, item 2: whichever the input
// desktop is, locked or not, input goes in only once the newest session's
// viewer showed a frame captured on this visit of it (FRAME_SHOWN), never
// on time alone; a viewer that sends no FRAME_SHOWN gets H7a's rule.
static void testServiceFollowMode() {
    using namespace jlh::service;
    bool bad = true;
    CHECK(secureDesktopModeFrom("", false, bad) == SecureDesktopMode::follow && !bad);  // not set
    CHECK(secureDesktopModeFrom("follow", true, bad) == SecureDesktopMode::follow && !bad);
    CHECK(secureDesktopModeFrom("FOLLOW", true, bad) == SecureDesktopMode::follow && !bad);
    CHECK(secureDesktopModeFrom("pause", true, bad) == SecureDesktopMode::pause && !bad);
    CHECK(secureDesktopModeFrom("Pause", true, bad) == SecureDesktopMode::pause && !bad);
    // Set but empty or unreadable, or a value nobody knows: pause.
    CHECK(secureDesktopModeFrom("", true, bad) == SecureDesktopMode::pause && bad);
    CHECK(secureDesktopModeFrom("on", true, bad) == SecureDesktopMode::pause && bad);
    CHECK(secureDesktopModeFrom(" follow", true, bad) == SecureDesktopMode::pause && bad);
    CHECK(std::string(secureDesktopModeName(SecureDesktopMode::follow)) == "follow");
    CHECK(std::string(secureDesktopModeName(SecureDesktopMode::pause)) == "pause");
    CHECK(std::string(followInputName(FollowInput::on)) == "on");
    CHECK(std::string(followInputName(FollowInput::await_frame)) == "await_frame");
    CHECK(std::string(followInputName(FollowInput::user_only)) == "user_only");
    CHECK(std::string(followInputName(FollowInput::settle)) == "settle");
    CHECK(std::string(followInputName(FollowInput::dropped)) == "dropped");

    // The line for input that went to a secure desktop: a line per button
    // press, keys one a second at most, nothing for the user's own desktop
    // or for moves, and never what was pressed (the call is not even told).
    {
        SecureInputLog in;
        CHECK(in.sent(L"Default", 1, SentInput::button, 0).empty());
        CHECK(in.sent(L"default", 1, SentInput::key, 0).empty());
        CHECK(in.sent(L"", 1, SentInput::button, 0).empty());
        CHECK(in.sent(L"Winlogon", 3, SentInput::other, 100).empty());
        CHECK(in.sent(L"Winlogon", 3, SentInput::button, 100) == "desktop.input sent=button desktop=Winlogon visit=3 n=1");
        CHECK(in.sent(L"Winlogon", 3, SentInput::button, 150) == "desktop.input sent=button desktop=Winlogon visit=3 n=2");
        CHECK(in.sent(L"Winlogon", 3, SentInput::key, 200) == "desktop.input sent=key desktop=Winlogon visit=3");
        CHECK(in.sent(L"Winlogon", 3, SentInput::key, 700).empty());
        CHECK(in.sent(L"Winlogon", 3, SentInput::key, 1199).empty());
        CHECK(in.sent(L"Winlogon", 3, SentInput::key, 1200) == "desktop.input sent=key desktop=Winlogon visit=3");
        // A new visit counts from 1 and logs its first key at once.
        CHECK(in.sent(L"Winlogon", 4, SentInput::key, 1300) == "desktop.input sent=key desktop=Winlogon visit=4");
        CHECK(in.sent(L"Winlogon", 4, SentInput::button, 1300) == "desktop.input sent=button desktop=Winlogon visit=4 n=1");
        // A name with odd characters is written printable only.
        CHECK(in.sent(L"Win logoné", 4, SentInput::button, 1400) ==
              "desktop.input sent=button desktop=Win?logon? visit=4 n=2");
    }

    // A UAC prompt, with a viewer that sends FRAME_SHOWN: nothing goes in
    // until it showed a frame of the prompt, however long the name stays;
    // a frame of the desktop before, or one sent before the switch, proves
    // nothing. The gate itself (clipboard and files) stays closed. Review
    // of #106 r2 (item 1): only the id of a frame sent on this visit
    // proves it, said on the connection of the session's latest control
    // login; an id not sent (higher or lower) proves nothing.
    {
        LockGate g;  // no lock watch yet: the gate is closed
        g.login(7, 100);
        g.viewer(7, 100, true);
        CHECK(g.showsFrames());
        CHECK(g.epoch() == 1);
        CHECK(g.followInput(0) == FollowInput::await_frame);  // nothing shown to this session yet
        CHECK(g.check(L"Default", 0) == GateWhy::events_pending);
        CHECK(g.epoch() == 1);            // the same name: the same visit
        CHECK(!g.frameShown(7, 100, 1));  // no frame of this visit was sent yet
        CHECK(!g.frameSent(7, 1, 0));     // captured off the input desktop: of no visit
        CHECK(g.proofFid() == 0);
        CHECK(g.frameSent(7, 2, 1));
        CHECK(g.proofFid() == 2);
        CHECK(!g.frameSent(7, 3, 1));     // kept, not the first
        CHECK(g.proofFid() == 2);         // the first one stays
        CHECK(!g.frameShown(7, 100, 1));  // never kept (of no visit)
        CHECK(!g.frameShown(7, 100, 4));  // not sent (yet): higher than every id sent
        CHECK(!g.frameShown(7, 100, ~uint64_t(0)));
        CHECK(!g.frameShown(7, 100, 0));
        CHECK(!g.frameShown(6, 100, 2));  // another session
        CHECK(!g.frameShown(7, 101, 2));  // another connection of this session
        CHECK(g.followInput(0) == FollowInput::await_frame);
        CHECK(g.frameShown(7, 100, 3));   // a frame sent on this visit, not only the first
        CHECK(!g.frameShown(7, 100, 2));  // proven already
        CHECK(g.followInput(0) == FollowInput::on);
        CHECK(!g.frameSent(7, 4, 1));     // proven: nothing more is kept
        // The prompt comes up: a new visit, refused at once and for as long
        // as no frame of it is shown (no wait lets input through).
        CHECK(g.check(L"Winlogon", 100) == GateWhy::events_pending);
        CHECK(g.epoch() == 2);
        CHECK(g.proofFid() == 0);
        CHECK(g.followInput(100) == FollowInput::await_frame);
        CHECK(g.followInput(60000) == FollowInput::await_frame);
        CHECK(!g.frameShown(7, 100, 3));  // a frame of Default, sent before the switch
        CHECK(!g.frameSent(7, 5, 1));     // still Default's visit: proves nothing
        CHECK(g.proofFid() == 0);
        CHECK(!g.frameShown(7, 100, 5));  // sent, but a picture of the visit before
        CHECK(g.frameSent(7, 6, 2));
        CHECK(!g.frameShown(7, 100, 7));  // a later id, not sent: proves nothing (r1 took it)
        CHECK(!g.frameShown(7, 100, 5));
        CHECK(g.followInput(200) == FollowInput::await_frame);
        CHECK(g.frameShown(7, 100, 6));   // exactly the frame sent
        CHECK(g.followInput(200) == FollowInput::on);
        CHECK(g.check(L"Winlogon", 300) == GateWhy::events_pending);
        CHECK(g.followInput(300) == FollowInput::on);  // the same visit
        CHECK(g.check(L"", 400) == GateWhy::events_pending);  // could not be named
        CHECK(g.followInput(400) == FollowInput::dropped);
        // The prompt answered: Default again, another visit.
        CHECK(g.check(L"Default", 500) == GateWhy::events_pending);
        CHECK(g.epoch() == 4);
        CHECK(g.followInput(500) == FollowInput::await_frame);
        CHECK(!g.frameShown(7, 100, 6));  // a frame of the prompt
        g.frameSent(7, 7, 4);
        CHECK(g.frameShown(7, 100, 7));
        CHECK(g.followInput(500) == FollowInput::on);
    }

    // A prompt that came and went between two frames: Default's frames from
    // before it do not prove the visit after it.
    {
        LockGate g;
        g.login(1, 10);
        g.viewer(1, 10, true);
        g.frameSent(1, 10, 1);
        CHECK(g.frameShown(1, 10, 10));
        CHECK(g.check(L"Winlogon", 0) == GateWhy::events_pending);
        CHECK(g.check(L"Default", 50) == GateWhy::events_pending);
        CHECK(g.epoch() == 3);
        g.frameSent(1, 11, 1);
        CHECK(!g.frameShown(1, 10, 11));
        CHECK(g.followInput(50) == FollowInput::await_frame);
        g.frameSent(1, 12, 3);
        CHECK(g.frameShown(1, 10, 12));
        CHECK(g.followInput(50) == FollowInput::on);
    }

    // Review of #106 r2 (item 1): a frame sent on a visit that has ended
    // proves no later one, even one the viewer really showed; nor does an
    // id of the new visit before that frame was sent.
    {
        LockGate g;
        g.login(1, 10);
        g.viewer(1, 10, true);
        CHECK(g.frameSent(1, 20, 1));
        CHECK(g.check(L"Winlogon", 0) == GateWhy::events_pending);  // before frame 20 was shown
        CHECK(!g.frameShown(1, 10, 20));  // sent on visit 1
        CHECK(g.frameSent(1, 21, 2));
        CHECK(!g.frameShown(1, 10, 22));  // not sent
        CHECK(g.check(L"Default", 50) == GateWhy::events_pending);
        CHECK(g.epoch() == 3);
        CHECK(!g.frameShown(1, 10, 21));  // sent on visit 2
        CHECK(!g.frameShown(1, 10, 20));
        CHECK(g.followInput(50) == FollowInput::await_frame);
        CHECK(g.frameSent(1, 22, 3));
        CHECK(g.frameShown(1, 10, 22));
        CHECK(g.followInput(50) == FollowInput::on);
    }

    // The ids kept are the newest LockGate::kSentKept sent on the visit;
    // an older one is no longer known and proves nothing.
    {
        LockGate g;
        g.login(1, 10);
        g.viewer(1, 10, true);
        for (uint64_t fid = 1; fid <= LockGate::kSentKept + 10; ++fid) g.frameSent(1, fid, 1);
        CHECK(g.proofFid() == 1);
        CHECK(!g.frameShown(1, 10, 10));  // pushed out by newer ones
        CHECK(g.followInput(0) == FollowInput::await_frame);
        CHECK(g.frameShown(1, 10, 11));   // the oldest still kept
        CHECK(g.followInput(0) == FollowInput::on);
    }

    // Sessions: a takeover starts with nothing shown, the old viewer's
    // FRAME_SHOWN and frames sent to the old session prove nothing, and a
    // late note for the old session changes nothing. Review of #106 r2
    // (item 1): a reconnect of the same session proves the visit again
    // with a frame sent since that login, said on the new connection; the
    // connection it replaced is not heard any more.
    {
        LockGate g;
        g.login(1, 100);
        g.viewer(1, 100, true);
        g.frameSent(1, 1, 1);
        CHECK(g.frameShown(1, 100, 1));
        CHECK(g.followInput(0) == FollowInput::on);
        g.login(2, 200);  // a takeover
        g.viewer(2, 200, true);
        CHECK(g.followInput(0) == FollowInput::await_frame);
        CHECK(!g.frameShown(1, 100, 1));  // the old viewer
        CHECK(!g.frameShown(2, 200, 1));  // a frame sent to the old session
        g.frameSent(1, 2, 1);             // to the old session still
        CHECK(!g.frameShown(2, 200, 2));
        g.frameSent(2, 3, 1);
        CHECK(g.proofFid() == 3);
        CHECK(!g.frameShown(2, 100, 3));  // said on the old session's connection
        CHECK(g.frameShown(2, 200, 3));
        CHECK(g.followInput(0) == FollowInput::on);
        g.viewer(1, 100, false);  // late, for the old session: ignored
        CHECK(g.showsFrames());
        CHECK(g.followInput(0) == FollowInput::on);
        g.viewer(2, 200, true);   // the same VIDEO_CONFIG again
        CHECK(g.followInput(0) == FollowInput::on);
        g.login(2, 201);          // the same viewer reconnecting: proves the visit again
        CHECK(g.showsFrames());
        CHECK(g.followInput(0) == FollowInput::await_frame);
        g.viewer(2, 200, false);  // late, on the connection it replaced: ignored
        CHECK(g.showsFrames());
        g.viewer(2, 201, true);   // its VIDEO_CONFIG on the new connection
        CHECK(!g.frameShown(2, 201, 3));  // sent (and shown) before this login
        g.frameSent(2, 4, 1);
        CHECK(!g.frameShown(2, 200, 4));  // said on the connection it replaced
        CHECK(g.frameShown(2, 201, 4));   // sent since the login, said on it
        CHECK(g.followInput(0) == FollowInput::on);
        g.login(1, 300);          // late, for the old session: ignored
        CHECK(g.followInput(0) == FollowInput::on);
        CHECK(!g.frameShown(1, 300, 4));
        g.login(3, 400);          // a takeover: no FRAME_SHOWN until its VIDEO_CONFIG, so H7a's rule
        CHECK(!g.showsFrames());
        CHECK(g.followInput(0) == FollowInput::user_only);  // no lock watch yet: the gate is closed
        CHECK(!g.frameShown(3, 400, 4));
        g.viewer(3, 400, true);
        CHECK(g.followInput(0) == FollowInput::await_frame);
        CHECK(!g.frameShown(3, 400, 4));  // sent to session 2
        g.frameSent(3, 5, 1);
        CHECK(g.frameShown(3, 400, 5));
        CHECK(g.followInput(0) == FollowInput::on);
    }

    // Win+L on Windows 11, with a viewer that sends FRAME_SHOWN: Winlogon,
    // then the lock screen on Default. Its password box takes keys once a
    // frame of it was shown; the gate stays closed until the unlock.
    // Review of #106 r2 (item 2): the lock event is a new visit by itself,
    // and so is the unlock, though the desktop is "Default" before and
    // after it: no key goes to the desktop after the unlock until a frame
    // captured after it was shown.
    {
        LockGate g;
        g.login(3, 30);
        g.viewer(3, 30, true);
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
        CHECK(g.check(L"Default", 0) == GateWhy::open);
        const uint64_t first = g.epoch();
        g.frameSent(3, 1, g.epoch());
        CHECK(g.frameShown(3, 30, 1));
        CHECK(g.followInput(0) == FollowInput::on);
        g.event(kWtsSessionLock);
        CHECK(g.epoch() == first + 1);
        CHECK(g.followInput(0) == FollowInput::await_frame);
        CHECK(g.check(L"Winlogon", 10) == GateWhy::lock_event);
        CHECK(g.followInput(10) == FollowInput::await_frame);
        g.frameSent(3, 2, g.epoch());
        CHECK(g.check(L"Default", 600) == GateWhy::lock_event);
        CHECK(!g.frameShown(3, 30, 2));  // the Winlogon frame, after the lock screen came
        CHECK(g.followInput(600) == FollowInput::await_frame);
        g.frameSent(3, 3, g.epoch());
        CHECK(g.frameShown(3, 30, 3));
        CHECK(g.followInput(600) == FollowInput::on);
        CHECK(g.check(L"Default", 1600) == GateWhy::lock_event);
        CHECK(g.followInput(1600) == FollowInput::on);
        const uint64_t lockScreen = g.epoch();
        g.event(kWtsSessionUnlock);
        CHECK(g.epoch() == lockScreen + 1);
        CHECK(g.followInput(1600) == FollowInput::await_frame);
        g.answer(SessionLock::unlocked, LockScreen::absent, 2000);
        CHECK(g.epoch() == lockScreen + 1);  // the answer agrees with the event: no new visit
        CHECK(g.check(L"Default", 2000) == GateWhy::open);
        CHECK(g.followInput(2000) == FollowInput::await_frame);  // open, but nothing shown yet
        CHECK(!g.frameShown(3, 30, 3));             // the lock screen's frame
        CHECK(!g.frameSent(3, 4, lockScreen));      // grabbed before the unlock
        CHECK(!g.frameShown(3, 30, 4));
        g.frameSent(3, 5, g.epoch());
        CHECK(g.frameShown(3, 30, 5));
        CHECK(g.followInput(2000) == FollowInput::on);
    }

    // Review of #106 r2 (item 2): a lock and an unlock that never change
    // the input desktop's name (the lock screen on "Default" from the
    // start): each is a new visit all the same, and input waits for a
    // frame of it each time.
    {
        LockGate g;
        g.login(1, 10);
        g.viewer(1, 10, true);
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
        CHECK(g.check(L"Default", 0) == GateWhy::open);
        const uint64_t v = g.epoch();
        g.frameSent(1, 1, v);
        CHECK(g.frameShown(1, 10, 1));
        CHECK(g.followInput(0) == FollowInput::on);
        g.event(kWtsSessionLock);
        CHECK(g.epoch() == v + 1);
        CHECK(g.check(L"Default", 10) == GateWhy::lock_event);
        CHECK(g.epoch() == v + 1);        // the same name: no visit more
        CHECK(g.followInput(10) == FollowInput::await_frame);
        CHECK(!g.frameShown(1, 10, 1));   // the desktop before the lock
        CHECK(!g.frameSent(1, 2, v));     // grabbed before the lock
        CHECK(!g.frameShown(1, 10, 2));
        CHECK(g.frameSent(1, 3, v + 1));
        CHECK(g.frameShown(1, 10, 3));    // the lock screen shown: its password box may take keys
        CHECK(g.followInput(10) == FollowInput::on);
        g.event(kWtsSessionUnlock);
        CHECK(g.epoch() == v + 2);
        CHECK(g.followInput(10) == FollowInput::await_frame);
        g.answer(SessionLock::unlocked, LockScreen::absent, 20);
        CHECK(g.check(L"Default", 20) == GateWhy::open);
        CHECK(g.epoch() == v + 2);
        CHECK(g.followInput(20) == FollowInput::await_frame);
        CHECK(!g.frameShown(1, 10, 3));   // the lock screen's
        g.frameSent(1, 4, v + 2);
        CHECK(g.frameShown(1, 10, 4));
        CHECK(g.followInput(20) == FollowInput::on);
    }

    // Review of #106 r2 (item 2): a lock or an unlock the session's answers
    // show before (or without) its event is a new visit too, once; the
    // first answer, and answers that cannot tell, start none. A lock event
    // is a new visit whatever an answer said before it.
    {
        LockGate g;
        g.eventsOn();
        const uint64_t v = g.epoch();
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
        CHECK(g.epoch() == v);            // the first answer: nothing to move from
        g.answer(SessionLock::unlocked, LockScreen::absent, 300);
        CHECK(g.epoch() == v);
        g.answer(SessionLock::unknown, LockScreen::unknown, 600);
        CHECK(g.epoch() == v);            // cannot tell
        g.answer(SessionLock::locked, LockScreen::absent, 900);
        CHECK(g.epoch() == v + 1);        // locked, its event not here yet
        g.answer(SessionLock::unlocked, LockScreen::shown, 1200);
        CHECK(g.epoch() == v + 1);        // the lock screen still up: still locked
        g.event(kWtsSessionLock);         // the event, late
        CHECK(g.epoch() == v + 2);
        g.answer(SessionLock::locked, LockScreen::shown, 1500);
        CHECK(g.epoch() == v + 2);        // agrees
        g.event(kWtsSessionUnlock);
        CHECK(g.epoch() == v + 3);
        g.answer(SessionLock::unlocked, LockScreen::absent, 1800);
        CHECK(g.epoch() == v + 3);        // agrees
        g.answer(SessionLock::unlocked, LockScreen::shown, 2100);
        CHECK(g.epoch() == v + 4);        // the lock screen again, no event (yet)
        g.answer(SessionLock::unlocked, LockScreen::absent, 2400);
        CHECK(g.epoch() == v + 5);        // and gone
    }

    // The same with a viewer that sends no FRAME_SHOWN: H7a's rule, input
    // only while the gate is open; none to Winlogon or the lock screen,
    // and held while the user's desktop settles after the unlock.
    {
        LockGate g;
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
        CHECK(!g.showsFrames());
        CHECK(g.check(L"Default", 0) == GateWhy::open);
        CHECK(g.followInput(0) == FollowInput::on);
        g.event(kWtsSessionLock);
        CHECK(g.check(L"Winlogon", 10) == GateWhy::lock_event);
        CHECK(g.followInput(10) == FollowInput::user_only);
        g.frameSent(0, 1, g.epoch());
        CHECK(!g.frameShown(0, 0, 1));  // it proves nothing
        CHECK(g.check(L"Default", 600) == GateWhy::lock_event);  // the lock screen on Default
        CHECK(g.followInput(600) == FollowInput::user_only);
        CHECK(g.followInput(60000) == FollowInput::user_only);
        g.event(kWtsSessionUnlock);
        g.answer(SessionLock::unlocked, LockScreen::absent, 1000);
        CHECK(g.check(L"Default", 1000) == GateWhy::settle);
        CHECK(g.followInput(1000) == FollowInput::settle);
        CHECK(g.check(L"Default", 1600) == GateWhy::open);
        CHECK(g.followInput(1600) == FollowInput::on);
    }
}

// H7b r1 (review item 4): the stretch a clipboard or file step holds from
// its gate check to its write or send. It stays while the gate stays open on
// the same visit, and moves on a desktop switch (also one that comes back to
// the same name), a lock or unlock (at once, before any check) and any
// closing.
static void testServiceStretch() {
    using namespace jlh::service;
    auto opened = [](LockGate& g, uint64_t now) {
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, now);
        return g.check(L"Default", now);
    };
    // Open the whole time, asked again in between: the same stretch.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const LockGate::Stretch held = g.stretch();
        CHECK(g.check(L"Default", 500) == GateWhy::open);
        g.answer(SessionLock::unlocked, LockScreen::absent, 600);
        CHECK(g.check(L"Default", 700) == GateWhy::open);
        CHECK(g.stretch() == held);
    }
    // A UAC prompt and back: open again on "Default", but not the stretch
    // that was held before the prompt.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const LockGate::Stretch held = g.stretch();
        CHECK(g.check(L"Winlogon", 100) == GateWhy::desktop);
        CHECK(g.stretch() != held);
        CHECK(g.check(L"Default", 200) == GateWhy::settle);
        CHECK(g.check(L"Default", 1200) == GateWhy::open);
        CHECK(g.stretch() != held);
        CHECK(g.stretch().epoch == held.epoch + 2);
        const LockGate::Stretch again = g.stretch();
        CHECK(g.check(L"Default", 1300) == GateWhy::open);
        CHECK(g.stretch() == again);
    }
    // Win+L: the lock event moves it before any check sees the desktop (a
    // new visit since review of #106 r2, item 2); an unlock and an unlocked
    // answer open the gate on a new stretch.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const LockGate::Stretch held = g.stretch();
        g.event(kWtsSessionLock);
        CHECK(g.stretch() != held);
        CHECK(g.stretch().epoch == held.epoch + 1);
        CHECK(g.check(L"Default", 100) == GateWhy::lock_event);
        g.event(kWtsSessionUnlock);
        g.answer(SessionLock::unlocked, LockScreen::absent, 200);
        CHECK(g.check(L"Default", 200) == GateWhy::open);
        CHECK(g.stretch() != held);
    }
    // The session says locked for a moment, same desktop: the closing moves
    // it, and (review of #106 r2, item 2) the answers start a new visit at
    // the lock and another at the unlock.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const LockGate::Stretch held = g.stretch();
        g.answer(SessionLock::locked, LockScreen::absent, 10);
        CHECK(g.check(L"Default", 10) == GateWhy::locked);
        g.answer(SessionLock::unlocked, LockScreen::absent, 20);
        CHECK(g.check(L"Default", 20) == GateWhy::open);
        CHECK(g.stretch().epoch == held.epoch + 2);
        CHECK(g.stretch() != held);
    }
    // The lock watch ends: closed, and the stretch moves.
    {
        LockGate g;
        CHECK(opened(g, 0) == GateWhy::open);
        const LockGate::Stretch held = g.stretch();
        g.eventsOff();
        CHECK(g.stretch() != held);
        CHECK(g.check(L"Default", 100) == GateWhy::events_off);
    }
}

// Review of #102 r2: a frame goes out only while the gate is open and has
// not closed since its grab began, and DDA's staging copy is never handed
// out again once the gate closed after it was made. Driven as the capture
// thread and capture.cpp drive them, with a LockGate in place of the
// agent's.
static void testGateHandOut() {
    using namespace jlh::service;
    using jlh::gateHandOut;
    using jlh::stagedCopyUsable;
    CHECK(gateHandOut(true, 3, 3));
    CHECK(!gateHandOut(false, 3, 3));
    CHECK(!gateHandOut(true, 3, 4));
    CHECK(!stagedCopyUsable(false, 3, true, 3));
    CHECK(stagedCopyUsable(true, 3, true, 3));
    CHECK(!stagedCopyUsable(true, 3, false, 3));
    CHECK(!stagedCopyUsable(true, 3, true, 5));

    LockGate g;
    g.eventsOn();
    g.answer(SessionLock::unlocked, LockScreen::absent, 0);
    CHECK(g.check(L"Default", 0) == GateWhy::open);
    // The gate asked first, then its count read (as open(closings) does).
    auto openNow = [&](uint64_t now) { return g.check(L"Default", now) == GateWhy::open; };

    // A grab begun while open and handed out while open: goes out; its
    // staging copy may go out again (a new session on a still desktop).
    const uint64_t atCopy = g.closings();
    bool o = openNow(10);
    CHECK(gateHandOut(o, atCopy, g.closings()));
    o = openNow(20);
    CHECK(stagedCopyUsable(true, atCopy, o, g.closings()));

    // A grab begun, then a lock and an unlock before it is handed out
    // (the gate open again by then): dropped.
    const uint64_t atGrab = g.closings();
    g.event(kWtsSessionLock);
    o = openNow(30);
    CHECK(!o);
    CHECK(!gateHandOut(o, atGrab, g.closings()));
    // While locked: no repeat of the copy for a new session.
    o = openNow(40);
    CHECK(!stagedCopyUsable(true, atCopy, o, g.closings()));
    g.event(kWtsSessionUnlock);
    g.answer(SessionLock::unlocked, LockScreen::absent, 5000);
    o = openNow(5000);
    CHECK(o);
    CHECK(!gateHandOut(o, atGrab, g.closings()));
    // The copy made before the lock: not usable after the unlock either.
    CHECK(!stagedCopyUsable(true, atCopy, o, g.closings()));
    // A grab begun after the unlock goes out.
    const uint64_t after = g.closings();
    o = openNow(5010);
    CHECK(gateHandOut(o, after, g.closings()));
    o = openNow(5020);
    CHECK(stagedCopyUsable(true, after, o, g.closings()));

    // A UAC prompt that comes and goes during one grab: dropped too.
    const uint64_t atGrab2 = g.closings();
    CHECK(g.check(L"Winlogon", 6000) == GateWhy::desktop);
    CHECK(g.check(L"Default", 6100) == GateWhy::settle);
    o = openNow(7100);
    CHECK(o);
    CHECK(!gateHandOut(o, atGrab2, g.closings()));
    CHECK(!stagedCopyUsable(true, after, o, g.closings()));
}

// H7b r4 (review of #106 r4, item 2): right before the socket write, under
// the gate's lock, the input desktop is named again and the gate told of
// it (sendOnVisitUnder): a UAC prompt that came up during the pacing wait
// holds the packet back and moves the visit, as does a name that cannot be
// read; the same desktop and visit send.
static void testSendOnVisitUnder() {
    using namespace jlh::service;
    using jlh::sendOnVisitUnder;
    struct SeenLock {  // a mutex that says whether it is held
        std::mutex m;
        bool held = false;
        void lock() {
            m.lock();
            held = true;
        }
        void unlock() {
            held = false;
            m.unlock();
        }
    } m;
    LockGate g;
    {
        std::lock_guard<SeenLock> l(m);
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
        g.check(L"Default", 0);
    }
    const uint64_t visit = g.epoch();
    CHECK(visit != 0);
    std::wstring input = L"Default";  // what OpenInputDesktop names now
    int sent = 0, namedUnderLock = 0, sentUnderLock = 0;
    const auto nameNow = [&] {
        if (m.held) ++namedUnderLock;
        return input;
    };
    const auto hear = [&](const std::wstring& name) { g.check(name, 10); };
    const auto epoch = [&] { return g.epoch(); };
    const auto send = [&] {
        ++sent;
        if (m.held) ++sentUnderLock;
    };
    // Same desktop, same visit: it goes, named and sent under the lock.
    CHECK(sendOnVisitUnder(m, visit, nameNow, hear, epoch, send));
    CHECK(sent == 1 && sentUnderLock == 1 && namedUnderLock == 1 && g.epoch() == visit);
    // Visit 0 (a picture of no visit): never.
    CHECK(!sendOnVisitUnder(m, 0, nameNow, hear, epoch, send) && sent == 1);
    // The UAC prompt came up during pacing, no event and no frame check
    // since: held back, and the gate's visit moved at this very check.
    input = L"Winlogon";
    CHECK(!sendOnVisitUnder(m, visit, nameNow, hear, epoch, send));
    CHECK(sent == 1 && g.epoch() != visit && g.desktop() == L"Winlogon");
    // A repair of the old visit after that: still held back.
    CHECK(!sendOnVisitUnder(m, visit, nameNow, hear, epoch, send) && sent == 1);
    // A packet of the prompt's visit goes.
    const uint64_t prompt = g.epoch();
    CHECK(sendOnVisitUnder(m, prompt, nameNow, hear, epoch, send) && sent == 2);
    // The input desktop cannot be named: held back.
    input.clear();
    CHECK(!sendOnVisitUnder(m, prompt, nameNow, hear, epoch, send) && sent == 2);
    CHECK(!sendOnVisitUnder(m, g.epoch(), nameNow, hear, epoch, send) && sent == 2);
    CHECK(sentUnderLock == sent && namedUnderLock == 7);
}

// Review of #102 r3: the check, the publish into the slot and the count of
// a frame are one step under the gate's lock (handOutUnder): a lock event
// (recorded under that lock) comes before the check, and the frame is not
// published, or after the publish and the count, never between them.
static void testGateHandOutUnder() {
    using namespace jlh::service;
    using jlh::handOutUnder;

    // putCurrent: true when the item went in (a replaced one included),
    // false only when stale.
    {
        jlh::LatestSlot<int> slot;
        int a = 1, b = 2, c = 3;
        CHECK(slot.putCurrent(a, slot.epoch()));
        CHECK(slot.putCurrent(b, slot.epoch()));  // replaces a: still in
        const uint64_t old = slot.epoch();
        slot.advanceEpoch();
        CHECK(!slot.putCurrent(c, old));
        CHECK(c == 3 && slot.stale() == 2 && slot.puts() == 3);
        int got = 0;
        CHECK(!slot.take(got, std::chrono::steady_clock::now()));  // the epoch dropped b
    }

    std::mutex m;  // the gate's lock (desktop_gate_win.hpp, State::m)
    LockGate g;
    jlh::LatestSlot<int> slot;
    uint64_t counted = 0;  // capture_total
    auto ask = [&](uint64_t& closingsNow) {
        const bool o = g.check(L"Default", 0) == GateWhy::open;
        closingsNow = g.closings();
        return o;
    };
    auto count = [&] { ++counted; };
    {
        std::lock_guard<std::mutex> l(m);
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
    }
    uint64_t epoch = slot.epoch();
    int item = 1;

    // Open: published, then counted.
    const uint64_t at1 = g.closings();
    CHECK(handOutUnder(m, at1, ask, [&] { return slot.putCurrent(item, epoch); }, count));
    CHECK(counted == 1 && slot.puts() == 1);

    // The lock event comes while the frame is being published: it waits
    // for the hand-out, and then finds the frame published and counted.
    item = 2;
    const uint64_t at2 = g.closings();
    std::future<std::pair<uint64_t, uint64_t>> lockSeen;
    bool lockWaited = false;
    CHECK(handOutUnder(
        m, at2, ask,
        [&] {
            lockSeen = std::async(std::launch::async, [&] {
                std::lock_guard<std::mutex> l(m);  // as onSessionEvent()
                g.event(kWtsSessionLock);
                return std::make_pair(slot.puts(), counted);
            });
            lockWaited = lockSeen.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;
            return slot.putCurrent(item, epoch);
        },
        count));
    CHECK(lockWaited);
    const auto seen = lockSeen.get();
    CHECK(seen.first == 2 && seen.second == 2);

    // After the lock event: neither a grab begun before it nor one begun
    // after it is published or counted.
    bool published = false;
    auto publishSeen = [&] {
        published = true;
        return slot.putCurrent(item, epoch);
    };
    CHECK(!handOutUnder(m, at2, ask, publishSeen, count));
    CHECK(!handOutUnder(m, g.closings(), ask, publishSeen, count));
    CHECK(!published && counted == 2 && slot.puts() == 2);

    // Open again, but the grab is stale (a new viewer session): not in the
    // slot, so not counted.
    {
        std::lock_guard<std::mutex> l(m);
        g.event(kWtsSessionUnlock);
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
    }
    const uint64_t at3 = g.closings();
    slot.advanceEpoch();
    CHECK(!handOutUnder(m, at3, ask, [&] { return slot.putCurrent(item, epoch); }, count));
    CHECK(counted == 2 && slot.stale() >= 1);
    epoch = slot.epoch();
    CHECK(handOutUnder(m, at3, ask, [&] { return slot.putCurrent(item, epoch); }, count));
    CHECK(counted == 3);
}

// Review of #102 r4: input's gate check and its SendInput under one lock
// (frame_slot.hpp, injectUnder; desktop_gate_win.hpp, inject). `send`
// stands in for SendInput: it counts the events that went in. Review of
// #104 r15: the gate's record (GateRecord) counts each refusal and each
// send in the same step, and `ask` writes a desktop.gate line on each
// change as openLocked() does, so its gate_sent counts every send before
// it and a refusal by the call that closed the gate counts after it.
static void testGateInjectUnder() {
    using namespace jlh::service;
    using jlh::injectUnder;

    CHECK(jlh::gateRecordText(jlh::GateRecord{}) == " gate_seq=0 gate_sent=0 gate_refused=0");

    std::mutex m;  // the gate's lock (desktop_gate_win.hpp, State::m)
    LockGate g;
    jlh::GateRecord rec;  // State::record
    std::vector<std::string> lines;  // the desktop.gate lines ask() wrote
    bool loggedOpen = true;  // openLocked() starts from the gate open
    int sent = 0;
    bool called = false;
    auto ask = [&] {
        const bool ok = g.check(L"Default", 0) == GateWhy::open;
        if (ok != loggedOpen) {
            loggedOpen = ok;
            rec.line();
            lines.push_back(std::string(ok ? "input=on" : "input=dropped") + jlh::gateRecordText(rec));
        }
        return ok;
    };
    auto send = [&] {
        called = true;
        ++sent;
        return true;
    };

    // Closed (no lock watch yet): nothing is sent. The line comes first,
    // then the refusal.
    CHECK(!injectUnder(m, rec, ask, send));
    CHECK(!called && sent == 0);
    CHECK(lines.size() == 1 && lines.back() == "input=dropped gate_seq=1 gate_sent=0 gate_refused=0");
    CHECK(rec.seq == 2 && rec.sent == 0 && rec.refused == 1);

    {
        std::lock_guard<std::mutex> l(m);
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
    }

    // Open: sent, counted after the line that opened the gate.
    CHECK(injectUnder(m, rec, ask, send));
    CHECK(called && sent == 1);
    CHECK(lines.size() == 2 && lines.back() == "input=on gate_seq=3 gate_sent=0 gate_refused=1");
    CHECK(rec.seq == 4 && rec.sent == 1 && rec.refused == 1);

    // Open, but Windows takes nothing: false, and send() was called (the
    // agent then reports SendInput's own error, not a closed gate). The
    // gate let it through, so it counts as sent.
    called = false;
    CHECK(!injectUnder(m, rec, ask, [&] {
        called = true;
        return false;
    }));
    CHECK(called && sent == 1);
    CHECK(rec.seq == 5 && rec.sent == 2 && rec.refused == 1);

    // The lock event comes while the events are going in: it waits for
    // send() to return, and then finds them sent.
    std::future<int> lockSeen;
    bool lockWaited = false;
    CHECK(injectUnder(m, rec, ask, [&] {
        lockSeen = std::async(std::launch::async, [&] {
            std::lock_guard<std::mutex> l(m);  // as onSessionEvent()
            g.event(kWtsSessionLock);
            return sent;
        });
        lockWaited = lockSeen.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;
        ++sent;
        return true;
    }));
    CHECK(lockWaited);
    CHECK(lockSeen.get() == 2);
    CHECK(rec.seq == 6 && rec.sent == 3 && rec.refused == 1);

    // After the lock event nothing is sent, however often it is asked. The
    // line that closed the gate counts the three sends before it; both
    // refusals count after it.
    called = false;
    CHECK(!injectUnder(m, rec, ask, send));
    CHECK(!injectUnder(m, rec, ask, send));
    CHECK(!called && sent == 2);
    CHECK(lines.size() == 3 && lines.back() == "input=dropped gate_seq=7 gate_sent=3 gate_refused=1");
    CHECK(rec.seq == 9 && rec.sent == 3 && rec.refused == 3);

    // Unlocked again and asked after the unlock: sent again.
    {
        std::lock_guard<std::mutex> l(m);
        g.event(kWtsSessionUnlock);
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
    }
    CHECK(injectUnder(m, rec, ask, send));
    CHECK(called && sent == 3);
    CHECK(lines.size() == 4 && lines.back() == "input=on gate_seq=10 gate_sent=3 gate_refused=3");
    CHECK(rec.seq == 11 && rec.sent == 4 && rec.refused == 3);
}

// Review of #104 r15: two input threads and the lock events racing. The
// order the record gives is the order things happened under the gate's
// lock: no send falls between a line that closed the gate and the line
// that opened it again, each such line's gate_sent is the sends before it,
// and every step moved gate_seq by one.
static void testGateRecordOrder() {
    using namespace jlh::service;
    using jlh::injectUnder;

    struct Line {
        bool open;
        jlh::GateRecord r;
    };
    std::mutex m;
    LockGate g;
    jlh::GateRecord rec;
    std::vector<Line> lines;
    std::vector<uint64_t> sendSeqs;  // gate_seq as each send() ran (under m)
    bool loggedOpen = true;
    auto ask = [&] {
        const bool ok = g.check(L"Default", 0) == GateWhy::open;
        if (ok != loggedOpen) {
            loggedOpen = ok;
            rec.line();
            lines.push_back({ok, rec});
        }
        return ok;
    };
    {
        std::lock_guard<std::mutex> l(m);
        g.eventsOn();
        g.answer(SessionLock::unlocked, LockScreen::absent, 0);
    }
    std::atomic<bool> stop{false};
    auto input = [&] {
        while (!stop.load()) {
            injectUnder(m, rec, ask, [&] {
                sendSeqs.push_back(rec.seq);
                return true;
            });
        }
    };
    // Waits, the input threads running, until `count` moved past `from`.
    auto until = [&](uint64_t jlh::GateRecord::*count, uint64_t from) {
        for (;;) {
            {
                std::lock_guard<std::mutex> l(m);
                if (rec.*count > from) return;
            }
            std::this_thread::yield();
        }
    };
    std::thread a(input), b(input);
    for (int i = 0; i < 200; ++i) {
        uint64_t from = 0;
        {
            std::lock_guard<std::mutex> l(m);
            g.event(kWtsSessionLock);
            from = rec.refused;
        }
        until(&jlh::GateRecord::refused, from);  // input asked while closed
        {
            std::lock_guard<std::mutex> l(m);
            g.event(kWtsSessionUnlock);
            g.answer(SessionLock::unlocked, LockScreen::absent, 0);
            from = rec.sent;
        }
        until(&jlh::GateRecord::sent, from);  // and again once open
    }
    stop.store(true);
    a.join();
    b.join();

    CHECK(rec.seq == rec.sent + rec.refused + lines.size());
    CHECK(rec.sent == sendSeqs.size());
    size_t closes = 0;
    bool orderOk = true;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].open) continue;
        ++closes;
        const uint64_t c = lines[i].r.seq;
        const uint64_t o = i + 1 < lines.size() ? lines[i + 1].r.seq : UINT64_MAX;
        uint64_t before = 0;
        for (uint64_t q : sendSeqs) {
            if (q < c) ++before;
            if (q > c && q < o) orderOk = false;
        }
        if (before != lines[i].r.sent) orderOk = false;
        if (i + 1 < lines.size() && !lines[i + 1].open) orderOk = false;
    }
    CHECK(orderOk);
    CHECK(closes == 200 && lines.size() == 400);
}

static void testServiceQuoteArg() {
    using jlh::service::quoteArg;
    CHECK(quoteArg(std::string("abc")) == "abc");
    CHECK(quoteArg(std::string("C:\\a\\b.exe")) == "C:\\a\\b.exe");
    CHECK(quoteArg(std::string("")) == "\"\"");
    CHECK(quoteArg(std::string("a b")) == "\"a b\"");
    CHECK(quoteArg(std::string("a\tb")) == "\"a\tb\"");
    CHECK(quoteArg(std::string("a\"b")) == "\"a\\\"b\"");
    CHECK(quoteArg(std::string("a\\\"b")) == "\"a\\\\\\\"b\"");
    CHECK(quoteArg(std::string("a\\b c")) == "\"a\\b c\"");
    CHECK(quoteArg(std::string("C:\\Program Files\\x\\")) == "\"C:\\Program Files\\x\\\\\"");
    CHECK(quoteArg(std::wstring(L"C:\\Program Files\\x.exe")) == L"\"C:\\Program Files\\x.exe\"");
#ifdef _WIN32
    // What CommandLineToArgvW (and so the C runtime) reads back.
    const std::wstring tricky[] = {L"",           L"a",        L"a b",        L"a\"b",          L"a\\\"b",
                                   L"a\\\\\"b",   L"a\\b c",   L"trail\\",    L"trail sp\\",    L"x\\\\",
                                   L"\"",         L"\\\"",     L"C:\\Program Files\\JerisLinkHostDev\\host.log"};
    for (const auto& t : tricky) {
        const std::wstring line = L"x.exe " + quoteArg(t) + L" next";
        int n = 0;
        LPWSTR* av = CommandLineToArgvW(line.c_str(), &n);
        CHECK(av && n == 3 && t == av[1] && std::wstring(L"next") == av[2]);
        if (av) LocalFree(av);
    }
#endif
}

static jlh::service::ObjectSecurity svcSec(const std::string& owner, std::vector<jlh::service::Ace> aces) {
    jlh::service::ObjectSecurity s;
    s.owner = owner;
    s.daclPresent = true;
    s.aces = std::move(aces);
    return s;
}

static jlh::service::Ace svcAce(const std::string& sid, uint32_t mask, bool allow = true, bool inheritOnly = false,
                                bool inherits = false) {
    jlh::service::Ace a;
    a.sid = sid;
    a.mask = mask;
    a.allow = allow;
    a.inheritOnly = inheritOnly;
    a.inherits = inherits;
    return a;
}

static void testServicePathTrust() {
    using namespace jlh::service;
    const std::string SY = sid::kSystem, BA = sid::kAdministrators, TI = sid::kTrustedInstaller;
    const std::string AU = "S-1-5-11", Users = "S-1-5-32-545", Everyone = "S-1-1-0", CreatorOwner = "S-1-3-0";
    const std::string CreatorGroup = "S-1-3-1";
    const std::string AppPackages = "S-1-15-2-1", Someone = "S-1-5-21-1-2-3-1001";
    const uint32_t full = 0x1F01FF, modify = 0x1301BF, rx = 0x1200A9;
    const PathRole roles[] = {PathRole::Exe, PathRole::ExeFolder, PathRole::Ancestor, PathRole::NewFolderParent};

    // The install folder as the dev script leaves it, and the exe in it.
    const ObjectSecurity installed = svcSec(BA, {svcAce(SY, full), svcAce(BA, full), svcAce(Users, rx)});
    for (PathRole r : roles) CHECK(!pathTrust(installed, r));
    // "C:\Program Files" (TrustedInstaller's, with the app package groups).
    // Its inheritable ACEs as Windows has them: (OI)(CI)(IO) for the creator,
    // SYSTEM and Administrators, (OI)(CI) read and run for the rest.
    const ObjectSecurity programFiles =
        svcSec(TI, {svcAce(TI, full), svcAce(SY, modify), svcAce(BA, modify), svcAce(Users, rx, true, false, true),
                    svcAce(CreatorOwner, 0x10000000, true, true, true), svcAce(SY, 0x10000000, true, true, true),
                    svcAce(BA, 0x10000000, true, true, true), svcAce(AppPackages, rx, true, false, true)});
    CHECK(!pathTrust(programFiles, PathRole::Ancestor));
    CHECK(!pathTrust(programFiles, PathRole::ExeFolder));
    CHECK(!pathTrust(programFiles, PathRole::NewFolderParent));   // the install folder may be made there
    // "C:\": anyone signed in may make a folder there (append data on this
    // folder, modify on what they make): fine above, not as the exe's folder.
    const ObjectSecurity driveRoot =
        svcSec(TI, {svcAce(BA, full), svcAce(SY, full), svcAce(Users, rx, true, false, true), svcAce(AU, 0x4),
                    svcAce(AU, modify, true, true, true), svcAce(CreatorOwner, 0x10000000, true, true, true)});
    CHECK(!pathTrust(driveRoot, PathRole::Ancestor));
    CHECK(pathTrust(driveRoot, PathRole::ExeFolder) == std::optional<std::string>("grant S-1-5-11 0x4"));
    // Review of #102 (round 2, item 1): nor as the folder the install folder
    // is made in: anyone could take the name first.
    CHECK(pathTrust(driveRoot, PathRole::NewFolderParent) == std::optional<std::string>("grant S-1-5-11 0x4"));

    // The owner: only SYSTEM, Administrators or TrustedInstaller.
    for (PathRole r : roles) {
        CHECK(pathTrust(svcSec("", {svcAce(SY, full)}), r) == std::optional<std::string>("owner unknown"));
        CHECK(pathTrust(svcSec(Someone, {svcAce(SY, full)}), r) == "owner " + Someone);
        CHECK(pathTrust(svcSec(Users, {svcAce(SY, full)}), r) == "owner " + Users);
        CHECK(!pathTrust(svcSec(SY, {svcAce(SY, full)}), r));
        CHECK(!pathTrust(svcSec(TI, {svcAce(SY, full)}), r));
    }
    // No DACL or a NULL one lets everyone in.
    for (PathRole r : roles) {
        ObjectSecurity none = svcSec(BA, {});
        none.daclPresent = false;
        CHECK(pathTrust(none, r) == std::optional<std::string>("no dacl"));
        ObjectSecurity nullDacl = svcSec(BA, {});
        nullDacl.nullDacl = true;
        CHECK(pathTrust(nullDacl, r) == std::optional<std::string>("no dacl"));
        CHECK(!pathTrust(svcSec(BA, {}), r));   // an empty DACL: nobody may do anything
    }
    // An ACE type the check does not know (an object or callback ACE): unsafe,
    // even for a trusted group.
    for (PathRole r : roles) {
        Ace odd = svcAce(SY, full);
        odd.known = false;
        CHECK(pathTrust(svcSec(BA, {svcAce(SY, full), odd}), r) == std::optional<std::string>("ace type unknown"));
    }

    // Each forbidden right, alone, granted to someone else; each allowed
    // one too. The table is winnt.h's, per role.
    struct Bit { uint32_t mask; bool exe, folder, ancestor, newParent; };
    const Bit bits[] = {
        {access::kWriteData, true, true, false, true},     {access::kAppendData, true, true, false, true},
        {access::kDeleteChild, false, true, true, true},   {access::kDelete, true, true, true, true},
        {access::kWriteDac, true, true, true, true},       {access::kWriteOwner, true, true, true, true},
        {access::kGenericAll, true, true, true, true},     {access::kGenericWrite, true, true, false, true},
        {0x0001, false, false, false, false} /* read data */, {0x0020, false, false, false, false} /* execute, traverse */,
        {0x0080, false, false, false, false} /* read attributes */, {0x0100, false, false, false, false} /* write attributes */,
        {0x0010, false, false, false, false} /* write EA */, {0x00020000, false, false, false, false} /* read control */,
        {0x00100000, false, false, false, false} /* synchronize */, {0x80000000u, false, false, false, false} /* generic read */,
    };
    for (const Bit& b : bits) {
        const bool forbidden[] = {b.exe, b.folder, b.ancestor, b.newParent};
        for (int i = 0; i < 4; ++i) {
            char hex[16];
            std::snprintf(hex, sizeof(hex), "0x%x", unsigned(b.mask));
            const auto got = pathTrust(svcSec(BA, {svcAce(SY, full), svcAce(Users, rx | b.mask)}), roles[i]);
            if (forbidden[i]) CHECK(got == "grant " + Users + " " + hex);
            else CHECK(!got);
            // The same right to SYSTEM, Administrators or TrustedInstaller is fine.
            for (const std::string& t : {SY, BA, TI}) CHECK(!pathTrust(svcSec(BA, {svcAce(t, b.mask)}), roles[i]));
            // Inherit-only and passed on to nothing (no OI or CI): no effect.
            CHECK(!pathTrust(svcSec(BA, {svcAce(Users, b.mask, true, true)}), roles[i]));
            // Review of #107 (item 1): inherit-only, for what is made inside
            // later: unsafe in the exe's folder and in the folder it is made
            // in (what the exe's folder forbids, as the folder and the exe
            // made there would get it), ignored above them and on the exe.
            const bool passesOn = roles[i] == PathRole::ExeFolder || roles[i] == PathRole::NewFolderParent;
            const auto inheritOnly = pathTrust(svcSec(BA, {svcAce(Users, b.mask, true, true, true)}), roles[i]);
            if (passesOn && b.folder) CHECK(inheritOnly == "inheritable grant " + Users + " " + hex);
            else CHECK(!inheritOnly);
            // The same for CREATOR OWNER (whoever makes it: only those the
            // folder's own grants let in, and the owner is checked on its own),
            // and for a trusted group.
            for (const std::string& t : {CreatorOwner, SY, BA, TI})
                CHECK(!pathTrust(svcSec(BA, {svcAce(t, b.mask, true, true, true)}), roles[i]));
            // Review of #107 (round 2, item 1): not for CREATOR GROUP. What
            // is made inside gets that ACE for the primary group of whoever
            // makes it (Domain Users, say), not for its maker.
            const auto creatorGroup = pathTrust(svcSec(BA, {svcAce(CreatorGroup, b.mask, true, true, true)}), roles[i]);
            if (passesOn && b.folder) CHECK(creatorGroup == "inheritable grant " + CreatorGroup + " " + hex);
            else CHECK(!creatorGroup);
            // A deny ACE is never a grant, and never makes a grant safe.
            CHECK(!pathTrust(svcSec(BA, {svcAce(Everyone, b.mask, false)}), roles[i]));
            const auto denied = pathTrust(svcSec(BA, {svcAce(Users, b.mask, false), svcAce(Users, b.mask)}), roles[i]);
            CHECK(bool(denied) == forbidden[i]);
        }
    }
    // Only the forbidden bits of a wider grant are named.
    CHECK(pathTrust(svcSec(BA, {svcAce(AU, modify)}), PathRole::Exe) ==
          std::optional<std::string>("grant S-1-5-11 0x10006"));
    CHECK(pathTrust(svcSec(BA, {svcAce(AU, modify)}), PathRole::Ancestor) ==
          std::optional<std::string>("grant S-1-5-11 0x10000"));
    // Review of #107 (item 1): a folder a user's group may not write to,
    // whose new files and folders that group may change. Windows writes
    // generic rights on an inherit-only ACE as they are.
    const ObjectSecurity passesOnModify =
        svcSec(BA, {svcAce(SY, full, true, false, true), svcAce(BA, full, true, false, true),
                    svcAce(Users, rx, true, false, true), svcAce(Someone, modify, true, true, true)});
    CHECK(!pathTrust(passesOnModify, PathRole::Ancestor));
    CHECK(!pathTrust(passesOnModify, PathRole::Exe));
    CHECK(pathTrust(passesOnModify, PathRole::ExeFolder) == "inheritable grant " + Someone + " 0x10006");
    CHECK(pathTrust(passesOnModify, PathRole::NewFolderParent) == "inheritable grant " + Someone + " 0x10006");
    // Review of #107 (round 2, item 1): "C:\Program Files" with an explicit
    // CREATOR GROUP (OI)(CI)(IO) modify added: fine above, refused as the
    // exe's folder and as the folder the install folder is made in. Its
    // CREATOR OWNER ACE (as Windows has it) stays fine.
    ObjectSecurity programFilesGroup = programFiles;
    programFilesGroup.aces.push_back(svcAce(CreatorGroup, modify, true, true, true));
    CHECK(!pathTrust(programFilesGroup, PathRole::Ancestor));
    CHECK(pathTrust(programFilesGroup, PathRole::ExeFolder) == "inheritable grant " + CreatorGroup + " 0x10006");
    CHECK(pathTrust(programFilesGroup, PathRole::NewFolderParent) == "inheritable grant " + CreatorGroup + " 0x10006");
    for (uint32_t generic : {access::kGenericAll, access::kGenericWrite}) {
        const ObjectSecurity g = svcSec(BA, {svcAce(SY, full), svcAce(AU, generic, true, true, true)});
        char hex[16];
        std::snprintf(hex, sizeof(hex), "0x%x", unsigned(generic));
        CHECK(pathTrust(g, PathRole::ExeFolder) == "inheritable grant " + AU + " " + hex);
        CHECK(!pathTrust(g, PathRole::Ancestor));
    }
    CHECK(pathTrust(svcSec(BA, {svcAce(Users, access::kWriteData, true, true, true)}), PathRole::NewFolderParent) ==
          "inheritable grant " + Users + " 0x2");
    // A grant that applies here and is passed on is named as a grant.
    CHECK(pathTrust(svcSec(BA, {svcAce(Users, modify, true, false, true)}), PathRole::ExeFolder) ==
          "grant " + Users + " 0x10006");
    // The first unsafe ACE is the one named.
    CHECK(pathTrust(svcSec(BA, {svcAce(SY, full), svcAce(Everyone, access::kWriteDac), svcAce(AU, access::kDelete)}),
                    PathRole::Ancestor) == std::optional<std::string>("grant S-1-1-0 0x40000"));
}

static void testServiceParentFolders() {
    using jlh::service::parentFolders;
    using V = std::vector<std::wstring>;
    CHECK(parentFolders(L"C:\\Program Files\\JerisLinkHostDev\\JerisLinkHost.exe") ==
          (V{L"C:\\Program Files\\JerisLinkHostDev", L"C:\\Program Files", L"C:\\"}));
    CHECK(parentFolders(L"C:\\x.exe") == (V{L"C:\\"}));
    CHECK(parentFolders(L"d:\\a\\b.exe") == (V{L"d:\\a", L"d:\\"}));
    CHECK(parentFolders(L"C:\\a\\..x.exe") == (V{L"C:\\a", L"C:\\"}));
    // Not a plain local drive path: nothing to check, the service refuses it.
    for (const wchar_t* p : {L"", L"C:\\", L"x.exe", L"C:x.exe", L"C:/a/x.exe", L"C:\\a/b\\x.exe", L"1:\\x.exe",
                             L"\\\\server\\share\\x.exe", L"\\\\?\\C:\\x.exe", L"\\\\.\\C:\\x.exe", L"C:\\a\\\\x.exe",
                             L"C:\\a\\..\\x.exe", L"C:\\a\\.\\x.exe", L"C:\\..\\x.exe", L"C:\\a\\", L"C:\\a\\.",
                             L"C:\\a\\.."})
        CHECK(parentFolders(p).empty());

    // Review of #102 (round 2, item 1).
    using jlh::service::installFolders;
    using jlh::service::withoutLongPrefix;
    CHECK(withoutLongPrefix(L"\\\\?\\C:\\Program Files\\x.exe") == L"C:\\Program Files\\x.exe");
    CHECK(withoutLongPrefix(L"\\\\?\\d:\\") == L"d:\\");
    for (const wchar_t* p : {L"C:\\a\\x.exe", L"\\\\?\\UNC\\server\\share\\x.exe", L"\\\\?\\C:", L"\\\\.\\C:\\x.exe", L"\\\\?\\Volume{1}\\x.exe", L""})
        CHECK(withoutLongPrefix(p) == p);
    CHECK(installFolders(L"C:\\Program Files\\JerisLinkHostDev") ==
          (V{L"C:\\Program Files\\JerisLinkHostDev", L"C:\\Program Files", L"C:\\"}));
    CHECK(installFolders(L"C:\\Program Files\\JerisLinkHostDev\\") ==
          (V{L"C:\\Program Files\\JerisLinkHostDev", L"C:\\Program Files", L"C:\\"}));
    CHECK(installFolders(L"d:\\a") == (V{L"d:\\a", L"d:\\"}));
    // A drive root, or a path that is not a plain local folder: none (the script refuses it).
    for (const wchar_t* p : {L"", L"C:", L"C:\\", L"C:\\a\\\\", L"\\\\server\\share\\a", L"\\\\?\\C:\\a", L"a",
                             L"C:\\a\\..", L"C:\\a\\.", L"C:\\a/b"})
        CHECK(installFolders(p).empty());
}

// PR #106: on the secure desktop, digits and punctuation go as the
// characters a US layout types for them (KEYEVENTF_UNICODE), so the desktop's
// own layout and input method cannot turn '+' into '-'; letters, Space, the
// keys that are not characters, modifiers and shortcuts go as keys; a key's
// up goes the way its down went (host_protocol.hpp, TypedKeys).
static void testSecureDesktopChars() {
    namespace km = jl::keymap;
    namespace vk = jlh::vk;
    namespace keymod = jlh::keymod;
    using jlh::usLayoutChar;

    // A US keyboard, key by key: the plain and the shifted character.
    struct UsRow {
        std::vector<uint16_t> vks;
        const char* plain;
        const char* shifted;
    };
    const UsRow rows[] = {
        {{vk::Oem3, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', vk::OemMinus, vk::OemPlus},
         "`1234567890-=", "~!@#$%^&*()_+"},
        {{vk::Oem4, vk::Oem6, vk::Oem5}, "[]\\", "{}|"},
        {{vk::Oem1, vk::Oem7}, ";'", ":\""},
        {{vk::OemComma, vk::OemPeriod, vk::Oem2}, ",./", "<>?"},
    };
    std::map<char, std::pair<uint16_t, bool>> usKey;  // character -> key, Shift
    for (const UsRow& r : rows) {
        CHECK(r.vks.size() == std::strlen(r.plain) && r.vks.size() == std::strlen(r.shifted));
        for (size_t i = 0; i < r.vks.size(); ++i) {
            CHECK(usLayoutChar(r.vks[i], false) == uint8_t(r.plain[i]));
            CHECK(usLayoutChar(r.vks[i], true) == uint8_t(r.shifted[i]));
            CHECK(jlh::semanticToVk(r.vks[i]) == r.vks[i]);
            usKey[r.plain[i]] = {r.vks[i], false};
            usKey[r.shifted[i]] = {r.vks[i], true};
        }
    }
    // Every printable ASCII character but the letters and the space.
    for (int c = 0x21; c < 0x7F; ++c)
        CHECK((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || usKey.count(char(c)) == 1);
    CHECK(usKey.size() == 94 - 52);
    // The numpad: operators whatever Shift; digits and the point only
    // without it.
    for (uint16_t d = 0; d < 10; ++d) {
        CHECK(usLayoutChar(uint16_t(vk::Numpad0 + d), false) == '0' + d);
        CHECK(usLayoutChar(uint16_t(vk::Numpad0 + d), true) == 0);
    }
    for (bool sh : {false, true}) {
        CHECK(usLayoutChar(vk::Multiply, sh) == '*' && usLayoutChar(vk::Add, sh) == '+');
        CHECK(usLayoutChar(vk::Subtract, sh) == '-' && usLayoutChar(vk::Divide, sh) == '/');
    }
    CHECK(usLayoutChar(vk::Decimal, false) == '.' && usLayoutChar(vk::Decimal, true) == 0);
    // No character for any other key the host presses.
    for (uint32_t s = 1; s < 0x10000; ++s) {
        const uint16_t v = jlh::semanticToVk(uint16_t(s));
        if (!v) continue;
        const bool typed = (v >= '0' && v <= '9') || (v >= vk::Numpad0 && v <= vk::Numpad9) ||
                           (v >= vk::Oem1 && v <= vk::Oem3) || (v >= vk::Oem4 && v <= vk::Oem7) ||
                           v == vk::Multiply || v == vk::Add || v == vk::Subtract || v == vk::Decimal ||
                           v == vk::Divide;
        CHECK(typed == (usLayoutChar(v, false) != 0));
        if (!typed) CHECK(usLayoutChar(v, true) == 0);
    }
    for (uint16_t v : {uint16_t('A'), uint16_t('Z'), vk::Space, vk::Return, vk::Back, vk::Tab, vk::Escape,
                       vk::Left, vk::Delete, vk::F1, vk::LShift, vk::LControl, vk::LMenu, vk::LWin, vk::Capital})
        CHECK(usLayoutChar(v, false) == 0 && usLayoutChar(v, true) == 0);

    // Shortcuts and AltGr stay keys; either Shift shifts.
    CHECK(jlh::secureChar(vk::OemPlus, 0) == '=');
    CHECK(jlh::secureChar(vk::OemPlus, keymod::bit(vk::LShift)) == '+');
    CHECK(jlh::secureChar(vk::OemPlus, keymod::bit(vk::RShift)) == '+');
    for (uint16_t m : {vk::LControl, vk::RControl, vk::LMenu, vk::RMenu, vk::LWin, vk::RWin}) {
        CHECK(keymod::bit(m) != 0);
        CHECK(jlh::secureChar(vk::OemPlus, keymod::bit(m)) == 0);
        CHECK(jlh::secureChar('1', uint8_t(keymod::bit(m) | keymod::bit(vk::LShift))) == 0);
    }
    CHECK(keymod::bit('A') == 0 && keymod::bit(vk::Space) == 0);

    // A character's KEYBDINPUT: no VK, the character in wScan, no scan
    // code flag, no E0.
    const jlh::KeyInject plusDown = jlh::charInject('+', true), plusUp = jlh::charInject('+', false);
    CHECK(plusDown.vk == 0 && plusDown.scan == '+' && plusDown.flags == jlh::keyflag::Unicode);
    CHECK(plusUp.vk == 0 && plusUp.scan == '+' && plusUp.flags == (jlh::keyflag::Unicode | jlh::keyflag::KeyUp));

    // Typed through the viewer (Windows preset, pass-through), the MRC1 key
    // frame and the host's decode, to what the host sends: on the secure
    // desktop the text comes out as characters, Shift as a key; elsewhere
    // every event is the key, as before.
    auto wireFor = [&](const char* text) {
        km::Translator t;
        t.setPassthrough(true);
        km::Held held;
        std::vector<std::pair<uint16_t, bool>> out;  // host VK, down
        auto viewerKey = [&](uint32_t key, bool down) {
            if (key == km::vk::Shift) held.shift = down;
            const km::Output o = down ? t.keyDown(key, false, held) : t.keyUp(key, held);
            CHECK(o.handled && o.events.size() == 1);
            for (const km::KeyEvent& ev : o.events) {
                const auto f = jlh::mrc1Frame(jlh::kMsgKey, {uint8_t(ev.down ? 1 : 0), uint8_t(ev.semantic >> 8),
                                                             uint8_t(ev.semantic)});
                const auto h = jlh::parseMrc1Header(f.data());
                const auto e = h ? jlh::decodeInput(*h, f.data() + jlh::kMrc1HeaderBytes) : std::nullopt;
                CHECK(e && e->kind == jlh::InputEvent::Kind::Key);
                if (e) out.push_back({jlh::semanticToVk(e->semantic), e->down});
            }
        };
        for (const char* c = text; *c; ++c) {
            const auto k = usKey.at(*c);
            if (k.second) viewerKey(km::vk::Shift, true);
            viewerKey(k.first, true);
            viewerKey(k.first, false);
            if (k.second) viewerKey(km::vk::Shift, false);
        }
        return out;
    };
    for (const char* text : {"!@#$%^&*()_+-=", "!@#$%^&_+-=", "!@#$%^&*_+-=", "+_=-+", "`~[{]}\\|;:'\",<.>/?",
                             "0123456789"}) {
        const auto wire = wireFor(text);
        for (bool secure : {true, false}) {
            jlh::TypedKeys typed;
            std::string chars, keyText;
            size_t keyEvents = 0;
            bool shift = false;
            for (const auto& [v, down] : wire) {
                const jlh::KeyInject k = typed.plan(v, down, secure, 0x11);
                CHECK(!(k.flags & jlh::keyflag::ScanCode));
                CHECK(bool(k.flags & jlh::keyflag::KeyUp) == !down);
                if (k.flags & jlh::keyflag::Unicode) {
                    CHECK(secure && v != vk::LShift && k.vk == 0);
                    if (down) chars += char(k.scan);
                } else {
                    CHECK(k.vk == v && k.scan == 0x11);
                    ++keyEvents;
                    if (v == vk::LShift) shift = down;
                    else if (down) keyText += char(usLayoutChar(v, shift));
                }
                typed.sent(v, down, k);
            }
            CHECK(typed.mods() == 0);
            if (secure) {
                CHECK(chars == text && keyText.empty());
            } else {
                CHECK(chars.empty() && keyText == text && keyEvents == wire.size());
            }
            if (secure && std::strcmp(text, "!@#$%^&*()_+-=") == 0) CHECK(wire.size() == 52 && keyEvents == 24);
        }
    }

    // The case from the hand test, event by event: Shift down (a key),
    // '=' down and up (as '+'), Shift up (a key).
    {
        jlh::TypedKeys t;
        auto step = [&](uint16_t v, bool down, bool secure) {
            const jlh::KeyInject k = t.plan(v, down, secure, 0);
            t.sent(v, down, k);
            return k;
        };
        CHECK(step(vk::LShift, true, true).vk == vk::LShift && t.mods() == keymod::bit(vk::LShift));
        const jlh::KeyInject d = step(vk::OemPlus, true, true);
        CHECK(d.vk == 0 && d.scan == '+' && d.flags == jlh::keyflag::Unicode);
        // Shift goes up first; the '=' key's up is still the '+' it typed,
        // and still a character when the thread is off the secure desktop.
        CHECK(step(vk::LShift, false, true).vk == vk::LShift && t.mods() == 0);
        const jlh::KeyInject u = step(vk::OemPlus, false, false);
        CHECK(u.vk == 0 && u.scan == '+' && u.flags == (jlh::keyflag::Unicode | jlh::keyflag::KeyUp));
        // Its next up, with nothing down, is a key.
        CHECK(step(vk::OemPlus, false, true).vk == vk::OemPlus);
        // Letters and Space stay keys, with Shift too; so do shortcuts.
        CHECK(step(vk::LShift, true, true).vk == vk::LShift);
        CHECK(step('A', true, true).vk == 'A' && step('A', false, true).vk == 'A');
        CHECK(step(vk::Space, true, true).vk == vk::Space && step(vk::Space, false, true).vk == vk::Space);
        CHECK(step(vk::LShift, false, true).vk == vk::LShift);
        CHECK(step(vk::LControl, true, true).vk == vk::LControl);
        CHECK(step('1', true, true).vk == '1' && step('1', false, true).vk == '1');
        CHECK(step(vk::LControl, false, true).vk == vk::LControl && t.mods() == 0);
        CHECK(step(vk::Return, true, true).vk == vk::Return && step(vk::Return, false, true).vk == vk::Return);
    }
    // What Windows refused changes nothing: a down it did not take leaves
    // the up a key; an up it did not take is tried again as the same
    // character; a modifier it did not take is not counted as down.
    {
        jlh::TypedKeys t;
        CHECK(t.plan(vk::OemMinus, true, true, 0).scan == '-');  // refused: no sent()
        CHECK(t.plan(vk::OemMinus, false, true, 0).vk == vk::OemMinus);
        const jlh::KeyInject d = t.plan(vk::OemMinus, true, true, 0);
        t.sent(vk::OemMinus, true, d);
        CHECK(t.plan(vk::OemMinus, false, true, 0).scan == '-');  // refused
        const jlh::KeyInject u = t.plan(vk::OemMinus, false, false, 0);
        CHECK(u.scan == '-' && (u.flags & jlh::keyflag::Unicode));
        t.sent(vk::OemMinus, false, u);
        CHECK(t.plan(vk::OemMinus, false, true, 0).vk == vk::OemMinus);
        t.plan(vk::LControl, true, true, 0);  // refused
        CHECK(t.mods() == 0 && t.plan(vk::OemMinus, true, true, 0).scan == '-');
    }

    // A key keeps the way its first down went until its up. Held as a key
    // (pressed on the user's desktop, or with Control down) and repeated on
    // the secure desktop or after Control went up: every repeat and the up
    // are that key, so its VK down has a VK up. Held as a character and
    // repeated off the secure desktop, or after Shift or Control changed:
    // every repeat and the up are that same character.
    {
        using jlh::keyflag::Unicode;
        using jlh::keyflag::KeyUp;
        jlh::TypedKeys t;
        auto step = [&](uint16_t v, bool down, bool secure) {
            const jlh::KeyInject k = t.plan(v, down, secure, 0x22);
            t.sent(v, down, k);
            return k;
        };
        auto isKey = [](const jlh::KeyInject& k, uint16_t v, bool down) {
            return k.vk == v && k.scan == 0x22 && !(k.flags & Unicode) && bool(k.flags & KeyUp) == !down;
        };
        auto isChar = [](const jlh::KeyInject& k, uint16_t ch, bool down) {
            return k.vk == 0 && k.scan == ch && k.flags == (down ? Unicode : uint32_t(Unicode | KeyUp));
        };
        for (uint16_t v : {uint16_t('1'), vk::OemPlus, vk::Oem2, uint16_t(vk::Numpad0 + 5), vk::Add, vk::Decimal}) {
            const uint16_t ch = usLayoutChar(v, false);
            CHECK(ch != 0);
            // Down on the user's desktop, repeats on the secure desktop.
            CHECK(isKey(step(v, true, false), v, true));
            for (int r = 0; r < 3; ++r) CHECK(isKey(step(v, true, true), v, true));
            CHECK(isKey(step(v, false, true), v, false));
            // Let go, the next down there is the character again.
            CHECK(isChar(step(v, true, true), ch, true));
            // Down as a character, repeats off the secure desktop.
            for (int r = 0; r < 3; ++r) CHECK(isChar(step(v, true, false), ch, true));
            CHECK(isChar(step(v, false, false), ch, false));
            // Let go, a key again off the secure desktop.
            CHECK(isKey(step(v, true, false), v, true) && isKey(step(v, false, false), v, false));
        }
        // Control down, '1' down (a key), Control up, '1' repeats: still
        // the key; then Shift down and up while it repeats.
        CHECK(isKey(step(vk::LControl, true, true), vk::LControl, true));
        CHECK(isKey(step('1', true, true), '1', true));
        CHECK(isKey(step(vk::LControl, false, true), vk::LControl, false) && t.mods() == 0);
        CHECK(isKey(step('1', true, true), '1', true));
        CHECK(isKey(step(vk::LShift, true, true), vk::LShift, true));
        CHECK(isKey(step('1', true, true), '1', true));
        CHECK(isKey(step(vk::LShift, false, true), vk::LShift, false));
        CHECK(isKey(step('1', false, true), '1', false));
        // '=' down as '=', then Shift and Control down while it repeats:
        // still '=' (not '+', not a key), and its up is '='.
        CHECK(isChar(step(vk::OemPlus, true, true), '=', true));
        CHECK(isKey(step(vk::LShift, true, true), vk::LShift, true));
        CHECK(isChar(step(vk::OemPlus, true, true), '=', true));
        CHECK(isKey(step(vk::RControl, true, true), vk::RControl, true));
        CHECK(isChar(step(vk::OemPlus, true, true), '=', true));
        CHECK(isChar(step(vk::OemPlus, false, true), '=', false));
        CHECK(isKey(step(vk::RControl, false, true), vk::RControl, false));
        CHECK(isKey(step(vk::LShift, false, true), vk::LShift, false) && t.mods() == 0);

        // Any order of downs, repeats and ups, on and off the secure
        // desktop, with modifiers going down and up in between: an event
        // for a held key goes the way its first down went, an up for a key
        // not held is a key, and once all is let go nothing stays held.
        const uint16_t keys[] = {uint16_t('1'), vk::OemPlus, uint16_t(vk::Numpad0 + 5), 'A', vk::LShift, vk::LControl, vk::RMenu};
        enum class Held { None, Key, Char };
        std::map<uint16_t, std::pair<Held, uint16_t>> model;
        uint32_t seed = 0x2545F491u;
        auto next = [&](uint32_t n) {
            seed = seed * 1664525u + 1013904223u;
            return (seed >> 8) % n;
        };
        size_t keyDowns = 0, keyUps = 0, charDowns = 0, charUps = 0;
        auto check = [&](uint16_t v, bool down, bool secure) {
            auto& [held, heldCh] = model[v];
            const jlh::KeyInject k = step(v, down, secure);
            if (held == Held::Key) {
                CHECK(isKey(k, v, down));
            } else if (held == Held::Char) {
                CHECK(isChar(k, heldCh, down));
            } else if (!down) {
                CHECK(isKey(k, v, false));
            }
            if (k.flags & Unicode) {
                if (down && held != Held::Char) ++charDowns;
                if (!down && held == Held::Char) ++charUps;
                held = down ? Held::Char : Held::None;
                heldCh = down ? k.scan : 0;
            } else {
                if (down && held != Held::Key) ++keyDowns;
                if (!down && held == Held::Key) ++keyUps;
                held = down ? Held::Key : Held::None;
            }
        };
        for (int i = 0; i < 4000; ++i) {
            // Modifiers mostly up, so plenty of keys go down without them.
            const uint16_t v = keys[next(sizeof(keys) / sizeof(keys[0]))];
            check(v, keymod::bit(v) ? next(4) == 0 : next(3) != 0, next(2) != 0);
        }
        for (uint16_t v : keys) check(v, false, next(2) != 0);
        for (uint16_t v : keys) CHECK(model[v].first == Held::None);
        CHECK(keyDowns == keyUps && charDowns == charUps && keyDowns > 100 && charDowns > 100);
        CHECK(t.mods() == 0);
    }

    // The secure desktop's name, any case; no other desktop.
    using jlh::service::winlogonDesktop;
    CHECK(winlogonDesktop(L"Winlogon") && winlogonDesktop(L"winlogon") && winlogonDesktop(L"WINLOGON"));
    CHECK(!winlogonDesktop(L"Default") && !winlogonDesktop(L"") && !winlogonDesktop(L"Winlogon2") &&
          !winlogonDesktop(L"Winlogo") && !winlogonDesktop(L"Screen-saver"));
}

#ifdef _WIN32
// Review of e7647b3 (item 1): the kind the desktop gate logs for a batch is
// read before prepare, so a key's INPUT carries its up flag from the start
// (input_kind_win.hpp, keyInput). A key up, a move and a button up are not
// presses; a key down and a button down are.
static void testSentInputKind() {
    using jlh::service::SentInput;
    for (uint32_t s = 1; s < 0x10000; ++s) {
        const uint16_t v = jlh::semanticToVk(uint16_t(s));
        if (!v) continue;
        for (bool down : {true, false}) {
            INPUT in = jlh::keyInput(v, down);
            CHECK(in.type == INPUT_KEYBOARD && in.ki.wVk == v && in.ki.wScan == 0);
            CHECK(bool(in.ki.dwFlags & KEYEVENTF_KEYUP) == !down);
            CHECK(bool(in.ki.dwFlags & KEYEVENTF_EXTENDEDKEY) == jlh::isExtendedVk(v));
            CHECK(!(in.ki.dwFlags & KEYEVENTF_SCANCODE));
            CHECK(jlh::sentInputKind(&in, 1) == (down ? SentInput::key : SentInput::other));
        }
    }
    // The INPUT as it used to start (no flags) reads as a press: what the
    // review found.
    INPUT blank{};
    blank.type = INPUT_KEYBOARD;
    CHECK(jlh::sentInputKind(&blank, 1) == SentInput::key);

    // The Task Manager chord: its three downs are presses, its three ups not.
    {
        jlh::HeldInput held;
        std::vector<SentInput> kinds;
        const bool chord = jlh::taskManagerChord(held, [&](uint16_t v, bool down) {
            const INPUT in = jlh::keyInput(v, down);
            kinds.push_back(jlh::sentInputKind(&in, 1));
            return true;
        });
        CHECK(chord);
        CHECK(kinds.size() == 6);
        for (size_t i = 0; i < kinds.size(); ++i) CHECK(kinds[i] == (i < 3 ? SentInput::key : SentInput::other));
    }

    // Mouse: a button down is a press, a button up, a move or a wheel turn not.
    auto mouse = [](DWORD f) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = f;
        return in;
    };
    for (DWORD f : {DWORD(MOUSEEVENTF_LEFTDOWN), DWORD(MOUSEEVENTF_RIGHTDOWN), DWORD(MOUSEEVENTF_MIDDLEDOWN)}) {
        const INPUT in = mouse(f);
        CHECK(jlh::sentInputKind(&in, 1) == SentInput::button);
    }
    for (DWORD f : {DWORD(MOUSEEVENTF_LEFTUP), DWORD(MOUSEEVENTF_RIGHTUP), DWORD(MOUSEEVENTF_MIDDLEUP),
                    DWORD(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE), DWORD(MOUSEEVENTF_WHEEL), DWORD(MOUSEEVENTF_HWHEEL)}) {
        const INPUT in = mouse(f);
        CHECK(jlh::sentInputKind(&in, 1) == SentInput::other);
    }
    {
        INPUT two[2] = {jlh::keyInput('A', false), jlh::keyInput('A', true)};
        CHECK(jlh::sentInputKind(two, 2) == SentInput::key);
        INPUT mixed[2] = {jlh::keyInput('A', true), mouse(MOUSEEVENTF_LEFTDOWN)};
        CHECK(jlh::sentInputKind(mixed, 2) == SentInput::button);
        CHECK(jlh::sentInputKind(nullptr, 0) == SentInput::other);
    }

    // Into the secure desktop's log: a key up there writes no line, so no
    // "desktop.input sent=key" for a release (host_service.hpp).
    {
        jlh::service::SecureInputLog secure;
        const INPUT shiftUp = jlh::keyInput(jlh::vk::LShift, false);
        CHECK(secure.sent(L"Winlogon", 1, jlh::sentInputKind(&shiftUp, 1), 0).empty());
        const INPUT plusUp = jlh::keyInput(jlh::vk::OemPlus, false);
        CHECK(secure.sent(L"Winlogon", 1, jlh::sentInputKind(&plusUp, 1), 10).empty());
        const INPUT plusDown = jlh::keyInput(jlh::vk::OemPlus, true);
        CHECK(secure.sent(L"Winlogon", 1, jlh::sentInputKind(&plusDown, 1), 20) ==
              "desktop.input sent=key desktop=Winlogon visit=1");
    }
}
#endif

int main() {
    testPacketizeRoundTrip();
    testCaptureTimePackets();
    testCaptureTimeConfig();
    testFrameShownProtocol();
    testCaptureTimeOptIn();
    testCaptureTimeQueue();
    testQpcTicksToUs();
    testPacer();
    testControlFrames();
    testConnectionSlots();
    testVideoConfig();
    testMrm1();
    testHostInfo();
    testDecodeInput();
    testKeysAgainstViewer();
    testTypedSymbolsAsVk();
    testSecureDesktopChars();
#ifdef _WIN32
    testSentInputKind();
#endif
    testHostInfoOnlyWhenAsked();
    testHeldInput();
    testTaskManagerRelease();
    testPointerMapping();
    testMrm1SessionAndCursor();
    testPointerSyncOrdering();
    testOwnerTakeover();
    testHoldStill();
    testAdmitInjectOrder();
    testRetryFailedUp();
    testLiveness();
    testPointerOwner();
    testUpPending();
    testStartupHang();
    testSilencedConnectionCloses();
    testLegacyUdpOff();
    testCursorDestination();
    testLivenessOptIn();
    testLegacyTcpMoves();
    testNoSessionLateUdp();
    testTaskManagerChord();
    testAnnexB();
    testColor();
    testMra1Layout();
    testAudioPipelineThroughViewer();
    testAudioRestart();
    testAudioLevelMeter();
    testAudioConvert();
    testAudioRequest();
    testSilenceClock();
    testGapFill();
    testGapFillKeepsPackets();
    testGapFillStaleBlocks();
    testGapFillIntermittentStale();
    testAudioRequestLog();
    testLatestSlot();
    testSessionFeedTakeover();
    testPercentile();
    testCaptureOutputSpec();
    testReopenBackoff();
    testRepeatOnNewSession();
    testOutputPin();
    testCaptureStop();
    // H6
    testNetqWire();
    testNetqHelpers();
    testRetransmitCache();
    testRetransmitBudget();
    testRetransmitter();
    testSentFramesWhole();  // H7b r3
    testRetransmitVisit();  // H7b r3
    testSendCounted();      // H7b r4
    testResendQueueLimits();
    testResendRefusal();
    testAbrGoldenOnHost();
    testAbrHostSessions();
    testAbrHostSlopeGate();
    testAbrHostSlowHost();
    testTestLink();
    testNackLoopback();
    testNackLoopbackRandomLoss();
    testAbrLoopbackLimit();
    testAbrLoopbackDelay();
    // H7a
    testServiceExitKind();
    testServiceSupervisor();
    testServiceLogExit();
    testServiceSessionKey();
    testServiceSignOutCheck();
    testServiceOptionRefusal();
#ifdef _WIN32
    testAutostartStartType();
#endif
    testServiceNormalDesktop();
    testServiceGateLock();
    testServiceFollowMode();
    testKeepDisplay();  // H7b: --keep-display
    testServiceStretch();
    testGateHandOut();
    testGateHandOutUnder();
    testSendOnVisitUnder();  // H7b r4
    testGateInjectUnder();
    testGateRecordOrder();
    testServiceQuoteArg();
    testServicePathTrust();
    testServiceParentFolders();
#ifdef _WIN32
    testEncoderLoopback();
    testEncoderLiveBitrate();  // H6
    testKeepDisplayWindows();  // H7b
#endif
    if (gFailures) {
        std::printf("JerisLinkHostTest: %d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("JerisLinkHostTest: all passed\n");
    return 0;
}
