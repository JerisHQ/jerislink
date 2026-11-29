// JerisLink Windows host: which DXGI output --capture dda duplicates, the
// names of the DXGI errors capture logs, and the wait before capture opens
// again after it failed (2026-11-29).
//
// On win01 (Hyper-V) the primary screen's desktop is composed at about 27
// frames a second, so no capture of it gets past that; a virtual display
// (Parsec VDD, a second adapter's output \\.\DISPLAY2) is composed at about
// 57, and duplication read it at 55 fps, 1.8 ms a frame. --capture-output
// names the output to duplicate. Portable: host_test.cpp checks it on any
// platform.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace jlh {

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
    std::string u;
    for (char c : s) u.push_back(c >= 'a' && c <= 'z' ? char(c - 'a' + 'A') : c);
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

// One DXGI output, in enumeration order.
struct OutputEntry {
    std::string adapter;  // the adapter's description
    std::string device;   // "\\.\DISPLAY1"
    bool attached = false;
    int left = 0, top = 0, width = 0, height = 0;  // DesktopCoordinates
};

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
// 0=\\.\DISPLAY1 "Microsoft Basic Render Driver" 0,0 1920x1080; ...
inline std::string describeOutputs(const std::vector<OutputEntry>& outs) {
    if (outs.empty()) return "none";
    std::string s;
    for (size_t i = 0; i < outs.size(); ++i) {
        const OutputEntry& o = outs[i];
        if (i) s += "; ";
        s += std::to_string(i) + "=" + o.device + " \"" + o.adapter + "\" " + std::to_string(o.left) + "," +
             std::to_string(o.top) + " " + std::to_string(o.width) + "x" + std::to_string(o.height);
        if (!o.attached) s += " detached";
    }
    return s;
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

}  // namespace jlh
