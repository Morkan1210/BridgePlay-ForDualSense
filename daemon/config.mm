#import <Foundation/Foundation.h>

#include "daemon/config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <sys/stat.h>

namespace bpds {

namespace {

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void ensure_dir(const std::string& path) {
    NSString* ns = [NSString stringWithUTF8String:path.c_str()];
    [[NSFileManager defaultManager] createDirectoryAtPath:ns
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
}

} // namespace

std::string ConfigManager::config_dir() {
    const char* home = std::getenv("HOME");
    std::string base = home ? home : "/tmp";
    return base + "/.config/bridgeplay-dualsense";
}

std::string ConfigManager::config_path() {
    return config_dir() + "/config.json";
}

uint32_t ConfigManager::parse_categories(const std::string& spec) {
    std::string low = to_lower(spec);
    if (low.empty() || low == "all" || low == "*") return BPDS_LOG_ALL;
    if (low == "none" || low == "off" || low == "0") return BPDS_LOG_NONE;

    uint32_t mask = 0;
    std::stringstream ss(low);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        // trim whitespace
        size_t a = tok.find_first_not_of(" \t\r\n");
        size_t b = tok.find_last_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        tok = tok.substr(a, b - a + 1);
        if (tok == "all")           mask |= BPDS_LOG_ALL;
        else if (tok == "usb")      mask |= BPDS_LOG_USB;
        else if (tok == "bt")       mask |= BPDS_LOG_BT;
        else if (tok == "audio")    mask |= BPDS_LOG_AUDIO;
        else if (tok == "hid")      mask |= BPDS_LOG_HID;
        else if (tok == "triggers") mask |= BPDS_LOG_TRIGGERS;
        else if (tok == "wasapi")   mask |= BPDS_LOG_WASAPI;
        else if (tok == "scepad")   mask |= BPDS_LOG_SCEPAD;
        else if (tok == "ipc")      mask |= BPDS_LOG_IPC;
    }
    return mask ? mask : BPDS_LOG_ALL;
}

std::string ConfigManager::format_categories(uint32_t mask) {
    if (mask == BPDS_LOG_NONE) return "none";
    if ((mask & BPDS_LOG_ALL) == BPDS_LOG_ALL) return "all";
    struct Entry { uint32_t bit; const char* name; };
    static constexpr Entry kEntries[] = {
        {BPDS_LOG_USB, "usb"}, {BPDS_LOG_BT, "bt"}, {BPDS_LOG_AUDIO, "audio"},
        {BPDS_LOG_HID, "hid"}, {BPDS_LOG_TRIGGERS, "triggers"},
        {BPDS_LOG_WASAPI, "wasapi"}, {BPDS_LOG_SCEPAD, "scepad"}, {BPDS_LOG_IPC, "ipc"},
    };
    std::string out;
    for (const auto& e : kEntries) {
        if (mask & e.bit) {
            if (!out.empty()) out += ",";
            out += e.name;
        }
    }
    return out.empty() ? "none" : out;
}

const char* ConfigManager::usb_audio_mode_str(UsbAudioMode m) {
    return (m == UsbAudioMode::Daemon) ? "daemon" : "direct";
}

const char* ConfigManager::bt_transport_str(BtTransportPref p) {
    switch (p) {
        case BtTransportPref::L2CAP: return "l2cap";
        case BtTransportPref::HID:   return "hid";
        default:                     return "auto";
    }
}

const char* ConfigManager::bt_speaker_mode_str(BtSpeakerMode m) {
    switch (m) {
        case BtSpeakerMode::MacAudio:       return "mac_audio";
        case BtSpeakerMode::BtExperimental: return "bt_experimental";
        case BtSpeakerMode::Off:            return "off";
        default:                            return "auto";
    }
}

Config ConfigManager::load_or_create() {
    Config cfg{};
    @autoreleasepool {
        std::string p = config_path();
        NSString* nsPath = [NSString stringWithUTF8String:p.c_str()];
        NSData* data = [NSData dataWithContentsOfFile:nsPath];
        if (!data) {
            save(cfg);
            return cfg;
        }
        NSError* err = nil;
        id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:&err];
        if (![obj isKindOfClass:[NSDictionary class]]) {
            return cfg;
        }
        NSDictionary* d = (NSDictionary*)obj;
        if ([d[@"speaker_volume"] isKindOfClass:[NSNumber class]]) {
            cfg.speaker_volume = static_cast<uint8_t>(std::clamp([d[@"speaker_volume"] intValue], 0, 100));
        }
        if ([d[@"speaker_preamp"] isKindOfClass:[NSNumber class]]) {
            cfg.speaker_preamp = static_cast<uint8_t>(std::clamp([d[@"speaker_preamp"] intValue], 0, 7));
        }
        if ([d[@"haptics_gain"] isKindOfClass:[NSNumber class]]) {
            cfg.haptics_gain = std::clamp([d[@"haptics_gain"] floatValue], 0.0f, 2.0f);
        }
        if ([d[@"trigger_reduction"] isKindOfClass:[NSNumber class]]) {
            cfg.trigger_reduction = static_cast<uint8_t>(std::clamp([d[@"trigger_reduction"] intValue], 0, 7));
        }
        if ([d[@"usb_audio_mode"] isKindOfClass:[NSString class]]) {
            std::string s = to_lower([d[@"usb_audio_mode"] UTF8String]);
            cfg.usb_audio_mode = (s == "daemon") ? UsbAudioMode::Daemon : UsbAudioMode::Direct;
        }
        if ([d[@"bt_transport"] isKindOfClass:[NSString class]]) {
            std::string s = to_lower([d[@"bt_transport"] UTF8String]);
            if (s == "l2cap") cfg.bt_transport = BtTransportPref::L2CAP;
            else if (s == "hid") cfg.bt_transport = BtTransportPref::HID;
            else cfg.bt_transport = BtTransportPref::Auto;
        }
        if ([d[@"bt_speaker_mode"] isKindOfClass:[NSString class]]) {
            std::string s = to_lower([d[@"bt_speaker_mode"] UTF8String]);
            if (s == "mac_audio") cfg.bt_speaker_mode = BtSpeakerMode::MacAudio;
            else if (s == "bt_experimental") cfg.bt_speaker_mode = BtSpeakerMode::BtExperimental;
            else if (s == "off") cfg.bt_speaker_mode = BtSpeakerMode::Off;
            else cfg.bt_speaker_mode = BtSpeakerMode::Auto;
        }
        if ([d[@"speaker_output_device"] isKindOfClass:[NSString class]]) {
            std::string s = [d[@"speaker_output_device"] UTF8String];
            if (!s.empty()) cfg.speaker_output_device = s;
        }
        if ([d[@"bt_mic_mute"] isKindOfClass:[NSNumber class]]) {
            cfg.bt_mic_mute = [d[@"bt_mic_mute"] boolValue];
        }
        if ([d[@"debug_logging"] isKindOfClass:[NSNumber class]]) {
            cfg.debug_logging = [d[@"debug_logging"] boolValue];
        }
        if ([d[@"debug_categories"] isKindOfClass:[NSString class]]) {
            cfg.debug_categories = parse_categories([d[@"debug_categories"] UTF8String]);
        }
    }
    return cfg;
}

