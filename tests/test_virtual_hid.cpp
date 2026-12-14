#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>

#include "protocol/bpds_hid_shm.h"
#include "protocol/ds5_hid_protocol.h"

int main() {
    // 1. Test BT 0x31 (78B) -> USB 0x01 (64B) normalization
    uint8_t bt78[78]{};
    bt78[0] = 0x31u;
    bt78[1] = 0x02u; // bt_tag
    bt78[2] = 0x11u; // LX
    bt78[3] = 0x22u; // LY
    bt78[4] = 0x33u; // RX
    bt78[5] = 0x44u; // RY
    bt78[6] = 0x55u; // L2
    bt78[7] = 0x66u; // R2
    bt78[9] = 0x28u; // Cross button + neutral dpad
    bt78[54] = 0x19u; // battery state/level
    bt78[55] = 0x03u; // headset + mic plugged

    uint8_t usb64[64]{};
    assert(ds5_normalize_input_to_usb01(bt78, sizeof(bt78), usb64));
    assert(usb64[0] == 0x01u);
    assert(usb64[1] == 0x11u);
    assert(usb64[2] == 0x22u);
    assert(usb64[3] == 0x33u);
    assert(usb64[4] == 0x44u);
    assert(usb64[5] == 0x55u);
    assert(usb64[6] == 0x66u);
    assert(usb64[8] == 0x28u);
    assert(usb64[53] == 0x19u);
    assert(usb64[54] == 0x03u);

    // 2. Test USB 0x01 (64B) passthrough
    uint8_t usb_out[64]{};
    assert(ds5_normalize_input_to_usb01(usb64, sizeof(usb64), usb_out));
    assert(std::memcmp(usb64, usb_out, 64) == 0);

    // 3. Test 10-byte basic BT 0x01 fallback
    uint8_t bt10[10] = {0x01, 0x70, 0x80, 0x90, 0xA0, 0x28, 0x0C, 0x01, 0xFE, 0xFD};
    uint8_t usb_from10[64]{};
    assert(ds5_normalize_input_to_usb01(bt10, sizeof(bt10), usb_from10));
    assert(usb_from10[0] == 0x01u);
    assert(usb_from10[1] == 0x70u && usb_from10[5] == 0xFEu && usb_from10[6] == 0xFDu && usb_from10[8] == 0x28u);

    // 4. Test lock-free seqlock SHM concurrent write/read + feature cache
    BpdsHidShm shm{};
    shm.magic = BPDS_HID_SHM_MAGIC;
    shm.version = BPDS_HID_SHM_VERSION;
    shm.connected = 1;
    shm.is_edge = 0;
    shm.feat_05_calib[0] = 0x05u;
    shm.feat_05_calib[40] = 0xABu;
    shm.feature_mask = BPDS_FEAT_HAS_05_CALIB;

    uint8_t fbuf[41]{};
    size_t flen = 0;
    assert(bpds_hid_shm_read_feature(&shm, 0x05u, fbuf, sizeof(fbuf), &flen));
    assert(flen == 41u && fbuf[0] == 0x05u && fbuf[40] == 0xABu);

    std::atomic<bool> done{false};
    std::thread writer([&]() {
        for (uint32_t i = 1; i <= 20000; ++i) {
            uint32_t s = __atomic_load_n(&shm.seq, __ATOMIC_RELAXED);
            __atomic_store_n(&shm.seq, s + 1u, __ATOMIC_RELEASE);
            shm.usb_input[0] = 0x01u;
            uint8_t v = static_cast<uint8_t>(i & 0xFFu);
            std::memset(&shm.usb_input[1], v, 63);
            shm.input_counter = i;
            __atomic_store_n(&shm.seq, s + 2u, __ATOMIC_RELEASE);
        }
        done.store(true, std::memory_order_release);
    });

    int reads = 0;
    while (!done.load(std::memory_order_acquire) || reads < 100) {
        uint8_t snap[64]{};
        uint32_t cnt = 0;
        uint8_t conn = 0, edge = 0;
        if (bpds_hid_shm_read_input(&shm, snap, &cnt, &conn, &edge)) {
            assert(conn == 1 && edge == 0);
            if (cnt > 0) {
                uint8_t expected = static_cast<uint8_t>(cnt & 0xFFu);
                for (int b = 1; b < 64; ++b) {
                    assert(snap[b] == expected); // zero torn reads!
                }
            }
            ++reads;
        }
    }
    writer.join();

    std::printf("test_virtual_hid: ALL PASSED (concurrent zero-tear reads=%d)\n", reads);
    return 0;
}
