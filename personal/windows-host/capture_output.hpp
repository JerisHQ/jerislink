// JerisLink Windows host: which DXGI output --capture dda duplicates, the
// names of the DXGI errors capture logs, and the wait before capture opens
// again after it failed (2026-11-29).
//
// On win01 (Hyper-V) the primary screen's desktop is composed at about 27
// frames a second, so no capture of it gets past that; a virtual display
// (Parsec VDD, a second adapter's output \\.\DISPLAY2) is composed at about
// 57, and duplication read it at 55 fps, 1.8 ms a frame. --capture-output
// names the output to duplicate, and capture keeps to that output, and to
// the monitor it was shown on, after that (OutputChoice); without it, to
// the output DDA first opened in the stream (review of #100 r2). Portable:
// host_test.cpp and capture_rotation_test.cpp check it on any platform.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jlh {

inline std::string upperAscii(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return s;
}

// --capture-output: an index into the outputs in DXGI's order (every
// adapter's outputs, adapter by adapter), or a GDI device name.
struct OutputSpec {
    enum class Kind { First, Index, Name };
    Kind kind = Kind::First;  // no --capture-output: what the host always did
    int index = 0;            // Kind::Index
    std::string name;         // Kind::Name, upper case: "\\.\DISPLAY2"
};

constexpr int kMaxOutputIndex = 63;

