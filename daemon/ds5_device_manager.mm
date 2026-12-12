#import <CoreAudio/CoreAudio.h>
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/hid/IOHIDDevice.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hid/IOHIDManager.h>

#include "daemon/daemon_state.hpp"
#include <chrono>
#include "daemon/logger.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bpds {

namespace {

struct TrackedHid {
    bool is_usb = false;
    bool is_bt  = false;
    bool is_edge = false;
    uint8_t input_buf[128]{};
};

struct DevMgrImpl {
    std::mutex mu;
    IOHIDManagerRef mgr = nullptr;
    std::unordered_map<IOHIDDeviceRef, std::unique_ptr<TrackedHid>> devices;
    DaemonContext* ctx = nullptr;
    AudioObjectPropertyListenerBlock ca_listener = nil;
    AudioObjectPropertyListenerBlock ca_default_listener = nil;
};

DevMgrImpl g_mgr;

std::string cf_to_str(CFTypeRef ref) {
    if (!ref || CFGetTypeID(ref) != CFStringGetTypeID()) return {};
    char buf[256]{};
    if (CFStringGetCString(static_cast<CFStringRef>(ref), buf, sizeof(buf), kCFStringEncodingUTF8)) {
        return buf;
    }
    return {};
}

int32_t cf_to_int(CFTypeRef ref, int32_t def = 0) {
    if (!ref || CFGetTypeID(ref) != CFNumberGetTypeID()) return def;
    int32_t v = def;
    CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberSInt32Type, &v);
    return v;
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void on_input_report(void* context, IOReturn result, void* /*sender*/,
                     IOHIDReportType /*type*/, uint32_t /*reportID*/, uint8_t* report, CFIndex reportLength)
{
    if (result != kIOReturnSuccess || !report || reportLength < 56) return;
    auto* ctx = reinterpret_cast<DaemonContext*>(context);
    if (!ctx) return;

    Ds5TouchState touch = ds5_parse_touch(report, static_cast<size_t>(reportLength));
    if (touch.valid) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(ctx->touch_mutex);
            for (int f = 0; f < 2; ++f) {
                if (ctx->touch.finger[f].down != touch.finger[f].down) changed = true;
            }
            if (ctx->touch.click != touch.click) changed = true;
            ctx->touch = touch;
            ctx->touch_updated_ms = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
        }
        if (changed) {
            BPDS_LOG(BPDS_LOG_HID, "Touchpad: f1=%d(%u,%u) f2=%d(%u,%u) click=%d",
                     touch.finger[0].down ? 1 : 0, touch.finger[0].x, touch.finger[0].y,
                     touch.finger[1].down ? 1 : 0, touch.finger[1].x, touch.finger[1].y,
                     touch.click ? 1 : 0);
        }
    }

    Ds5InputParsed parsed = ds5_parse_input_report(report, static_cast<size_t>(reportLength));
    if (!parsed.valid) return;

    uint8_t prev_bat = ctx->battery_percent.exchange(parsed.battery_percent, std::memory_order_relaxed);
    bool prev_chg    = ctx->battery_charging.exchange(parsed.charging, std::memory_order_relaxed);
    bool prev_hp     = ctx->headset_plugged.exchange(parsed.headset_plugged, std::memory_order_acq_rel);
    bool prev_mic    = ctx->mic_plugged.exchange(parsed.mic_plugged, std::memory_order_acq_rel);

    if (prev_hp != parsed.headset_plugged || prev_mic != parsed.mic_plugged) {
        BPDS_LOG(BPDS_LOG_HID, "3.5mm jack state changed: headset=%d mic=%d (report=0x%02x)",
                 parsed.headset_plugged ? 1 : 0, parsed.mic_plugged ? 1 : 0, parsed.report_id);
        // Immediately re-apply audio routing on active transport
        if (UsbHidTransport::instance().is_attached()) UsbHidTransport::instance().send_audio_init();
        if (BtTransport::instance().is_attached()) BtTransport::instance().send_audio_init();
    }
    if (prev_bat != parsed.battery_percent || prev_chg != parsed.charging) {
        BPDS_LOG(BPDS_LOG_HID, "Battery state: %u%% (charging=%d)", parsed.battery_percent, parsed.charging ? 1 : 0);
    }
}

