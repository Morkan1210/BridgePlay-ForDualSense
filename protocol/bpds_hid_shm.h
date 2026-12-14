#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// BridgePlay-ForDualSense Lock-Free Input & Feature Report Shared Memory
// Written by macOS bpds-daemon (IOHID RunLoop), read by Win64 bpds_core.dll
// via Z:\tmp\bpds-hid-shm at native DualSense polling rate (250-1000 Hz).
// ---------------------------------------------------------------------------
#define BPDS_HID_SHM_PATH      "/tmp/bpds-hid-shm"
#define BPDS_HID_SHM_WIN_PATH  L"Z:\\tmp\\bpds-hid-shm"
#define BPDS_HID_SHM_MAGIC     0x48534450u /* "PDSH" little-endian */
#define BPDS_HID_SHM_VERSION   1u

#define BPDS_FEAT_HAS_05_CALIB 0x01u
#define BPDS_FEAT_HAS_09_MAC   0x02u
#define BPDS_FEAT_HAS_20_FW    0x04u

typedef struct BpdsHidShm {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;                 // Seqlock: odd = write in progress, even = stable snapshot
    uint32_t input_counter;       // Monotonic count of published input reports
    uint8_t  connected;           // 1 if DualSense or DualSense Edge attached
    uint8_t  is_edge;             // 0 = DualSense (0x0CE6), 1 = DualSense Edge (0x0DF2)
    uint8_t  transport;           // BpdsTransport (1=USB, 2=BT_L2CAP, 3=BT_HID)
    uint8_t  feature_mask;        // Bitmask of cached real hardware feature reports
    uint32_t pad0;                // Explicit 8-byte alignment for input_timestamp_us
    uint64_t input_timestamp_us;  // Monotonic timestamp in microseconds
    uint8_t  usb_input[64];       // Latest canonical 64-byte USB 0x01 input report
    uint8_t  feat_05_calib[41];   // Feature Report 0x05 (41B IMU calibration)
    uint8_t  feat_09_mac[20];     // Feature Report 0x09 (20B MAC / pairing info)
    uint8_t  feat_20_fw[64];      // Feature Report 0x20 (64B firmware / hardware version)
    uint8_t  container_guid[16];  // Canonical GUID matching 4ch Virtual DualSense WASAPI
    uint8_t  reserved[275];       // Pad to 512 bytes
} BpdsHidShm;

// Lock-free seqlock snapshot reader (safe across macOS writer <-> Wine Win64 reader)
static inline bool bpds_hid_shm_read_input(
    const volatile BpdsHidShm* shm,
    uint8_t out_usb64[64],
    uint32_t* out_counter,
    uint8_t* out_connected,
    uint8_t* out_is_edge)
{
    if (!shm || !out_usb64) return false;
    if (__atomic_load_n(&shm->magic, __ATOMIC_ACQUIRE) != BPDS_HID_SHM_MAGIC) return false;
    if (__atomic_load_n(&shm->version, __ATOMIC_ACQUIRE) != BPDS_HID_SHM_VERSION) return false;

    for (int attempt = 0; attempt < 8; ++attempt) {
        uint32_t s1 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue; // writer active

        uint8_t tmp[64];
        for (size_t i = 0; i < 64; ++i) tmp[i] = shm->usb_input[i];
        uint32_t cnt = shm->input_counter;
        uint8_t conn = shm->connected;
        uint8_t edge = shm->is_edge;

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            memcpy(out_usb64, tmp, 64);
            if (out_counter) *out_counter = cnt;
            if (out_connected) *out_connected = conn;
            if (out_is_edge) *out_is_edge = edge;
            return true;
        }
    }
    return false;
}

static inline bool bpds_hid_shm_read_feature(
    const volatile BpdsHidShm* shm,
    uint8_t report_id,
    uint8_t* out_buf,
    size_t max_len,
    size_t* out_len)
{
    if (!shm || !out_buf || max_len == 0) return false;
    if (__atomic_load_n(&shm->magic, __ATOMIC_ACQUIRE) != BPDS_HID_SHM_MAGIC) return false;

    for (int attempt = 0; attempt < 8; ++attempt) {
        uint32_t s1 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;

        uint8_t mask = shm->feature_mask;
        const volatile uint8_t* src = NULL;
        size_t need = 0;
        if (report_id == 0x05u && (mask & BPDS_FEAT_HAS_05_CALIB)) {
            src = shm->feat_05_calib;
            need = 41u;
        } else if (report_id == 0x09u && (mask & BPDS_FEAT_HAS_09_MAC)) {
            src = shm->feat_09_mac;
            need = 20u;
        } else if (report_id == 0x20u && (mask & BPDS_FEAT_HAS_20_FW)) {
            src = shm->feat_20_fw;
            need = 64u;
        } else {
            return false;
        }
        size_t n = (need < max_len) ? need : max_len;
        uint8_t tmp[64];
        for (size_t i = 0; i < n; ++i) tmp[i] = src[i];

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            memcpy(out_buf, tmp, n);
            if (out_len) *out_len = n;
            return true;
        }
    }
    return false;
}

#ifdef __cplusplus
}
#endif
