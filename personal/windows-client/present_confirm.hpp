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

class PresentConfirm {
public:
    static constexpr size_t kSlots = 32;

    // A present that returned S_OK (not occluded): `presentId` from
    // GetLastPresentCount right after it, `fid` the frame drawn into it
    // (0: unknown, not recorded).
    void onPresented(uint32_t presentId, uint64_t fid) {
        if (fid == 0) return;
        Slot& s = slots_[presentId % kSlots];
        s.id = presentId;
        s.fid = fid;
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
        if (s.used && s.id == statsPresentCount && s.fid != confirmed_) {
            confirmed_ = s.fid;
            newer = true;
        }
        // Nothing recorded after the one on screen: nothing to wait for.
        if (!after(newestId_, statsPresentCount)) pending_ = false;
        return newer;
    }

    // The newest frame DXGI said reached the screen (0: none yet).
    uint64_t confirmed() const { return confirmed_; }
    // A recorded present is newer than any the statistics named: worth
    // reading them again.
    bool pending() const { return pending_; }

    // A new swap chain: its present ids start again. What was confirmed
    // stays confirmed.
    void resetPresents() {
        slots_ = {};
        newestId_ = 0;
        pending_ = false;
    }

private:
    struct Slot {
        uint32_t id = 0;
        uint64_t fid = 0;
        bool used = false;
    };
    // a is after b, across the 32-bit wrap.
    static bool after(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) > 0; }

    std::array<Slot, kSlots> slots_{};
    uint32_t newestId_ = 0;
    bool pending_ = false;
    uint64_t confirmed_ = 0;
};

}  // namespace jl