void handle_attach(IOHIDDeviceRef dev) {
    if (!dev || !g_mgr.ctx) return;
    uint16_t vid = static_cast<uint16_t>(cf_to_int(IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDVendorIDKey))));
    uint16_t pid = static_cast<uint16_t>(cf_to_int(IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductIDKey))));
    if (vid != DS5_VENDOR_ID || (pid != DS5_PRODUCT_ID && pid != DS5_EDGE_PRODUCT_ID)) return;

    std::string tr_low = to_lower(cf_to_str(IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDTransportKey))));
    std::string serial = cf_to_str(IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDSerialNumberKey)));
    const bool is_usb  = (tr_low.find("usb") != std::string::npos);
    const bool is_bt   = (tr_low.find("bluetooth") != std::string::npos);
    const bool is_edge = (pid == DS5_EDGE_PRODUCT_ID);
    if (!is_usb && !is_bt) return;

    IOReturn rc = IOHIDDeviceOpen(dev, kIOHIDOptionsTypeNone);
    if (rc != kIOReturnSuccess) {
        BPDS_LOG(BPDS_LOG_HID, "IOHIDDeviceOpen(%s) failed rc=0x%08x", tr_low.c_str(), static_cast<unsigned>(rc));
        return;
    }

    auto tracked = std::make_unique<TrackedHid>();
    tracked->is_usb = is_usb;
    tracked->is_bt  = is_bt;
    tracked->is_edge = is_edge;
    uint8_t* buf_ptr = tracked->input_buf;
    size_t buf_sz = sizeof(tracked->input_buf);
    {
        std::lock_guard<std::mutex> lk(g_mgr.mu);
        g_mgr.devices[dev] = std::move(tracked);
    }

    IOHIDDeviceRegisterInputReportCallback(dev, buf_ptr, static_cast<CFIndex>(buf_sz), on_input_report, g_mgr.ctx);
    IOHIDDeviceScheduleWithRunLoop(dev, CFRunLoopGetMain(), kCFRunLoopDefaultMode);

    if (is_usb) {
        UsbHidTransport::instance().attach(dev, is_edge);
        Config cfg = g_mgr.ctx->snapshot_config();
        if (cfg.usb_audio_mode == UsbAudioMode::Direct) {
            UsbAudioEngine::instance().configure_only_if_available();
        } else {
            UsbAudioEngine::instance().start_if_available();
        }
    } else if (is_bt) {
        BtTransport::instance().attach(dev, is_edge, serial);
    }
    DeviceManager::instance().refresh_active_transport();
}

void handle_detach(IOHIDDeviceRef dev) {
    if (!dev) return;
    bool was_usb = false, was_bt = false;
    {
        std::lock_guard<std::mutex> lk(g_mgr.mu);
        auto it = g_mgr.devices.find(dev);
        if (it != g_mgr.devices.end()) {
            was_usb = it->second->is_usb;
            was_bt  = it->second->is_bt;
            g_mgr.devices.erase(it);
        }
    }
    uint8_t dummy_buf[1]{};
    IOHIDDeviceRegisterInputReportCallback(dev, dummy_buf, 0, nullptr, nullptr);
    IOHIDDeviceClose(dev, kIOHIDOptionsTypeNone);

    if (was_usb) {
        UsbHidTransport::instance().detach(dev);
        UsbAudioEngine::instance().stop();
    }
    if (was_bt) {
        BtTransport::instance().detach(dev);
    }
    DeviceManager::instance().refresh_active_transport();
}

void on_hid_match(void*, IOReturn, void*, IOHIDDeviceRef dev) { handle_attach(dev); }
void on_hid_remove(void*, IOReturn, void*, IOHIDDeviceRef dev) { handle_detach(dev); }

} // namespace

DeviceManager& DeviceManager::instance() {
    static DeviceManager inst;
    return inst;
}

void DeviceManager::init(DaemonContext* ctx) {
    ctx_ = ctx;
    g_mgr.ctx = ctx;
}

