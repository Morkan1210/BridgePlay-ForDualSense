#pragma once
// DualSense USB microphone: query/control the macOS CoreAudio input device.
// Over USB the controller's mic is a standard 2ch/48 kHz UAC input device; macOS exposes a master
// input volume and mute for it. (Over Bluetooth macOS exposes no mic: the HID descriptor declares no
// audio input report.)
#include <cstdint>

namespace bpds {

struct UsbMicInfo {
    bool     present = false;
    uint32_t device_id = 0;
    uint32_t channels = 0;
    double   sample_rate = 0.0;
    bool     volume_supported = false;
    float    volume = 0.0f;       // 0..1 (macOS input volume scalar)
    bool     mute_supported = false;
    bool     muted = false;
    bool     in_use = false;      // some app is currently capturing from it
};

UsbMicInfo usb_mic_query();
bool usb_mic_set_volume(float scalar_0_to_1);  // returns false if no device / not settable
bool usb_mic_set_mute(bool mute);

} // namespace bpds
