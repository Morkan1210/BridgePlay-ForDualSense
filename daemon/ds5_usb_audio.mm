#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>

#include "daemon/daemon_state.hpp"
#include "daemon/logger.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

namespace bpds {

namespace {

struct UsbAudioImpl {
    std::mutex mu;
    AudioDeviceID dev_id = kAudioObjectUnknown;
    AudioDeviceIOProcID io_proc_id = nullptr;
    std::string uid;
    uint32_t num_channels = 4;
    std::vector<float> spk_tmp;
    std::vector<float> hap_tmp;
};

UsbAudioImpl g_usb_audio;

std::string get_device_string_prop(AudioDeviceID id, AudioObjectPropertySelector sel) {
    AudioObjectPropertyAddress addr{sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CFStringRef cf = nullptr;
    UInt32 sz = sizeof(cf);
    if (AudioObjectGetPropertyData(id, &addr, 0, nullptr, &sz, &cf) != noErr || !cf) {
        return {};
    }
    char buf[256]{};
    Boolean ok = CFStringGetCString(cf, buf, sizeof(buf), kCFStringEncodingUTF8);
    CFRelease(cf);
    return ok ? std::string(buf) : std::string{};
}

uint32_t get_output_channel_count(AudioDeviceID id) {
    AudioObjectPropertyAddress addr{
        kAudioDevicePropertyStreamConfiguration,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(id, &addr, 0, nullptr, &sz) != noErr || sz == 0) {
        return 0;
    }
    std::vector<uint8_t> raw(sz);
    auto* list = reinterpret_cast<AudioBufferList*>(raw.data());
    if (AudioObjectGetPropertyData(id, &addr, 0, nullptr, &sz, list) != noErr) {
        return 0;
    }
    uint32_t ch = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) {
        ch += list->mBuffers[i].mNumberChannels;
    }
    return ch;
}

AudioDeviceID find_dualsense_usb_audio_device(std::string& out_uid, uint32_t& out_channels) {
    AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &sz) != noErr || sz == 0) {
        return kAudioObjectUnknown;
    }
    std::vector<AudioDeviceID> devs(sz / sizeof(AudioDeviceID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &sz, devs.data()) != noErr) {
        return kAudioObjectUnknown;
    }

