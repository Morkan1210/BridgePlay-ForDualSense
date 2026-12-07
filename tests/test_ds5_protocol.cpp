#include "protocol/ds5_hid_protocol.h"
#include "protocol/bpds_ipc.h"

#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
    // 1. Verify CRC32 determinism & non-zero output on 0x31
    uint8_t sony47[47]{};
    ds5_apply_audio_preamp_47(sony47, DS5_AUDIO_PATH_SPEAKER, 100, 127, 4, 0, true, true);
    assert((sony47[0] & 0x02u) == 0);   // audio haptics NOT disabled
    assert((sony47[0] & 0xB0u) == 0xB0u);
    assert((sony47[1] & 0x80u) == 0x80u); // AUDIO_CONTROL2_ENABLE set!
    assert(sony47[5] == 100u);          // speaker vol
    assert(sony47[7] == 0x30u);         // internal speaker path
    assert((sony47[9] & 0x10u) == 0x10u); // BT mic muted
    assert(sony47[36] == 0x00u);        // 0 dB trigger/haptic reduction = 100% power
    assert(sony47[37] == 4u);           // speaker preamp = 4

    // 2. USB 0x02 round-trip extraction
    uint8_t usb02[DS5_USB_REPORT_SIZE]{};
    ds5_build_usb_02(usb02, sony47);
    assert(usb02[0] == 0x02u);
    assert(usb02[38] == 4u);            // preamp at offset 1+37=38
    uint8_t extracted_usb[47]{};
    assert(ds5_extract_common47(usb02, sizeof(usb02), extracted_usb));
    assert(std::memcmp(extracted_usb, sony47, 47) == 0);

    // 3. BT 0x31 round-trip extraction & CRC32 check
    uint8_t bt31[DS5_BT_REPORT_31_SIZE]{};
    ds5_build_bt_31(bt31, 0x0Au, sony47);
    assert(bt31[0] == 0x31u);
    assert(bt31[1] == 0xA0u);
    assert(bt31[2] == 0x10u);
    assert(bt31[40] == 4u);             // preamp at offset 3+37=40
    uint32_t crc_check = ds5_crc32_bt_output(bt31, sizeof(bt31));
    uint32_t stored = static_cast<uint32_t>(bt31[74]) | (static_cast<uint32_t>(bt31[75]) << 8) |
                      (static_cast<uint32_t>(bt31[76]) << 16) | (static_cast<uint32_t>(bt31[77]) << 24);
    assert(crc_check == stored && crc_check != 0u);
    uint8_t extracted_bt[47]{};
    assert(ds5_extract_common47(bt31, sizeof(bt31), extracted_bt));
    assert(std::memcmp(extracted_bt, sony47, 47) == 0);

    // 4. BT 0x32 double haptics layout (142B)
    uint8_t hap128[128];
    for (int i = 0; i < 128; ++i) hap128[i] = static_cast<uint8_t>(i);
    uint8_t bt32[DS5_BT_REPORT_32_SIZE]{};
    ds5_build_bt_32_haptics_double(bt32, 3, 42, 48, hap128);
    assert(bt32[0] == 0x32u && bt32[1] == 0x30u);
    assert(bt32[2] == 0x91u && bt32[3] == 4u && bt32[4] == 0x66u && bt32[7] == 42u);
    assert(bt32[8] == 0xD2u && bt32[9] == 64u);
    assert(std::memcmp(bt32 + 10, hap128, 128) == 0);

    // 4b. BT 0x32 combined single-block (0x91 + 0x92 + 0x93 = 136B payload)
    uint8_t opus60[DS5_OPUS_COMPACT_SIZE];
    std::memset(opus60, 0xAB, sizeof(opus60));
    uint8_t bt32c[DS5_BT_REPORT_32_SIZE]{};
    ds5_build_bt_32_combined_single(bt32c, 4, 9, 48, false, hap128, opus60);
    assert(bt32c[0] == 0x32u && bt32c[1] == 0x40u && bt32c[10] == 0x92u && bt32c[11] == 64u);
    assert(bt32c[76] == 0x93u && bt32c[77] == DS5_OPUS_COMPACT_SIZE);
    assert(std::memcmp(bt32c + 12, hap128, 64) == 0);
    assert(std::memcmp(bt32c + 78, opus60, DS5_OPUS_COMPACT_SIZE) == 0);

    // 4c. BT 0x32 half-duty haptics (0x92 1x64B) + full-rate 24kbps speaker (0xD3 2x30B) = 136B exact
    uint8_t opus_u60[2 * DS5_OPUS_ULTRA_SIZE];
    std::memset(opus_u60, 0xCD, sizeof(opus_u60));
    uint8_t bt32h[DS5_BT_REPORT_32_SIZE]{};
    ds5_build_bt_32_half_haptics_full_speaker(bt32h, 5, 10, 48, false, hap128, opus_u60);
    assert(bt32h[0] == 0x32u && bt32h[1] == 0x50u && bt32h[10] == 0x92u && bt32h[11] == 64u);
    assert(bt32h[76] == 0xD3u && bt32h[77] == DS5_OPUS_ULTRA_SIZE);
    assert(std::memcmp(bt32h + 12, hap128, 64) == 0);
    assert(std::memcmp(bt32h + 78, opus_u60, 2 * DS5_OPUS_ULTRA_SIZE) == 0);

    // 4d. BT 0x33 (206B: 100% 0xD2 + 100% 24kbps 0xD3) & 0x34 (270B: 100% 0xD2 + 100% 48kbps 0xD3)
    uint8_t bt33[DS5_BT_REPORT_33_SIZE]{};
    ds5_build_bt_33_full_hap_24k_spk(bt33, 6, 12, 48, false, hap128, opus_u60);
    assert(bt33[0] == 0x33u && bt33[10] == 0xD2u && bt33[140] == 0xD3u && bt33[141] == DS5_OPUS_ULTRA_SIZE);
    assert(std::memcmp(bt33 + 12, hap128, 128) == 0);
    assert(std::memcmp(bt33 + 142, opus_u60, 2 * DS5_OPUS_ULTRA_SIZE) == 0);

    uint8_t opus120[2 * DS5_OPUS_COMPACT_SIZE];
    std::memset(opus120, 0xEF, sizeof(opus120));
    uint8_t bt34[DS5_BT_REPORT_34_SIZE]{};
    ds5_build_bt_34_full_hap_48k_spk(bt34, 7, 14, 48, false, hap128, opus120);
    assert(bt34[0] == 0x34u && bt34[10] == 0xD2u && bt34[140] == 0xD3u && bt34[141] == DS5_OPUS_COMPACT_SIZE);
    assert(std::memcmp(bt34 + 12, hap128, 128) == 0);
    assert(std::memcmp(bt34 + 142, opus120, 2 * DS5_OPUS_COMPACT_SIZE) == 0);

    // 5. BT 0x36 (398B) & 0x39 (547B) full 200B Opus layouts
    uint8_t opus200[200]; std::memset(opus200, 0xFC, sizeof(opus200));
    uint8_t bt36[DS5_BT_REPORT_36_SIZE]{};
    ds5_build_bt_36_full(bt36, 5, 7, 64, false, 100, 127, 4, hap128, opus200);
    assert(bt36[0] == 0x36u && bt36[4] == 0xFEu && bt36[11] == 0x90u && bt36[76] == 0x92u && bt36[142] == 0x93u && bt36[143] == 200u);
    assert(bt36[13 + 37] == 4u);

    uint8_t opus400[400]; std::memset(opus400, 0xFC, sizeof(opus400));
    uint8_t bt39[DS5_BT_REPORT_39_SIZE]{};
    ds5_build_bt_39_full(bt39, 6, 8, 48, true, hap128, opus400);
    assert(bt39[0] == 0x39u && bt39[10] == 0xD2u && bt39[140] == 0xD6u && bt39[141] == 200u);

    // 6. Input report parser (USB 0x01 & BT 0x31 battery + 3.5mm jack)
    uint8_t in_usb[64]{};
    in_usb[0] = 0x01u;
    in_usb[53] = 0x17u; // charging (1), level 7 -> 75%
    in_usb[54] = 0x03u; // headset + mic plugged
    Ds5InputParsed pu = ds5_parse_input_report(in_usb, sizeof(in_usb));
    assert(pu.valid && pu.charging && pu.battery_percent == 75u && pu.headset_plugged && pu.mic_plugged);

    uint8_t in_bt[78]{};
    in_bt[0] = 0x31u;
    in_bt[54] = 0x20u; // full (2) -> 100%
    in_bt[55] = 0x01u; // headset only
    Ds5InputParsed pb = ds5_parse_input_report(in_bt, sizeof(in_bt));
    assert(pb.valid && pb.charging && pb.battery_percent == 100u && pb.headset_plugged && !pb.mic_plugged);

    std::printf("PASS: test_ds5_protocol (all 6 protocol & CRC assertions passed)\n");
    return 0;
}