void DeviceManager::start() {
    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!mgr) return;

    CFMutableArrayRef matches = CFArrayCreateMutable(kCFAllocatorDefault, 2, &kCFTypeArrayCallBacks);
    auto add_pid = [&](uint16_t pid) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int iv = DS5_VENDOR_ID, ip = pid;
        CFNumberRef cv = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &iv);
        CFNumberRef cp = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &ip);
        CFDictionarySetValue(d, CFSTR(kIOHIDVendorIDKey), cv);
        CFDictionarySetValue(d, CFSTR(kIOHIDProductIDKey), cp);
        CFArrayAppendValue(matches, d);
        CFRelease(cv); CFRelease(cp); CFRelease(d);
    };
    add_pid(DS5_PRODUCT_ID);
    add_pid(DS5_EDGE_PRODUCT_ID);
    IOHIDManagerSetDeviceMatchingMultiple(mgr, matches);
    CFRelease(matches);

    IOHIDManagerRegisterDeviceMatchingCallback(mgr, on_hid_match, nullptr);
    IOHIDManagerRegisterDeviceRemovalCallback(mgr, on_hid_remove, nullptr);
    IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);
    g_mgr.mgr = mgr;

    // Attach already-connected DualSense devices immediately
    CFSetRef devs = IOHIDManagerCopyDevices(mgr);
    if (devs) {
        CFIndex count = CFSetGetCount(devs);
        std::vector<const void*> raw(static_cast<size_t>(count));
        CFSetGetValues(devs, raw.data());
        for (const void* p : raw) {
            handle_attach(static_cast<IOHIDDeviceRef>(const_cast<void*>(p)));
        }
        CFRelease(devs);
    }

    // Watch CoreAudio device list so USB DualSense audio attaches even if CoreAudio enumerates slightly after HID
    AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    g_mgr.ca_listener = ^(UInt32 /*inNumberAddresses*/, const AudioObjectPropertyAddress* /*inAddresses*/) {
        // Auto-switch controller speaker output when AirPods / headphones connect or disconnect!
        AudioEngine::instance().refresh_mac_speaker_output_device();
        if (UsbHidTransport::instance().is_attached() && g_mgr.ctx) {
            Config cfg = g_mgr.ctx->snapshot_config();
            if (cfg.usb_audio_mode == UsbAudioMode::Direct) {
                UsbAudioEngine::instance().configure_only_if_available();
            } else if (!UsbAudioEngine::instance().is_running()) {
                UsbAudioEngine::instance().start_if_available();
            }
            DeviceManager::instance().refresh_active_transport();
        }
    };
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &addr, dispatch_get_main_queue(), g_mgr.ca_listener);

    // Watch macOS Default Output Device changes (e.g. MacBook Speakers <-> AirPods) so BOTH
    // controller speaker fallback AND running Wine games switch live without restarting!
    AudioObjectPropertyAddress def_addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    g_mgr.ca_default_listener = ^(UInt32 /*inNumberAddresses*/, const AudioObjectPropertyAddress* /*inAddresses*/) {
        if (g_mgr.ctx) {
            uint8_t ep = g_mgr.ctx->default_audio_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
            BPDS_LOG(BPDS_LOG_AUDIO, "macOS Default Output Device changed (epoch=%u)", static_cast<unsigned>(ep));
        }
        AudioEngine::instance().refresh_mac_speaker_output_device();
    };
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &def_addr, dispatch_get_main_queue(), g_mgr.ca_default_listener);
}

void DeviceManager::stop() {
    if (g_mgr.ca_default_listener) {
        AudioObjectPropertyAddress def_addr{
            kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &def_addr, dispatch_get_main_queue(), g_mgr.ca_default_listener);
        g_mgr.ca_default_listener = nil;
    }
    if (g_mgr.ca_listener) {
        AudioObjectPropertyAddress addr{
            kAudioHardwarePropertyDevices,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &addr, dispatch_get_main_queue(), g_mgr.ca_listener);
        g_mgr.ca_listener = nil;
    }
    UsbAudioEngine::instance().stop();
    if (g_mgr.mgr) {
        IOHIDManagerClose(g_mgr.mgr, kIOHIDOptionsTypeNone);
        CFRelease(g_mgr.mgr);
        g_mgr.mgr = nullptr;
    }
}

