#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/hid/IOHIDDevice.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hid/IOHIDManager.h>

#include "protocol/ds5_hid_protocol.h"

#include <opus.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

using steady = std::chrono::steady_clock;

std::string cf_str(CFTypeRef ref) {
    if (!ref || CFGetTypeID(ref) != CFStringGetTypeID()) return {};
    char buf[256]{};
    return CFStringGetCString(static_cast<CFStringRef>(ref), buf, sizeof(buf), kCFStringEncodingUTF8) ? std::string(buf) : std::string{};
}

int32_t cf_int(CFTypeRef ref) {
    if (!ref || CFGetTypeID(ref) != CFNumberGetTypeID()) return 0;
    int32_t v = 0;
    CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberSInt32Type, &v);
    return v;
}

struct AsyncSlot {
    std::vector<uint8_t> buf;
    steady::time_point t_submit;
    std::atomic<bool> in_flight{false};
    std::atomic<int>* completed_ok = nullptr;
    std::atomic<int>* completed_err = nullptr;
    std::atomic<int>* in_flight_total = nullptr;
    std::vector<double>* lat_ms = nullptr;
};

void async_report_cb(void* context, IOReturn result, void* /*sender*/,
                     IOHIDReportType /*type*/, uint32_t /*reportID*/,
                     uint8_t* /*report*/, CFIndex /*reportLength*/)
{
    auto* slot = reinterpret_cast<AsyncSlot*>(context);
    if (!slot) return;
    double ms = std::chrono::duration<double, std::milli>(steady::now() - slot->t_submit).count();
    if (result == kIOReturnSuccess) {
        slot->completed_ok->fetch_add(1, std::memory_order_relaxed);
        slot->lat_ms->push_back(ms);
    } else {
        slot->completed_err->fetch_add(1, std::memory_order_relaxed);
    }
    slot->in_flight.store(false, std::memory_order_release);
    slot->in_flight_total->fetch_sub(1, std::memory_order_acq_rel);
}

void run_a1_bench(IOHIDDeviceRef dev, uint8_t report_id, size_t report_sz, int max_inflight, int total_pkts, uint8_t& seq4) {
    std::atomic<int> ok{0}, err{0}, inflight{0};
    std::vector<double> lats;
    lats.reserve(static_cast<size_t>(total_pkts));

    std::vector<AsyncSlot> slots(static_cast<size_t>(max_inflight));
    for (auto& s : slots) {
        s.buf.assign(report_sz, 0);
        s.completed_ok = &ok;
        s.completed_err = &err;
        s.in_flight_total = &inflight;
        s.lat_ms = &lats;
    }

    auto t0 = steady::now();
    int submitted = 0;
    int submit_fail = 0;

    while (submitted < total_pkts) {
        bool dispatched = false;
        for (auto& s : slots) {
            if (submitted >= total_pkts) break;
            if (!s.in_flight.load(std::memory_order_acquire)) {
                std::fill(s.buf.begin(), s.buf.end(), 0);
                s.buf[0] = report_id;
                s.buf[1] = static_cast<uint8_t>(((seq4++) & 0x0Fu) << 4);
                s.buf[2] = 0x91u;
                s.buf[3] = 4u;
                s.buf[4] = 0x66u;
                ds5_fill_crc32_bt(s.buf.data(), report_sz);

                s.t_submit = steady::now();
                s.in_flight.store(true, std::memory_order_release);
                inflight.fetch_add(1, std::memory_order_acq_rel);
                IOReturn rc = IOHIDDeviceSetReportWithCallback(
                    dev, kIOHIDReportTypeOutput, static_cast<CFIndex>(report_id),
                    s.buf.data(), static_cast<CFIndex>(report_sz),
                    0.5 /* timeout sec */, async_report_cb, &s);
                if (rc != kIOReturnSuccess) {
                    s.in_flight.store(false, std::memory_order_release);
                    inflight.fetch_sub(1, std::memory_order_acq_rel);
                    ++submit_fail;
                }
                ++submitted;
                dispatched = true;
            }
        }
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, dispatched ? 0.0005 : 0.002, true);
        if (std::chrono::duration<double>(steady::now() - t0).count() > 6.0) {
            break; // safety guard if macOS stalls
        }
    }

    auto drain_start = steady::now();
    while (inflight.load(std::memory_order_acquire) > 0 &&
           std::chrono::duration<double>(steady::now() - drain_start).count() < 2.0) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, true);
    }

    double total_ms = std::chrono::duration<double, std::milli>(steady::now() - t0).count();
    double avg_lat = 0.0, p95_lat = 0.0, max_lat = 0.0;
    if (!lats.empty()) {
        std::sort(lats.begin(), lats.end());
        for (double v : lats) avg_lat += v;
        avg_lat /= static_cast<double>(lats.size());
        p95_lat = lats[std::min(lats.size() - 1, (lats.size() * 95) / 100)];
        max_lat = lats.back();
    }
    double hz = (ok.load() * 1000.0) / std::max(total_ms, 0.01);
    std::printf("  A-1 0x%02x (%3zuB) inflight=%d: ok=%2d/%2d err=%d subFail=%d | rate=%6.1f Hz | cb_lat avg=%5.2f p95=%5.2f max=%5.2f ms\n",
                report_id, report_sz, max_inflight, ok.load(), total_pkts, err.load(), submit_fail,
                hz, avg_lat, p95_lat, max_lat);
}

