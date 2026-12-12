#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Sony DualSense (054C:0CE6) & DualSense Edge (054C:0DF2) HID Protocol
// Clean-room implementation of publicly documented DualSense USB/BT HID report
// layouts (protocol specifications referenced from community research; see README)
// and verified macOS hardware measurements.
// ---------------------------------------------------------------------------

#define DS5_VENDOR_ID             0x054Cu
#define DS5_PRODUCT_ID            0x0CE6u
#define DS5_EDGE_PRODUCT_ID       0x0DF2u

#define DS5_USB_REPORT_ID         0x02u
#define DS5_USB_REPORT_SIZE       48u

#define DS5_BT_REPORT_31_ID       0x31u
#define DS5_BT_REPORT_31_SIZE     78u

#define DS5_BT_REPORT_32_ID       0x32u
#define DS5_BT_REPORT_32_SIZE     142u

#define DS5_BT_REPORT_33_ID       0x33u
#define DS5_BT_REPORT_33_SIZE     206u

#define DS5_BT_REPORT_34_ID       0x34u
#define DS5_BT_REPORT_34_SIZE     270u

#define DS5_BT_REPORT_36_ID       0x36u
#define DS5_BT_REPORT_36_SIZE     398u

#define DS5_BT_REPORT_39_ID       0x39u
#define DS5_BT_REPORT_39_SIZE     547u

#define DS5_HAPTICS_BLOCK_SIZE    64u    // 32 stereo int8 frames @ 3 kHz (10.667 ms)
#define DS5_OPUS_FULL_SIZE        200u   // 10 ms @ 160 kbps CBR stereo CELT (0x36 / 0x39)
#define DS5_OPUS_COMPACT_SIZE     60u    // 10 ms @ 48 kbps CBR stereo CELT (experimental 0x32 double)
#define DS5_OPUS_ULTRA_SIZE       30u    // 10 ms @ 24 kbps Hard CBR Wideband (0x32 0x92+0xD3 simultaneous!)
#define DS5_STATE_SNAP_SIZE       63u

// Audio output paths
#define DS5_AUDIO_PATH_SPEAKER    0u
#define DS5_AUDIO_PATH_HEADSET    1u
#define DS5_AUDIO_PATH_BOTH       2u

// Normalized DualSense 47-byte Sony common payload (starts at USB[1..47] == BT_0x31[3..49])
// Offsets within sony47[0..46]:
//   [0]  valid_flag0:
//          bit 0 (0x01) = compatible vibration / rumble
//          bit 1 (0x02) = disable audio haptics (MUST be 0 when audio haptics active!)
//          bit 2 (0x04) = right trigger effect valid
//          bit 3 (0x08) = left trigger effect valid
//          bit 4 (0x10) = headphone volume valid
//          bit 5 (0x20) = speaker volume valid
//          bit 6 (0x40) = mic volume valid
//          bit 7 (0x80) = audio_control valid
//   [1]  valid_flag1:
//          bit 0 (0x01) = mic LED valid
//          bit 1 (0x02) = power_save_control valid
//          bit 2 (0x04) = lightbar RGB valid
//          bit 3 (0x08) = release LEDs
//          bit 4 (0x10) = player LEDs valid
//          bit 5 (0x20) = haptics LPF enable
//          bit 6 (0x40) = motor_power_reduction valid ([36])
//          bit 7 (0x80) = audio_control2 / speaker preamp valid ([37])
//   [2]  motor_right (legacy rumble)
//   [3]  motor_left  (legacy rumble)
//   [4]  headphone_volume (0x00..0x7F)
//   [5]  speaker_volume   (0x00..0x64)
//   [6]  mic_volume       (0x00..0x40)
//   [7]  audio_control    (bits 4..5: 0x00=headset, 0x20=speaker, 0x30=both)
//   [8]  mute_button_led
//   [9]  power_save_control (bit 4=0x10 mute mic, bit 5=0x20 mute audio, bit 6=0x40 mute haptics, bit 7=0x80 mute spk)
//   [10..20] right_trigger_effect (11 bytes: mode + 10 params)
//   [21..31] left_trigger_effect  (11 bytes: mode + 10 params)
//   [36] motor_power_reduction (high nibble = trigger reduction 0..7, low nibble = haptic reduction 0..7; 0x00 = 100%)
//   [37] audio_control2 (bits 0..2 = speaker_preamp 0..7; bit 4 = beam-forming)
//   [38] valid_flag2 (bit 2 = 0x04 modern BT rumble/haptics)
//   [43] player_leds
//   [44..46] lightbar R, G, B