namespace {
NSDictionary* read_config_dict() {
    NSData* data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:ConfigManager::config_path().c_str()]];
    if (!data) return nil;
    id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary*)obj : nil;
}

bool write_config_dict(NSDictionary* dict) {
    NSData* json = [NSJSONSerialization dataWithJSONObject:dict
                                                   options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                     error:nil];
    if (!json) return false;
    std::string tmp = ConfigManager::config_path() + ".tmp";
    std::string dst = ConfigManager::config_path();
    if (![json writeToFile:[NSString stringWithUTF8String:tmp.c_str()] atomically:NO]) return false;
    return std::rename(tmp.c_str(), dst.c_str()) == 0;
}
} // namespace

std::map<std::string, Profile> ConfigManager::load_profiles() {
    std::map<std::string, Profile> out;
    @autoreleasepool {
        NSDictionary* profiles = read_config_dict()[@"profiles"];
        if (![profiles isKindOfClass:[NSDictionary class]]) return out;
        for (NSString* name in profiles) {
            NSDictionary* v = profiles[name];
            if (![name isKindOfClass:[NSString class]] || ![v isKindOfClass:[NSDictionary class]]) continue;
            Profile p;
            if ([v[@"speaker_volume"] isKindOfClass:[NSNumber class]]) {
                p.speaker_volume = static_cast<uint8_t>(std::clamp([v[@"speaker_volume"] intValue], 0, 100));
            }
            if ([v[@"speaker_preamp"] isKindOfClass:[NSNumber class]]) {
                p.speaker_preamp = static_cast<uint8_t>(std::clamp([v[@"speaker_preamp"] intValue], 0, 7));
            }
            if ([v[@"haptics_gain"] isKindOfClass:[NSNumber class]]) {
                p.haptics_gain = std::clamp([v[@"haptics_gain"] floatValue], 0.0f, 2.0f);
            }
            if ([v[@"trigger_reduction"] isKindOfClass:[NSNumber class]]) {
                p.trigger_reduction = static_cast<uint8_t>(std::clamp([v[@"trigger_reduction"] intValue], 0, 7));
            }
            out[std::string([name UTF8String])] = p;
        }
    }
    return out;
}

