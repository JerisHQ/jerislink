// Windows viewer, D3D11 presenter: which MR02 frame DXGI says reached the
// screen, for FRAME_SHOWN (MRC1 0x28). No Win32 here: the unit test runs it.
//
// Review of #106 r5 (item 1): a Present(0, DXGI_PRESENT_DO_NOT_WAIT) that
// returns S_OK has only queued the frame. It reaches the screen at a later
// refresh, or never: a newer present can replace it in the queue first.
// So a present is only recorded here (its present id, from
// IDXGISwapChain::GetLastPresentCount right after it, and the frame id
// drawn into it), and a frame counts as shown only once
// IDXGISwapChain::GetFrameStatistics names that present id. For a flip
// model swap chain, DXGI_FRAME_STATISTICS::PresentCount is the present id
// of the newest present that reached the screen ("IDXGISwapChain::
// GetLastPresentCount": for flip model, this present id is the value of the
// PresentCount member). A present the statistics skip over (replaced, or
// shown and gone before they were read) is never named, so its frame is
// never claimed; the one they name is newer, and its frame is claimed.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace jl {

// Review of #106 r13 (item 1) and r15: a frame on its way to the screen,
// its MR02 frame id and the stream generation it came in: the UDP session
// the first datagram of the frame was checked against (udptag::View::open,
// checkVideoDatagram). A host that started again numbers its frames from 1
// again, so an id alone can name a frame of the old host process still on
// screen; the generation tells the two apart (hostinfo::frameShownDue).
// fid 0: none.
struct StreamFrame {
    uint64_t fid = 0;
    uint64_t gen = 0;
};
inline bool operator==(const StreamFrame& a, const StreamFrame& b) { return a.fid == b.fid && a.gen == b.gen; }
inline bool operator!=(const StreamFrame& a, const StreamFrame& b) { return !(a == b); }

// The MF H.264 decoder hands a picture back with the sample time it went in
// with, and nothing else of it. So each frame goes in under a decode number
// (submit(): 1, 2, ..., never used twice by one decoder; frame ids repeat
// when the host starts again, decode numbers do not), made into its sample
// time, and its StreamFrame stays here under that number until the picture
// comes out (find()). A number kSlots or more submits old is gone: find()
// says none (fid 0), never another frame's.
class FrameTags {
public:
    static constexpr size_t kSlots = 256;

    uint64_t submit(StreamFrame f) {
        ++seq_;
        slots_[seq_ % kSlots] = Slot{seq_, f};
        return seq_;
    }
    StreamFrame find(uint64_t seq) const {
        if (seq == 0) return {};
        const Slot& s = slots_[seq % kSlots];
        return s.seq == seq ? s.frame : StreamFrame{};
    }

private:
    struct Slot {
        uint64_t seq = 0;
        StreamFrame frame;
    };
    std::array<Slot, kSlots> slots_{};
    uint64_t seq_ = 0;
};

class PresentConfirm {
public:
    static constexpr size_t kSlots = 32;

    // A present that returned S_OK (not occluded): `presentId` from
    // GetLastPresentCount right after it, `fid` and `gen` the frame drawn
    // into it (StreamFrame; fid 0: unknown, not recorded).
    void onPresented(uint32_t presentId, uint64_t fid, uint64_t gen = 0) {
        if (fid == 0) return;
        Slot& s = slots_[presentId % kSlots];
        s.id = presentId;
        s.frame = StreamFrame{fid, gen};
        s.used = true;
        newestId_ = presentId;
        pending_ = true;
    }

    // The newest frame statistics read without error. `statsPresentCount`
    // is DXGI_FRAME_STATISTICS::PresentCount. True when it names a present
    // recorded here whose frame is not the one confirmed already.
    bool onStatistics(uint32_t statsPresentCount) {
        if (!pending_) return false;
        bool newer = false;
        const Slot& s = slots_[statsPresentCount % kSlots];
        if (s.used && s.id == statsPresentCount) {
            if (!namedAny_ || after(statsPresentCount, lastNamed_)) {
                namedAny_ = true;
                lastNamed_ = statsPresentCount;
                ++named_;
            }
            if (s.frame != confirmed_) {
                confirmed_ = s.frame;
                newer = true;
            }
        }
        // Nothing recorded after the one on screen: nothing to wait for.
        if (!after(newestId_, statsPresentCount)) pending_ = false;
        return newer;
    }

    // The newest frame DXGI said reached the screen (0: none yet), and with
    // the generation it came in.
    uint64_t confirmed() const { return confirmed_.fid; }
    StreamFrame confirmedFrame() const { return confirmed_; }
    // A recorded present is newer than any the statistics named: worth
    // reading them again.
    bool pending() const { return pending_; }
    // Review of #106 r6 (item 1): how many times the statistics named a
    // recorded present newer than the one they named before (the same frame
    // drawn again counts too). ConfirmStall reads it: the statistics move.
    uint64_t named() const { return named_; }

    // A new swap chain: its present ids start again. What was confirmed
    // stays confirmed.
    void resetPresents() {
        slots_ = {};
        newestId_ = 0;
        pending_ = false;
        namedAny_ = false;
        lastNamed_ = 0;
    }

private:
    struct Slot {
        uint32_t id = 0;
        StreamFrame frame;
        bool used = false;
    };
    // a is after b, across the 32-bit wrap.
    static bool after(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) > 0; }

    std::array<Slot, kSlots> slots_{};
    uint32_t newestId_ = 0;
    bool pending_ = false;
    StreamFrame confirmed_;
    bool namedAny_ = false;
    uint32_t lastNamed_ = 0;
    uint64_t named_ = 0;
};

