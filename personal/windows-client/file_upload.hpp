#pragma once

// Paste to the host (F2; H5 for a Windows host): the parts of the viewer
// side that need no Win32, so file_upload_test.cpp can lock them down.
//
// - PasteGate: watches the key events the viewer sends to the host. Its
//   paste key is Cmd+V for a Mac host and Ctrl+V for a Windows host (keys
//   go through as they are then); "Cmd+V" and "the Mac" below mean that key
//   and that host. Shift+Insert and a right-click Paste are never held, nor
//   on a Windows host Ctrl+V with Shift, Alt or Win as well.
//   When a Cmd+V goes out while the Windows clipboard holds files newer than the
//   last upload, it holds the V (the Mac sees no paste yet) and asks the
//   viewer to upload. When the upload ends within 3 s it gives back a Cmd+V
//   to send; later than that, or after focus left, the chip says "Ready,
//   press Cmd+V again" instead, so a late paste never lands elsewhere.
//   While any transfer runs, a Cmd+V with new files is eaten and the chip
//   says so (never a stale paste on the Mac, never a second transfer).
//   While a paste is held or refused, every V press is eaten (a Mac host,
//   Cmd+V, as always). On a Windows host (Ctrl+V) only that V press (its
//   repeats and its up) and a new Ctrl+V are eaten; any other V (Ctrl let
//   go, then V; Win+V) goes out as it is.
//   A new Cmd+V while a paste upload is held, after something other than
//   files was copied (text), goes out at once: the text paste is not eaten,
//   and the held file paste is given up (the chip says the files are on the
//   Mac; Finished::superseded asks the viewer to send the text again).
// - Pacer: token bucket for FileTransferMaxMbps (0 = no cap).
// - Text for the progress chip and the disconnect confirm.
// - ConfirmKeys: keyboard rules of the disconnect confirm.

#include "keymap.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace jl::fileup {

inline constexpr double kPasteHoldMs = 3000.0;
inline constexpr uint16_t kKeyV = 'V';
inline constexpr uint32_t kDefaultMaxMbps = 100;
inline constexpr uint64_t kWindowBytes = 4ull * 1024 * 1024;  // max unacknowledged

class PasteGate {
public:
    // The paste key's modifier: keymap::kWin (Command, a Mac host) or
    // keymap::kCtrl (a Windows host).
    explicit PasteGate(uint16_t pasteModifier = keymap::kWin) { setPasteModifier(pasteModifier); }
    // The host turned out to be another kind (HOST_INFO): a held paste is
    // never sent with the new key, it ends as Late (the chip says Ready).
    void setPasteModifier(uint16_t pasteModifier) {
        const uint16_t m = pasteModifier == keymap::kCtrl ? keymap::kCtrl : keymap::kWin;
        if (m == mod_) return;
        abandon();
        modifiersReleased();
        mod_ = m;
        other_ = m == keymap::kCtrl ? keymap::kWin : keymap::kCtrl;
    }
    uint16_t pasteModifier() const { return mod_; }
    struct Filtered {
        std::vector<keymap::KeyEvent> events;  // what to send to the Mac
        bool startUpload = false;              // a new hold began: start the upload now
        bool refusedBusy = false;              // Cmd+V eaten: files copied, but a transfer runs
    };
    enum class Outcome { None, Paste, Late, Dropped };
    struct Finished {
        Outcome outcome = Outcome::None;
        bool superseded = false;               // a newer non-file copy was pasted during the hold
        std::vector<keymap::KeyEvent> events;  // Cmd+V to send when outcome == Paste
    };