bool ConfigManager::save_profiles(const std::map<std::string, Profile>& profiles) {
    @autoreleasepool {
        ensure_dir(config_dir());
        NSMutableDictionary* dict = [NSMutableDictionary dictionaryWithDictionary:read_config_dict() ?: @{}];
        NSMutableDictionary* pd = [NSMutableDictionary dictionary];
        for (const auto& kv : profiles) {
            pd[[NSString stringWithUTF8String:kv.first.c_str()]] = @{
                @"speaker_volume": @(kv.second.speaker_volume),
                @"speaker_preamp": @(kv.second.speaker_preamp),
                @"haptics_gain": @(kv.second.haptics_gain),
                @"trigger_reduction": @(kv.second.trigger_reduction),
            };
        }
        if (pd.count) dict[@"profiles"] = pd; else [dict removeObjectForKey:@"profiles"];
        return write_config_dict(dict);
    }
}

bool ConfigManager::save(const Config& cfg) {
    @autoreleasepool {
        ensure_dir(config_dir());
        NSDictionary* dict = @{
            @"speaker_volume": @(cfg.speaker_volume),
            @"speaker_preamp": @(cfg.speaker_preamp),
            @"haptics_gain": @(cfg.haptics_gain),
            @"trigger_reduction": @(cfg.trigger_reduction),
            @"usb_audio_mode": [NSString stringWithUTF8String:usb_audio_mode_str(cfg.usb_audio_mode)],
            @"bt_transport": [NSString stringWithUTF8String:bt_transport_str(cfg.bt_transport)],
            @"bt_speaker_mode": [NSString stringWithUTF8String:bt_speaker_mode_str(cfg.bt_speaker_mode)],
            @"speaker_output_device": [NSString stringWithUTF8String:cfg.speaker_output_device.c_str()],
            @"bt_mic_mute": @(cfg.bt_mic_mute),
            @"debug_logging": @(cfg.debug_logging),
            @"debug_categories": [NSString stringWithUTF8String:format_categories(cfg.debug_categories).c_str()],
        };
        // Preserve user profiles: they live in the same file but are not part of Config.
        NSDictionary* existing_profiles = read_config_dict()[@"profiles"];
        if ([existing_profiles isKindOfClass:[NSDictionary class]] && existing_profiles.count) {
            NSMutableDictionary* merged = [NSMutableDictionary dictionaryWithDictionary:dict];
            merged[@"profiles"] = existing_profiles;
            dict = merged;
        }
        NSError* err = nil;
        NSData* json = [NSJSONSerialization dataWithJSONObject:dict
                                                       options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                         error:&err];
        if (!json) return false;
        std::string tmp = config_path() + ".tmp";
        std::string dst = config_path();
        if (![json writeToFile:[NSString stringWithUTF8String:tmp.c_str()] atomically:NO]) {
            return false;
        }
        return std::rename(tmp.c_str(), dst.c_str()) == 0;
    }
}

} // namespace bpds
