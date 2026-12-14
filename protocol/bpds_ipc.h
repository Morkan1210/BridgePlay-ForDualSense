#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// BridgePlay-ForDualSense Shared IPC Protocol (macOS daemon <-> Win64 hooks)
// ---------------------------------------------------------------------------
#define BPDS_IPC_MAGIC            0x53445042u /* "BPDS" little-endian */
#define BPDS_IPC_VERSION          1u
#define BPDS_IPC_UDP_PORT         19560u
#define BPDS_CTRL_SOCK_PATH       "/tmp/bridgeplay-dualsense.sock"

// IPC Message Types
enum BpdsMsgType : uint8_t {
    BPDS_MSG_HELLO       = 1,  // Win64 -> Daemon: heartbeat + game info
    BPDS_MSG_STATUS      = 2,  // Daemon -> Win64: controller & logging state
    BPDS_MSG_HID_OUTPUT  = 3,  // Win64 -> Daemon: raw 48B USB 0x02 or 78B BT 0x31 report
    BPDS_MSG_AUDIO_4CH   = 4,  // Win64 -> Daemon: 4ch 48kHz int16 PCM (ch0/1 spk, ch2/3 hap)
    BPDS_MSG_AUDIO_CTRL  = 5,  // Win64 -> Daemon: audio out path + speaker/hp/hap volume
    BPDS_MSG_LOG_EVENT   = 6,  // Win64 -> Daemon: structured debug log event (when log_enabled)
    BPDS_MSG_GOODBYE     = 7,  // Win64 -> Daemon: clean game exit
};

// Active Physical Transport on macOS
enum BpdsTransport : uint8_t {
    BPDS_TRANSPORT_NONE     = 0,
    BPDS_TRANSPORT_USB      = 1, // Wired USB-C (CoreAudio 4ch Quadraphonic + HID 0x02)
    BPDS_TRANSPORT_BT_L2CAP = 2, // Wireless BT Tier-1 (L2CAP PSM 0x0013, 0x36/0x39 200B Opus)
    BPDS_TRANSPORT_BT_HID   = 3, // Wireless BT Tier-2 (IOHID 0x32 46.9Hz HD haptics + 0x31 preamp)
};

// Virtual USB HID mode propagated in BpdsMsgStatus.hdr.flags (bits 0..1)
enum BpdsVirtualHidMode : uint8_t {
    BPDS_VHID_OFF  = 0, // Disabled (v1.0 behavior)
    BPDS_VHID_AUTO = 1, // Active for non-libScePad games, passive when libScePad.dll is present
    BPDS_VHID_ON   = 2, // Always active
};

// Audio 4ch Packet Channel Flags
enum BpdsAudioFlags : uint8_t {
    BPDS_AUDIO_AUTO     = 0x00u,
    BPDS_AUDIO_SPK_ONLY = 0x01u, // ch0, ch1 contain speaker/headset PCM
    BPDS_AUDIO_HAP_ONLY = 0x02u, // ch2, ch3 contain HD haptics PCM
    BPDS_AUDIO_BOTH     = 0x03u, // all 4 channels active
};

// Global / Per-Subsystem Detailed Logging Bitmask
enum BpdsLogCategory : uint32_t {
    BPDS_LOG_NONE     = 0x00000000u,
    BPDS_LOG_USB      = 0x00000001u, // bit 0
    BPDS_LOG_BT       = 0x00000002u, // bit 1
    BPDS_LOG_AUDIO    = 0x00000004u, // bit 2
    BPDS_LOG_HID      = 0x00000008u, // bit 3
    BPDS_LOG_TRIGGERS = 0x00000010u, // bit 4
    BPDS_LOG_WASAPI   = 0x00000020u, // bit 5
    BPDS_LOG_SCEPAD   = 0x00000040u, // bit 6
    BPDS_LOG_IPC      = 0x00000080u, // bit 7
    BPDS_LOG_ALL      = 0x000000FFu,
};

