#pragma once
// Haptics/audio profiles: named snapshots of speaker_volume, speaker_preamp, haptics_gain and
// trigger_reduction. Header-only logic with no platform dependencies so it can be unit tested.
#include "daemon/config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace bpds {

struct BuiltinProfile {
    const char* name;
    const char* description;
    Profile     values;
};

// Read-only presets. "default" restores the project defaults.
inline const std::vector<BuiltinProfile>& builtin_profiles() {
    static const std::vector<BuiltinProfile> kBuiltins = {
        {"default",        "project defaults",                       {100, 4, 1.0f, 0}},
        {"subtle",         "half-strength haptics",                  {100, 4, 0.5f, 0}},
        {"strong",         "1.5x haptics",                           {100, 4, 1.5f, 0}},
        {"light-triggers", "softer adaptive trigger motors",         {100, 4, 1.0f, 4}},
        {"quiet",          "lower speaker volume and boost",         {50, 2, 1.0f, 0}},
    };
    return kBuiltins;
}

inline std::string profile_lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// 1..32 chars of a-z 0-9 '-' '_' (names are stored lower-case).
inline bool valid_profile_name(const std::string& name) {
    if (name.empty() || name.size() > 32) return false;
    for (char c : name) {
        unsigned char u = static_cast<unsigned char>(c);
        if (!(std::islower(u) || std::isdigit(u) || c == '-' || c == '_')) return false;
    }
    return true;
}

inline bool is_builtin_profile(const std::string& name) {
    for (const auto& b : builtin_profiles()) {
        if (name == b.name) return true;
    }
    return false;
}

// Look up built-ins first, then user profiles. Returns false if unknown.
inline bool find_profile(const std::string& name, const std::map<std::string, Profile>& user, Profile& out) {
    for (const auto& b : builtin_profiles()) {
        if (name == b.name) { out = b.values; return true; }
    }
    auto it = user.find(name);
    if (it == user.end()) return false;
    out = it->second;
    return true;
}

inline Profile profile_from_config(const Config& c) {
    Profile p;
    p.speaker_volume = c.speaker_volume;
    p.speaker_preamp = c.speaker_preamp;
    p.haptics_gain = c.haptics_gain;
    p.trigger_reduction = c.trigger_reduction;
    return p;
}

// Apply with the same clamping the `config` command uses.
inline void apply_profile(Config& c, const Profile& p) {
    c.speaker_volume = static_cast<uint8_t>(std::min<int>(p.speaker_volume, 100));
    c.speaker_preamp = static_cast<uint8_t>(std::min<int>(p.speaker_preamp, 7));
    c.haptics_gain = std::clamp(p.haptics_gain, 0.0f, 2.0f);
    c.trigger_reduction = static_cast<uint8_t>(std::min<int>(p.trigger_reduction, 7));
}

inline std::string format_profile(const Profile& p) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "haptics_gain=%.2f trigger_reduction=%d speaker_volume=%d speaker_preamp=%d",
                  p.haptics_gain, p.trigger_reduction, p.speaker_volume, p.speaker_preamp);
    return buf;
}

enum class ProfileAction { List, Show, Save, Apply, Delete };

struct ProfileCmd {
    ProfileAction action = ProfileAction::List;
    std::string   name;  // lower-cased; empty for List
};

// list (default) | show <name> | save <name> | apply <name> | delete <name>
inline bool parse_profile_cmd(const std::vector<std::string>& args, ProfileCmd& out) {
    if (args.empty()) { out.action = ProfileAction::List; out.name.clear(); return true; }
    std::string a = profile_lower(args[0]);
    if (args.size() == 1) {
        if (a == "list") { out.action = ProfileAction::List; out.name.clear(); return true; }
        return false;
    }
    if (args.size() != 2) return false;
    std::string name = profile_lower(args[1]);
    if (!valid_profile_name(name)) return false;
    if (a == "show")        out.action = ProfileAction::Show;
    else if (a == "save")   out.action = ProfileAction::Save;
    else if (a == "apply")  out.action = ProfileAction::Apply;
    else if (a == "delete") out.action = ProfileAction::Delete;
    else return false;
    out.name = name;
    return true;
}

} // namespace bpds