// "0" to "63" (no sign, no leading zero), or "\\.\DISPLAYn" / "DISPLAYn"
// with n from 1, any case. False for anything else.
inline bool parseOutputSpec(const std::string& s, OutputSpec& out) {
    auto digits = [](const std::string& d) {
        if (d.empty() || d.size() > 3 || d[0] == '0') return false;
        return std::all_of(d.begin(), d.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    if (s == "0" || digits(s)) {
        const int n = std::stoi(s);
        if (n > kMaxOutputIndex) return false;
        out = OutputSpec{OutputSpec::Kind::Index, n, {}};
        return true;
    }
    std::string u = upperAscii(s);
    const std::string prefix = "\\\\.\\";
    if (u.compare(0, prefix.size(), prefix) == 0) u.erase(0, prefix.size());
    if (u.compare(0, 7, "DISPLAY") != 0 || !digits(u.substr(7))) return false;
    out = OutputSpec{OutputSpec::Kind::Name, 0, prefix + u};
    return true;
}

// What the log says the host was asked for.
inline std::string outputSpecText(const OutputSpec& s) {
    switch (s.kind) {
    case OutputSpec::Kind::Index: return "index " + std::to_string(s.index);
    case OutputSpec::Kind::Name: return s.name;
    default: return "first";
    }
}

// "0x1a2b": a LUID, or any number, in hex for the log.
inline std::string luidText(uint64_t v) {
    const char* digits = "0123456789abcdef";
    std::string s;
    do {
        s.insert(s.begin(), digits[v & 15]);
        v >>= 4;
    } while (v);
    return "0x" + s;
}

// The monitor a GDI source is shown on: the target of an active display
// path, as QueryDisplayConfig has it (2026-11-30, review of #86 r2). A GDI
// name (\\.\DISPLAY2) names a source, and an adapter LUID an adapter; on
// the same adapter the same source can be put on another monitor.
//
// The target LUID and id name the connector (the output end), not what is
// plugged into it (review of #86 r3). The monitor on it is known only by
// its device path, the monitor's PnP device interface (review of #86 r4):
// "\\?\DISPLAY#PSCCDD0#4&2c3d&0&UID4357#{...}". A target with an empty path
// names no monitor (target_identity=none) and is never pinned or opened
// again, whatever else it has.
//
// The EDID manufacturer and product codes (edidManufactureId and
// edidProductCodeId, valid only with flags.edidIdsValid) name a model, not
// one monitor: on the same connector another monitor of that model gives
// the same codes. They are kept and compared too, so a target whose path
// stays while its codes change is not the same, but they never stand in
// for the path. DISPLAYCONFIG_TARGET_DEVICE_NAME has no serial number, and
// the ways Windows gives one (the EDID stored with the monitor's device,
// WMI's WmiMonitorID) start from that same monitor device, so with no path
// there is no serial either. connectorInstance and outputTechnology
// describe the connector, as the target id does; monitorFriendlyDeviceName
// is a display name. None of them says which monitor.
//
// The path itself is the model plus the connector (its instance ends in
// the target id, UID4357), so two monitors of one model swapped on one
// connector most likely give the same path and are taken as the same.
struct DisplayTarget {
    uint64_t adapterLuid = 0;  // DISPLAYCONFIG_PATH_TARGET_INFO.adapterId
    uint32_t id = 0;           // .id: the target (connector) on that adapter
    std::string monitor;       // DISPLAYCONFIG_TARGET_DEVICE_NAME.monitorDevicePath, maybe empty
    bool edidIds = false;           // .flags.edidIdsValid
    // .edidManufactureId as Windows gives it, the EDID's two bytes swapped
    // ("MSH" is 0x3668 in the EDID, 0x6836 here); 0 without edidIds.
    uint16_t edidManufacturer = 0;
    uint16_t edidProduct = 0;       // .edidProductCodeId; 0 without edidIds
};

// Whether the target says which monitor is on it: a device path. Without
// one (forced, a driver that gives no monitor device, or EDID codes only)
// it is a connector with any monitor of that model, or any monitor, or
// none, on it.
inline bool identifiesMonitor(const DisplayTarget& t) { return !t.monitor.empty(); }

// The same target with the same monitor on it: the same device path
// (case-blind) and the same EDID ids, or both without. False when either
// target has no device path.
inline bool sameTarget(const DisplayTarget& a, const DisplayTarget& b) {
    return identifiesMonitor(a) && identifiesMonitor(b) && a.adapterLuid == b.adapterLuid && a.id == b.id &&
           upperAscii(a.monitor) == upperAscii(b.monitor) && a.edidIds == b.edidIds &&
           a.edidManufacturer == b.edidManufacturer && a.edidProduct == b.edidProduct;
}

// 0x1c3d4:4357 monitor="\\?\DISPLAY#..." edid=0x...:0x... (the two codes as
// Windows gives them, in hex; edid=none without), and with no path:
// 0x1c3d4:4357 monitor="" edid=... target_identity=none
inline std::string targetText(const DisplayTarget& t) {
    std::string s = luidText(t.adapterLuid) + ":" + std::to_string(t.id) + " monitor=\"" + t.monitor + "\" edid=";
    s += t.edidIds ? luidText(t.edidManufacturer) + ":" + luidText(t.edidProduct) : std::string("none");
    if (!identifiesMonitor(t)) s += " target_identity=none";
    return s;
}

// Two reads of a target that say the same: every field alike, the device
// path case-blind. Unlike sameTarget() also true for two targets that name
// no monitor: it says nothing changed, not which monitor is there.
inline bool equalTarget(const DisplayTarget& a, const DisplayTarget& b) {
    return a.adapterLuid == b.adapterLuid && a.id == b.id && upperAscii(a.monitor) == upperAscii(b.monitor) &&
           a.edidIds == b.edidIds && a.edidManufacturer == b.edidManufacturer && a.edidProduct == b.edidProduct;
}

// The same targets, in any order.
inline bool equalTargets(const std::vector<DisplayTarget>& a, const std::vector<DisplayTarget>& b) {
    if (a.size() != b.size()) return false;
    std::vector<bool> used(b.size(), false);
    for (const DisplayTarget& t : a) {
        size_t i = 0;
        while (i < b.size() && (used[i] || !equalTarget(t, b[i]))) ++i;
        if (i == b.size()) return false;
        used[i] = true;
    }
    return true;
}

// The same monitors, in any order: each target of `a` sameTarget() as its
// own one of `b` (review of #100 r6). False when a target on either side
// names no monitor: the same adapter and target id is only the same
// connector, and another monitor on it would pass.
inline bool sameTargets(const std::vector<DisplayTarget>& a, const std::vector<DisplayTarget>& b) {
    if (a.size() != b.size()) return false;
    std::vector<bool> used(b.size(), false);
    for (const DisplayTarget& t : a) {
        size_t i = 0;
        while (i < b.size() && (used[i] || !sameTarget(t, b[i]))) ++i;
        if (i == b.size()) return false;
        used[i] = true;
    }
    return true;
}

// One DXGI output, in enumeration order.
struct OutputEntry {
    std::string adapter;  // the adapter's description
    std::string device;   // "\\.\DISPLAY1"
    bool attached = false;
    int left = 0, top = 0, width = 0, height = 0;  // DesktopCoordinates
    uint64_t adapterLuid = 0;  // the adapter's LUID: HighPart << 32 | LowPart
    // The monitors this output's source is shown on (attachTargets()):
    // none while it is shown on none or they could not be read, more than
    // one when it is cloned.
    std::vector<DisplayTarget> targets = {};
};

// One active display path: its GDI source (viewGdiDeviceName) and target.
struct DisplayPath {
    std::string source;  // "\\.\DISPLAY2"
    DisplayTarget target;
};

// The targets of the active paths whose source is GDI device `device` (one
// name, one source, on the whole system), case-blind.
inline std::vector<DisplayTarget> targetsOf(const std::string& device, const std::vector<DisplayPath>& paths) {
    std::vector<DisplayTarget> t;
    for (const DisplayPath& p : paths)
        if (!device.empty() && upperAscii(p.source) == upperAscii(device)) t.push_back(p.target);
    return t;
}

// Gives each output the targets of the active paths whose source it is.
inline void attachTargets(std::vector<OutputEntry>& outs, const std::vector<DisplayPath>& paths) {
    for (OutputEntry& o : outs) o.targets = targetsOf(o.device, paths);
}

// The position in `outs` of the output `spec` names, or -1. First: the
// first output (the first output of the first adapter that has one, as
// before --capture-output). Name: case-blind.
inline int matchOutput(const std::vector<OutputEntry>& outs, const OutputSpec& spec) {
    switch (spec.kind) {
    case OutputSpec::Kind::First: return outs.empty() ? -1 : 0;
    case OutputSpec::Kind::Index: return spec.index >= 0 && size_t(spec.index) < outs.size() ? spec.index : -1;
    case OutputSpec::Kind::Name: {
        OutputSpec mine;
        for (size_t i = 0; i < outs.size(); ++i)
            if (parseOutputSpec(outs[i].device, mine) && mine.kind == OutputSpec::Kind::Name && mine.name == spec.name)
                return int(i);
        return -1;
    }
    }
    return -1;
}

// For the log and the dda.no_output error, one output after another:
// 0=\\.\DISPLAY1 "Microsoft Basic Render Driver" 0,0 1920x1080 luid=0x1a2b
// target=0x1a2b:4352 monitor="\\?\DISPLAY#..." edid=0x...:0x...; ...
// ("target=none" when shown on no monitor, one target= per monitor when
// cloned, target_identity=none after a target that names no monitor).
inline std::string describeOutputs(const std::vector<OutputEntry>& outs) {
    if (outs.empty()) return "none";
    std::string s;
    for (size_t i = 0; i < outs.size(); ++i) {
        const OutputEntry& o = outs[i];
        if (i) s += "; ";
        s += std::to_string(i) + "=" + o.device + " \"" + o.adapter + "\" " + std::to_string(o.left) + "," +
             std::to_string(o.top) + " " + std::to_string(o.width) + "x" + std::to_string(o.height) +
             " luid=" + luidText(o.adapterLuid);
        if (o.targets.empty()) s += " target=none";
        for (const DisplayTarget& t : o.targets) s += " target=" + targetText(t);
        if (!o.attached) s += " detached";
    }
    return s;
}

// The output capture keeps to across reopens.
//
// --capture-output (2026-11-29, review of #86): the output it names is
// looked up by index or name once, on the first open that finds it, and
// pinned: from then on capture opens only that output, known by its GDI
// device name on an adapter with the same LUID, wherever DXGI lists it now,
// and fails with dda.no_output while it is not there (the caller waits and
// tries again). Before, every reopen looked the index up again: with
// --capture-output 1, once \\.\DISPLAY2 was removed the next output
// (\\.\DISPLAY3) took index 1 and was streamed instead, and the pointer
// followed it.
//
// The name and LUID still let through the same source put on another
// monitor of the same adapter (2026-11-30, review of #86 r2). So the pin
// holds the monitor too: the one target the output was shown on when it was
// pinned (DisplayTarget: target LUID, target id, monitor device path, EDID
// ids). An output is pinned only while it is shown on exactly one monitor
// that its target identifies (identifiesMonitor(): a device path; reviews
// of #86 r3 and r4), and opened again only while it is shown on exactly
// that one; on none, on another, on more than one (cloned), or on a target
// that does not say which monitor is on it, the open fails with
// dda.no_output and the caller waits and tries again. That pin lasts until
// set() (the host sets it once, so until the host exits).
//
// Without --capture-output (review of #100 r2): the first open takes the
// first output, as before, and the output DDA opened is pinned (opened())
// for the rest of the stream. Before, every reopen took whatever output DXGI
// listed first: after a rotation, which loses the duplication, DXGI can
// list the outputs in another order, or the rotated one late, and the
// stream went on with another monitor. Now a reopen takes only the pinned
// output, wherever it is listed, and fails with dda.no_output while it is
// not there; Auto's GDI fallback captures that output too (autoFallback()),
// never the primary screen in its place. The pin is the adapter LUID and
// the GDI device name, and the monitor as above when the output was shown
// on exactly one that its target identifies. When it was not, the default
// must still stream there, where --capture-output would refuse; review of
// #100 r5: the pin then holds the targets as they were read (a cloned
// output: each of its targets), and a reopen takes the output only on the
// same monitors (review of #100 r6: sameTargets(), each target with its
// device path). When none were read (the display paths could not be read,
// or none had the device as its source), or (r6) one of them names no
// monitor (no device path: the adapter and target id are only a connector,
// and another monitor on it passes them, EDID codes and all), nothing in
// the pin says which monitor the stream was on, and no later read can tell
// it from a device of the same name on another monitor at the same place
// and size: every reopen in that stream fails, DDA with
// dda.output_unverified and GDI with gdi.output_unverified (gdiNoOutput()),
// and no frame comes until newStream(). Before r5, such a pin was the LUID
// and device name only, and after a loss (a rotation, a desktop switch) a
// device of that name on another monitor passed both; before r6 a pin on a
// target with no device path passed the same adapter and target id
// (equalTargets()). A virtual display (a Hyper-V-like VM's display, a
// virtual display driver's) is no such target when Windows gives its
// monitor a device path and EDID codes: its stream pins that monitor, and
// a reopen after a rotation or a loss takes it only while Windows reports
// the same adapter and target with the same device path and EDID codes
// again. HMONITOR is not part of it: it is a handle Windows may give out
// again after a display change, not a name for the monitor. newStream()
// forgets this pin (the host calls it when a new session starts:
// planSession()), so the next viewer's stream starts again on the first
// output as it is then. One thread at a time.
class OutputChoice {
public:
    void set(const OutputSpec& spec) {
        spec_ = spec;
        unpin();
    }
    const OutputSpec& spec() const { return spec_; }
    bool pinned() const { return pinned_; }
    // Review of #100 r5: the pin holds the monitors the output was shown on
    // (a target or more), so a reopen can tell whether it is still there.
    // False while nothing is pinned, and for a First pin made while none
    // was read or (review of #100 r6) while one of its targets named no
    // monitor (identifiesMonitor()): find() then never finds it, until
    // newStream().
    bool knowsMonitors() const {
        return pinned_ && !targets_.empty() && std::all_of(targets_.begin(), targets_.end(), identifiesMonitor);
    }

    // A new stream (review of #100 r2): without --capture-output, the next
    // open takes the first output again. A named output stays pinned.
    void newStream() {
        if (spec_.kind == OutputSpec::Kind::First) unpin();
    }

    // The position in `outs` to open, or -1. Pins the output a
    // --capture-output spec names the first time it is there on one monitor
    // that is known. Once pinned: find().
    int pick(const std::vector<OutputEntry>& outs) {
        if (pinned_) return find(outs);
        const int i = matchOutput(outs, spec_);
        if (i < 0 || spec_.kind == OutputSpec::Kind::First) return i;  // First: pinned by opened()
        const OutputEntry& e = outs[size_t(i)];
        // Which monitor is not clear: the next open looks again.
        if (e.targets.size() != 1 || !identifiesMonitor(e.targets[0])) return -1;
        pin(e);
        return i;
    }

    // DDA opened `e` (review of #100 r2): without --capture-output, the
    // stream keeps to it from now on.
    void opened(const OutputEntry& e) {
        if (pinned_ || spec_.kind != OutputSpec::Kind::First) return;
        pin(e);
    }

    // Where the pinned output is in `outs` now, or -1: not pinned, or not
    // there as it was pinned, or (review of #100 r5, r6) pinned with no
    // monitor known (knowsMonitors()).
    int find(const std::vector<OutputEntry>& outs) const {
        if (!knowsMonitors()) return -1;
        for (size_t i = 0; i < outs.size(); ++i) {
            const OutputEntry& e = outs[i];
            if (e.adapterLuid != luid_ || upperAscii(e.device) != device_) continue;
            // On the same monitors as when pinned, every one (one with
            // --capture-output). sameTargets() is false for a target that
            // does not say which monitor is on it, as well as for another
            // monitor (review of #100 r6: before, a pin with no monitor
            // took the same adapter and target id, equalTargets()).
            if (sameTargets(e.targets, targets_)) return int(i);
        }
        return -1;
    }

    // The error for a pick() that returned -1. Before the pin, targets=N
    // when the output the spec names is there but on N monitors, not one,
    // and targets=1 target_identity=none when on one whose target does not
    // say which monitor it is. After it, have= shows each target as it is
    // now (target_identity=none on such a target). First: "dda.no_output"
    // when there is no output at all, with pinned= once one was opened, and
    // dda.output_unverified (review of #100 r5) once pinned with no monitor
    // known: find() never finds that pin.
    std::string missing(const std::vector<OutputEntry>& outs) const {
        if (spec_.kind == OutputSpec::Kind::First && !pinned_) return "dda.no_output";
        std::string s = std::string(pinned_ && !knowsMonitors() ? "dda.output_unverified" : "dda.no_output") +
                        " want=" + outputSpecText(spec_);
        if (pinned_) s += " pinned=" + pinText();
        else if (const int i = matchOutput(outs, spec_); i >= 0) {
            const std::vector<DisplayTarget>& t = outs[size_t(i)].targets;
            s += " targets=" + std::to_string(t.size());
            if (t.size() == 1 && !identifiesMonitor(t[0])) s += " target_identity=none";
        }
        return s + " have=" + describeOutputs(outs);
    }

    // \\.\DISPLAY2 luid=0x1a2b target=0x1a2b:4357 monitor="\\?\DISPLAY#..."
    // edid=none; without the monitor (First, see above) each target pinned,
    // as describeOutputs() has them, or target=unknown when none was read;
    // "" while nothing is pinned.
    std::string pinText() const {
        if (!pinned_) return std::string();
        std::string s = device_ + " luid=" + luidText(luid_);
        if (targets_.empty()) return s + " target=unknown";
        for (const DisplayTarget& t : targets_) s += " target=" + targetText(t);
        return s;
    }

private:
    // The pin keeps `e`'s targets as read (with --capture-output exactly
    // one, which identifies its monitor).
    void pin(const OutputEntry& e) {
        pinned_ = true;
        device_ = upperAscii(e.device);
        luid_ = e.adapterLuid;
        targets_ = e.targets;
    }
    void unpin() {
        pinned_ = false;
        device_.clear();
        luid_ = 0;
        targets_.clear();
    }

    OutputSpec spec_;
    bool pinned_ = false;
    std::string device_;  // upper case
    uint64_t luid_ = 0;
    // As read when pinned; empty: none was read (First only), and a target
    // with no device path (First only) knows no monitor either.
    std::vector<DisplayTarget> targets_;
};

// What the stream does when the viewer session it serves changes (review
// of #100 r3, point 2). A session it did not serve before (newSession) is
// the first one, one after the stream went idle, or a takeover: another
// viewer's session while it was streaming. Each is a new stream for
// capture's output choice too: without --capture-output capture closes,
// OutputChoice::newStream() forgets the output the last viewer's stream
// had, and the next open takes the first output as it is then
// (restartCapture). Before, only a stream that went idle did that, so a
// takeover went on with the last viewer's pin, and while that output was
// gone the new viewer waited for it for good (dda.no_output). With
// --capture-output the named output stays pinned and capture stays open.
struct SessionPlan {
    bool newSession = false;
    bool takeover = false;        // newSession while streaming to another session
    bool restartCapture = false;  // close capture and newStream() before the next open
};

inline SessionPlan planSession(bool streaming, uint64_t servedGeneration, uint64_t generation,
                               const OutputSpec& spec) {
    SessionPlan p;
    p.newSession = !streaming || generation != servedGeneration;
    p.takeover = p.newSession && streaming;
    p.restartCapture = p.newSession && spec.kind == OutputSpec::Kind::First;
    return p;
}

// The DXGI and Win32 results capture meets, by name, for the log; nullptr
// for any other.
inline const char* dxgiErrorName(uint32_t hr) {
    switch (hr) {
    case 0x887A0001u: return "invalid_call";
    case 0x887A0002u: return "not_found";
    case 0x887A0004u: return "unsupported";
    case 0x887A0005u: return "device_removed";
    case 0x887A0006u: return "device_hung";
    case 0x887A0007u: return "device_reset";
    case 0x887A0022u: return "not_currently_available";
    case 0x887A0026u: return "access_lost";
    case 0x887A0027u: return "wait_timeout";
    case 0x887A0028u: return "session_disconnected";
    case 0x80070005u: return "access_denied";
    case 0x80070057u: return "invalid_arg";
    case 0x8007000Eu: return "out_of_memory";
    default: return nullptr;
    }
}

// The wait before capture opens again after it failed to open or was lost
// (ACCESS_LOST on a mode change or a desktop switch, the output gone, the
// device removed): 100 ms after the first failure, doubling to at most 1 s
// (the wait before was 1 s after a failed open and 100 ms after a loss,
// with no limit on how often a loss could follow an open), until a frame
// comes again. The log gets the first failure, every failure with another
// error than the one logged last, and then the 2nd, 4th, 8th... in a row.
// One thread only.
class ReopenBackoff {
public:
    static constexpr std::chrono::milliseconds kFirst{100}, kMax{1000};

    // One more failure; the wait before the next open.
    std::chrono::milliseconds failed(const std::string& error) {
        ++failures_;
        logNow_ = error != logged_ || (failures_ & (failures_ - 1)) == 0;
        if (logNow_) logged_ = error;
        const auto wait = std::min<std::chrono::milliseconds::rep>(
            kMax.count(), kFirst.count() << std::min<uint64_t>(failures_ - 1, 10));
        return std::chrono::milliseconds(wait);
    }

    // Whether the failure failed() just counted goes to the log.
    bool shouldLog() const { return logNow_; }
    // Failures in a row.
    uint64_t failures() const { return failures_; }

    // A frame came: the next failure waits kFirst again and is logged.
    void succeeded() {
        failures_ = 0;
        logged_.clear();
        logNow_ = false;
    }

private:
    uint64_t failures_ = 0;
    std::string logged_;
    bool logNow_ = false;
};

// Auto capture once DDA has opened (review of #100): what a later DDA open
// that fails does. Right after a mode change (a rotation among them)
// DuplicateOutput can fail for a moment (E_ACCESSDENIED, DXGI_ERROR_UNSUPPORTED,
// the output not listed yet), and GDI, the slower capture, would then stay
// until a probe (before review of #100 r2 it also took the primary screen,
// which may be another monitor than the one DDA had). So the open fails
// instead (retryDda(): the caller opens again after its ReopenBackoff wait,
// DDA first), kRetries times in a row (100 + 200 + 400 + 800 + 1000 ms of
// waits); only then does Auto open GDI, on the output DDA had
// (autoFallback()). On that GDI a DDA probe is due
// kFirstProbe after the GDI open, twice as long after each later one (at
// most kMaxProbe): acquire() then reports an error, so the caller opens
// again and DDA is tried first. DDA opening ends all of it. Before DDA
// ever opened (a VM or a session with no duplication) Auto opens GDI at
// once and stays on it, as before; so does a lasting DDA failure
// (ScreenCapture's ddaUnusable_), which never reaches this. One thread.
class DdaRecovery {
public:
    static constexpr int kRetries = 5;
    static constexpr std::chrono::milliseconds kFirstProbe{2000}, kMaxProbe{32000};

    // DDA opened.
    void ddaOpened() {
        worked_ = true;
        failures_ = 0;
        probeWait_ = std::chrono::milliseconds{0};
        probeAt_.reset();
    }

    // A DDA open in Auto mode failed: true when open() fails (DDA is tried
    // again on the next open), false when it opens GDI.
    bool retryDda() {
        if (!worked_ || failures_ >= kRetries) return false;
        ++failures_;
        return true;
    }

    // Auto opened GDI at time now. Once DDA has worked, the next probe is due.
    void gdiOpened(std::chrono::steady_clock::time_point now) {
        if (!worked_) return;
        probeWait_ = probeWait_.count() == 0 ? kFirstProbe : std::min(probeWait_ * 2, kMaxProbe);
        probeAt_ = now + probeWait_;
    }

    // On GDI: true once DDA is to be tried again.
    bool probeDue(std::chrono::steady_clock::time_point now) const { return probeAt_ && now >= *probeAt_; }

    bool worked() const { return worked_; }
    int failures() const { return failures_; }  // failed DDA opens retried since DDA last opened
    std::chrono::milliseconds probeWait() const { return probeWait_; }  // 0: no probe

private:
    bool worked_ = false;
    int failures_ = 0;
    std::chrono::milliseconds probeWait_{0};
    std::optional<std::chrono::steady_clock::time_point> probeAt_;
};

// What Auto opens when DDA did not open (review of #100 r2): the open
// fails so the caller tries DDA again (DdaRecovery::retryDda(); not when
// DDA is unusable), or GDI. GDI captures the output the stream had when one
// is pinned (OutputChoice), at its place on the desktop, and the primary
// screen only when none is: DDA never opened (a VM, a session with no
// duplication), or it opened on none in this stream yet. When the pinned
// output is not there the open fails too (gdi.no_output; review of #100
// r5: gdi.output_unverified for a pin that holds no monitor, see
// gdiNoOutput()): the caller waits and tries again, DDA first, and capture
// never moves to another monitor.
struct AutoFallback {
    enum class Kind { RetryDda, GdiPrimary, GdiOutput, NoOutput };
    Kind kind = Kind::GdiPrimary;
    int index = -1;  // GdiOutput: the position in outs
};

inline AutoFallback autoFallback(DdaRecovery& recovery, bool ddaUsable, const OutputChoice& choice,
                                 const std::vector<OutputEntry>& outs) {
    if (ddaUsable && recovery.retryDda()) return {AutoFallback::Kind::RetryDda, -1};
    if (!choice.pinned()) return {AutoFallback::Kind::GdiPrimary, -1};
    const int i = choice.find(outs);
    if (i < 0) return {AutoFallback::Kind::NoOutput, -1};
    return {AutoFallback::Kind::GdiOutput, i};
}

// The error for autoFallback()'s NoOutput: gdi.no_output while the pinned
// output is not there as pinned, and (review of #100 r5)
// gdi.output_unverified when the pin knows no monitor
// (OutputChoice::knowsMonitors()), so no read can show it is there: no GDI
// frame until the next stream.
inline std::string gdiNoOutput(const OutputChoice& choice) {
    return std::string(choice.pinned() && !choice.knowsMonitors() ? "gdi.output_unverified" : "gdi.no_output") +
           " pinned=" + choice.pinText();
}

// A GDI device as Windows has it now (review of #100 r3): where its desktop
// sits, how big it is and its orientation (EnumDisplaySettingsEx; a
// rotation swaps the width and height), and the monitors its source is on
// (QueryDisplayConfig, by GDI device name as attachTargets() gives an
// output its targets). capture.cpp reads it; the checks below decide.
struct GdiOutputState {
    bool present = false;  // the device has a current mode
    int left = 0, top = 0, width = 0, height = 0, orientation = 0;
    std::vector<DisplayTarget> targets = {};
    std::string targetsError;  // the display paths could not be read (targets is empty)
};

inline std::string rectText(int left, int top, int width, int height) {
    return std::to_string(left) + "," + std::to_string(top) + " " + std::to_string(width) + "x" +
           std::to_string(height);
}

// For the log: "target=... target=..." as describeOutputs() has them, or
// "target=none", or why they could not be read.
inline std::string targetsText(const std::vector<DisplayTarget>& t, const std::string& error) {
    if (!error.empty()) return "targets_unread";
    if (t.empty()) return "target=none";
    std::string s;
    for (const DisplayTarget& x : t) s += (s.empty() ? "target=" : " target=") + targetText(x);
    return s;
}

// Whether a read says which monitors the device's source is on (review of
// #100 r4): the display paths were read and at least one active path has
// that device as its source. Without that, GDI cannot tell the pinned
// output from a device of the same name on another monitor at the same
// place and size, so it gives no frame from it.
inline bool gdiTargetsKnown(const std::vector<DisplayTarget>& targets, const std::string& error) {
    return error.empty() && !targets.empty();
}

// GDI on the pinned output (review of #100 r3, point 1): autoFallback() gave
// GdiOutput, and `e` is that output as DXGI listed it, the entry
// OutputChoice::find() matched to the pin: adapter, device name and the
// monitors the pin holds (review of #100 r5: a pin that holds none finds
// nothing, so GDI never gets here with it). `now` is the same device read
// again for GDI, after that list. GDI captures `now`'s rectangle, and only
// when it is `e`'s: the device has a mode, at the same place and size, on the
// same monitors, and both reads said which monitors (gdiTargetsKnown()).
// Review of #100 r4: a read that could not say (the display paths not read, or
// no path from the device) fails the open with gdi.output_unverified; before,
// two such reads passed as the same monitors. Before r3, the BitBlt took
// DXGI's rectangle while the frame check compared with a mode read later, so a
// move between the two reads went unseen and capture kept the old rectangle
// for good; and a device of the same name put on another monitor in the same
// mode passed. "" when they agree; else why not, and the open fails (the
// caller waits, lists the outputs again and finds the pin again, DDA first).
inline std::string gdiOpenCheck(const OutputEntry& e, const std::string& displayConfigError,
                                const GdiOutputState& now) {
    const std::string out = " output=" + e.device;
    if (!now.present) return "gdi.output_lost" + out;
    if (now.left != e.left || now.top != e.top || now.width != e.width || now.height != e.height)
        return "gdi.output_moved" + out + " dxgi=" + rectText(e.left, e.top, e.width, e.height) +
               " gdi=" + rectText(now.left, now.top, now.width, now.height);
    if (!gdiTargetsKnown(e.targets, displayConfigError) || !gdiTargetsKnown(now.targets, now.targetsError))
        return "gdi.output_unverified" + out + " dxgi=" + targetsText(e.targets, displayConfigError) +
               " gdi=" + targetsText(now.targets, now.targetsError);
    if (!equalTargets(e.targets, now.targets))
        return "gdi.output_monitor" + out + " dxgi=" + targetsText(e.targets, displayConfigError) +
               " gdi=" + targetsText(now.targets, now.targetsError);
    return {};
}

// Each GDI frame on that output: `base` is the state gdiOpenCheck() passed
// (the rectangle the BitBlt reads), `now` the device read again after the
// BitBlt. "" when nothing changed; else why the frame is dropped
// (acquire() returns -1 and the caller opens again, which checks it all
// before the next frame): gone, moved, resized or turned, its source on
// other monitors (a same-name device on another monitor, mode and all), or
// (review of #100 r4) the read does not say which monitors
// (gdiTargetsKnown(); gdi.output_unverified): the reopen then fails the same
// way until a read says, and says the same monitors.
inline std::string gdiFrameCheck(const std::string& device, const GdiOutputState& base, const GdiOutputState& now) {
    const std::string out = " output=" + device;
    if (!now.present) return "gdi.output_lost" + out;
    if (now.left != base.left || now.top != base.top || now.width != base.width || now.height != base.height ||
        now.orientation != base.orientation)
        return "gdi.output_changed" + out + " from=" + rectText(base.left, base.top, base.width, base.height) +
               " orientation=" + std::to_string(base.orientation) +
               " to=" + rectText(now.left, now.top, now.width, now.height) +
               " orientation=" + std::to_string(now.orientation);
    if (!gdiTargetsKnown(base.targets, base.targetsError) || !gdiTargetsKnown(now.targets, now.targetsError))
        return "gdi.output_unverified" + out + " from=" + targetsText(base.targets, base.targetsError) +
               " to=" + targetsText(now.targets, now.targetsError);
    if (!equalTargets(base.targets, now.targets))
        return "gdi.output_monitor" + out + " from=" + targetsText(base.targets, base.targetsError) +
               " to=" + targetsText(now.targets, now.targetsError);
    return {};
}

}  // namespace jlh
