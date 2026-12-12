#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <string>

#include "protocol/bpds_ipc.h"

namespace bpds {

enum class BtTransportPref : uint8_t {
    Auto  = 0,
    L2CAP = 1,
    HID   = 2,
};

enum class BtSpeakerMode : uint8_t {
    Auto           = 0, // Full 200B Opus if BT_L2CAP active, else clean Mac CoreAudio speaker mix
    MacAudio       = 1, // Always route BT controller speaker audio cleanly to Mac default output
    BtExperimental = 2, // Compact 0x32 double-block 48kbps Opus over BT HID with preamp boost
    Off            = 3, // Silence controller speaker over BT (keep HD haptics & triggers only)
};

enum class UsbAudioMode : uint8_t {
    Direct = 0, // Zero-hop direct Wine USB 4ch WASAPI + inline HID 0x02 preamp patch (lowest latency!)
    Daemon = 1, // Unified daemon 0-prebuffer USB 4ch CoreAudio IOProc (for legacy games needing fixed endpoint ID)
};

struct Config {
    uint8_t         speaker_volume    = 100;  // 0..100 (maps to Sony 0x00..0x64)
    uint8_t         speaker_preamp    = 4;    // 0..7 (audio_control2 preamp boost; 4 = clear PS5-like DS5 speaker loudness)
    float           haptics_gain      = 1.0f; // 0.0..2.0
    uint8_t         trigger_reduction = 0;    // 0..7 (0 = 100% full trigger motor force)
    UsbAudioMode    usb_audio_mode    = UsbAudioMode::Direct;
    BtTransportPref bt_transport      = BtTransportPref::HID;
    BtSpeakerMode   bt_speaker_mode   = BtSpeakerMode::BtExperimental; // 0x33 100% HD Haptics + Hybrid Fullband Mono DS5 Speaker
    std::string     speaker_output_device = "default"; // "default" (Mac default speaker) or named CoreAudio output device
    bool            bt_mic_mute       = true; // mute BT mic (0xFE) to prevent 0xD4 input flood
    bool            debug_logging     = false; // DEFAULT OFF!
    uint32_t        debug_categories  = BPDS_LOG_ALL;
};

// A named snapshot of the settings that shape feel and loudness. Stored in config.json under "profiles".
// Kept out of Config on purpose: Config is copied on the audio hot path.
struct Profile {
    uint8_t speaker_volume    = 100;
    uint8_t speaker_preamp    = 4;
    float   haptics_gain      = 1.0f;
    uint8_t trigger_reduction = 0;
};

struct ConfigManager {
    static std::string config_dir();
    static std::string config_path();
    static Config load_or_create();
    static bool save(const Config& cfg);
    // User profiles in config.json ("profiles"); save() preserves them when it rewrites the file.
    static std::map<std::string, Profile> load_profiles();
    static bool save_profiles(const std::map<std::string, Profile>& profiles);
    static uint32_t parse_categories(const std::string& spec);
    static std::string format_categories(uint32_t mask);
    static const char* usb_audio_mode_str(UsbAudioMode m);
    static const char* bt_transport_str(BtTransportPref p);
    static const char* bt_speaker_mode_str(BtSpeakerMode m);
};

} // namespace bpds