void run_a2_combined_test(IOHIDDeviceRef dev, uint8_t& seq4) {
    std::printf("\n=== A-2: Single 0x32 (142B) Combined 0x92(64B Haptics) + 0x93(60B Wideband Opus) @ 93.75 Hz (2.0s) ===\n");

    // 1. Send 0x31 audio/preamp init (preamp=2, vol=100, audio haptics enabled)
    uint8_t s47[47]{};
    ds5_apply_audio_preamp_47(s47, DS5_AUDIO_PATH_SPEAKER, 100, 0x7Fu, 2, 0, true, true);
    uint8_t pkt31[DS5_BT_REPORT_31_SIZE];
    ds5_build_bt_31(pkt31, seq4++, s47);
    IOReturn init_rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeOutput, DS5_BT_REPORT_31_ID, pkt31, sizeof(pkt31));
    std::printf("  0x31 init rc=0x%08x\n", static_cast<unsigned>(init_rc));

    // 2. Prepare 48 kbps Wideband Opus encoder (60B per 10ms / 480 samples)
    int oerr = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_CELT, &oerr);
    if (!enc || oerr != OPUS_OK) {
        std::printf("  Failed to create Opus encoder: %d\n", oerr);
        return;
    }
    opus_encoder_ctl(enc, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(DS5_OPUS_COMPACT_SIZE * 8 * 100));
    opus_encoder_ctl(enc, OPUS_SET_VBR(0));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(8));
    opus_encoder_ctl(enc, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    constexpr int kBlocks = 188; // ~2.0 seconds at 93.75 Hz (10.667 ms/block)
    constexpr auto kPeriod = std::chrono::nanoseconds(10666667);
    constexpr int kSlots = 4;

    std::atomic<int> ok{0}, err{0}, inflight{0};
    std::vector<double> lats;
    lats.reserve(kBlocks);
    std::vector<AsyncSlot> slots(kSlots);
    for (auto& s : slots) {
        s.buf.assign(DS5_BT_REPORT_32_SIZE, 0);
        s.completed_ok = &ok;
        s.completed_err = &err;
        s.in_flight_total = &inflight;
        s.lat_ms = &lats;
    }

    std::vector<float> opus_in(480 * 2, 0.0f);
    uint8_t opus60[DS5_OPUS_COMPACT_SIZE]{};
    int8_t hap64[DS5_HAPTICS_BLOCK_SIZE]{};
    uint8_t pkt_cnt = 0;
    int busy_drops = 0;
    int sub_fail = 0;

    auto t0 = steady::now();
    auto next_tick = t0;
    for (int blk = 0; blk < kBlocks; ++blk) {
        // Generate continuous 440 Hz tone @ 45kHz/48kHz (480 samples/block)
        for (int i = 0; i < 480; ++i) {
            double sample_idx = static_cast<double>(blk) * 480.0 + i;
            float env = 1.0f;
            if (blk < 3) env = static_cast<float>(blk * 480 + i) / (3.0f * 480.0f);
            else if (blk > kBlocks - 4) env = static_cast<float>((kBlocks - blk) * 480 - i) / (3.0f * 480.0f);
            float v = static_cast<float>(std::sin(6.283185307179586 * 440.0 * sample_idx / 48000.0) * 0.45 * std::clamp(env, 0.0f, 1.0f));
            opus_in[i * 2 + 0] = v;
            opus_in[i * 2 + 1] = v;
        }
        int nb = opus_encode_float(enc, opus_in.data(), 480, opus60, DS5_OPUS_COMPACT_SIZE);
        if (nb > 0 && nb < static_cast<int>(DS5_OPUS_COMPACT_SIZE)) {
            std::memset(opus60 + nb, 0, DS5_OPUS_COMPACT_SIZE - static_cast<size_t>(nb));
        }

        // Generate 3 kHz HD haptics sweep (32 stereo int8 frames/block, 70 -> 180 Hz)
        for (int i = 0; i < 32; ++i) {
            double idx = static_cast<double>(blk) * 32.0 + i;
            double frac = idx / static_cast<double>(kBlocks * 32);
            double f = 70.0 + 110.0 * frac;
            int8_t sv = static_cast<int8_t>(std::lround(std::sin(6.283185307179586 * f * idx / 3000.0) * 90.0));
            hap64[i * 2 + 0] = sv;
            hap64[i * 2 + 1] = sv;
        }

        // Find free slot
        AsyncSlot* free_slot = nullptr;
        for (auto& s : slots) {
            if (!s.in_flight.load(std::memory_order_acquire)) {
                free_slot = &s;
                break;
            }
        }
        if (!free_slot) {
            ++busy_drops;
        } else {
            ds5_build_bt_32_combined_single(
                free_slot->buf.data(), seq4++, pkt_cnt++, 48, false,
                reinterpret_cast<const uint8_t*>(hap64), opus60);
            free_slot->t_submit = steady::now();
            free_slot->in_flight.store(true, std::memory_order_release);
            inflight.fetch_add(1, std::memory_order_acq_rel);
            IOReturn rc = IOHIDDeviceSetReportWithCallback(
                dev, kIOHIDReportTypeOutput, DS5_BT_REPORT_32_ID,
                free_slot->buf.data(), DS5_BT_REPORT_32_SIZE,
                0.5, async_report_cb, free_slot);
            if (rc != kIOReturnSuccess) {
                free_slot->in_flight.store(false, std::memory_order_release);
                inflight.fetch_sub(1, std::memory_order_acq_rel);
                ++sub_fail;
            }
        }

        next_tick += kPeriod;
        while (steady::now() < next_tick) {
            double rem = std::chrono::duration<double>(next_tick - steady::now()).count();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, std::min(rem, 0.002), true);
        }
    }

    auto drain_start = steady::now();
    while (inflight.load(std::memory_order_acquire) > 0 &&
           std::chrono::duration<double>(steady::now() - drain_start).count() < 1.0) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, true);
    }

    double total_ms = std::chrono::duration<double, std::milli>(steady::now() - t0).count();
    double avg_lat = 0.0, p95_lat = 0.0, max_lat = 0.0;
    if (!lats.empty()) {
        std::sort(lats.begin(), lats.end());
        for (double v : lats) avg_lat += v;
        avg_lat /= static_cast<double>(lats.size());
        p95_lat = lats[std::min(lats.size() - 1, (lats.size() * 95) / 100)];
        max_lat = lats.back();
    }
    double hz = (ok.load() * 1000.0) / std::max(total_ms, 0.01);
    std::printf("  A-2 RESULT: ok=%d/%d err=%d busyDrops=%d subFail=%d | rate=%.1f Hz (target 93.8 Hz) | cb_lat avg=%.2f p95=%.2f max=%.2f ms\n",
                ok.load(), kBlocks, err.load(), busy_drops, sub_fail, hz, avg_lat, p95_lat, max_lat);

    opus_encoder_destroy(enc);
}

