#pragma once
// Argument parsing for the lightbar / player-LED / mic-LED CLI commands.
// Header-only and free of platform dependencies so it can be unit tested.
#include <cstdint>
#include <cctype>
#include <string>
#include <vector>

namespace bpds {

inline bool led_parse_u8(const std::string& s, int max, int& out) {
    if (s.empty() || s.size() > 3) return false;
    int v = 0;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        v = v * 10 + (c - '0');
    }
    if (v > max) return false;
    out = v;
    return true;
}

inline std::string led_lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// "off" | <name> | #rrggbb | rrggbb | <r> <g> <b>
inline bool parse_lightbar_color(const std::vector<std::string>& args, uint8_t rgb[3]) {
    struct Named { const char* name; uint8_t r, g, b; };
    static const Named kNamed[] = {
        {"off", 0, 0, 0},       {"red", 255, 0, 0},     {"green", 0, 255, 0},
        {"blue", 0, 0, 255},    {"white", 255, 255, 255}, {"yellow", 255, 200, 0},
        {"cyan", 0, 255, 255},  {"magenta", 255, 0, 255}, {"orange", 255, 90, 0},
        {"purple", 128, 0, 255}, {"pink", 255, 60, 140},
    };
    if (args.size() == 3) {
        int v[3];
        for (int i = 0; i < 3; ++i) {
            if (!led_parse_u8(args[i], 255, v[i])) return false;
        }
        for (int i = 0; i < 3; ++i) rgb[i] = static_cast<uint8_t>(v[i]);
        return true;
    }
    if (args.size() != 1) return false;
    std::string a = led_lower(args[0]);
    for (const auto& n : kNamed) {
        if (a == n.name) { rgb[0] = n.r; rgb[1] = n.g; rgb[2] = n.b; return true; }
    }
    if (!a.empty() && a[0] == '#') a.erase(0, 1);
    if (a.size() != 6) return false;
    int v[3];
    for (int i = 0; i < 3; ++i) {
        int part = 0;
        for (int j = 0; j < 2; ++j) {
            char c = a[i * 2 + j];
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
            else return false;
            part = part * 16 + d;
        }
        v[i] = part;
    }
    for (int i = 0; i < 3; ++i) rgb[i] = static_cast<uint8_t>(v[i]);
    return true;
}

// "off" | 0 | 1..5 (Sony player-number patterns) | mask <0..31>
inline bool parse_player_leds(const std::vector<std::string>& args, uint8_t& mask) {
    static const uint8_t kPlayer[6] = {0x00, 0x04, 0x0A, 0x15, 0x1B, 0x1F};
    if (args.size() == 1) {
        std::string a = led_lower(args[0]);
        if (a == "off") { mask = 0; return true; }
        int n;
        if (!led_parse_u8(a, 5, n)) return false;
        mask = kPlayer[n];
        return true;
    }
    if (args.size() == 2 && led_lower(args[0]) == "mask") {
        int m;
        if (!led_parse_u8(args[1], 31, m)) return false;
        mask = static_cast<uint8_t>(m);
        return true;
    }
    return false;
}

// "off" | "on" | "pulse"
inline bool parse_mic_led(const std::vector<std::string>& args, uint8_t& mode) {
    if (args.size() != 1) return false;
    std::string a = led_lower(args[0]);
    if (a == "off") { mode = 0; return true; }
    if (a == "on") { mode = 1; return true; }
    if (a == "pulse") { mode = 2; return true; }
    return false;
}

} // namespace bpds
