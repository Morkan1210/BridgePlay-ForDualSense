#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>

#include "daemon/daemon_state.hpp"
#include "daemon/logger.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <thread>

namespace bpds {

namespace {

constexpr size_t kMaxRingFrames      = 5120;      // 106.7 ms hard safety cap (micro-catch-up in BT worker keeps normal lag ~30-60ms with 0 drops!)
constexpr size_t kTrimTargetFrames   = 2560;      // 53.3 ms kept if hard safety cap is ever reached
constexpr size_t kSpkPrebufferFrames = 1280;      // 26.7 ms jitter cushion (absorbs single 25ms BT spike cleanly)

struct AudioEngineImpl {
    std::mutex mu;
    std::vector<float> spk_ring; // interleaved L,R @ 48 kHz
    std::vector<float> hap_ring; // interleaved L,R @ 48 kHz
    bool spk_primed = false;

    // Mac speaker CoreAudio AudioQueue output (BT Tier-2 auto/mac_audio; supports dedicated target device e.g. AirPods)
    std::mutex mac_mu;
    AudioQueueRef aq = nullptr;
    bool mac_enabled = false;
    std::string bound_uid;   // empty = system default
    std::string bound_name;  // human-readable active device name
    std::string requested_pref;
    static constexpr int kAqBuffers = 3;
    static constexpr uint32_t kAqFrames = 512;
    AudioQueueBufferRef aq_bufs[kAqBuffers]{};
};

AudioEngineImpl g_audio;

struct OutputDeviceInfo {
    AudioDeviceID id = kAudioObjectUnknown;
    std::string name;
    std::string uid;
    uint32_t out_channels = 0;
    bool is_default = false;
};

std::string str_to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string ca_get_string_prop(AudioDeviceID id, AudioObjectPropertySelector sel) {
    AudioObjectPropertyAddress addr{sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CFStringRef cf = nullptr;
    UInt32 sz = sizeof(cf);
    if (AudioObjectGetPropertyData(id, &addr, 0, nullptr, &sz, &cf) != noErr || !cf) return {};
    char buf[256]{};
    Boolean ok = CFStringGetCString(cf, buf, sizeof(buf), kCFStringEncodingUTF8);
    CFRelease(cf);
    return ok ? std::string(buf) : std::string{};
}

uint32_t ca_get_out_channels(AudioDeviceID id) {
    AudioObjectPropertyAddress addr{
        kAudioDevicePropertyStreamConfiguration,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(id, &addr, 0, nullptr, &sz) != noErr || sz == 0) return 0;
    std::vector<uint8_t> raw(sz);
    auto* list = reinterpret_cast<AudioBufferList*>(raw.data());
    if (AudioObjectGetPropertyData(id, &addr, 0, nullptr, &sz, list) != noErr) return 0;
    uint32_t ch = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) ch += list->mBuffers[i].mNumberChannels;
    return ch;
}

std::vector<OutputDeviceInfo> enumerate_output_devices() {
    std::vector<OutputDeviceInfo> out;
    AudioDeviceID def_id = kAudioObjectUnknown;
    {
        AudioObjectPropertyAddress daddr{
            kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        UInt32 dsz = sizeof(def_id);
        AudioObjectGetPropertyData(kAudioObjectSystemObject, &daddr, 0, nullptr, &dsz, &def_id);
    }
    AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &sz) != noErr || sz == 0) return out;
    std::vector<AudioDeviceID> ids(sz / sizeof(AudioDeviceID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &sz, ids.data()) != noErr) return out;