typedef struct Ds5InputParsed {
    bool    valid;
    uint8_t report_id;        // 0x01 (USB/BT-short) or 0x31 (BT-full)
    uint8_t battery_percent;  // 0..100
    bool    charging;
    bool    headset_plugged;  // 3.5mm TRS/TRRS headphones
    bool    mic_plugged;      // 3.5mm headset microphone
} Ds5InputParsed;

// Sony DualSense Bluetooth CRC-32 with 0xA2 HIDP DATA|OUTPUT seed
static inline uint32_t ds5_crc32_bt_output(const uint8_t* report, size_t total_size) {
    if (!report || total_size < 5u) return 0u;
    uint32_t crc = 0xFFFFFFFFu;
    // Seed byte 0xA2 (Bluetooth HIDP DATA | OUTPUT transaction header)
    crc ^= 0xA2u;
    for (int b = 0; b < 8; ++b) {
        crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    }
    for (size_t i = 0; i + 4u < total_size; ++i) {
        crc ^= report[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

static inline void ds5_fill_crc32_bt(uint8_t* report, size_t total_size) {
    if (!report || total_size < 5u) return;
    uint32_t crc = ds5_crc32_bt_output(report, total_size);
    report[total_size - 4u] = (uint8_t)(crc & 0xFFu);
    report[total_size - 3u] = (uint8_t)((crc >> 8) & 0xFFu);
    report[total_size - 2u] = (uint8_t)((crc >> 16) & 0xFFu);
    report[total_size - 1u] = (uint8_t)((crc >> 24) & 0xFFu);
}

static inline bool ds5_is_trigger_active_mode(uint8_t mode) {
    // 0x00 = Off, 0x05 = Reset/Off on Sony DualSense firmware
    return mode != 0x00u && mode != 0x05u;
}

// Extract normalized 47-byte Sony payload from either 48B USB (0x02) or 78B BT (0x31) report
static inline bool ds5_extract_common47(const uint8_t* raw, size_t len, uint8_t out47[47]) {
    if (!raw || !out47) return false;
    if (len >= DS5_USB_REPORT_SIZE && raw[0] == DS5_USB_REPORT_ID) {
        memcpy(out47, raw + 1, 47);
        return true;
    }
    if (len >= DS5_BT_REPORT_31_SIZE && raw[0] == DS5_BT_REPORT_31_ID) {
        memcpy(out47, raw + 3, 47);
        return true;
    }
    return false;
}

// Apply DualSense audio routing, speaker preamp (fixes quiet speaker!), and full motor power onto sony47
static inline void ds5_apply_audio_preamp_47(
    uint8_t sony47[47],
    uint8_t audio_out_path,
    uint8_t speaker_vol,
    uint8_t headphone_vol,
    uint8_t speaker_preamp,
    uint8_t trigger_reduction,
    bool    mute_mic,
    bool    keep_audio_haptics)
{
    if (!sony47) return;
    if (keep_audio_haptics) {
        sony47[0] &= (uint8_t)~0x02u; // never disable voice-coil audio haptics
        sony47[9] &= (uint8_t)~0xE0u; // never mute audio/haptics/speaker in power_save
    }
    sony47[0] |= 0xB0u; // AllowHpVol (0x10) | AllowSpkVol (0x20) | AllowAudioCtrl (0x80)
    sony47[1] |= 0xC2u; // PowerSaveControl (0x02) | MotorPowerReduction (0x40) | AudioControl2/Preamp (0x80)
    if (speaker_vol <= 0x64u) {
        sony47[5] = speaker_vol;
    }
    if (headphone_vol <= 0x7Fu) {
        sony47[4] = headphone_vol;
    }
    if (audio_out_path == DS5_AUDIO_PATH_HEADSET) {
        sony47[7] = 0x00u; // 3.5mm headset output
    } else if (audio_out_path == DS5_AUDIO_PATH_BOTH) {
        sony47[7] = 0x30u; // speaker + headset
    } else {
        sony47[7] = 0x30u; // internal speaker enabled (0x30 verified on DualSense hardware)
    }
    if (mute_mic) {
        sony47[0] |= 0x40u; // AllowMicVol
        sony47[6] = 0x00u;  // mic_volume = 0
        sony47[9] |= 0x10u; // power_save mic mute bit
    } else {
        sony47[9] &= (uint8_t)~0x10u;
    }
    // motor_power_reduction: high nibble = trigger, low nibble = haptic (0x00 = 0 dB = 100% power)
    uint8_t trig_red = (trigger_reduction <= 7u) ? trigger_reduction : 0u;
    sony47[36] = (uint8_t)((trig_red << 4) | 0x00u);
    // audio_control2: bits 0..2 = speaker preamp gain (0..7; 2..4 gives full PS5-like speaker volume)
    uint8_t preamp = (speaker_preamp <= 7u) ? speaker_preamp : 4u;
    sony47[37] = preamp;
    sony47[38] |= 0x04u; // modern haptics/rumble control bit
}

// Build 48-byte USB Output Report 0x02 from normalized sony47
static inline void ds5_build_usb_02(uint8_t out48[DS5_USB_REPORT_SIZE], const uint8_t sony47[47]) {
    memset(out48, 0, DS5_USB_REPORT_SIZE);
    out48[0] = DS5_USB_REPORT_ID;
    if (sony47) {
        memcpy(out48 + 1, sony47, 47);
    }
}

// Build 78-byte Bluetooth Output Report 0x31 from normalized sony47
static inline void ds5_build_bt_31(uint8_t out78[DS5_BT_REPORT_31_SIZE], uint8_t seq4, const uint8_t sony47[47]) {
    memset(out78, 0, DS5_BT_REPORT_31_SIZE);
    out78[0] = DS5_BT_REPORT_31_ID;
    out78[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out78[2] = 0x10u; // HID tag for controller state
    if (sony47) {
        memcpy(out78 + 3, sony47, 47);
    }
    ds5_fill_crc32_bt(out78, DS5_BT_REPORT_31_SIZE);
}

// Build 142-byte Bluetooth Output Report 0x32: Double-block 3 kHz HD Haptics (2x64B = 21.333 ms @ 46.875 Hz)
static inline void ds5_build_bt_32_haptics_double(
    uint8_t out142[DS5_BT_REPORT_32_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    const uint8_t hap128[2 * DS5_HAPTICS_BLOCK_SIZE])
{
    memset(out142, 0, DS5_BT_REPORT_32_SIZE);
    out142[0] = DS5_BT_REPORT_32_ID;
    out142[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out142[2] = 0x91u; // Config TLV (0x11 | 0x80)
    out142[3] = 4u;
    out142[4] = 0x66u; // Mic off, apply buffer lengths
    out142[5] = ctrl_buf_frames;
    out142[6] = ctrl_buf_frames;
    out142[7] = packet_counter;
    out142[8] = 0xD2u; // Haptics TLV (0x12 | DOUBLE 0x40 | LEN 0x80)
    out142[9] = DS5_HAPTICS_BLOCK_SIZE;
    if (hap128) {
        memcpy(out142 + 10, hap128, 2 * DS5_HAPTICS_BLOCK_SIZE);
    }
    ds5_fill_crc32_bt(out142, DS5_BT_REPORT_32_SIZE);
}

// Build 142-byte Bluetooth Output Report 0x32: Experimental Double-block Compact Opus Speaker (2x60B @ 46.875 Hz)
static inline void ds5_build_bt_32_speaker_double(
    uint8_t out142[DS5_BT_REPORT_32_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    bool    headset_path,
    const uint8_t opus120[2 * DS5_OPUS_COMPACT_SIZE])
{
    memset(out142, 0, DS5_BT_REPORT_32_SIZE);
    out142[0] = DS5_BT_REPORT_32_ID;
    out142[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out142[2] = 0x91u;
    out142[3] = 6u;
    out142[4] = 0x7Eu;
    out142[5] = ctrl_buf_frames;
    out142[6] = ctrl_buf_frames;
    out142[7] = ctrl_buf_frames;
    out142[8] = ctrl_buf_frames;
    out142[9] = packet_counter;
    out142[10] = (uint8_t)((headset_path ? 0x16u : 0x13u) | 0x40u | 0x80u);
    out142[11] = DS5_OPUS_COMPACT_SIZE;
    if (opus120) {
        memcpy(out142 + 12, opus120, 2 * DS5_OPUS_COMPACT_SIZE);
    }
    ds5_fill_crc32_bt(out142, DS5_BT_REPORT_32_SIZE);
}

// Build 142-byte Bluetooth Output Report 0x32: Single-block Combined Haptics (64B) + Compact Opus Speaker (60B)
// Layout: 0x91(8B) + 0x92(66B) + 0x93(62B) = 136B exact usable payload inside 142B report (93.75 Hz single-block)
static inline void ds5_build_bt_32_combined_single(
    uint8_t out142[DS5_BT_REPORT_32_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    bool    headset_path,
    const uint8_t hap64[DS5_HAPTICS_BLOCK_SIZE],
    const uint8_t opus60[DS5_OPUS_COMPACT_SIZE])
{
    memset(out142, 0, DS5_BT_REPORT_32_SIZE);
    out142[0] = DS5_BT_REPORT_32_ID;
    out142[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out142[2] = 0x91u;
    out142[3] = 6u;
    out142[4] = 0x7Eu;
    out142[5] = ctrl_buf_frames;
    out142[6] = ctrl_buf_frames;
    out142[7] = ctrl_buf_frames;
    out142[8] = ctrl_buf_frames;
    out142[9] = packet_counter;

    // 0x92 Single-block 3 kHz HD Haptics (2 + 64 = 66B at offsets 10..75)
    out142[10] = 0x92u;
    out142[11] = DS5_HAPTICS_BLOCK_SIZE;
    if (hap64) {
        memcpy(out142 + 12, hap64, DS5_HAPTICS_BLOCK_SIZE);
    }

    // 0x93/0x96 Single-block Compact Opus Speaker/Headset (2 + 60 = 62B at offsets 76..137)
    out142[76] = (uint8_t)((headset_path ? 0x16u : 0x13u) | 0x80u);
    out142[77] = DS5_OPUS_COMPACT_SIZE;
    if (opus60) {
        memcpy(out142 + 78, opus60, DS5_OPUS_COMPACT_SIZE);
    }

    ds5_fill_crc32_bt(out142, DS5_BT_REPORT_32_SIZE);
}

// Build 142-byte Bluetooth Output Report 0x32: Half-duty Haptics (0x92 1x64B) + Full-rate Speaker (0xD3 2x30B @ 24kbps)
// Layout: 0x91(8B) + 0x92(66B) + 0xD3(62B) = 136B exact usable payload inside 142B 0x32 @ 46.875 Hz!
static inline void ds5_build_bt_32_half_haptics_full_speaker(
    uint8_t out142[DS5_BT_REPORT_32_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    bool    headset_path,
    const uint8_t hap64[DS5_HAPTICS_BLOCK_SIZE],
    const uint8_t opus60[2 * DS5_OPUS_ULTRA_SIZE])
{
    memset(out142, 0, DS5_BT_REPORT_32_SIZE);
    out142[0] = DS5_BT_REPORT_32_ID;
    out142[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out142[2] = 0x91u;
    out142[3] = 6u;
    out142[4] = 0x7Eu;
    out142[5] = ctrl_buf_frames;
    out142[6] = ctrl_buf_frames;
    out142[7] = ctrl_buf_frames;
    out142[8] = ctrl_buf_frames;
    out142[9] = packet_counter;

    // 0x92 Single-block 3 kHz HD Haptics (2 + 64 = 66B at offsets 10..75)
    out142[10] = 0x92u;
    out142[11] = DS5_HAPTICS_BLOCK_SIZE;
    if (hap64) {
        memcpy(out142 + 12, hap64, DS5_HAPTICS_BLOCK_SIZE);
    }

    // 0xD3/0xD6 Double-block 24 kbps Hard CBR Opus Speaker/Headset (2 + 60 = 62B at offsets 76..137)
    out142[76] = (uint8_t)((headset_path ? 0x16u : 0x13u) | 0x40u | 0x80u);
    out142[77] = DS5_OPUS_ULTRA_SIZE;
    if (opus60) {
        memcpy(out142 + 78, opus60, 2 * DS5_OPUS_ULTRA_SIZE);
    }

    ds5_fill_crc32_bt(out142, DS5_BT_REPORT_32_SIZE);
}

// Build 206-byte Bluetooth Output Report 0x33: 100% HD Haptics (0xD2 2x64B) + 100% 24kbps Speaker (0xD3 2x30B) @ 46.875 Hz
// Exact layout: id(1) + seq(1) + 0x91(8) + 0xD2(130) + 0xD3(62) + CRC32(4) = 206B (9.66 KB/s)
static inline void ds5_build_bt_33_full_hap_24k_spk(
    uint8_t out206[DS5_BT_REPORT_33_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    bool    headset_path,
    const uint8_t hap128[2 * DS5_HAPTICS_BLOCK_SIZE],
    const uint8_t opus60[2 * DS5_OPUS_ULTRA_SIZE])
{
    memset(out206, 0, DS5_BT_REPORT_33_SIZE);
    out206[0] = DS5_BT_REPORT_33_ID;
    out206[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out206[2] = 0x91u;
    out206[3] = 6u;
    out206[4] = 0x7Eu;
    out206[5] = ctrl_buf_frames;
    out206[6] = ctrl_buf_frames;
    out206[7] = ctrl_buf_frames;
    out206[8] = ctrl_buf_frames;
    out206[9] = packet_counter;

    out206[10] = 0xD2u;
    out206[11] = DS5_HAPTICS_BLOCK_SIZE;
    if (hap128) {
        memcpy(out206 + 12, hap128, 2 * DS5_HAPTICS_BLOCK_SIZE);
    }

    out206[140] = (uint8_t)((headset_path ? 0x16u : 0x13u) | 0x40u | 0x80u);
    out206[141] = DS5_OPUS_ULTRA_SIZE;
    if (opus60) {
        memcpy(out206 + 142, opus60, 2 * DS5_OPUS_ULTRA_SIZE);
    }

    ds5_fill_crc32_bt(out206, DS5_BT_REPORT_33_SIZE);
}

// Build 270-byte Bluetooth Output Report 0x34: 100% HD Haptics (0xD2 2x64B) + 100% 48kbps Speaker (0xD3 2x60B) @ 46.875 Hz
// Exact layout: id(1) + seq(1) + 0x91(8) + 0xD2(130) + 0xD3(122) + pad(4) + CRC32(4) = 270B (12.66 KB/s)
static inline void ds5_build_bt_34_full_hap_48k_spk(
    uint8_t out270[DS5_BT_REPORT_34_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    bool    headset_path,
    const uint8_t hap128[2 * DS5_HAPTICS_BLOCK_SIZE],
    const uint8_t opus120[2 * DS5_OPUS_COMPACT_SIZE])
{
    memset(out270, 0, DS5_BT_REPORT_34_SIZE);
    out270[0] = DS5_BT_REPORT_34_ID;
    out270[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out270[2] = 0x91u;
    out270[3] = 6u;
    out270[4] = 0x7Eu;
    out270[5] = ctrl_buf_frames;
    out270[6] = ctrl_buf_frames;
    out270[7] = ctrl_buf_frames;
    out270[8] = ctrl_buf_frames;
    out270[9] = packet_counter;

    out270[10] = 0xD2u;
    out270[11] = DS5_HAPTICS_BLOCK_SIZE;
    if (hap128) {
        memcpy(out270 + 12, hap128, 2 * DS5_HAPTICS_BLOCK_SIZE);
    }

    out270[140] = (uint8_t)((headset_path ? 0x16u : 0x13u) | 0x40u | 0x80u);
    out270[141] = DS5_OPUS_COMPACT_SIZE;
    if (opus120) {
        memcpy(out270 + 142, opus120, 2 * DS5_OPUS_COMPACT_SIZE);
    }

    ds5_fill_crc32_bt(out270, DS5_BT_REPORT_34_SIZE);
}

// Build 398-byte Bluetooth Output Report 0x36 (double-block 0xD2 + 0xD3 48kbps) for active-mode 398B wire-size bench
static inline void ds5_build_bt_36_double_48k(
    uint8_t out398[DS5_BT_REPORT_36_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    bool    headset_path,
    const uint8_t hap128[2 * DS5_HAPTICS_BLOCK_SIZE],
    const uint8_t opus120[2 * DS5_OPUS_COMPACT_SIZE])
{
    memset(out398, 0, DS5_BT_REPORT_36_SIZE);
    out398[0] = DS5_BT_REPORT_36_ID;
    out398[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out398[2] = 0x91u;
    out398[3] = 6u;
    out398[4] = 0x7Eu;
    out398[5] = ctrl_buf_frames;
    out398[6] = ctrl_buf_frames;
    out398[7] = ctrl_buf_frames;
    out398[8] = ctrl_buf_frames;
    out398[9] = packet_counter;

    out398[10] = 0xD2u;
    out398[11] = DS5_HAPTICS_BLOCK_SIZE;
    if (hap128) {
        memcpy(out398 + 12, hap128, 2 * DS5_HAPTICS_BLOCK_SIZE);
    }

    out398[140] = (uint8_t)((headset_path ? 0x16u : 0x13u) | 0x40u | 0x80u);
    out398[141] = DS5_OPUS_COMPACT_SIZE;
    if (opus120) {
        memcpy(out398 + 142, opus120, 2 * DS5_OPUS_COMPACT_SIZE);
    }

    ds5_fill_crc32_bt(out398, DS5_BT_REPORT_36_SIZE);
}

// Build 398-byte Bluetooth Output Report 0x36: Single-block Full 160kbps (200B) Opus + 64B Haptics + 63B State
// Standard 398-byte DualSense 0x36 report layout for Tier-1 L2CAP Interrupt transport (10.667 ms @ 93.75 Hz)
static inline void ds5_build_bt_36_full(
    uint8_t out398[DS5_BT_REPORT_36_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    bool    headset_path,
    uint8_t speaker_vol,
    uint8_t headphone_vol,
    uint8_t speaker_preamp,
    const uint8_t hap64[DS5_HAPTICS_BLOCK_SIZE],
    const uint8_t opus200[DS5_OPUS_FULL_SIZE])
{
    memset(out398, 0, DS5_BT_REPORT_36_SIZE);
    out398[0] = DS5_BT_REPORT_36_ID;
    out398[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    // 0x11 Config block (mask 0xFE = mic muted so 0xD4 input stream does not flood BT)
    out398[2] = 0x91u;
    out398[3] = 7u;
    out398[4] = 0xFEu;
    out398[5] = ctrl_buf_frames;
    out398[6] = ctrl_buf_frames;
    out398[7] = ctrl_buf_frames;
    out398[8] = ctrl_buf_frames;
    out398[9] = ctrl_buf_frames;
    out398[10] = packet_counter;

    // 0x10 State snapshot (63 bytes at offset 13..75)
    out398[11] = 0x90u;
    out398[12] = DS5_STATE_SNAP_SIZE;
    uint8_t* st = out398 + 13;
    st[0] = 0xFDu; // audio controls enabled, audio haptics enabled (bit 1 = 0)
    st[1] = 0xE3u; // power_save + motor_reduction + audio_control2 preamp enabled
    st[4] = headphone_vol;
    st[5] = speaker_vol;
    st[6] = 0x00u; // mic vol = 0
    st[7] = headset_path ? 0x00u : 0x30u; // audio_control
    st[9] = 0x10u; // power_save: mute mic only
    st[36] = 0x00u; // 0 dB reduction (100% power)
    st[37] = (speaker_preamp <= 7u) ? speaker_preamp : 4u; // preamp boost
    st[38] = 0x04u; // modern BT haptics control

    // 0x12 Haptics block (64 bytes at offset 78..141)
    out398[76] = 0x92u;
    out398[77] = DS5_HAPTICS_BLOCK_SIZE;
    if (hap64) {
        memcpy(out398 + 78, hap64, DS5_HAPTICS_BLOCK_SIZE);
    }

    // 0x13/0x16 Speaker/Headset Opus block (200 bytes at offset 144..343)
    out398[142] = (uint8_t)((headset_path ? 0x16u : 0x13u) | 0x80u);
    out398[143] = DS5_OPUS_FULL_SIZE;
    if (opus200) {
        memcpy(out398 + 144, opus200, DS5_OPUS_FULL_SIZE);
    }

    ds5_fill_crc32_bt(out398, DS5_BT_REPORT_36_SIZE);
}

// Build 547-byte Bluetooth Output Report 0x39: Double-block Full 160kbps (2x200B) Opus + 2x64B Haptics (21.333 ms)
static inline void ds5_build_bt_39_full(
    uint8_t out547[DS5_BT_REPORT_39_SIZE],
    uint8_t seq4,
    uint8_t packet_counter,
    uint8_t ctrl_buf_frames,
    bool    headset_path,
    const uint8_t hap128[2 * DS5_HAPTICS_BLOCK_SIZE],
    const uint8_t opus400[2 * DS5_OPUS_FULL_SIZE])
{
    memset(out547, 0, DS5_BT_REPORT_39_SIZE);
    out547[0] = DS5_BT_REPORT_39_ID;
    out547[1] = (uint8_t)((seq4 & 0x0Fu) << 4);
    out547[2] = 0x91u;
    out547[3] = 6u;
    out547[4] = 0x7Eu;
    out547[5] = ctrl_buf_frames;
    out547[6] = ctrl_buf_frames;
    out547[7] = ctrl_buf_frames;
    out547[8] = ctrl_buf_frames;
    out547[9] = packet_counter;

    out547[10] = 0xD2u;
    out547[11] = DS5_HAPTICS_BLOCK_SIZE;
    if (hap128) {
        memcpy(out547 + 12, hap128, 2 * DS5_HAPTICS_BLOCK_SIZE);
    }

    out547[140] = (uint8_t)((headset_path ? 0x16u : 0x13u) | 0x40u | 0x80u);
    out547[141] = DS5_OPUS_FULL_SIZE;
    if (opus400) {
        memcpy(out547 + 142, opus400, 2 * DS5_OPUS_FULL_SIZE);
    }

    ds5_fill_crc32_bt(out547, DS5_BT_REPORT_39_SIZE);
}

// Parse DualSense USB (0x01, 64B) or Bluetooth full (0x31, 78B) input report for battery & 3.5mm jack state
static inline Ds5InputParsed ds5_parse_input_report(const uint8_t* report, size_t len) {
    Ds5InputParsed out;
    memset(&out, 0, sizeof(out));
    if (!report || len < 56u) return out;

    size_t status_off = 0;
    if (report[0] == 0x01u && len >= 64u) {
        // USB 0x01 input report: status0 (battery) at byte 53, status1 (ext_dev_flags) at byte 54
        status_off = 53u;
    } else if (report[0] == 0x31u && len >= 78u) {
        // BT 0x31 input report: payload shifted by +1 byte after report_id + bt_flags -> byte 54, 55
        status_off = 54u;
    } else {
        return out;
    }

    uint8_t s0 = report[status_off];
    uint8_t s1 = report[status_off + 1u];
    uint8_t bat_lvl = s0 & 0x0Fu;     // 0..10 (10 = 100%)
    uint8_t bat_state = (s0 >> 4) & 0x0Fu; // 0=discharging, 1=charging, 2=full

    out.valid = true;
    out.report_id = report[0];
    if (bat_state == 2u) {
        out.battery_percent = 100u;
        out.charging = true;
    } else {
        uint8_t pct = (uint8_t)((bat_lvl * 10u) + 5u);
        if (pct > 100u) pct = 100u;
        out.battery_percent = pct;
        out.charging = (bat_state == 1u);
    }
    out.headset_plugged = (s1 & 0x01u) != 0;
    out.mic_plugged = (s1 & 0x02u) != 0;
    return out;
}

// Touchpad: two tracked fingers plus the pad click, from a USB 0x01 (64B) or BT 0x31 (78B) input report.
// Layout verified on hardware (USB offsets; BT 0x31 payload is shifted +1 like the battery bytes):
//   [10] buttons2: bit 1 (0x02) = touchpad click
//   [33..36] finger 1, [37..40] finger 2, each: byte0 = id (bits 0..6), bit 7 set = NOT touching;
//            byte1 = X low 8; byte2 = X high 4 (bits 0..3) | Y low 4 (bits 4..7); byte3 = Y high 8
#define DS5_TOUCH_MAX_X 1919u
#define DS5_TOUCH_MAX_Y 1079u

typedef struct Ds5TouchFinger {
    bool     down;
    uint8_t  id;   // increments each time the finger is lifted and placed again (0..127)
    uint16_t x;    // 0..DS5_TOUCH_MAX_X
    uint16_t y;    // 0..DS5_TOUCH_MAX_Y
} Ds5TouchFinger;

typedef struct Ds5TouchState {
    bool           valid;
    bool           click;
    Ds5TouchFinger finger[2];
} Ds5TouchState;

static inline Ds5TouchState ds5_parse_touch(const uint8_t* report, size_t len) {
    Ds5TouchState out;
    memset(&out, 0, sizeof(out));
    if (!report || len == 0) return out;

    const uint8_t* p = NULL;
    if (report[0] == 0x01u && len >= 64u) {
        p = report;
    } else if (report[0] == 0x31u && len >= 78u) {
        p = report + 1;
    } else {
        return out;
    }

    out.valid = true;
    out.click = (p[10] & 0x02u) != 0;
    for (int f = 0; f < 2; ++f) {
        const uint8_t* t = p + 33 + f * 4;
        if (t[0] & 0x80u) continue; // not touching
        out.finger[f].down = true;
        out.finger[f].id = (uint8_t)(t[0] & 0x7Fu);
        out.finger[f].x = (uint16_t)(t[1] | ((t[2] & 0x0Fu) << 8));
        out.finger[f].y = (uint16_t)((t[2] >> 4) | ((uint16_t)t[3] << 4));
    }
    return out;
}

#ifdef __cplusplus
}
#endif
