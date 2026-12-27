// For CI: the packets of a capture hand-over, as RetransmitSelfTest and
// capture-recovery-ci.js keep them, go through the receiver of the viewer that
// is in the Store, unchanged: video_receiver.hpp from the tag v0.4.1.
//
//   store-receiver <pace>-<on|off>-old<n>[-lost|-size]-new<id>.mr02 ...
//
// on: ids go on (captureAutoRecovery). The new capture's keyframe, with that
// id, has to be shown, and no later frame before it. size: it has another size,
// so the viewer also has to mark it for its decoder as a cut (discontinuity).
// off: ids start again at 1, as they always did. After 1 to 3 old frames the
// viewer drops the new keyframe and shows what comes after it. That is what the
// setting is for, and it proves that this check can fail.
#include "video_receiver.hpp"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <regex>

struct Shown { uint64_t id; bool key, cut; };

static std::vector<Shown> show(const std::vector<uint8_t>& file, bool nack) {
    std::vector<Shown> shown;
    jl::ReceiverConfig config;
    config.nack = nack;
    jl::ReceiverHooks hooks;
    hooks.submit = [&](uint64_t id, const std::vector<uint8_t>&, bool cut, bool key) { shown.push_back({id, key, cut}); };
    jl::VideoReceiver viewer(config, hooks);
    viewer.setRttMs(5);
    viewer.start();
    double now = 1000;
    for (size_t at = 0; at + 2 <= file.size();) {
        const size_t n = size_t(file[at]) << 8 | file[at + 1];
        if (at + 2 + n > file.size()) break;
        now += 0.1;
        viewer.tick(now);
        // A long pause before each packet: nothing helps more to see a restart.
        viewer.onPacket(file.data() + at + 2, n, now, 1000);
        at += 2 + n;
    }
    return shown;
}

int main(int argc, char** argv) {
    int failed = argc < 2;
    for (int i = 1; i < argc; ++i) {
        const std::string path = argv[i], name = path.substr(path.find_last_of('/') + 1);
        std::smatch m;
        if (!std::regex_match(name, m, std::regex("(\\w+)-(on|off)-old(\\d+)(-lost|-size)?-new(\\d+)\\.mr02"))) { ++failed; continue; }
        std::ifstream in(path, std::ios::binary);
        const std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)), {});
        const uint64_t old = std::stoull(m[3]), first = std::stoull(m[5]);
        const bool on = m[2] == "on", lost = m[4] == "-lost", size = m[4] == "-size";
        for (const bool nack : {true, false}) {
            if (lost && !nack) continue;  // nobody would have asked for it again
            const auto shown = show(file, nack);
            std::string list;
            for (const auto& s : shown) list += " " + std::to_string(s.id) + (s.key ? "K" : "") + (s.cut ? "|" : "");
            const bool got = shown.size() > old && shown[old].key && shown[old].id == first;
            const bool ok = got == (on || old > 3) && (!size || (got && shown[old].cut));
            std::printf("%s store viewer, %s, nack %s: %s:%s\n", ok ? "PASS" : "FAIL", name.c_str(), nack ? "on" : "off",
                        !got ? "the new keyframe is dropped" : shown[old].cut ? "the new keyframe is shown, as a cut" : "the new keyframe is shown", list.substr(0, 160).c_str());
            failed += !ok;
        }
    }
    return failed ? 1 : 0;
}