    for (AudioDeviceID id : ids) {
        uint32_t ch = ca_get_out_channels(id);
        if (ch == 0) continue;
        OutputDeviceInfo info;
        info.id = id;
        info.name = ca_get_string_prop(id, kAudioObjectPropertyName);
        info.uid = ca_get_string_prop(id, kAudioDevicePropertyDeviceUID);
        info.out_channels = ch;
        info.is_default = (id == def_id);
        out.push_back(std::move(info));
    }
    return out;
}

bool resolve_target_output_device(const std::string& pref, std::string& out_uid, std::string& out_name) {
    out_uid.clear();
    out_name = "System Default";
    std::string low = str_to_lower(pref);
    if (low.empty() || low == "default" || low == "system") {
        auto devs = enumerate_output_devices();
        for (const auto& d : devs) {
            if (d.is_default) { out_name = d.name + " (System Default)"; break; }
        }
        return false; // system default (no explicit UID override)
    }

    auto devs = enumerate_output_devices();
    // 1. Exact UID match
    for (const auto& d : devs) {
        if (d.uid == pref) {
            out_uid = d.uid;
            out_name = d.name;
            return true;
        }
    }
    // 2. Case-insensitive substring match on name (e.g. "AirPods" -> "User's AirPods Pro")
    for (const auto& d : devs) {
        if (str_to_lower(d.name).find(low) != std::string::npos) {
            out_uid = d.uid;
            out_name = d.name;
            return true;
        }
    }
    // Fallback to default if preferred device (e.g. AirPods) is currently disconnected
    out_name = "System Default (waiting for \"" + pref + "\")";
    return false;
}

void mac_aq_callback(void* userdata, AudioQueueRef aq, AudioQueueBufferRef buf);

bool start_mac_aq_locked(DaemonContext* ctx, const std::string& target_uid, const std::string& target_name) {
    AudioStreamBasicDescription fmt{};
    fmt.mSampleRate       = 48000.0;
    fmt.mFormatID         = kAudioFormatLinearPCM;
    fmt.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    fmt.mBytesPerPacket   = 8;
    fmt.mFramesPerPacket  = 1;
    fmt.mBytesPerFrame    = 8;
    fmt.mChannelsPerFrame = 2;
    fmt.mBitsPerChannel   = 32;

    OSStatus st = AudioQueueNewOutput(&fmt, mac_aq_callback, ctx, nullptr, nullptr, 0, &g_audio.aq);
    if (st != noErr || !g_audio.aq) {
        BPDS_LOG(BPDS_LOG_AUDIO, "Mac speaker AudioQueueNewOutput failed: %d", static_cast<int>(st));
        return false;
    }

    if (!target_uid.empty()) {
        CFStringRef cf_uid = CFStringCreateWithCString(kCFAllocatorDefault, target_uid.c_str(), kCFStringEncodingUTF8);
        if (cf_uid) {
            OSStatus dev_st = AudioQueueSetProperty(g_audio.aq, kAudioQueueProperty_CurrentDevice, &cf_uid, sizeof(cf_uid));
            CFRelease(cf_uid);
            if (dev_st != noErr) {
                BPDS_LOG(BPDS_LOG_AUDIO, "AudioQueueSetProperty(CurrentDevice=%s) failed: %d -> using default",
                         target_uid.c_str(), static_cast<int>(dev_st));
            }
        }
    }

    const uint32_t bytes = AudioEngineImpl::kAqFrames * 2 * sizeof(float);
    for (int i = 0; i < AudioEngineImpl::kAqBuffers; ++i) {
        AudioQueueAllocateBuffer(g_audio.aq, bytes, &g_audio.aq_bufs[i]);
        std::memset(g_audio.aq_bufs[i]->mAudioData, 0, bytes);
        g_audio.aq_bufs[i]->mAudioDataByteSize = bytes;
        AudioQueueEnqueueBuffer(g_audio.aq, g_audio.aq_bufs[i], 0, nullptr);
    }
    AudioQueueStart(g_audio.aq, nullptr);
    g_audio.mac_enabled = true;
    g_audio.bound_uid = target_uid;
    g_audio.bound_name = target_name;
    BPDS_LOG(BPDS_LOG_AUDIO, "Controller speaker routed to CoreAudio output: %s (uid=%s)",
             target_name.c_str(), target_uid.empty() ? "default" : target_uid.c_str());
    return true;
}

void stop_mac_aq_locked() {
    if (g_audio.aq) {
        AudioQueueStop(g_audio.aq, true);
        AudioQueueDispose(g_audio.aq, true);
        g_audio.aq = nullptr;
    }
    g_audio.mac_enabled = false;
    g_audio.bound_uid.clear();
    g_audio.bound_name.clear();
}

void mac_aq_callback(void* userdata, AudioQueueRef aq, AudioQueueBufferRef buf) {
    auto* ctx = reinterpret_cast<DaemonContext*>(userdata);
    float* out = reinterpret_cast<float*>(buf->mAudioData);
    const uint32_t frames = AudioEngineImpl::kAqFrames;
    size_t got = AudioEngine::instance().pull_speaker(out, frames, nullptr);
    if (got < frames) {
        std::fill_n(out + got * 2, (frames - got) * 2, 0.0f);
    }
    if (ctx && got > 0) {
        bool nz = false;
        for (size_t i = 0; i < got * 2; ++i) {
            if (std::fabs(out[i]) > 1e-4f) { nz = true; break; }
        }
        if (nz) ctx->metrics.spk_nz_blocks.fetch_add(1, std::memory_order_relaxed);
    }
    if (ctx) {
        Config cfg = ctx->snapshot_config();
        float vol = static_cast<float>(cfg.speaker_volume) / 100.0f;
        if (vol < 0.999f) {
            for (size_t i = 0; i < frames * 2; ++i) out[i] *= vol;
        }
    }
    buf->mAudioDataByteSize = frames * 2 * sizeof(float);
    AudioQueueEnqueueBuffer(aq, buf, 0, nullptr);
}

} // namespace