    for (AudioDeviceID id : devs) {
        uint32_t out_ch = get_output_channel_count(id);
        if (out_ch < 4) continue;

        UInt32 transport = 0;
        UInt32 tsz = sizeof(transport);
        AudioObjectPropertyAddress taddr{
            kAudioDevicePropertyTransportType,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        if (AudioObjectGetPropertyData(id, &taddr, 0, nullptr, &tsz, &transport) == noErr) {
            if (transport != kAudioDeviceTransportTypeUSB) continue;
        }

        std::string name = get_device_string_prop(id, kAudioObjectPropertyName);
        std::string mfg  = get_device_string_prop(id, kAudioObjectPropertyManufacturer);
        std::string uid  = get_device_string_prop(id, kAudioDevicePropertyDeviceUID);
        if (name.find("DualSense") != std::string::npos ||
            name.find("Wireless Controller") != std::string::npos ||
            uid.find("DualSense") != std::string::npos ||
            mfg.find("Sony") != std::string::npos) {
            out_uid = uid;
            out_channels = out_ch;
            return id;
        }
    }
    return kAudioObjectUnknown;
}

// Programmatically set Quadraphonic 4ch layout + 48kHz + 128-frame (~2.67ms) low-latency buffer
// Fixes macOS '!siz' (kAudioHardwareBadPropertySizeError) by properly sizing AudioChannelLayout!
void configure_quadraphonic_4ch(AudioDeviceID id) {
    // 1. Ensure 48,000 Hz sample rate
    Float64 rate = 48000.0;
    AudioObjectPropertyAddress sr_addr{
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectSetPropertyData(id, &sr_addr, 0, nullptr, sizeof(rate), &rate);

    // 2. Set preferred channel layout = 4ch Quadraphonic (FL/FR speaker, RL/RR haptics)
    AudioObjectPropertyAddress cl_addr{
        kAudioDevicePropertyPreferredChannelLayout,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 cur_sz = 0;
    AudioObjectGetPropertyDataSize(id, &cl_addr, 0, nullptr, &cur_sz);

    // First try compact tag-only AudioChannelLayout (header size = offsetof(mChannelDescriptions) = 12B)
    constexpr UInt32 kHeaderSz = static_cast<UInt32>(offsetof(AudioChannelLayout, mChannelDescriptions));
    AudioChannelLayout tag_layout{};
    tag_layout.mChannelLayoutTag = kAudioChannelLayoutTag_Quadraphonic;
    tag_layout.mChannelBitmap = 0;
    tag_layout.mNumberChannelDescriptions = 0;
    OSStatus cl_st = AudioObjectSetPropertyData(id, &cl_addr, 0, nullptr, kHeaderSz, &tag_layout);

    if (cl_st != noErr) {
        // Fallback: explicit 4-channel descriptions matching CoreAudio's exact expected variable-length layout
        UInt32 desc4_sz = kHeaderSz + 4u * static_cast<UInt32>(sizeof(AudioChannelDescription));
        UInt32 alloc_sz = std::max(desc4_sz, cur_sz);
        std::vector<uint8_t> buf(alloc_sz, 0);
        auto* acl = reinterpret_cast<AudioChannelLayout*>(buf.data());
        acl->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
        acl->mChannelBitmap = 0;
        acl->mNumberChannelDescriptions = 4;
        const AudioChannelLabel labels[4] = {
            kAudioChannelLabel_Left,
            kAudioChannelLabel_Right,
            kAudioChannelLabel_LeftSurround,
            kAudioChannelLabel_RightSurround,
        };
        for (int i = 0; i < 4; ++i) {
            acl->mChannelDescriptions[i].mChannelLabel = labels[i];
            acl->mChannelDescriptions[i].mChannelFlags = kAudioChannelFlags_AllOff;
        }
        cl_st = AudioObjectSetPropertyData(id, &cl_addr, 0, nullptr, desc4_sz, acl);
    }

    // Also set PreferredChannelsForStereo to channels 1 & 2 (speaker L/R) so stereo apps stay off haptic ch 3/4
    UInt32 stereo_ch[2] = {1, 2};
    AudioObjectPropertyAddress st_addr{
        kAudioDevicePropertyPreferredChannelsForStereo,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    AudioObjectSetPropertyData(id, &st_addr, 0, nullptr, sizeof(stereo_ch), stereo_ch);

    // 3. Set 128-frame I/O buffer (~2.67 ms latency; falls back to 256 if rejected)
    UInt32 buf_frames = 128;
    AudioObjectPropertyAddress bf_addr{
        kAudioDevicePropertyBufferFrameSize,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    OSStatus bf_st = AudioObjectSetPropertyData(id, &bf_addr, 0, nullptr, sizeof(buf_frames), &buf_frames);
    if (bf_st != noErr) {
        buf_frames = 256;
        bf_st = AudioObjectSetPropertyData(id, &bf_addr, 0, nullptr, sizeof(buf_frames), &buf_frames);
    }

    // 4. Unmute and set full hardware volume across master + all 4 individual channels (elements 0..4)
    UInt32 muted = 0;
    Float32 vol = 1.0f;
    for (UInt32 elem = 0; elem <= 4; ++elem) {
        AudioObjectPropertyAddress mute_addr{kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, elem};
        AudioObjectSetPropertyData(id, &mute_addr, 0, nullptr, sizeof(muted), &muted);
        AudioObjectPropertyAddress vol_addr{kAudioDevicePropertyVolumeScalar, kAudioDevicePropertyScopeOutput, elem};
        AudioObjectSetPropertyData(id, &vol_addr, 0, nullptr, sizeof(vol), &vol);
    }

    BPDS_LOG(BPDS_LOG_USB, "CoreAudio USB 4ch configured: dev=%u curSz=%u quad_rc=%d buf=%u(rc=%d)",
             static_cast<unsigned>(id), static_cast<unsigned>(cur_sz), static_cast<int>(cl_st),
             static_cast<unsigned>(buf_frames), static_cast<int>(bf_st));
}

OSStatus usb_audio_ioproc(
    AudioDeviceID /*inDevice*/,
    const AudioTimeStamp* /*inNow*/,
    const AudioBufferList* /*inInputData*/,
    const AudioTimeStamp* /*inInputTime*/,
    AudioBufferList* outOutputData,
    const AudioTimeStamp* /*inOutputTime*/,
    void* inClientData)
{
    auto* ctx = reinterpret_cast<DaemonContext*>(inClientData);
    if (!outOutputData || outOutputData->mNumberBuffers == 0) return noErr;

    AudioBuffer& ab = outOutputData->mBuffers[0];
    if (!ab.mData || ab.mNumberChannels < 4) return noErr;

    const uint32_t ch = ab.mNumberChannels;
    const uint32_t frames = ab.mDataByteSize / (ch * sizeof(float));
    float* out = reinterpret_cast<float*>(ab.mData);

    if (g_usb_audio.spk_tmp.size() < frames * 2) g_usb_audio.spk_tmp.resize(frames * 2);
    if (g_usb_audio.hap_tmp.size() < frames * 2) g_usb_audio.hap_tmp.resize(frames * 2);

    // Zero-prebuffer pull for USB daemon fallback (~2.67ms latency instead of 32ms BT prebuffer!)
    size_t got_spk = AudioEngine::instance().pull_speaker_lowlatency(g_usb_audio.spk_tmp.data(), frames);
    size_t got_hap = AudioEngine::instance().pull_haptics(g_usb_audio.hap_tmp.data(), frames);

    float spk_gain = 1.0f;
    float hap_gain = 1.0f;
    if (ctx) {
        Config cfg = ctx->snapshot_config();
        spk_gain = static_cast<float>(cfg.speaker_volume) / 100.0f;
        hap_gain = cfg.haptics_gain;
        ctx->metrics.usb_audio_callbacks.fetch_add(1, std::memory_order_relaxed);
        if (got_spk > 0) ctx->metrics.spk_nz_blocks.fetch_add(1, std::memory_order_relaxed);
        if (got_hap > 0) ctx->metrics.hap_nz_blocks.fetch_add(1, std::memory_order_relaxed);
    }

    for (uint32_t i = 0; i < frames; ++i) {
        float sl = (i < got_spk) ? std::clamp(g_usb_audio.spk_tmp[i * 2 + 0] * spk_gain, -1.0f, 1.0f) : 0.0f;
        float sr = (i < got_spk) ? std::clamp(g_usb_audio.spk_tmp[i * 2 + 1] * spk_gain, -1.0f, 1.0f) : 0.0f;
        float hl = (i < got_hap) ? std::clamp(g_usb_audio.hap_tmp[i * 2 + 0] * hap_gain, -1.0f, 1.0f) : 0.0f;
        float hr = (i < got_hap) ? std::clamp(g_usb_audio.hap_tmp[i * 2 + 1] * hap_gain, -1.0f, 1.0f) : 0.0f;
        out[i * ch + 0] = sl;
        out[i * ch + 1] = sr;
        out[i * ch + 2] = hl;
        out[i * ch + 3] = hr;
        for (uint32_t c = 4; c < ch; ++c) out[i * ch + c] = 0.0f;
    }
    return noErr;
}

} // namespace

UsbAudioEngine& UsbAudioEngine::instance() {
    static UsbAudioEngine inst;
    return inst;
}

void UsbAudioEngine::init(DaemonContext* ctx) {
    ctx_ = ctx;
}

void UsbAudioEngine::configure_only_if_available() {
    std::lock_guard<std::mutex> lk(g_usb_audio.mu);
    // Stop daemon IOProc if previously running so Wine direct 0-hop owns the physical device cleanly
    if (g_usb_audio.dev_id != kAudioObjectUnknown && g_usb_audio.io_proc_id) {
        AudioDeviceStop(g_usb_audio.dev_id, g_usb_audio.io_proc_id);
        AudioDeviceDestroyIOProcID(g_usb_audio.dev_id, g_usb_audio.io_proc_id);
        g_usb_audio.io_proc_id = nullptr;
        running_.store(false, std::memory_order_release);
    }
    std::string uid;
    uint32_t ch = 0;
    AudioDeviceID id = find_dualsense_usb_audio_device(uid, ch);
    if (id == kAudioObjectUnknown) {
        BPDS_LOG(BPDS_LOG_USB, "Direct USB mode: waiting for 4ch USB DualSense CoreAudio device...");
        if (ctx_) ctx_->usb_audio_ready.store(false, std::memory_order_release);
        return;
    }
    if (g_usb_audio.dev_id != id) {
        configure_quadraphonic_4ch(id);
        g_usb_audio.dev_id = id;
        g_usb_audio.uid = uid;
        g_usb_audio.num_channels = ch;
        BPDS_LOG(BPDS_LOG_USB, "USB DualSense 4ch CoreAudio configured for Direct 0-hop Wine passthrough (dev=%u ch=%u)",
                 static_cast<unsigned>(id), ch);
    }
    if (ctx_) ctx_->usb_audio_ready.store(true, std::memory_order_release);
}

void UsbAudioEngine::start_if_available() {
    std::lock_guard<std::mutex> lk(g_usb_audio.mu);
    if (running_.load(std::memory_order_acquire)) return;

    std::string uid;
    uint32_t ch = 0;
    AudioDeviceID id = find_dualsense_usb_audio_device(uid, ch);
    if (id == kAudioObjectUnknown) {
        BPDS_LOG(BPDS_LOG_USB, "No 4ch USB DualSense CoreAudio output device found yet");
        return;
    }

    configure_quadraphonic_4ch(id);
    g_usb_audio.spk_tmp.resize(1024 * 2);
    g_usb_audio.hap_tmp.resize(1024 * 2);

    AudioDeviceIOProcID proc = nullptr;
    OSStatus st = AudioDeviceCreateIOProcID(id, usb_audio_ioproc, ctx_, &proc);
    if (st != noErr || !proc) {
        BPDS_LOG(BPDS_LOG_USB, "AudioDeviceCreateIOProcID failed for dev=%u: %d", static_cast<unsigned>(id), static_cast<int>(st));
        return;
    }
    st = AudioDeviceStart(id, proc);
    if (st != noErr) {
        AudioDeviceDestroyIOProcID(id, proc);
        BPDS_LOG(BPDS_LOG_USB, "AudioDeviceStart failed for dev=%u: %d", static_cast<unsigned>(id), static_cast<int>(st));
        return;
    }

    g_usb_audio.dev_id = id;
    g_usb_audio.io_proc_id = proc;
    g_usb_audio.uid = uid;
    g_usb_audio.num_channels = ch;
    running_.store(true, std::memory_order_release);
    if (ctx_) ctx_->usb_audio_ready.store(true, std::memory_order_release);
    BPDS_LOG(BPDS_LOG_USB, "USB DualSense 4ch CoreAudio HAL IOProc STARTED (dev=%u ch=%u uid=%s)",
             static_cast<unsigned>(id), ch, uid.c_str());
}

void UsbAudioEngine::stop() {
    std::lock_guard<std::mutex> lk(g_usb_audio.mu);
    if (g_usb_audio.dev_id != kAudioObjectUnknown && g_usb_audio.io_proc_id) {
        AudioDeviceStop(g_usb_audio.dev_id, g_usb_audio.io_proc_id);
        AudioDeviceDestroyIOProcID(g_usb_audio.dev_id, g_usb_audio.io_proc_id);
        BPDS_LOG(BPDS_LOG_USB, "USB DualSense CoreAudio HAL IOProc STOPPED (dev=%u)",
                 static_cast<unsigned>(g_usb_audio.dev_id));
    }
    g_usb_audio.dev_id = kAudioObjectUnknown;
    g_usb_audio.io_proc_id = nullptr;
    g_usb_audio.uid.clear();
    running_.store(false, std::memory_order_release);
    if (ctx_) ctx_->usb_audio_ready.store(false, std::memory_order_release);
}

std::string UsbAudioEngine::device_uid() const {
    std::lock_guard<std::mutex> lk(g_usb_audio.mu);
    return g_usb_audio.uid;
}

} // namespace bpds
