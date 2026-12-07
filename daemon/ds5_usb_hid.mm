#import <CoreFoundation/CoreFoundation.h>
#import <IOKit/hid/IOHIDDevice.h>

#include "daemon/daemon_state.hpp"
#include "daemon/logger.hpp"

#include <cstring>
#include <mutex>
#include <thread>

namespace bpds {

namespace {

struct UsbHidImpl {
    std::mutex mu;
    IOHIDDeviceRef dev = nullptr;
    bool is_edge = false;
    bool has_right_trig = false;
    bool has_left_trig = false;
    uint8_t cached_right_trig[11]{};
    uint8_t cached_left_trig[11]{};
    bool has_last_47 = false;
    uint8_t last_47[47]{};
    uint64_t last_send_ms = 0;
    uint64_t last_r_trig_ms = 0;
    uint64_t last_l_trig_ms = 0;
};

UsbHidImpl g_usb_hid;

} // namespace

UsbHidTransport& UsbHidTransport::instance() {
    static UsbHidTransport inst;
    return inst;
}

void UsbHidTransport::init(DaemonContext* ctx) {
    ctx_ = ctx;
}

void UsbHidTransport::attach(IOHIDDeviceRef dev, bool is_edge) {
    if (!dev) return;
    {
        std::lock_guard<std::mutex> lk(g_usb_hid.mu);
        if (g_usb_hid.dev == dev) return;
        if (g_usb_hid.dev) {
            CFRelease(g_usb_hid.dev);
        }
        CFRetain(dev);
        g_usb_hid.dev = dev;
        g_usb_hid.is_edge = is_edge;
        g_usb_hid.has_right_trig = false;
        g_usb_hid.has_left_trig = false;
        g_usb_hid.has_last_47 = false;
    }
    attached_.store(true, std::memory_order_release);
    BPDS_LOG(BPDS_LOG_USB, "USB DualSense HID attached (edge=%d)", is_edge ? 1 : 0);
    send_audio_init();
}

void UsbHidTransport::detach(IOHIDDeviceRef dev) {
    std::lock_guard<std::mutex> lk(g_usb_hid.mu);
    if (g_usb_hid.dev && g_usb_hid.dev == dev) {
        CFRelease(g_usb_hid.dev);
        g_usb_hid.dev = nullptr;
        attached_.store(false, std::memory_order_release);
        BPDS_LOG(BPDS_LOG_USB, "USB DualSense HID detached");
    }
}

void UsbHidTransport::send_audio_init() {
    uint8_t sony47[47]{};
    Config cfg = ctx_ ? ctx_->snapshot_config() : Config{};
    uint8_t path = (ctx_ && ctx_->headset_plugged.load(std::memory_order_relaxed))
                       ? DS5_AUDIO_PATH_HEADSET
                       : DS5_AUDIO_PATH_SPEAKER;
    ds5_apply_audio_preamp_47(sony47, path, cfg.speaker_volume, 0x7Fu, cfg.speaker_preamp,
                              cfg.trigger_reduction, false /* USB mic enabled! */, true);
    send_common47(sony47, true);
    BPDS_LOG(BPDS_LOG_USB, "USB 0x02 audio/preamp init sent (vol=%u preamp=%u path=%u)",
             cfg.speaker_volume, cfg.speaker_preamp, path);
}

bool UsbHidTransport::send_common47(const uint8_t in47[47], bool force_send) {
    if (!in47) return false;
    std::lock_guard<std::mutex> lk(g_usb_hid.mu);
    if (!g_usb_hid.dev) return false;

    uint8_t sony47[47];
    std::memcpy(sony47, in47, 47);

    const uint64_t now = steady_now_ms();

    // Preserve active Adaptive Trigger state across partial reports
    if ((sony47[0] & 0x04u) != 0) {
        if (!g_usb_hid.has_right_trig || std::memcmp(g_usb_hid.cached_right_trig, sony47 + 10, 11) != 0) {
            uint64_t dt = g_usb_hid.last_r_trig_ms ? (now - g_usb_hid.last_r_trig_ms) : 0;
            g_usb_hid.last_r_trig_ms = now;
            BPDS_LOG(BPDS_LOG_TRIGGERS, "USB Trigger R -> mode=0x%02x (%02x %02x %02x %02x) dt=%llums",
                     sony47[10], sony47[11], sony47[12], sony47[13], sony47[14], (unsigned long long)dt);
        }
        std::memcpy(g_usb_hid.cached_right_trig, sony47 + 10, 11);
        g_usb_hid.has_right_trig = true;
    } else if (g_usb_hid.has_right_trig && ds5_is_trigger_active_mode(g_usb_hid.cached_right_trig[0])) {
        std::memcpy(sony47 + 10, g_usb_hid.cached_right_trig, 11);
        sony47[0] |= 0x04u;
    }

    if ((sony47[0] & 0x08u) != 0) {
        if (!g_usb_hid.has_left_trig || std::memcmp(g_usb_hid.cached_left_trig, sony47 + 21, 11) != 0) {
            uint64_t dt = g_usb_hid.last_l_trig_ms ? (now - g_usb_hid.last_l_trig_ms) : 0;
            g_usb_hid.last_l_trig_ms = now;
            BPDS_LOG(BPDS_LOG_TRIGGERS, "USB Trigger L -> mode=0x%02x (%02x %02x %02x %02x) dt=%llums",
                     sony47[21], sony47[22], sony47[23], sony47[24], sony47[25], (unsigned long long)dt);
        }
        std::memcpy(g_usb_hid.cached_left_trig, sony47 + 21, 11);
        g_usb_hid.has_left_trig = true;
    } else if (g_usb_hid.has_left_trig && ds5_is_trigger_active_mode(g_usb_hid.cached_left_trig[0])) {
        std::memcpy(sony47 + 21, g_usb_hid.cached_left_trig, 11);
        sony47[0] |= 0x08u;
    }

    // Keep voice-coil haptics, audio preamp, and configured routing intact
    Config cfg = ctx_ ? ctx_->snapshot_config() : Config{};
    uint8_t path = (ctx_ && ctx_->headset_plugged.load(std::memory_order_relaxed))
                       ? DS5_AUDIO_PATH_HEADSET
                       : DS5_AUDIO_PATH_SPEAKER;
    ds5_apply_audio_preamp_47(sony47, path, cfg.speaker_volume, 0x7Fu, cfg.speaker_preamp,
                              cfg.trigger_reduction, false, true);

    if (!force_send && g_usb_hid.has_last_47 &&
        std::memcmp(g_usb_hid.last_47, sony47, 47) == 0 &&
        (now - g_usb_hid.last_send_ms) < 250u) {
        if (ctx_) ctx_->metrics.hid_dedup.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    uint8_t pkt[DS5_USB_REPORT_SIZE];
    ds5_build_usb_02(pkt, sony47);
    IOReturn rc = IOHIDDeviceSetReport(g_usb_hid.dev, kIOHIDReportTypeOutput, DS5_USB_REPORT_ID, pkt, sizeof(pkt));
    if (rc == kIOReturnSuccess) {
        std::memcpy(g_usb_hid.last_47, sony47, 47);
        g_usb_hid.has_last_47 = true;
        g_usb_hid.last_send_ms = now;
        if (ctx_) ctx_->metrics.usb_02_sent.fetch_add(1, std::memory_order_relaxed);
        BPDS_LOG(BPDS_LOG_HID, "USB 0x02 sent OK (f0=0x%02x f1=0x%02x spk=%u preamp=%u)",
                 sony47[0], sony47[1], sony47[5], sony47[37]);
        return true;
    }
    BPDS_LOG(BPDS_LOG_USB, "USB 0x02 IOHIDDeviceSetReport failed rc=0x%08x", rc);
    return false;
}

void UsbHidTransport::run_trigger_test() {
    uint8_t s[47]{};
    // 1. Heavy continuous resistance (mode 0x01) on L2 & R2
    s[0] = 0x0Cu;
    s[10] = 0x01; s[11] = 0x20; s[12] = 0xFF;
    s[21] = 0x01; s[22] = 0x20; s[23] = 0xFF;
    send_common47(s, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // 2. Weapon click (mode 0x02)
    std::memset(s, 0, sizeof(s));
    s[0] = 0x0Cu;
    s[10] = 0x02; s[11] = 0x20; s[12] = 0x60; s[13] = 0xFF;
    s[21] = 0x02; s[22] = 0x20; s[23] = 0x60; s[24] = 0xFF;
    send_common47(s, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // 3. Vibration trigger (mode 0x06)
    std::memset(s, 0, sizeof(s));
    s[0] = 0x0Cu;
    s[10] = 0x06; s[11] = 0x10; s[12] = 0xFF; s[13] = 0x28;
    s[21] = 0x06; s[22] = 0x10; s[23] = 0xFF; s[24] = 0x28;
    send_common47(s, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // 4. Reset to off (mode 0x05)
    std::memset(s, 0, sizeof(s));
    s[0] = 0x0Cu;
    s[10] = 0x05;
    s[21] = 0x05;
    send_common47(s, true);
}

} // namespace bpds