AudioEngine& AudioEngine::instance() {
    static AudioEngine inst;
    return inst;
}

void AudioEngine::init(DaemonContext* ctx) {
    ctx_ = ctx;
}

void AudioEngine::shutdown() {
    set_mac_speaker_fallback_enabled(false);
    std::lock_guard<std::mutex> lk(g_audio.mu);
    g_audio.spk_ring.clear();
    g_audio.hap_ring.clear();
    g_audio.spk_primed = false;
}

void AudioEngine::push_4ch_pcm(const int16_t* pcm4ch, uint16_t frame_count, uint8_t ch_flags) {
    if (!pcm4ch || frame_count == 0) return;

    bool push_spk = (ch_flags == BPDS_AUDIO_SPK_ONLY) || (ch_flags == BPDS_AUDIO_BOTH);
    bool push_hap = (ch_flags == BPDS_AUDIO_HAP_ONLY) || (ch_flags == BPDS_AUDIO_BOTH);

    if (ch_flags == BPDS_AUDIO_AUTO) {
        bool nz_spk = false, nz_hap = false;
        for (uint16_t i = 0; i < frame_count; ++i) {
            if (pcm4ch[i * 4 + 0] != 0 || pcm4ch[i * 4 + 1] != 0) nz_spk = true;
            if (pcm4ch[i * 4 + 2] != 0 || pcm4ch[i * 4 + 3] != 0) nz_hap = true;
        }
        if (nz_spk && !nz_hap) {
            push_spk = true; push_hap = false;
        } else if (nz_hap && !nz_spk) {
            push_spk = false; push_hap = true;
        } else {
            push_spk = nz_spk; push_hap = true;
        }
    }

    const uint64_t t = steady_now_ms();
    last_audio_rx_ms_.store(t, std::memory_order_relaxed);
    if (push_spk) last_spk_rx_ms_.store(t, std::memory_order_relaxed);
    if (push_hap) last_hap_rx_ms_.store(t, std::memory_order_relaxed);
    if (ctx_) ctx_->metrics.audio_rx_frames.fetch_add(frame_count, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lk(g_audio.mu);
    if (push_spk) {
        if ((g_audio.spk_ring.size() / 2 + frame_count) > kMaxRingFrames) {
            size_t keep_floats = kTrimTargetFrames * 2;
            if (g_audio.spk_ring.size() > keep_floats) {
                size_t dropped = (g_audio.spk_ring.size() - keep_floats) / 2;
                if (ctx_) ctx_->metrics.spk_drops.fetch_add(dropped, std::memory_order_relaxed);
                g_audio.spk_ring.erase(g_audio.spk_ring.begin(),
                                       g_audio.spk_ring.end() - static_cast<std::ptrdiff_t>(keep_floats));
                BPDS_LOG(BPDS_LOG_AUDIO, "spk_ring overflow trim: dropped=%zu frames", dropped);
            }
        }
        size_t old_sz = g_audio.spk_ring.size();
        g_audio.spk_ring.resize(old_sz + static_cast<size_t>(frame_count) * 2);
        for (uint16_t i = 0; i < frame_count; ++i) {
            g_audio.spk_ring[old_sz + i * 2 + 0] = static_cast<float>(pcm4ch[i * 4 + 0]) / 32768.0f;
            g_audio.spk_ring[old_sz + i * 2 + 1] = static_cast<float>(pcm4ch[i * 4 + 1]) / 32768.0f;
        }
    }
    if (push_hap) {
        if ((g_audio.hap_ring.size() / 2 + frame_count) > kMaxRingFrames) {
            size_t keep_floats = kTrimTargetFrames * 2;
            if (g_audio.hap_ring.size() > keep_floats) {
                g_audio.hap_ring.erase(g_audio.hap_ring.begin(),
                                       g_audio.hap_ring.end() - static_cast<std::ptrdiff_t>(keep_floats));
            }
        }
        size_t old_sz = g_audio.hap_ring.size();
        g_audio.hap_ring.resize(old_sz + static_cast<size_t>(frame_count) * 2);
        for (uint16_t i = 0; i < frame_count; ++i) {
            g_audio.hap_ring[old_sz + i * 2 + 0] = static_cast<float>(pcm4ch[i * 4 + 2]) / 32768.0f;
            g_audio.hap_ring[old_sz + i * 2 + 1] = static_cast<float>(pcm4ch[i * 4 + 3]) / 32768.0f;
        }
    }
}

size_t AudioEngine::speaker_avail_frames() {
    std::lock_guard<std::mutex> lk(g_audio.mu);
    return g_audio.spk_ring.size() / 2;
}

size_t AudioEngine::haptics_avail_frames() {
    std::lock_guard<std::mutex> lk(g_audio.mu);
    return g_audio.hap_ring.size() / 2;
}

size_t AudioEngine::pull_speaker(float* out_lr, size_t max_frames, bool* out_primed) {
    if (!out_lr || max_frames == 0) return 0;
    std::lock_guard<std::mutex> lk(g_audio.mu);
    const size_t avail = g_audio.spk_ring.size() / 2;
    const uint64_t age = steady_now_ms() - last_spk_rx_ms_.load(std::memory_order_relaxed);
    if (!g_audio.spk_primed) {
        if (avail >= kSpkPrebufferFrames || (avail >= max_frames && age >= 35)) {
            g_audio.spk_primed = true;
        }
    } else if (avail == 0 && age >= 35) {
        g_audio.spk_primed = false;
    }
    if (out_primed) *out_primed = g_audio.spk_primed;
    if (!g_audio.spk_primed || avail == 0) return 0;
    if (avail < max_frames && age < 35) return 0;

    size_t take = std::min(avail, max_frames);
    std::memcpy(out_lr, g_audio.spk_ring.data(), take * 2 * sizeof(float));
    g_audio.spk_ring.erase(g_audio.spk_ring.begin(), g_audio.spk_ring.begin() + static_cast<std::ptrdiff_t>(take * 2));
    if (take < max_frames) {
        g_audio.spk_primed = false;
    }
    return take;
}

size_t AudioEngine::pull_speaker_lowlatency(float* out_lr, size_t max_frames) {
    if (!out_lr || max_frames == 0) return 0;
    std::lock_guard<std::mutex> lk(g_audio.mu);
    const size_t avail = g_audio.spk_ring.size() / 2;
    if (avail == 0) return 0;
    size_t take = std::min(avail, max_frames);
    std::memcpy(out_lr, g_audio.spk_ring.data(), take * 2 * sizeof(float));
    g_audio.spk_ring.erase(g_audio.spk_ring.begin(), g_audio.spk_ring.begin() + static_cast<std::ptrdiff_t>(take * 2));
    return take;
}

size_t AudioEngine::pull_haptics(float* out_lr, size_t max_frames) {
    if (!out_lr || max_frames == 0) return 0;
    std::lock_guard<std::mutex> lk(g_audio.mu);
    const size_t avail = g_audio.hap_ring.size() / 2;
    if (avail == 0) return 0;
    size_t take = std::min(avail, max_frames);
    std::memcpy(out_lr, g_audio.hap_ring.data(), take * 2 * sizeof(float));
    g_audio.hap_ring.erase(g_audio.hap_ring.begin(), g_audio.hap_ring.begin() + static_cast<std::ptrdiff_t>(take * 2));
    return take;
}

void AudioEngine::set_mac_speaker_fallback_enabled(bool enable) {
    std::string pref = ctx_ ? ctx_->snapshot_config().speaker_output_device : "default";
    std::string target_uid, target_name;
    if (enable) {
        resolve_target_output_device(pref, target_uid, target_name);
    }

    std::lock_guard<std::mutex> lk(g_audio.mac_mu);
    if (enable == g_audio.mac_enabled) {
        if (!enable) return;
        // Rebind cleanly if target device UID changed (e.g. AirPods connected or config updated)
        if (target_uid == g_audio.bound_uid && pref == g_audio.requested_pref) return;
        stop_mac_aq_locked();
        g_audio.requested_pref = pref;
        start_mac_aq_locked(ctx_, target_uid, target_name);
        return;
    }
    if (enable) {
        g_audio.requested_pref = pref;
        start_mac_aq_locked(ctx_, target_uid, target_name);
    } else {
        stop_mac_aq_locked();
        BPDS_LOG(BPDS_LOG_AUDIO, "Mac speaker output STOPPED");
    }
}

void AudioEngine::refresh_mac_speaker_output_device() {
    std::string pref = ctx_ ? ctx_->snapshot_config().speaker_output_device : "default";
    std::string target_uid, target_name;
    resolve_target_output_device(pref, target_uid, target_name);

    std::lock_guard<std::mutex> lk(g_audio.mac_mu);
    g_audio.requested_pref = pref;
    if (!g_audio.mac_enabled) {
        g_audio.bound_uid = target_uid;
        g_audio.bound_name = target_name;
        return;
    }
    if (target_uid == g_audio.bound_uid) {
        g_audio.bound_name = target_name;
        return;
    }
    stop_mac_aq_locked();
    start_mac_aq_locked(ctx_, target_uid, target_name);
}

std::string AudioEngine::active_speaker_output_summary() {
    std::string pref = ctx_ ? ctx_->snapshot_config().speaker_output_device : "default";
    std::string uid, name;
    resolve_target_output_device(pref, uid, name);
    std::lock_guard<std::mutex> lk(g_audio.mac_mu);
    if (g_audio.mac_enabled && !g_audio.bound_name.empty()) {
        return g_audio.bound_name;
    }
    return name;
}

std::string AudioEngine::list_output_devices_text() {
    std::string pref = ctx_ ? ctx_->snapshot_config().speaker_output_device : "default";
    std::string matched_uid, matched_name;
    resolve_target_output_device(pref, matched_uid, matched_name);

    auto devs = enumerate_output_devices();
    std::ostringstream oss;
    oss << "Available macOS Audio Output Devices (configured speaker_output_device=\"" << pref << "\"):\n";
    for (const auto& d : devs) {
        bool selected = (!matched_uid.empty() && d.uid == matched_uid) ||
                        (matched_uid.empty() && d.is_default);
        oss << (selected ? "  * " : "    ")
            << d.name << "  (" << d.out_channels << "ch)"
            << (d.is_default ? " [DEFAULT]" : "")
            << (selected ? " [ACTIVE FOR BT CONTROLLER SPEAKER]" : "")
            << "\n      UID: " << d.uid << "\n";
    }
    oss << "\nSwitch live: bpds config speaker_output_device \"AirPods\"   (or \"default\")\n";
    return oss.str();
}

void AudioEngine::inject_test_tone(float freq_hz, float duration_sec, float amplitude, bool to_haptics) {
    const size_t total = static_cast<size_t>(std::clamp(duration_sec, 0.1f, 5.0f) * 48000.0f);
    std::vector<int16_t> pcm(240 * 4, 0);
    const double two_pi = 6.283185307179586;
    const float amp = std::clamp(amplitude, 0.05f, 0.95f);

    size_t sent = 0;
    while (sent < total) {
        uint16_t n = static_cast<uint16_t>(std::min<size_t>(240, total - sent));
        std::fill(pcm.begin(), pcm.end(), 0);
        for (uint16_t i = 0; i < n; ++i) {
            double idx = static_cast<double>(sent + i);
            double env = 1.0;
            if (sent + i < 960) env = idx / 960.0;
            else if (total - (sent + i) < 960) env = static_cast<double>(total - (sent + i)) / 960.0;

            double f = to_haptics ? (50.0 + 180.0 * (idx / static_cast<double>(total))) : static_cast<double>(freq_hz);
            float sample = static_cast<float>(std::sin(two_pi * f * idx / 48000.0) * env * amp);
            int16_t s16 = static_cast<int16_t>(std::lround(std::clamp(sample * 32767.0f, -32768.0f, 32767.0f)));
            if (to_haptics) {
                // Pan left then right across sweep so both actuators can be verified independently
                double pan = idx / static_cast<double>(total);
                pcm[i * 4 + 2] = (pan < 0.65) ? s16 : 0;
                pcm[i * 4 + 3] = (pan > 0.35) ? s16 : 0;
            } else {
                pcm[i * 4 + 0] = s16;
                pcm[i * 4 + 1] = s16;
            }
        }
        push_4ch_pcm(pcm.data(), n, to_haptics ? BPDS_AUDIO_HAP_ONLY : BPDS_AUDIO_SPK_ONLY);
        sent += n;
        // Pace injection in real time (~5 ms per 240 frames) so long test tones (>0.5s) never overflow spk_ring!
        if (sent < total) {
            std::this_thread::sleep_for(std::chrono::microseconds(4800));
        }
    }
    BPDS_LOG(BPDS_LOG_AUDIO, "Injected test %s (%zu frames @ %.1f Hz)",
             to_haptics ? "haptics sweep" : "speaker tone", total, freq_hz);
}

void AudioEngine::downsample_haptics_512_to_32(const float* in_512_lr, float gain, int8_t* out_32_lr, bool& nonsilent) {
    nonsilent = false;
    for (int i = 0; i < 32; ++i) {
        float sum_l = 0.0f;
        float sum_r = 0.0f;
        const int base = i * 16;
        for (int k = 0; k < 16; ++k) {
            sum_l += in_512_lr[(base + k) * 2 + 0];
            sum_r += in_512_lr[(base + k) * 2 + 1];
        }
        float avg_l = (sum_l / 16.0f) * gain * 127.0f;
        float avg_r = (sum_r / 16.0f) * gain * 127.0f;
        int il = static_cast<int>(std::lround(std::clamp(avg_l, -128.0f, 127.0f)));
        int ir = static_cast<int>(std::lround(std::clamp(avg_r, -128.0f, 127.0f)));
        if (il != 0 || ir != 0) nonsilent = true;
        out_32_lr[i * 2 + 0] = static_cast<int8_t>(il);
        out_32_lr[i * 2 + 1] = static_cast<int8_t>(ir);
    }
}

static inline float soft_limit(float x) {
    // 1:1 untouched original audio up to 0.92 (-0.7 dBFS); smooth tanh ceiling only on extreme peaks
    constexpr float kKnee = 0.92f;
    float ax = std::fabs(x);
    if (ax <= kKnee) return x;
    float excess = (ax - kKnee) / (1.0f - kKnee);
    float shaped = kKnee + (1.0f - kKnee) * std::tanh(excess);
    return (x >= 0.0f) ? shaped : -shaped;
}

static inline float catmull_rom(float y0, float y1, float y2, float y3, float t) {
    float t2 = t * t;
    float t3 = t2 * t;
    return 0.5f * ((2.0f * y1) +
                   (-y0 + y2) * t +
                   (2.0f * y0 - 5.0f * y1 + 4.0f * y2 - y3) * t2 +
                   (-y0 + 3.0f * y1 - 3.0f * y2 + y3) * t3);
}

void AudioEngine::resample_speaker_512_to_480(
    const float* in_512_lr, float& prev_l, float& prev_r, float gain, float* out_480_lr, bool& nonsilent)
{
    nonsilent = false;
    bool has_l = false, has_r = false;
    float peak_raw = 0.0f;
    for (int i = 0; i < 512; ++i) {
        float al = std::fabs(in_512_lr[i * 2 + 0]);
        float ar = std::fabs(in_512_lr[i * 2 + 1]);
        if (al > 1e-4f) has_l = true;
        if (ar > 1e-4f) has_r = true;
        if (al > peak_raw) peak_raw = al;
        if (ar > peak_raw) peak_raw = ar;
    }
    // Audible speaker activity gate (-42 dBFS ~= 0.008) prevents game mixer dither / silence floor
    // from falsely holding spk_alive=true and starving 3 kHz HD haptics in bt_experimental mode!
    if (peak_raw > 0.008f) {
        nonsilent = true;
    }
    auto sample_ch = [&](int idx, int ch) -> float {
        if (idx < 0) return (ch == 0) ? prev_l : prev_r;
        if (idx > 511) idx = 511;
        return in_512_lr[idx * 2 + ch];
    };
    constexpr double step = 512.0 / 480.0; // exact 16:15 ratio (48kHz -> 45kHz DualSense DAC)
    for (int i = 0; i < 480; ++i) {
        double src = (static_cast<double>(i) + 0.5) * step - 0.5;
        int idx1 = static_cast<int>(std::floor(src));
        float frac = static_cast<float>(src - static_cast<double>(idx1));
        // 4-tap Catmull-Rom cubic interpolation avoids high-frequency linear-interpolation aliasing/sizzle
        float l = catmull_rom(sample_ch(idx1 - 1, 0), sample_ch(idx1, 0),
                              sample_ch(idx1 + 1, 0), sample_ch(idx1 + 2, 0), frac);
        float r = catmull_rom(sample_ch(idx1 - 1, 1), sample_ch(idx1, 1),
                              sample_ch(idx1 + 1, 1), sample_ch(idx1 + 2, 1), frac);
        if (has_l && !has_r) r = l;
        else if (has_r && !has_l) l = r;
        out_480_lr[i * 2 + 0] = soft_limit(l * gain);
        out_480_lr[i * 2 + 1] = soft_limit(r * gain);
    }
    prev_l = in_512_lr[511 * 2 + 0];
    prev_r = in_512_lr[511 * 2 + 1];
}

} // namespace bpds