    // eligible() is asked only when a Cmd+V down is about to go out and no
    // hold is running: clipboard has files newer than the last upload and
    // the host can receive them. busy() is asked only after eligible() said
    // yes: a transfer (upload, Send to, Mac->Windows pull) is running. Then
    // the V is eaten, so the Mac never pastes its stale pasteboard, and
    // refusedBusy asks the viewer to say why. Without files (text) or with
    // an old host the Cmd+V passes through as before.
    // passWhileHeld() is asked only for a fresh Cmd+V press while a hold
    // runs: true when the clipboard changed to something other than files
    // since the upload began. That press goes to the Mac (its text paste
    // works) and the held file paste never fires afterwards.
    Filtered filter(const std::vector<keymap::KeyEvent>& in, double nowMs,
                    const std::function<bool()>& eligible, const std::function<bool()>& busy = nullptr,
                    const std::function<bool()>& passWhileHeld = nullptr) {
        Filtered out;
        for (const auto& e : in) {
            if (e.semantic == mod_) cmd_ = e.down;
            else if (e.semantic == other_) ctrl_ = e.down;
            else if (e.semantic == keymap::kAlt) alt_ = e.down;
            else if (e.semantic == keymap::kShift) shift_ = e.down;
            if (e.semantic == kKeyV) {
                if (passing_) {  // this V press went out as it is: so do its repeats and its up
                    if (!e.down) passing_ = false;
                    out.events.push_back(e);
                    continue;
                }
                // On a Windows host only a plain Ctrl+V is the paste key.
                // With Shift, Alt or Win as well it is another shortcut
                // (Ctrl+Shift+V pastes plain text; Ctrl+Alt+V is AltGr+V on
                // some layouts): a fresh press goes out as it is, before,
                // during and after a hold, and leaves the hold alone.
                if (e.down && mod_ == keymap::kCtrl && cmd_ && (shift_ || alt_ || ctrl_) && !swallowUp_) {
                    passing_ = true;
                    out.events.push_back(e);
                    continue;
                }
                if (e.down && holding_ && !refusing_ && cmd_ && !swallowUp_ && passWhileHeld && passWhileHeld()) {
                    late_ = true;  // never paste the files over this newer copy
                    superseded_ = true;
                    passing_ = true;
                    out.events.push_back(e);
                    continue;
                }
                // A repeat of a held press with Shift, Alt or Win added since
                // is still no paste key.
                const bool pasteKey = cmd_ && !(mod_ == keymap::kCtrl && (shift_ || alt_ || ctrl_));
                if (e.down && (holding_ || refusing_)) {
                    // A Mac host (Cmd+V) keeps the gate it always had: every
                    // V press while a paste is held or refused is eaten. On a
                    // Windows host (Ctrl+V) only that press (its repeats; V
                    // is still down, so swallowUp_) and a new paste key press
                    // are eaten: never a second paste. Any other V (Ctrl let
                    // go, then V; Win+V) goes out as it is.
                    if (mod_ != keymap::kCtrl || swallowUp_ || pasteKey) {
                        swallowUp_ = true;
                        continue;
                    }
                    passing_ = true;
                    out.events.push_back(e);
                    continue;
                }
                if (!e.down && refusing_) refusing_ = false;
                if (e.down && pasteKey && eligible && eligible()) {
                    if (busy && busy()) {
                        refusing_ = true;
                        swallowUp_ = true;
                        out.refusedBusy = true;
                        continue;
                    }
                    holding_ = true;
                    late_ = false;
                    superseded_ = false;
                    startMs_ = nowMs;
                    swallowUp_ = true;
                    out.startUpload = true;
                    continue;
                }
                if (!e.down && swallowUp_) {
                    swallowUp_ = false;
                    continue;
                }
            }
            out.events.push_back(e);
        }
        return out;
    }

    // The upload ended. ok: the Mac pasteboard now holds the files.
    Finished finish(bool ok, double nowMs) {
        Finished f;
        if (!holding_) return f;
        holding_ = false;
        f.superseded = superseded_;
        superseded_ = false;
        if (!ok) {
            f.outcome = Outcome::Dropped;
            return f;
        }
        if (late_ || nowMs - startMs_ > kPasteHoldMs) {
            f.outcome = Outcome::Late;
            return f;
        }
        f.outcome = Outcome::Paste;
        // A plain paste key: lift the other modifier if held (on a Mac, the
        // Mac preset re-sends Control after Ctrl+V; on Windows, Win+Ctrl+V
        // is no paste) and put it back afterwards. On a Windows host Shift
        // and Alt pressed during the hold are lifted too: the paste is a
        // plain Ctrl+V.
        const bool liftShift = mod_ == keymap::kCtrl && shift_, liftAlt = mod_ == keymap::kCtrl && alt_;
        if (ctrl_) f.events.push_back({false, other_});
        if (liftShift) f.events.push_back({false, keymap::kShift});
        if (liftAlt) f.events.push_back({false, keymap::kAlt});
        if (!cmd_) f.events.push_back({true, mod_});
        f.events.push_back({true, kKeyV});
        f.events.push_back({false, kKeyV});
        if (!cmd_) f.events.push_back({false, mod_});
        if (liftAlt) f.events.push_back({true, keymap::kAlt});
        if (liftShift) f.events.push_back({true, keymap::kShift});
        if (ctrl_) f.events.push_back({true, other_});
        return f;
    }