void run_a2_melody_sync_test(IOHIDDeviceRef dev, uint8_t& seq4) {
    std::printf("\n=== A-2 Clear Separation Test (Sync 0x32: 0x91+0x92+0x93) ===\n");
    std::printf("  [0.0-1.5s] HIGH MELODY (C5-E5-G5-C6 chime) ONLY (zero haptics)\n");
    std::printf("  [1.5-2.0s] SILENCE\n");
    std::printf("  [2.0-4.0s] HIGH MELODY + LOW 65Hz PULSE VIBRATION TOGETHER in same 0x32 packet\n");
    std::fflush(stdout);

    // Send 0x31 audio/preamp init (preamp=4 so speaker chime is unmistakably audible!)
    uint8_t s47[47]{};
    ds5_apply_audio_preamp_47(s47, DS5_AUDIO_PATH_SPEAKER, 100, 0x7Fu, 4, 0, true, true);
    uint8_t pkt31[DS5_BT_REPORT_31_SIZE];
    ds5_build_bt_31(pkt31, seq4++, s47);
    IOHIDDeviceSetReport(dev, kIOHIDReportTypeOutput, DS5_BT_REPORT_31_ID, pkt31, sizeof(pkt31));

    int oerr = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_CELT, &oerr);
    if (!enc || oerr != OPUS_OK) return;
    opus_encoder_ctl(enc, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(DS5_OPUS_COMPACT_SIZE * 8 * 100));
    opus_encoder_ctl(enc, OPUS_SET_VBR(0));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(8));
    opus_encoder_ctl(enc, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));

    constexpr int kBlocks = 376; // 4.0 seconds @ 93.75 Hz (10.667 ms/block)
    constexpr auto kPeriod = std::chrono::nanoseconds(10666667);
    const double notes[4] = {523.25, 659.25, 783.99, 1046.50}; // C5, E5, G5, C6

    std::vector<float> opus_in(480 * 2, 0.0f);
    uint8_t opus60[DS5_OPUS_COMPACT_SIZE]{};
    int8_t hap64[DS5_HAPTICS_BLOCK_SIZE]{};
    uint8_t pkt32[DS5_BT_REPORT_32_SIZE]{};
    uint8_t pkt_cnt = 0;
    int ok = 0;
    double phase = 0.0;

    auto t0 = steady::now();
    auto next_tick = t0;
    for (int blk = 0; blk < kBlocks; ++blk) {
        double sec = blk * (10.666667 / 1000.0);
        bool play_spk = (sec < 1.5) || (sec >= 2.0);
        bool play_hap = (sec >= 2.0) && (std::fmod(sec - 2.0, 0.5) < 0.25); // distinct 2Hz rhythmic pulse!

        int note_idx = static_cast<int>(sec * 3.0) % 4;
        double freq = notes[note_idx];
        for (int i = 0; i < 480; ++i) {
            float v = 0.0f;
            if (play_spk) {
                phase += 6.283185307179586 * freq / 48000.0;
                if (phase > 6.283185307179586) phase -= 6.283185307179586;
                v = static_cast<float>(std::sin(phase) * 0.65);
            }
            opus_in[i * 2 + 0] = v;
            opus_in[i * 2 + 1] = v;
        }
        int nb = opus_encode_float(enc, opus_in.data(), 480, opus60, DS5_OPUS_COMPACT_SIZE);
        if (nb > 0 && nb < static_cast<int>(DS5_OPUS_COMPACT_SIZE)) {
            std::memset(opus60 + nb, 0, DS5_OPUS_COMPACT_SIZE - static_cast<size_t>(nb));
        }

        std::memset(hap64, 0, sizeof(hap64));
        if (play_hap) {
            for (int i = 0; i < 32; ++i) {
                double idx = static_cast<double>(blk) * 32.0 + i;
                int8_t sv = static_cast<int8_t>(std::lround(std::sin(6.283185307179586 * 65.0 * idx / 3000.0) * 100.0));
                hap64[i * 2 + 0] = sv;
                hap64[i * 2 + 1] = sv;
            }
        }

        ds5_build_bt_32_combined_single(
            pkt32, seq4++, pkt_cnt++, 48, false,
            reinterpret_cast<const uint8_t*>(hap64), opus60);
        if (IOHIDDeviceSetReport(dev, kIOHIDReportTypeOutput, DS5_BT_REPORT_32_ID, pkt32, sizeof(pkt32)) == kIOReturnSuccess) {
            ++ok;
        }

        next_tick += kPeriod;
        auto now = steady::now();
        if (next_tick > now) {
            std::this_thread::sleep_until(next_tick);
        } else if (now - next_tick > std::chrono::milliseconds(50)) {
            next_tick = now;
        }
    }

    double total_ms = std::chrono::duration<double, std::milli>(steady::now() - t0).count();
    std::printf("  A-2 Sync Result: ok=%d/%d | actual rate=%.1f Hz (target 93.8 Hz) | total=%.0f ms\n",
                ok, kBlocks, (ok * 1000.0) / std::max(total_ms, 0.01), total_ms);
    opus_encoder_destroy(enc);
}