void DeviceManager::refresh_active_transport() {
    if (!ctx_) return;
    uint8_t next = BPDS_TRANSPORT_NONE;
    bool edge = false;

    if (UsbHidTransport::instance().is_attached()) {
        next = BPDS_TRANSPORT_USB;
        Config cfg = ctx_->snapshot_config();
        if (cfg.usb_audio_mode == UsbAudioMode::Direct) {
            UsbAudioEngine::instance().configure_only_if_available();
        } else if (!UsbAudioEngine::instance().is_running()) {
            UsbAudioEngine::instance().start_if_available();
        }
        AudioEngine::instance().set_mac_speaker_fallback_enabled(false);
    } else if (BtTransport::instance().is_attached()) {
        next = ctx_->bt_l2cap_ready.load(std::memory_order_acquire)
                   ? BPDS_TRANSPORT_BT_L2CAP
                   : BPDS_TRANSPORT_BT_HID;
    }

    {
        std::lock_guard<std::mutex> lk(g_mgr.mu);
        for (const auto& kv : g_mgr.devices) {
            if ((next == BPDS_TRANSPORT_USB && kv.second->is_usb) ||
                ((next == BPDS_TRANSPORT_BT_L2CAP || next == BPDS_TRANSPORT_BT_HID) && kv.second->is_bt)) {
                edge = kv.second->is_edge;
                break;
            }
        }
    }

    ctx_->is_edge.store(edge, std::memory_order_release);
    uint8_t prev = ctx_->active_transport.exchange(next, std::memory_order_acq_rel);
    if (prev != next) {
        const char* names[] = {"NONE", "USB", "BT_L2CAP", "BT_HID"};
        Logger::instance().critical("Active DualSense transport: %s -> %s (edge=%d, usbAudio=%d)",
                                    names[prev <= 3 ? prev : 0], names[next <= 3 ? next : 0],
                                    edge ? 1 : 0, UsbAudioEngine::instance().is_running() ? 1 : 0);
    }
}

void DeviceManager::route_hid_output(const uint8_t* raw_report, size_t len, uint8_t /*source_api*/) {
    uint8_t sony47[47];
    if (!ds5_extract_common47(raw_report, len, sony47)) return;

    uint8_t tr = ctx_ ? ctx_->active_transport.load(std::memory_order_acquire) : BPDS_TRANSPORT_NONE;
    if (tr == BPDS_TRANSPORT_USB) {
        UsbHidTransport::instance().send_common47(sony47, false);
    } else if (tr == BPDS_TRANSPORT_BT_L2CAP || tr == BPDS_TRANSPORT_BT_HID) {
        BtTransport::instance().send_common47(sony47, false);
    }
}

void DeviceManager::apply_audio_ctrl(uint8_t path, uint8_t spk_vol, uint8_t hp_vol, uint8_t hap_vol) {
    if (!ctx_) return;
    ctx_->game_audio_path.store(path, std::memory_order_relaxed);
    if (spk_vol <= 0x64u) ctx_->game_spk_vol.store(spk_vol, std::memory_order_relaxed);
    if (hp_vol <= 0x7Fu)  ctx_->game_hp_vol.store(hp_vol, std::memory_order_relaxed);
    if (hap_vol <= 0x7Fu) ctx_->game_hap_vol.store(hap_vol, std::memory_order_relaxed);
    BPDS_LOG(BPDS_LOG_AUDIO, "Game audio_ctrl: path=%u spkVol=0x%02x hpVol=0x%02x hapVol=0x%02x",
             path, spk_vol, hp_vol, hap_vol);
}

void DeviceManager::run_trigger_test() {
    uint8_t tr = ctx_ ? ctx_->active_transport.load(std::memory_order_acquire) : BPDS_TRANSPORT_NONE;
    if (tr == BPDS_TRANSPORT_USB) {
        UsbHidTransport::instance().run_trigger_test();
    } else if (tr == BPDS_TRANSPORT_BT_L2CAP || tr == BPDS_TRANSPORT_BT_HID) {
        BtTransport::instance().run_trigger_test();
    }
}

} // namespace bpds