// Review of #106 r6 (item 1): a host in follow mode refuses all input, on
// the user's own desktop too, until the viewer says it showed a frame of
// the desktop now on screen. A presenter whose frame statistics never name
// a present (GetFrameStatistics failing, GetLastPresentCount failing, or
// statistics that do not move) would withhold FRAME_SHOWN for good. This
// bounds the wait: frames went to the viewer window while it was the
// foreground window, and the statistics named none of them for kStallMs.
// The viewer then acts on it (confirmRecovery). The host's rule is
// unchanged: input onto a new desktop (the sign-in screen, a UAC prompt)
// still waits for a frame of it to be confirmed on screen.
//
// Hand test of #106 at b3e19f5: with the viewer behind another window
// (not minimized), Present() went on returning S_OK, not
// DXGI_STATUS_OCCLUDED, while the statistics named none of those presents
// (DWM does not have to compose a covered window). After kStallMs the
// viewer left the GPU presenter although nothing was wrong with it. So the
// clock runs only while the viewer window is the foreground window: keys
// go to the window in front, and FRAME_SHOWN held back meanwhile only keeps
// the host refusing (fail-safe). In front again, the clock starts at the
// next present.
class ConfirmStall {
public:
    static constexpr double kStallMs = 3000.0;

    // Whether the viewer window is the foreground window: at each present
    // and each time the presenter is serviced. Leaving the front stops the
    // clock (clear()), and statistics read meanwhile do not start it.
    void foreground(bool inFront) {
        if (inFront == foreground_) return;
        foreground_ = inFront;
        if (!inFront) clear();
    }
    // A present that returned S_OK and was not occluded, at `nowMs`,
    // whether or not it could be recorded in PresentConfirm. Not counted
    // while the window is not in front.
    void onPresent(double nowMs) {
        if (!foreground_) return;
        if (!waiting_) {
            waiting_ = true;
            sinceMs_ = nowMs;
        }
        ++presents_;
    }
    // After the statistics were read: `named` is PresentConfirm::named(),
    // `pending` PresentConfirm::pending(). When they named a newer present,
    // the presents up to it are accounted for and the clock starts again
    // for those after it (if any, and if the window is in front).
    void onStatistics(uint64_t named, bool pending, double nowMs) {
        if (named == named_) return;
        named_ = named;
        waiting_ = pending && foreground_;
        sinceMs_ = nowMs;
        presents_ = 0;
    }
    // The window cannot be seen (minimized, occluded) or the swap chain is
    // gone: nothing it presented can reach the screen, and nothing is owed.
    // The next visible present starts the clock again.
    void clear() {
        waiting_ = false;
        presents_ = 0;
    }
    bool stalled(double nowMs) const { return foreground_ && waiting_ && nowMs - sinceMs_ >= kStallMs; }
    // For the log.
    double waitedMs(double nowMs) const { return waiting_ ? nowMs - sinceMs_ : 0.0; }
    uint64_t presentsWaiting() const { return presents_; }

private:
    bool foreground_ = true;
    bool waiting_ = false;
    double sinceMs_ = 0.0;
    uint64_t named_ = 0;
    uint64_t presents_ = 0;
};

// What the viewer does about a stalled confirmation (review of #106 r6,
// item 1). Only for a host that reads FRAME_SHOWN: any other host needs
// no confirmation, and keeps the hardware presenter. HEVC has no CPU path:
// nothing to move to (a host that reads FRAME_SHOWN streams H.264).
//
// Hand test of #106 at b3e19f5: the CPU presenter draws with GDI
// (BitBlt), and Microsoft's DXGI flip model page says: "After the first
// successful call to IDXGISwapChain1::Present1 on a flip-model swap chain,
// GDI no longer works with the HWND that is associated with that swap
// chain, even after the destruction of the swap chain." Once the GPU
// presenter presented on the viewer window, a CPU presenter on it shows
// nothing (the picture stays as it was), yet would report each frame it
// drew as shown: a FRAME_SHOWN for a frame never on screen. So the CPU
// presenter takes over only a window the GPU presenter never presented
// on; otherwise the session ends (end_session) and says why, and a new
// one starts with a new window.
enum class ConfirmRecovery { none, cpu, end_session, unavailable };

inline ConfirmRecovery confirmRecovery(bool hostReadsFrameShown, bool stalled, bool cpuPathAvailable,
                                       bool windowFlipPresented) {
    if (!hostReadsFrameShown || !stalled) return ConfirmRecovery::none;
    if (!cpuPathAvailable) return ConfirmRecovery::unavailable;
    return windowFlipPresented ? ConfirmRecovery::end_session : ConfirmRecovery::cpu;
}

// Review of #106 r13 (item 2): whether the window has had a flip model
// present, for confirmRecovery() and for the GPU presenter's fallback to
// the CPU presenter on an error (viewer.cpp VideoPipeline::fallbackToCpu).
// GDI stops working on the window at the first Present that succeeds, so
// the mark is set as Present returns any success code (S_OK,
// DXGI_STATUS_OCCLUDED), before the checks after it that can throw (device
// removed, ...): the fallback such a throw leads to must already see it.
// Never cleared: a new swap chain on the same window does not bring GDI
// back.
class FlipPresentMark {
public:
    void onPresentReturned(int32_t hr) {
        if (hr >= 0) presented_ = true;
    }
    bool presented() const { return presented_; }

private:
    bool presented_ = false;
};

// One present in that order: present() (returns its HRESULT), the mark,
// then checks(hr), which may throw. Returns the HRESULT.
template <class Present, class Checks>
int32_t presentAndMark(FlipPresentMark& mark, Present&& present, Checks&& checks) {
    const int32_t hr = static_cast<int32_t>(present());
    mark.onPresentReturned(hr);
    checks(hr);
    return hr;
}

}  // namespace jl