void run_asym_probe(IOHIDDeviceRef dev, uint8_t& seq4) {
    std::printf("\n=== Asymmetric 0x32 (0x92 + 0xD3) & Haptics Missing-Block Probe @ 46.875 Hz ===\n");
    std::printf("  [Stage 1: 0.0-2.0s] Baseline 100%%-duty 0xD2 (2x64B) 140Hz smooth sine haptics (NO speaker)\n");
    std::printf("  [Pause  : 2.0-2.5s] Silence\n");
    std::printf("  [Stage 2: 2.5-4.5s] 50%%-duty 0x92 (1x64B, every other 10.67ms omitted, RAW) haptics (NO speaker)\n");
    std::printf("                      -> Check: silence gap vs hold vs repeat, and raw 47Hz tick feel\n");
    std::printf("  [Pause  : 4.5-5.0s] Silence\n");
    std::printf("  [Stage 3: 5.0-7.5s] Asymmetric 0x92 (1x64B w/ 1.67ms Hann fade) + 0xD3 (2x30B 24kbps pure chime)\n");
    std::printf("                      -> Check: (1) 0x92+0xD3 parsed, (2) speaker glitch on hap underrun, (3) Hann feel\n");
    std::fflush(stdout);

    // Enable BT speaker amp (preamp=3, vol=100, audio haptics enabled)
    uint8_t s47[47]{};
    ds5_apply_audio_preamp_47(s47, DS5_AUDIO_PATH_SPEAKER, 100, 0x7Fu, 3, 0, true, true);
    uint8_t pkt31[DS5_BT_REPORT_31_SIZE];
    ds5_build_bt_31(pkt31, seq4++, s47);
    IOReturn init_rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeOutput, DS5_BT_REPORT_31_ID, pkt31, sizeof(pkt31));
    std::printf("  0x31 init rc=0x%08x\n", static_cast<unsigned>(init_rc));

    int oerr = 0;
    OpusEncoder* enc_ultra = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_CELT, &oerr);
    if (!enc_ultra || oerr != OPUS_OK) {
        std::printf("  Opus encoder init failed: %d\n", oerr);
        return;
    }
    opus_encoder_ctl(enc_ultra, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
    opus_encoder_ctl(enc_ultra, OPUS_SET_BITRATE(static_cast<opus_int32>(DS5_OPUS_ULTRA_SIZE * 8 * 100)));
    opus_encoder_ctl(enc_ultra, OPUS_SET_VBR(0));
    opus_encoder_ctl(enc_ultra, OPUS_SET_COMPLEXITY(8));
    opus_encoder_ctl(enc_ultra, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    opus_encoder_ctl(enc_ultra, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    constexpr auto kPeriod = std::chrono::nanoseconds(21333333); // 46.875 Hz (21.333 ms)
    static constexpr float kHann5[5] = {0.0955f, 0.3455f, 0.6545f, 0.9045f, 0.9904f};
    const double notes[4] = {523.25, 659.25, 783.99, 1046.50};

    uint8_t pkt[DS5_BT_REPORT_32_SIZE]{};
    uint8_t hap128[2 * DS5_HAPTICS_BLOCK_SIZE]{};
    uint8_t hap64[DS5_HAPTICS_BLOCK_SIZE]{};
    uint8_t opus60[2 * DS5_OPUS_ULTRA_SIZE]{};
    std::vector<float> opus_in(480 * 2, 0.0f);

    uint8_t pkt_cnt = 0;
    double spk_phase = 0.0;
    double hap_phase = 0.0;

    auto run_stage = [&](const char* name, int ticks, int mode) {
        int ok = 0, err = 0;
        double sum_ms = 0.0, max_ms = 0.0;
        auto t0 = steady::now();
        auto next_tick = t0;
        for (int tk = 0; tk < ticks; ++tk) {
            if (mode == 0) {
                // Stage 1: 100%-duty 0xD2 (2x64B) 140Hz smooth sine haptics
                auto* h = reinterpret_cast<int8_t*>(hap128);
                for (int i = 0; i < 64; ++i) {
                    hap_phase += 6.283185307179586 * 140.0 / 3000.0;
                    if (hap_phase > 6.283185307179586) hap_phase -= 6.283185307179586;
                    int8_t sv = static_cast<int8_t>(std::lround(std::sin(hap_phase) * 95.0));
                    h[i * 2 + 0] = sv;
                    h[i * 2 + 1] = sv;
                }
                ds5_build_bt_32_haptics_double(pkt, seq4++, pkt_cnt, 48, hap128);
            } else if (mode == 1) {
                // Stage 2: 50%-duty 0x92 (1x64B RAW, omitting every other 10.67ms block, NO speaker)
                auto* h = reinterpret_cast<int8_t*>(hap64);
                for (int i = 0; i < 32; ++i) {
                    hap_phase += 6.283185307179586 * 140.0 / 3000.0;
                    if (hap_phase > 6.283185307179586) hap_phase -= 6.283185307179586;
                    int8_t sv = static_cast<int8_t>(std::lround(std::sin(hap_phase) * 95.0));
                    h[i * 2 + 0] = sv;
                    h[i * 2 + 1] = sv;
                }
                std::memset(pkt, 0, sizeof(pkt));
                pkt[0] = DS5_BT_REPORT_32_ID;
                pkt[1] = static_cast<uint8_t>(((seq4++) & 0x0Fu) << 4);
                pkt[2] = 0x91u; pkt[3] = 4u; pkt[4] = 0x66u;
                pkt[5] = 48u; pkt[6] = 48u; pkt[7] = pkt_cnt;
                pkt[8] = 0x92u; pkt[9] = DS5_HAPTICS_BLOCK_SIZE;
                std::memcpy(pkt + 10, hap64, DS5_HAPTICS_BLOCK_SIZE);
                ds5_fill_crc32_bt(pkt, sizeof(pkt));
            } else {
                // Stage 3: Asymmetric 0x92 (1x64B w/ 1.67ms Hann fade) + 0xD3 (2x30B 24kbps pure chime)
                auto* h = reinterpret_cast<int8_t*>(hap64);
                for (int i = 0; i < 32; ++i) {
                    hap_phase += 6.283185307179586 * 140.0 / 3000.0;
                    if (hap_phase > 6.283185307179586) hap_phase -= 6.283185307179586;
                    float env = 1.0f;
                    if (i < 5) env = kHann5[i];
                    else if (i >= 27) env = kHann5[31 - i];
                    int8_t sv = static_cast<int8_t>(std::lround(std::sin(hap_phase) * 95.0 * env));
                    h[i * 2 + 0] = sv;
                    h[i * 2 + 1] = sv;
                }
                double sec = tk * (21.333333 / 1000.0);
                double freq = notes[static_cast<int>(sec * 2.0) % 4];
                for (int b = 0; b < 2; ++b) {
                    for (int i = 0; i < 480; ++i) {
                        spk_phase += 6.283185307179586 * freq / 48000.0;
                        if (spk_phase > 6.283185307179586) spk_phase -= 6.283185307179586;
                        float v = static_cast<float>(std::sin(spk_phase) * 0.55);
                        opus_in[i * 2 + 0] = v;
                        opus_in[i * 2 + 1] = v;
                    }
                    int nb = opus_encode_float(enc_ultra, opus_in.data(), 480,
                                               opus60 + b * DS5_OPUS_ULTRA_SIZE, DS5_OPUS_ULTRA_SIZE);
                    if (nb > 0 && static_cast<size_t>(nb) < DS5_OPUS_ULTRA_SIZE) {
                        std::memset(opus60 + b * DS5_OPUS_ULTRA_SIZE + nb, 0,
                                    DS5_OPUS_ULTRA_SIZE - static_cast<size_t>(nb));
                    }
                }
                ds5_build_bt_32_half_haptics_full_speaker(pkt, seq4++, pkt_cnt, 48, false, hap64, opus60);
            }
            pkt_cnt = static_cast<uint8_t>(pkt_cnt + 2);

            auto w0 = steady::now();
            IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeOutput, DS5_BT_REPORT_32_ID, pkt, sizeof(pkt));
            double wms = std::chrono::duration<double, std::milli>(steady::now() - w0).count();
            if (rc == kIOReturnSuccess) {
                ++ok;
                sum_ms += wms;
                if (wms > max_ms) max_ms = wms;
            } else {
                ++err;
            }

            next_tick += kPeriod;
            auto now = steady::now();
            if (next_tick > now) {
                std::this_thread::sleep_until(next_tick);
            } else if (now - next_tick > std::chrono::milliseconds(60)) {
                next_tick = now;
            }
        }
        double total_ms = std::chrono::duration<double, std::milli>(steady::now() - t0).count();
        std::printf("  [%s] ok=%d/%d err=%d | actual=%.1f Hz | write avg=%.2f ms max=%.2f ms\n",
                    name, ok, ticks, err, (ok * 1000.0) / std::max(total_ms, 0.01),
                    ok > 0 ? (sum_ms / ok) : 0.0, max_ms);
        std::fflush(stdout);
    };

    run_stage("Stage1 0xD2 100%% Hap", 94, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    run_stage("Stage2 0x92  50%% Raw", 94, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    run_stage("Stage3 0x92+0xD3 Asym", 118, 2);

    opus_encoder_destroy(enc_ultra);
}

} // namespace

int main(int argc, char** argv) {
    bool run_a1 = true;
    bool run_a2 = true;
    bool run_melody = false;
    bool run_asym = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--a1-only") == 0) run_a2 = false;
        if (std::strcmp(argv[i], "--melody-only") == 0) { run_a1 = false; run_a2 = false; run_melody = true; }
        if (std::strcmp(argv[i], "--asym-probe") == 0) { run_a1 = false; run_a2 = false; run_asym = true; }
    }

    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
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
    IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);

    IOHIDDeviceRef bt_dev = nullptr;
    CFSetRef devs = IOHIDManagerCopyDevices(mgr);
    if (devs) {
        CFIndex n = CFSetGetCount(devs);
        std::vector<const void*> raw(static_cast<size_t>(n));
        CFSetGetValues(devs, raw.data());
        for (const void* p : raw) {
            auto d = static_cast<IOHIDDeviceRef>(const_cast<void*>(p));
            std::string tr = cf_str(IOHIDDeviceGetProperty(d, CFSTR(kIOHIDTransportKey)));
            int vid = cf_int(IOHIDDeviceGetProperty(d, CFSTR(kIOHIDVendorIDKey)));
            int pid = cf_int(IOHIDDeviceGetProperty(d, CFSTR(kIOHIDProductIDKey)));
            if (vid == DS5_VENDOR_ID && (pid == DS5_PRODUCT_ID || pid == DS5_EDGE_PRODUCT_ID) &&
                (tr.find("Bluetooth") != std::string::npos || tr.find("bluetooth") != std::string::npos)) {
                bt_dev = d;
                break;
            }
        }
        CFRelease(devs);
    }

    if (!bt_dev) {
        std::printf("No Bluetooth DualSense connected! Please connect DualSense over Bluetooth (unplug USB-C) and re-run.\n");
        IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        CFRelease(mgr);
        return 1;
    }

    IOReturn rc = IOHIDDeviceOpen(bt_dev, kIOHIDOptionsTypeNone);
    if (rc != kIOReturnSuccess) {
        std::printf("IOHIDDeviceOpen failed: 0x%08x\n", static_cast<unsigned>(rc));
        return 1;
    }
    IOHIDDeviceScheduleWithRunLoop(bt_dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);

    uint8_t seq4 = 0;
    if (run_a1) {
        std::printf("=== A-1: Async IOHIDDeviceSetReportWithCallback Pipelining Benchmark (safe, no PSM 0x0013 touch) ===\n");
        for (int inflight : {1, 2, 4}) {
            run_a1_bench(bt_dev, DS5_BT_REPORT_32_ID, DS5_BT_REPORT_32_SIZE, inflight, 40, seq4);
        }
        for (int inflight : {1, 4}) {
            run_a1_bench(bt_dev, 0x34u, 270u, inflight, 20, seq4);
            run_a1_bench(bt_dev, DS5_BT_REPORT_36_ID, DS5_BT_REPORT_36_SIZE, inflight, 20, seq4);
            run_a1_bench(bt_dev, DS5_BT_REPORT_39_ID, DS5_BT_REPORT_39_SIZE, inflight, 20, seq4);
        }
    }

    if (run_a2) {
        run_a2_combined_test(bt_dev, seq4);
    }
    if (run_melody) {
        run_a2_melody_sync_test(bt_dev, seq4);
    }
    if (run_asym) {
        run_asym_probe(bt_dev, seq4);
    }

    IOHIDDeviceUnscheduleFromRunLoop(bt_dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDDeviceClose(bt_dev, kIOHIDOptionsTypeNone);
    IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
    CFRelease(mgr);
    return 0;
}