    // Focus left the viewer: never paste into whatever has the Mac's focus later.
    void abandon() {
        if (holding_) late_ = true;
    }
    // All modifiers were released on the Mac (focus loss, disconnect).
    void modifiersReleased() {
        cmd_ = false;
        ctrl_ = false;
        alt_ = false;
        shift_ = false;
        swallowUp_ = false;
        refusing_ = false;
        passing_ = false;
    }
    bool holding() const { return holding_; }

private:
    uint16_t mod_ = keymap::kWin;     // the paste key's modifier
    uint16_t other_ = keymap::kCtrl;  // lifted around the paste key when held
    bool cmd_ = false;   // mod_ is down
    bool ctrl_ = false;  // other_ is down
    bool alt_ = false;   // Alt is down
    bool shift_ = false; // Shift is down
    bool holding_ = false;
    bool refusing_ = false;  // a busy refusal ate this V down; eat its repeats too
    bool late_ = false;
    bool superseded_ = false;  // a text Cmd+V went out during this hold
    bool passing_ = false;     // the V now down was passed through; let its repeats and up pass too
    bool swallowUp_ = false;
    double startMs_ = 0.0;
};

// Token bucket: bytes per ms from Mbps, at most 50 ms of burst.
class Pacer {
public:
    explicit Pacer(uint32_t maxMbps = kDefaultMaxMbps) : mbps_(maxMbps) {}
    void setMbps(uint32_t mbps) { mbps_ = mbps; }
    uint32_t mbps() const { return mbps_; }
    // How long to wait before sending `bytes` at nowMs, then counts them as sent.
    double delayMs(uint64_t bytes, double nowMs) {
        if (mbps_ == 0) return 0.0;
        const double bytesPerMs = mbps_ * 1000.0 / 8.0;  // 1 Mbps = 125 bytes/ms
        if (!started_) {
            started_ = true;
            nextMs_ = nowMs;
        }
        nextMs_ = std::max(nextMs_, nowMs - kBurstMs);
        const double wait = std::max(0.0, nextMs_ - nowMs);
        nextMs_ += static_cast<double>(bytes) / bytesPerMs;
        return wait;
    }

private:
    static constexpr double kBurstMs = 50.0;
    uint32_t mbps_;
    bool started_ = false;
    double nextMs_ = 0.0;
};

// Decimal units, like Finder and Explorer's copy dialogs: "512 B", "12 KB",
// "85 MB", "1.2 GB" (one decimal under 10, none above).
inline std::string formatBytes(uint64_t n) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    if (n < 1000) return std::to_string(n) + " B";
    double v = static_cast<double>(n);
    int u = 0;
    while (v >= 1000.0 && u < 4) {
        v /= 1000.0;
        ++u;
    }
    char buf[32];
    if (v < 9.95) std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[u]);
    else std::snprintf(buf, sizeof(buf), "%.0f %s", v, units[u]);
    return buf;
}

// Same unit for both numbers: "1.2 / 4.0 GB".
inline std::string formatPair(uint64_t done, uint64_t total) {
    const std::string t = formatBytes(total);
    const auto space = t.find(' ');
    const std::string unit = t.substr(space + 1);
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double div = 1.0;
    for (const char* u : units) {
        if (unit == u) break;
        div *= 1000.0;
    }
    char buf[48];
    if (div == 1.0) {
        std::snprintf(buf, sizeof(buf), "%llu / %s", static_cast<unsigned long long>(done), t.c_str());
    } else {
        const double totalV = static_cast<double>(total) / div;
        const double doneV = std::min(static_cast<double>(done), static_cast<double>(total)) / div;
        if (totalV < 9.95) std::snprintf(buf, sizeof(buf), "%.1f / %s", doneV, t.c_str());
        else std::snprintf(buf, sizeof(buf), "%.0f / %s", doneV, t.c_str());
    }
    return buf;
}