#pragma pack(push, 1)

typedef struct BpdsHeader {
    uint32_t magic;
    uint8_t  version;
    uint8_t  type;
    uint8_t  flags;
    uint8_t  reserved;
    uint16_t payload_size;
    uint16_t seq;
} BpdsHeader;

// Win64 -> Daemon heartbeat / registration
typedef struct BpdsMsgHello {
    BpdsHeader hdr;
    uint32_t   pid;
    char       exe_name[64];
} BpdsMsgHello;

// Daemon -> Win64 status response
typedef struct BpdsMsgStatus {
    BpdsHeader hdr;
    uint8_t    connected;             // 1 if DualSense or DualSense Edge attached
    uint8_t    transport;             // BpdsTransport
    uint8_t    is_edge;               // 1 if DualSense Edge (PID 0x0DF2)
    uint8_t    speaker_supported;     // 1 if speaker path active (USB, BT_L2CAP, or mac_audio/bt_exp)
    uint8_t    headset_plugged;       // 1 if 3.5mm headphones detected
    uint8_t    mic_plugged;           // 1 if 3.5mm headset mic detected
    uint8_t    battery_percent;       // 0..100
    uint8_t    battery_charging;      // 1 if charging/USB power
    uint8_t    usb_audio_managed;     // 1 if daemon owns physical USB CoreAudio 4ch (hide Wine dup)
    uint8_t    log_enabled;           // 1 if global detailed logging is ON (default 0 = OFF)
    uint8_t    usb_direct_passthrough;// 1 if wired USB uses 0-hop direct Wine WASAPI + inline HID 0x02 patch
    uint8_t    usb_hid_tuning;        // bits 0..2: preamp (0..7), bits 4..6: trigger_reduction (0..7), bit 7: valid
    uint32_t   log_category_mask;     // BpdsLogCategory bitmask
    uint8_t    container_guid[16];    // Canonical GUID bytes for ContainerId matching
} BpdsMsgStatus;

// Win64 -> Daemon HID output report (48B USB 0x02 or 78B BT 0x31)
typedef struct BpdsMsgHidOutput {
    BpdsHeader hdr;
    uint8_t    report_id;             // 0x02 (USB) or 0x31 (BT)
    uint8_t    report_len;            // 48 or 78
    uint8_t    source_api;            // 0=unknown, 1=libScePad, 2=HidD/WriteFile
    uint8_t    reserved;
    uint8_t    data[78];
} BpdsMsgHidOutput;

// Win64 -> Daemon 4-channel 48kHz int16 PCM chunk (followed by frame_count * 4 * int16_t)
typedef struct BpdsMsgAudio4ch {
    BpdsHeader hdr;
    uint16_t   frame_count;           // <= 240 frames per UDP datagram
    uint16_t   client_epoch;          // increments on WASAPI Start()
} BpdsMsgAudio4ch;

// Win64 -> Daemon audio routing & volume gains
typedef struct BpdsMsgAudioCtrl {
    BpdsHeader hdr;
    uint8_t    audio_out_path;        // 0=speaker, 1=headset, 2=speaker+headset, 3=auto
    uint8_t    speaker_vol;           // 0x00..0x64 (or 0xFF = unchanged)
    uint8_t    headphone_vol;         // 0x00..0x7F (or 0xFF = unchanged)
    uint8_t    haptics_vol;           // 0x00..0x7F (or 0xFF = unchanged)
} BpdsMsgAudioCtrl;

// Win64 -> Daemon structured log line (only emitted when log_enabled == 1)
typedef struct BpdsMsgLogEvent {
    BpdsHeader hdr;
    uint32_t   pid;
    uint32_t   category;              // single BpdsLogCategory bit
    char       exe_name[32];
    char       message[256];
} BpdsMsgLogEvent;

#pragma pack(pop)

#ifdef __cplusplus
}
#endif
