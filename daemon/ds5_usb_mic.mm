// DualSense USB microphone control via CoreAudio. See ds5_usb_mic.hpp.
#include "daemon/ds5_usb_mic.hpp"

#include <CoreAudio/CoreAudio.h>

#include <string>
#include <vector>

namespace bpds {
namespace {

std::string string_prop(AudioObjectID id, AudioObjectPropertySelector sel) {
    AudioObjectPropertyAddress addr{sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CFStringRef cf = nullptr;
    UInt32 sz = sizeof(cf);
    if (AudioObjectGetPropertyData(id, &addr, 0, nullptr, &sz, &cf) != noErr || !cf) return {};
    char buf[256]{};
    Boolean ok = CFStringGetCString(cf, buf, sizeof(buf), kCFStringEncodingUTF8);
    CFRelease(cf);
    return ok ? std::string(buf) : std::string{};
}

uint32_t input_channels(AudioObjectID id) {
    AudioObjectPropertyAddress addr{kAudioDevicePropertyStreamConfiguration, kAudioDevicePropertyScopeInput,
                                    kAudioObjectPropertyElementMain};
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(id, &addr, 0, nullptr, &sz) != noErr || sz == 0) return 0;
    std::vector<uint8_t> raw(sz);
    auto* list = reinterpret_cast<AudioBufferList*>(raw.data());
    if (AudioObjectGetPropertyData(id, &addr, 0, nullptr, &sz, list) != noErr) return 0;
    uint32_t ch = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) ch += list->mBuffers[i].mNumberChannels;
    return ch;
}

AudioObjectID find_mic_device() {
    AudioObjectPropertyAddress addr{kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &sz) != noErr || sz == 0) {
        return kAudioObjectUnknown;
    }
    std::vector<AudioObjectID> devs(sz / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &sz, devs.data()) != noErr) {
        return kAudioObjectUnknown;
    }
    for (AudioObjectID id : devs) {
        if (input_channels(id) == 0) continue;
        UInt32 transport = 0, tsz = sizeof(transport);
        AudioObjectPropertyAddress taddr{kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal,
                                         kAudioObjectPropertyElementMain};
        if (AudioObjectGetPropertyData(id, &taddr, 0, nullptr, &tsz, &transport) == noErr &&
            transport != kAudioDeviceTransportTypeUSB) {
            continue;
        }
        std::string name = string_prop(id, kAudioObjectPropertyName);
        std::string mfg = string_prop(id, kAudioObjectPropertyManufacturer);
        if (name.find("DualSense") != std::string::npos || name.find("Wireless Controller") != std::string::npos ||
            mfg.find("Sony") != std::string::npos) {
            return id;
        }
    }
    return kAudioObjectUnknown;
}

AudioObjectPropertyAddress in_addr(AudioObjectPropertySelector sel, UInt32 element = kAudioObjectPropertyElementMain) {
    return {sel, kAudioDevicePropertyScopeInput, element};
}

} // namespace

UsbMicInfo usb_mic_query() {
    UsbMicInfo info;
    AudioObjectID id = find_mic_device();
    if (id == kAudioObjectUnknown) return info;
    info.present = true;
    info.device_id = id;
    info.channels = input_channels(id);

    Float64 rate = 0;
    UInt32 rs = sizeof(rate);
    AudioObjectPropertyAddress ra{kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
                                  kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(id, &ra, 0, nullptr, &rs, &rate) == noErr) info.sample_rate = rate;

    AudioObjectPropertyAddress va = in_addr(kAudioDevicePropertyVolumeScalar);
    if (AudioObjectHasProperty(id, &va)) {
        Float32 v = 0;
        UInt32 vs = sizeof(v);
        if (AudioObjectGetPropertyData(id, &va, 0, nullptr, &vs, &v) == noErr) {
            info.volume_supported = true;
            info.volume = v;
        }
    }
    AudioObjectPropertyAddress ma = in_addr(kAudioDevicePropertyMute);
    if (AudioObjectHasProperty(id, &ma)) {
        UInt32 m = 0, ms = sizeof(m);
        if (AudioObjectGetPropertyData(id, &ma, 0, nullptr, &ms, &m) == noErr) {
            info.mute_supported = true;
            info.muted = (m != 0);
        }
    }
    UInt32 run = 0, rsz = sizeof(run);
    AudioObjectPropertyAddress ua{kAudioDevicePropertyDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal,
                                  kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(id, &ua, 0, nullptr, &rsz, &run) == noErr) info.in_use = (run != 0);
    return info;
}

bool usb_mic_set_volume(float scalar) {
    AudioObjectID id = find_mic_device();
    if (id == kAudioObjectUnknown) return false;
    if (scalar < 0.0f) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;
    AudioObjectPropertyAddress va = in_addr(kAudioDevicePropertyVolumeScalar);
    Boolean settable = false;
    if (!AudioObjectHasProperty(id, &va) || AudioObjectIsPropertySettable(id, &va, &settable) != noErr || !settable) {
        return false;
    }
    Float32 v = scalar;
    return AudioObjectSetPropertyData(id, &va, 0, nullptr, sizeof(v), &v) == noErr;
}

bool usb_mic_set_mute(bool mute) {
    AudioObjectID id = find_mic_device();
    if (id == kAudioObjectUnknown) return false;
    AudioObjectPropertyAddress ma = in_addr(kAudioDevicePropertyMute);
    Boolean settable = false;
    if (!AudioObjectHasProperty(id, &ma) || AudioObjectIsPropertySettable(id, &ma, &settable) != noErr || !settable) {
        return false;
    }
    UInt32 m = mute ? 1u : 0u;
    return AudioObjectSetPropertyData(id, &ma, 0, nullptr, sizeof(m), &m) == noErr;
}

} // namespace bpds
