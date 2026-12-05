// JerisLink Windows host: screen capture (H1).
//
// DXGI Desktop Duplication of one output: the first output of the first
// adapter that has one, or (2026-11-29, --capture-output with --capture dda)
// the one named by index or device name; on a rotated output (#99) each
// frame is turned to the desktop as the user sees it, the rotation read on
// every open, never set by hand (capture_rotation.hpp). A stream keeps to
// the output DDA opened first (review of #100 r2, OutputChoice): a reopen
// after a rotation takes that output wherever DXGI lists it now, or waits
// for it, never another one. GDI BitBlt as the fallback: of the primary
// screen (and with --capture gdi) for a desktop where duplication is not
// available, and of the output DDA had when DDA stops opening on it later
// (autoFallback()). Both hand back BGRA in CPU memory: H1 converts and
// encodes in software. Open, grab and close on one thread: ReleaseDC must be
// called from the thread that called GetDC, and the D3D11 device is not
// shared (the host's capture pipeline runs both on a thread of its own).
#pragma once

#include "capture_output.hpp"
#include "host_protocol.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace jlh {

enum class CaptureMode { Auto, Dda, Gdi };
class StopFlag;  // frame_slot.hpp

struct CapturedFrame {
    const uint8_t* bgra = nullptr;  // valid until the next acquire()
    int width = 0, height = 0;
    size_t stride = 0;
    // 2026-11-30: when the pixels were captured, in host QPC microseconds
    // (the clock MRA1 audio timestamps use; qpcTicksToUs). DDA: the frame's
    // LastPresentTime; GDI: the middle of the BitBlt. 0 when unknown, and
    // from repeat(): those pixels are an old picture again.
    uint64_t captureUs = 0;
    // Set by the caller before acquire() or repeat() (review of #100): on a
    // rotated DDA output the frame is turned straight into this buffer
    // (resized to fit; bgra then points into it, rows width * 4 bytes), the
    // only copy the caller then needs. Null: capture's own buffer, valid
    // until the next acquire(). Unused unrotated and on GDI.
    std::vector<uint8_t>* turnInto = nullptr;
    // H7a, review of #102 r2: set by acquire() and repeat() when they
    // returned 0 because the agent's desktop gate is closed (or closed
    // since the copy repeat() would hand out was made), not because nothing
    // changed. The caller then must not ask repeat() for the held frame.
    bool gated = false;
};

class ScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture();
    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    bool open(CaptureMode mode, std::string& error);
    void close();
    // GDI only: BitBlt with CAPTUREBLT (on, the default: what H1 to H4 did)
    // or plain SRCCOPY (--gdi-captureblt off). Set it before open();
    // describe() says which.
    void setGdiCaptureBlt(bool on) { gdiCaptureBlt_ = on; }
    // DDA only (2026-11-29): the output to duplicate. Set it before open().
    // An output the spec does not match fails open() with dda.no_output and
    // the outputs there are; Auto then uses GDI, so the host lets
    // --capture-output go only with --capture dda. The first open that finds
    // a named output pins it: later opens take only that output
    // (OutputChoice), until the next setDdaOutput(). Without
    // --capture-output the output DDA opens is pinned the same way until
    // newStream().
    void setDdaOutput(const OutputSpec& spec) { ddaOutput_.set(spec); }
    // A new stream (review of #100 r2; the host calls it, with capture
    // closed, when a stream goes idle and, review of #100 r3, when a new
    // session starts, a takeover among them: planSession()): without
    // --capture-output the next open takes the first output again, not the
    // one the last stream had. It is also the only end to the pause of a pin
    // made while Windows listed no monitor for the output (review of #100
    // r5: dda.output_unverified, gdi.output_unverified ... target=unknown;
    // r6: or a target with no device path, target_identity=none).
    void newStream();
    // DDA (2026-11-29, review of #86): acquire() and repeat() wait for the
    // readback of a frame by polling, and give up (return 0) once *stop is
    // stopped. Null (the default): they poll until it is done. The capture
    // thread sets its own flag and clears it before it ends.
    void setStop(const StopFlag* stop) { stop_ = stop; }
    const char* backend() const;  // "dda", "gdi" or "none"
    std::string describe() const; // adapter / output / DDA rotation, for the log
    // Where the captured monitor sits on the virtual desktop, in pixels (H2
    // places the pointer with it). Width and height follow the frames (on a
    // rotated output: the turned frames, as the desktop is). GDI on the
    // output DDA had: that output's place, not the primary screen's.
    DesktopRect desktopRect() const;

    // 1: a new frame; 0: nothing changed within timeoutMs (or stopped, see
    // setStop()); -1: error (call open() again, e.g. after ACCESS_LOST or a
    // desktop switch; a rotation or another mode change is one of them, and
    // DDA's frame changing size after the first is lost the same way). GDI
    // that Auto opened after DDA had worked also returns -1 (gdi.dda_probe)
    // when DDA is due to be tried again (DdaRecovery), and on the output DDA
    // had once that output moves, changes mode, goes or is on other monitors
    // (gdi.output_changed, gdi.output_lost, gdi.output_monitor; review of
    // #100 r3: read after the copy, and that frame is dropped), and while
    // Windows does not say which monitors it is on (gdi.output_unverified;
    // review of #100 r4: the reopen fails the same way until it does).
    int acquire(int timeoutMs, CapturedFrame& out, std::string& error);

    // DDA (2026-11-29): the frame acquire() last returned 1 for, again,
    // from the copy capture holds (valid until the next acquire()). After
    // acquire() timed out that is the desktop as it is now. 1, or 0 when
    // there is none (none yet, or GDI) or when stopped; -1: error, as
    // acquire().
    int repeat(CapturedFrame& out, std::string& error);

private:
    struct Impl;
    Impl* impl_ = nullptr;
    // Set when DDA opens but cannot hand back frames we can use (staging
    // texture, pixel format). Reopening would hit it again, so Auto then
    // uses GDI for the rest of the process.
    std::string ddaUnusable_;
    // Auto, once DDA has opened: a failed DDA open is retried before GDI,
    // and GDI tries DDA again now and then (review of #100).
    DdaRecovery ddaRecovery_;
    bool gdiCaptureBlt_ = true;
    OutputChoice ddaOutput_;
    const StopFlag* stop_ = nullptr;
};

// Every DXGI output, adapter by adapter, in the order --capture-output
// counts them (--probe logs them), each with the monitors it is shown on.
// False with `error` when DXGI does not start; `displayConfigError` when
// the monitors could not be read (the outputs then have none).
bool listDxgiOutputs(std::vector<OutputEntry>& out, std::string& error, std::string& displayConfigError);

// Review of #100 r3 (--probe): output `e`, one listDxgiOutputs() gave with
// its displayConfigError, read again as GDI on it reads it: "" when GDI
// would capture it there (gdiOpenCheck()), else why not. `state` gets
// what was read and readUs how long the read took (GDI does it once a
// frame).
std::string checkGdiOutput(const OutputEntry& e, const std::string& displayConfigError, GdiOutputState& state,
                           double& readUs);

}  // namespace jlh
