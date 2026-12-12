#pragma once
// Argument parsing for `bpds mic ...`. Header-only and platform independent so it can be unit tested.
#include <cctype>
#include <string>
#include <vector>

namespace bpds {

enum class MicAction { Status, SetGain, Mute, Unmute };

struct MicCmd {
    MicAction action = MicAction::Status;
    int gain_percent = 0;  // valid for SetGain, 0..100
};

// status (default) | gain <0-100> | mute | unmute
inline bool parse_mic_cmd(const std::vector<std::string>& args, MicCmd& out) {
    auto lower = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    if (args.empty()) { out.action = MicAction::Status; return true; }
    std::string a = lower(args[0]);
    if (args.size() == 1) {
        if (a == "status") { out.action = MicAction::Status; return true; }
        if (a == "mute")   { out.action = MicAction::Mute;   return true; }
        if (a == "unmute") { out.action = MicAction::Unmute; return true; }
        return false;
    }
    if (args.size() == 2 && a == "gain") {
        const std::string& n = args[1];
        if (n.empty() || n.size() > 3) return false;
        int v = 0;
        for (char c : n) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
            v = v * 10 + (c - '0');
        }
        if (v > 100) return false;
        out.action = MicAction::SetGain;
        out.gain_percent = v;
        return true;
    }
    return false;
}

} // namespace bpds