inline std::string plural(uint64_t n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

// UTF-8 "↑ 3 files · 1.2 / 4.0 GB · 85 MB/s". Rate 0 is left out.
inline std::string chipText(uint64_t files, uint64_t done, uint64_t total, uint64_t bytesPerSec) {
    std::string s = "\xE2\x86\x91 " + plural(files, "file", "files") + " \xC2\xB7 " + formatPair(done, total);
    if (bytesPerSec > 0) s += " \xC2\xB7 " + formatBytes(bytesPerSec) + "/s";
    return s;
}

// The words for the host: "Mac" or "Windows PC", its paste key and its file
// manager (H5: a Windows host).
struct HostWords {
    const char* name;
    const char* pasteKey;
    const char* fileManager;
};
inline HostWords hostWords(bool windowsHost) {
    return windowsHost ? HostWords{"Windows PC", "Ctrl+V", "Explorer"} : HostWords{"Mac", "Cmd+V", "Finder"};
}

// F5b: a Finder "Send to JerisLink" push coming into this PC (on a Windows
// host, Explorer's Send to; "from Windows" there, so 120 files of GBs still
// fit the chip on one line).
inline std::string chipTextReceive(uint64_t files, uint64_t done, uint64_t total, bool windowsHost = false) {
    return "\xE2\x86\x93 " + plural(files, "file", "files") + (windowsHost ? " from Windows" : " from the Mac") +
           " \xC2\xB7 " + formatPair(done, total);
}

inline std::string receivedText(uint64_t files) {
    return "Received " + plural(files, "file", "files") + " in Downloads\\JerisLink";
}

// Cmd+V with copied files while a transfer runs: nothing is pasted on the Mac.
inline std::string pasteBusy(bool windowsHost = false) {
    return std::string("A transfer is running. Wait or cancel it in Files, then press ") +
           hostWords(windowsHost).pasteKey + " again.";
}

// The chip after a paste upload: pasted, ready (the upload took over 3 s or
// focus left: press the key again), failed.
inline std::string pastedText(uint64_t files, bool windowsHost = false) {
    return "Pasted " + plural(files, "file", "files") + " on the " + hostWords(windowsHost).name;
}
inline std::string pasteReadyText(bool windowsHost = false) {
    return std::string("Ready, press ") + hostWords(windowsHost).pasteKey + " again";
}
inline std::string pasteFailedText(bool windowsHost = false) {
    return std::string("Paste to the ") + hostWords(windowsHost).name + " failed";
}

// The host's Send to push (F5b; H5 on a Windows host) failed, and a paste of
// the host's copied files into this PC failed (F3).
inline std::string receiveFailedText(bool windowsHost = false) {
    const HostWords w = hostWords(windowsHost);
    return std::string("Receiving from the ") + w.name + " failed \xE2\x80\x94 send again from " + w.fileManager;
}
inline std::string pullFailedText(bool windowsHost = false) {
    return windowsHost ? "Paste from the Windows PC failed \xE2\x80\x94 copy there and try again"
                       : "Paste from the Mac failed \xE2\x80\x94 copy on the Mac and try again";
}

// A text Cmd+V went out while a file paste upload ran: the files are not
// pasted over that newer copy.
inline std::string pasteSuperseded() {
    return "Files not pasted: you copied something newer. Copy the files again to paste them.";
}

inline std::string confirmTitle() { return "File transfer in progress"; }

// {n} = files not finished; bytes like the chip. F2 has uploads only, so the
// destination is always the host.
inline std::string confirmBody(uint64_t filesLeft, uint64_t done, uint64_t total, bool windowsHost = false) {
    return std::to_string(filesLeft) + " file(s) are still transferring (" + formatBytes(std::min(done, total)) +
           " of " + formatBytes(total) +
           "). If you disconnect now, the transfer stops and unfinished files are removed from the " +
           hostWords(windowsHost).name + ". Files that already finished are kept.";
}

// Same, while Explorer is pasting Mac files into this PC (F3). Explorer
// owns the files it writes; the viewer only stops feeding them.
inline std::string confirmBodyPull(uint64_t filesLeft, uint64_t done, uint64_t total) {
    return std::to_string(filesLeft) + " file(s) are still being pasted into this PC (" + formatBytes(std::min(done, total)) +
           " of " + formatBytes(total) +
           "). If you disconnect now, the paste stops and Explorer reports the unfinished files. "
           "Files that already finished are kept.";
}

inline std::string confirmBodyPush(uint64_t filesLeft, uint64_t done, uint64_t total, bool windowsHost = false) {
    return std::to_string(filesLeft) + " file(s) from the " + hostWords(windowsHost).name +
           " are still arriving in Downloads\\JerisLink (" +
           formatBytes(std::min(done, total)) + " of " + formatBytes(total) +
           "). If you disconnect now, the unfinished file is removed. Files that already arrived are kept.";
}

// Disconnect confirm keys. Keep is the default; Esc and Enter keep;
// "Disconnect and remove" needs Tab (or an arrow) to it, then Space.
class ConfirmKeys {
public:
    enum class Button { Keep, Disconnect };
    enum class Action { None, Keep, Disconnect };
    void reset() { focus_ = Button::Keep; }
    Button focus() const { return focus_; }
    // vk: Windows virtual-key code (keymap::vk values).
    Action key(uint32_t vk) {
        switch (vk) {
        case keymap::vk::Escape:
        case keymap::vk::Return:
            return Action::Keep;
        case keymap::vk::Tab:
        case keymap::vk::Left:
        case keymap::vk::Right:
            focus_ = focus_ == Button::Keep ? Button::Disconnect : Button::Keep;
            return Action::None;
        case keymap::vk::Space:
            return focus_ == Button::Keep ? Action::Keep : Action::Disconnect;
        default:
            return Action::None;
        }
    }

private:
    Button focus_ = Button::Keep;
};

}  // namespace jl::fileup
