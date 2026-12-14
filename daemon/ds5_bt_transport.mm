#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOBluetooth/IOBluetooth.h>
#import <IOKit/hid/IOHIDDevice.h>

#include "daemon/daemon_state.hpp"
#include "daemon/logger.hpp"

#include <opus.h>
#include <pthread/qos.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace bpds {

namespace {

struct BtImpl {
    std::mutex mu;
    IOHIDDeviceRef dev = nullptr;
    bool is_edge = false;
    std::string bt_addr;

    // Tier-1 L2CAP Interrupt channel (PSM 0x0013) if macOS allows opening it
    IOBluetoothL2CAPChannel* l2cap_intr = nil;
    bool l2cap_active = false;

    uint8_t seq4 = 0;
    uint8_t pkt_counter = 0;

    bool has_right_trig = false;
    bool has_left_trig = false;
    uint8_t cached_right_trig[11]{};
    uint8_t cached_left_trig[11]{};
    bool has_last_47 = false;
    uint8_t last_47[47]{};
    uint64_t last_31_send_ms = 0;
    uint64_t last_r_trig_ms = 0;
    uint64_t last_l_trig_ms = 0;

    std::atomic<bool> audio_active{false};
    std::thread worker;
    std::atomic<bool> worker_stop{false};

    // Live in-game Active Mode format benchmark state (0x32/0x33/0x34/0x36/0x39 sync vs async)
    std::mutex probe_mu;
    std::condition_variable probe_cv;
    std::atomic<int> probe_req{0}; // 0=none, 1=probe-active, 2=probe-opus
    bool probe_done = false;
    std::string probe_report;
};

BtImpl g_bt;

void record_bt_write_latency(DaemonContext* ctx, uint64_t us) {
    if (!ctx) return;
    ctx->metrics.bt_write_us_sum.fetch_add(us, std::memory_order_relaxed);
    ctx->metrics.bt_write_count.fetch_add(1, std::memory_order_relaxed);
    uint64_t prev = ctx->metrics.bt_write_us_max.load(std::memory_order_relaxed);
    while (us > prev && !ctx->metrics.bt_write_us_max.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {}
}

IOBluetoothDevice* find_connected_ds5_bluetooth(const std::string& preferred_addr) {
    @autoreleasepool {
        NSArray* paired = [IOBluetoothDevice pairedDevices];
        IOBluetoothDevice* fallback = nil;
        for (id obj in paired) {
            if (![obj isKindOfClass:[IOBluetoothDevice class]]) continue;
            IOBluetoothDevice* d = (IOBluetoothDevice*)obj;
            if (![d isConnected]) continue;
            NSString* addr = [d addressString] ?: @"";
            NSString* name = [d name] ?: @"";
            if (!preferred_addr.empty() &&
                [addr caseInsensitiveCompare:[NSString stringWithUTF8String:preferred_addr.c_str()]] == NSOrderedSame) {
                return d;
            }
            if ([name localizedCaseInsensitiveContainsString:@"DualSense"] ||
                [name localizedCaseInsensitiveContainsString:@"Wireless Controller"]) {
                fallback = d;
            }
        }
        return fallback;
    }
}

void close_l2cap_locked() {
    if (g_bt.l2cap_intr) {
        [g_bt.l2cap_intr closeChannel];
        g_bt.l2cap_intr = nil;
    }
    g_bt.l2cap_active = false;
}

bool try_open_l2cap_interrupt_locked(const std::string& bt_addr, std::string* diag_out = nullptr) {
    close_l2cap_locked();
    @autoreleasepool {
        IOBluetoothDevice* bdev = find_connected_ds5_bluetooth(bt_addr);
        if (!bdev) {
            if (diag_out) *diag_out += "L2CAP PSM 0x0013: no connected IOBluetoothDevice found\n";
            return false;
        }
        IOBluetoothL2CAPChannel* ch = nil;
        IOReturn rc = [bdev openL2CAPChannelSync:&ch withPSM:kBluetoothL2CAPPSMHIDInterrupt delegate:nil];
        if (rc != kIOReturnSuccess || !ch) {
            char line[160];
            std::snprintf(line, sizeof(line),
                          "L2CAP PSM 0x0013 open denied/busy by macOS bluetoothd (rc=0x%08x) -> using Tier-2 IOHID\n",
                          static_cast<unsigned>(rc));
            if (diag_out) *diag_out += line;
            BPDS_LOG(BPDS_LOG_BT, "%s", line);
            return false;
        }
        BluetoothL2CAPMTU mtu = [ch outgoingMTU];
        if (mtu < DS5_BT_REPORT_36_SIZE + 1) {
            char line[160];
            std::snprintf(line, sizeof(line),
                          "L2CAP PSM 0x0013 opened but outgoingMTU=%u < %u -> closing\n",
                          static_cast<unsigned>(mtu), static_cast<unsigned>(DS5_BT_REPORT_36_SIZE + 1));
            if (diag_out) *diag_out += line;
            [ch closeChannel];
            return false;
        }
        g_bt.l2cap_intr = ch;
        g_bt.l2cap_active = true;
        char line[160];
        std::snprintf(line, sizeof(line), "L2CAP PSM 0x0013 OPENED! outgoingMTU=%u (Tier-1 full 200B Opus enabled)\n",
                      static_cast<unsigned>(mtu));
        if (diag_out) *diag_out += line;
        BPDS_LOG(BPDS_LOG_BT, "%s", line);
        return true;
    }
}

IOReturn bt_send_raw_locked(DaemonContext* ctx, const uint8_t* report, size_t len) {
    if (!report || len == 0) return kIOReturnBadArgument;
    auto t0 = std::chrono::steady_clock::now();
    IOReturn rc = kIOReturnNotOpen;

    if (g_bt.l2cap_active && g_bt.l2cap_intr && len > DS5_BT_REPORT_32_SIZE) {
        // Bluetooth HIDP Interrupt DATA | OUTPUT = 0xA2 prefix + report bytes
        uint8_t frame[DS5_BT_REPORT_39_SIZE + 1];
        if (len + 1 <= sizeof(frame)) {
            frame[0] = 0xA2u;
            std::memcpy(frame + 1, report, len);
            rc = [g_bt.l2cap_intr writeAsync:frame length:static_cast<uint16_t>(len + 1) refcon:nullptr];
        }
    } else if (g_bt.dev) {
        rc = IOHIDDeviceSetReport(g_bt.dev, kIOHIDReportTypeOutput, static_cast<CFIndex>(report[0]),
                                  report, static_cast<CFIndex>(len));
    }

    uint64_t us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    record_bt_write_latency(ctx, us);
    return rc;
}

struct LiveAsyncSlot {
    uint8_t buf[DS5_BT_REPORT_39_SIZE]{};
    std::chrono::steady_clock::time_point t_submit{};
    std::atomic<bool> busy{false};
    std::atomic<int>* ok_cnt = nullptr;
    std::atomic<int>* err_cnt = nullptr;
    std::mutex* lat_mu = nullptr;
    std::vector<double>* lats = nullptr;
};

LiveAsyncSlot g_live_async_slots[2];

void live_async_cb(void* context, IOReturn result, void* /*sender*/,
                   IOHIDReportType /*type*/, uint32_t /*reportID*/,
                   uint8_t* /*report*/, CFIndex /*reportLength*/)
{
    auto* s = reinterpret_cast<LiveAsyncSlot*>(context);
    if (!s) return;
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s->t_submit).count();
    if (result == kIOReturnSuccess) {
        if (s->ok_cnt) s->ok_cnt->fetch_add(1, std::memory_order_relaxed);
        if (s->lat_mu && s->lats) {
            std::lock_guard<std::mutex> lk(*s->lat_mu);
            s->lats->push_back(ms);
        }
    } else {
        if (s->err_cnt) s->err_cnt->fetch_add(1, std::memory_order_relaxed);
    }
    s->busy.store(false, std::memory_order_release);
}

std::string run_live_active_probe(DaemonContext* ctx,
                                  OpusEncoder* enc_full,
                                  OpusEncoder* enc_compact,
                                  OpusEncoder* enc_ultra,
                                  float& prev_spk_l,
                                  float& prev_spk_r)
{
    using clock = std::chrono::steady_clock;
    std::ostringstream oss;
    oss << "=== Live In-Game Active-Mode BT Format Benchmark (real game audio/haptics, 2.5s/stage) ===\n";
    BPDS_LOG(BPDS_LOG_BT, "Starting live in-game Active-Mode BT format benchmark...");

    struct StageSpec {
        const char* label;
        uint8_t report_id;
        size_t report_sz;
        bool single_93hz;
        bool use_async;
    };
    const StageSpec stages[] = {
        {"1. 0x32(142B) Asym 92+D3(24k) Sync",  DS5_BT_REPORT_32_ID, DS5_BT_REPORT_32_SIZE, false, false},
        {"2. 0x33(206B) Full D2+D3(24k) Sync",  DS5_BT_REPORT_33_ID, DS5_BT_REPORT_33_SIZE, false, false},
        {"3. 0x34(270B) Full D2+D3(48k) Sync",  DS5_BT_REPORT_34_ID, DS5_BT_REPORT_34_SIZE, false, false},
        {"4. 0x36(398B) Full D2+D3(48k) Sync",  DS5_BT_REPORT_36_ID, DS5_BT_REPORT_36_SIZE, false, false},
        {"5. 0x39(547B) PS5  D2+D3(160k) Sync", DS5_BT_REPORT_39_ID, DS5_BT_REPORT_39_SIZE, false, false},
        {"6. 0x32(142B) 93Hz 92+93(48k) Sync",  DS5_BT_REPORT_32_ID, DS5_BT_REPORT_32_SIZE, true,  false},
        {"7. 0x34(270B) Full D2+D3(48k) Async", DS5_BT_REPORT_34_ID, DS5_BT_REPORT_34_SIZE, false, true},
        {"8. 0x39(547B) PS5  D2+D3(160k) Async",DS5_BT_REPORT_39_ID, DS5_BT_REPORT_39_SIZE, false, true},
    };

    std::vector<float> spk_chunk(1024 * 2, 0.0f);
    std::vector<float> hap_chunk(1024 * 2, 0.0f);
    std::vector<float> opus_in(480 * 2, 0.0f);
    uint8_t hap128[2 * DS5_HAPTICS_BLOCK_SIZE]{};
    uint8_t hap64_win[DS5_HAPTICS_BLOCK_SIZE]{};
    uint8_t opus_full[2 * DS5_OPUS_FULL_SIZE]{};
    uint8_t opus_compact[2 * DS5_OPUS_COMPACT_SIZE]{};
    uint8_t opus_ultra[2 * DS5_OPUS_ULTRA_SIZE]{};
    uint8_t pkt[DS5_BT_REPORT_39_SIZE]{};
    static constexpr float kHann5[5] = {0.0955f, 0.3455f, 0.6545f, 0.9045f, 0.9904f};

    for (const auto& st : stages) {
        if (!ctx->running.load(std::memory_order_acquire) || g_bt.worker_stop.load(std::memory_order_acquire)) break;

        const size_t chunk_frames = st.single_93hz ? 512u : 1024u;
        const int blocks = st.single_93hz ? 1 : 2;
        const int ticks = st.single_93hz ? 234 : 117; // ~2.5 seconds each
        const auto period = st.single_93hz ? std::chrono::nanoseconds(10666667)
                                           : std::chrono::nanoseconds(21333333);
        const double target_hz = st.single_93hz ? 93.75 : 46.875;

        std::atomic<int> ok{0}, err{0};
        int busy_drops = 0;
        std::mutex lat_mu;
        std::vector<double> lats;
        lats.reserve(static_cast<size_t>(ticks));

        if (st.use_async) {
            for (auto& s : g_live_async_slots) {
                s.busy.store(false, std::memory_order_release);
                s.ok_cnt = &ok;
                s.err_cnt = &err;
                s.lat_mu = &lat_mu;
                s.lats = &lats;
            }
        }

        auto t0 = clock::now();
        auto next_tick = t0;

        for (int tk = 0; tk < ticks; ++tk) {
            Config cfg = ctx->snapshot_config();
            const float spk_gain = std::clamp((static_cast<float>(cfg.speaker_volume) / 100.0f) * 0.88f, 0.0f, 1.0f);
            const bool headset = ctx->headset_plugged.load(std::memory_order_relaxed);

            size_t got_spk = AudioEngine::instance().pull_speaker(spk_chunk.data(), chunk_frames, nullptr);
            if (got_spk < chunk_frames) {
                std::fill_n(spk_chunk.data() + got_spk * 2, (chunk_frames - got_spk) * 2, 0.0f);
            }
            size_t got_hap = AudioEngine::instance().pull_haptics(hap_chunk.data(), chunk_frames);
            if (got_hap < chunk_frames) {
                std::fill_n(hap_chunk.data() + got_hap * 2, (chunk_frames - got_hap) * 2, 0.0f);
            }

            for (int b = 0; b < blocks; ++b) {
                bool b_hap = false, b_spk = false;
                AudioEngine::downsample_haptics_512_to_32(
                    hap_chunk.data() + b * 1024, cfg.haptics_gain,
                    reinterpret_cast<int8_t*>(hap128 + b * DS5_HAPTICS_BLOCK_SIZE), b_hap);
                AudioEngine::resample_speaker_512_to_480(
                    spk_chunk.data() + b * 1024, prev_spk_l, prev_spk_r, spk_gain, opus_in.data(), b_spk);

                if (st.report_id == DS5_BT_REPORT_39_ID && enc_full) {
                    int nb = opus_encode_float(enc_full, opus_in.data(), 480,
                                               opus_full + b * DS5_OPUS_FULL_SIZE, DS5_OPUS_FULL_SIZE);
                    if (nb > 0 && static_cast<size_t>(nb) < DS5_OPUS_FULL_SIZE)
                        std::memset(opus_full + b * DS5_OPUS_FULL_SIZE + nb, 0, DS5_OPUS_FULL_SIZE - static_cast<size_t>(nb));
                } else if ((st.report_id == DS5_BT_REPORT_34_ID || st.report_id == DS5_BT_REPORT_36_ID || st.single_93hz) && enc_compact) {
                    int nb = opus_encode_float(enc_compact, opus_in.data(), 480,
                                               opus_compact + b * DS5_OPUS_COMPACT_SIZE, DS5_OPUS_COMPACT_SIZE);
                    if (nb > 0 && static_cast<size_t>(nb) < DS5_OPUS_COMPACT_SIZE)
                        std::memset(opus_compact + b * DS5_OPUS_COMPACT_SIZE + nb, 0, DS5_OPUS_COMPACT_SIZE - static_cast<size_t>(nb));
                } else if (enc_ultra) {
                    int nb = opus_encode_float(enc_ultra, opus_in.data(), 480,
                                               opus_ultra + b * DS5_OPUS_ULTRA_SIZE, DS5_OPUS_ULTRA_SIZE);
                    if (nb > 0 && static_cast<size_t>(nb) < DS5_OPUS_ULTRA_SIZE)
                        std::memset(opus_ultra + b * DS5_OPUS_ULTRA_SIZE + nb, 0, DS5_OPUS_ULTRA_SIZE - static_cast<size_t>(nb));
                }
            }

            bool skipped = false;
            {
                std::lock_guard<std::mutex> lk(g_bt.mu);
                if (!g_bt.dev) break;
                uint8_t seq = g_bt.seq4;
                g_bt.seq4 = (g_bt.seq4 + 1) & 0x0Fu;
                uint8_t cnt = g_bt.pkt_counter;
                g_bt.pkt_counter = static_cast<uint8_t>(g_bt.pkt_counter + blocks);

                uint8_t* dst = pkt;
                LiveAsyncSlot* aslot = nullptr;
                if (st.use_async) {
                    for (auto& s : g_live_async_slots) {
                        if (!s.busy.load(std::memory_order_acquire)) {
                            aslot = &s;
                            break;
                        }
                    }
                    if (!aslot) {
                        ++busy_drops;
                        skipped = true;
                    } else {
                        dst = aslot->buf;
                    }
                }

                if (!skipped) {
                    if (st.report_id == DS5_BT_REPORT_32_ID && st.single_93hz) {
                        ds5_build_bt_32_combined_single(dst, seq, cnt, 48, headset, hap128, opus_compact);
                    } else if (st.report_id == DS5_BT_REPORT_32_ID) {
                        const auto* h0 = reinterpret_cast<const int8_t*>(hap128);
                        auto* dh = reinterpret_cast<int8_t*>(hap64_win);
                        for (int f = 0; f < 32; ++f) {
                            float env = (f < 5) ? kHann5[f] : ((f >= 27) ? kHann5[31 - f] : 1.0f);
                            dh[f * 2 + 0] = static_cast<int8_t>(std::lround(h0[f * 2 + 0] * env));
                            dh[f * 2 + 1] = static_cast<int8_t>(std::lround(h0[f * 2 + 1] * env));
                        }
                        ds5_build_bt_32_half_haptics_full_speaker(dst, seq, cnt, 48, headset, hap64_win, opus_ultra);
                    } else if (st.report_id == DS5_BT_REPORT_33_ID) {
                        ds5_build_bt_33_full_hap_24k_spk(dst, seq, cnt, 48, headset, hap128, opus_ultra);
                    } else if (st.report_id == DS5_BT_REPORT_34_ID) {
                        ds5_build_bt_34_full_hap_48k_spk(dst, seq, cnt, 48, headset, hap128, opus_compact);
                    } else if (st.report_id == DS5_BT_REPORT_36_ID) {
                        ds5_build_bt_36_double_48k(dst, seq, cnt, 48, headset, hap128, opus_compact);
                    } else {
                        ds5_build_bt_39_full(dst, seq, cnt, 48, headset, hap128, opus_full);
                    }

                    if (st.use_async && aslot) {
                        aslot->t_submit = clock::now();
                        aslot->busy.store(true, std::memory_order_release);
                        IOReturn rc = IOHIDDeviceSetReportWithCallback(
                            g_bt.dev, kIOHIDReportTypeOutput, static_cast<CFIndex>(st.report_id),
                            aslot->buf, static_cast<CFIndex>(st.report_sz),
                            0.5, live_async_cb, aslot);
                        if (rc != kIOReturnSuccess) {
                            aslot->busy.store(false, std::memory_order_release);
                            err.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {
                        auto w0 = clock::now();
                        IOReturn rc = IOHIDDeviceSetReport(
                            g_bt.dev, kIOHIDReportTypeOutput, static_cast<CFIndex>(st.report_id),
                            dst, static_cast<CFIndex>(st.report_sz));
                        double wms = std::chrono::duration<double, std::milli>(clock::now() - w0).count();
                        if (rc == kIOReturnSuccess) {
                            ok.fetch_add(1, std::memory_order_relaxed);
                            lats.push_back(wms);
                        } else {
                            err.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }

            if (err.load(std::memory_order_relaxed) >= 8) break;

            next_tick += period;
            auto now_tp = clock::now();
            if (next_tick > now_tp) {
                std::this_thread::sleep_until(next_tick);
            } else if (now_tp - next_tick > std::chrono::milliseconds(60)) {
                next_tick = now_tp;
            }
        }

        if (st.use_async) {
            auto drain0 = clock::now();
            while ((g_live_async_slots[0].busy.load(std::memory_order_acquire) ||
                    g_live_async_slots[1].busy.load(std::memory_order_acquire)) &&
                   std::chrono::duration<double>(clock::now() - drain0).count() < 1.0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            for (auto& s : g_live_async_slots) {
                s.ok_cnt = nullptr;
                s.err_cnt = nullptr;
                s.lat_mu = nullptr;
                s.lats = nullptr;
            }
        }

        double total_s = std::chrono::duration<double>(clock::now() - t0).count();
        double avg_ms = 0.0, p95_ms = 0.0, max_ms = 0.0;
        {
            std::lock_guard<std::mutex> lk(lat_mu);
            if (!lats.empty()) {
                std::sort(lats.begin(), lats.end());
                for (double v : lats) avg_ms += v;
                avg_ms /= static_cast<double>(lats.size());
                p95_ms = lats[std::min(lats.size() - 1, (lats.size() * 95) / 100)];
                max_ms = lats.back();
            }
        }
        int ok_v = ok.load();
        int err_v = err.load();
        double hz = ok_v / std::max(total_s, 0.01);
        double kbps = (hz * static_cast<double>(st.report_sz)) / 1024.0;
        char line[256];
        std::snprintf(line, sizeof(line),
                      "  %-37s | ok=%3d/%3d err=%d drop=%d | %5.1f/%5.1f Hz (%5.2f KB/s) | lat avg=%5.2f p95=%5.2f max=%5.2f ms\n",
                      st.label, ok_v, ticks, err_v, busy_drops, hz, target_hz, kbps, avg_ms, p95_ms, max_ms);
        oss << line;
        BPDS_LOG(BPDS_LOG_BT, "ACTIVE-PROBE: %s", line);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    BPDS_LOG(BPDS_LOG_BT, "Live in-game Active-Mode BT format benchmark complete.");
    return oss.str();
}

std::string run_opus_codec_probe(DaemonContext* ctx) {
    using clock = std::chrono::steady_clock;
    std::ostringstream oss;
    oss << "=== DualSense 24 kbps Opus Codec Compatibility & Quality Probe (0x32 142B @ 46.875 Hz, zero BT congestion) ===\n";
    BPDS_LOG(BPDS_LOG_BT, "Starting 5-stage Opus 24kbps codec compatibility & quality probe...");

    struct OpusStage {
        const char* label;
        int application;
        int force_channels; // 1=mono, 2=stereo
        int frame_ms;       // 10 or 20
        int bandwidth;      // OPUS_BANDWIDTH_WIDEBAND or OPUS_BANDWIDTH_MEDIUMBAND
        int signal_type;
    };
    const OpusStage stages[] = {
        {"1. [Baseline] CELT Stereo 10ms WB (12k/ch)", OPUS_APPLICATION_RESTRICTED_CELT, 2, 10, OPUS_BANDWIDTH_WIDEBAND, OPUS_SIGNAL_VOICE},
        {"2. [Mono 2x]  CELT Mono   10ms WB (24k/ch)", OPUS_APPLICATION_RESTRICTED_CELT, 1, 10, OPUS_BANDWIDTH_WIDEBAND, OPUS_SIGNAL_VOICE},
        {"3. [SILK 10m] VOIP Mono   10ms WB (24k/ch)", OPUS_APPLICATION_VOIP,            1, 10, OPUS_BANDWIDTH_WIDEBAND, OPUS_AUTO},
        {"4. [CELT 20m] CELT Mono   20ms WB (0x93 60B)", OPUS_APPLICATION_RESTRICTED_CELT, 1, 20, OPUS_BANDWIDTH_WIDEBAND, OPUS_AUTO},
    };

    constexpr auto kPeriod = std::chrono::nanoseconds(21333333); // 46.875 Hz
    constexpr int kTicks = 117; // ~2.5s per stage

    uint8_t pkt32[DS5_BT_REPORT_32_SIZE]{};
    uint8_t opus60[60]{};
    std::vector<float> pcm_960_stereo(960 * 2, 0.0f);
    std::vector<float> pcm_960_mono(960, 0.0f);
    std::vector<float> drain_buf(2048, 0.0f);

    for (const auto& st : stages) {
        if (!ctx->running.load(std::memory_order_acquire) || g_bt.worker_stop.load(std::memory_order_acquire)) break;

        int oerr = 0;
        const int enc_ch = st.force_channels;
        OpusEncoder* enc = opus_encoder_create(48000, enc_ch, st.application, &oerr);
        if (!enc || oerr != OPUS_OK) {
            oss << "  " << st.label << " -> encoder create failed (" << oerr << ")\n";
            continue;
        }
        opus_encoder_ctl(enc, OPUS_SET_EXPERT_FRAME_DURATION(st.frame_ms == 20 ? OPUS_FRAMESIZE_20_MS : OPUS_FRAMESIZE_10_MS));
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(24000));
        opus_encoder_ctl(enc, OPUS_SET_VBR(0));
        opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(10));
        opus_encoder_ctl(enc, OPUS_SET_MAX_BANDWIDTH(st.bandwidth));
        opus_encoder_ctl(enc, OPUS_SET_SIGNAL(st.signal_type));

        int ok = 0, err = 0;
        int first_toc = -1, min_nb = 999, max_nb = 0;
        double sum_ms = 0.0;
        double ph1 = 0.0, ph2 = 0.0, ph3 = 0.0;
        const double chords[4][3] = {
            {261.63, 523.25, 1046.50}, // C4 + C5 + C6 (rich harmonics expose CELT crunch!)
            {329.63, 659.25, 1318.51}, // E4 + E5 + E6
            {392.00, 783.99, 1567.98}, // G4 + G5 + G6
            {440.00, 880.00, 1760.00}, // A4 + A5 + A6
        };

        auto t0 = clock::now();
        auto next_tick = t0;
        for (int tk = 0; tk < kTicks; ++tk) {
            // Silently drain live game audio rings during codec probe so active game stays responsive with zero overflow
            AudioEngine::instance().pull_speaker_lowlatency(drain_buf.data(), 1024);
            AudioEngine::instance().pull_haptics(drain_buf.data(), 1024);

            double sec = tk * (21.333333 / 1000.0);
            int ci = static_cast<int>(sec * 1.6) % 4;
            // Rich harmonic voice-band chord with gentle amplitude modulation (exposes codec distortion clearly)
            for (int i = 0; i < 960; ++i) {
                double t_s = (tk * 960 + i) / 48000.0;
                double mod = 0.72 + 0.28 * std::sin(6.283185307179586 * 5.0 * t_s);
                ph1 += 6.283185307179586 * chords[ci][0] / 48000.0;
                ph2 += 6.283185307179586 * chords[ci][1] / 48000.0;
                ph3 += 6.283185307179586 * chords[ci][2] / 48000.0;
                if (ph1 > 6.283185307179586) ph1 -= 6.283185307179586;
                if (ph2 > 6.283185307179586) ph2 -= 6.283185307179586;
                if (ph3 > 6.283185307179586) ph3 -= 6.283185307179586;
                float vl = static_cast<float>((0.42 * std::sin(ph1) + 0.32 * std::sin(ph2) + 0.16 * std::sin(ph3)) * 0.50 * mod);
                float vr = static_cast<float>((0.42 * std::sin(ph1 + 0.7) + 0.32 * std::sin(ph2 - 0.5) + 0.16 * std::sin(ph3 + 1.1)) * 0.50 * mod);
                pcm_960_mono[i] = 0.5f * (vl + vr);
                pcm_960_stereo[i * 2 + 0] = vl;
                pcm_960_stereo[i * 2 + 1] = vr;
            }

            std::memset(opus60, 0, sizeof(opus60));
            if (st.frame_ms == 10) {
                for (int b = 0; b < 2; ++b) {
                    int nb = (enc_ch == 1)
                                 ? opus_encode_float(enc, pcm_960_mono.data() + b * 480, 480, opus60 + b * 30, 30)
                                 : opus_encode_float(enc, pcm_960_stereo.data() + b * 960, 480, opus60 + b * 30, 30);
                    if (nb > 0) {
                        if (first_toc < 0) first_toc = opus60[b * 30];
                        if (nb < min_nb) min_nb = nb;
                        if (nb > max_nb) max_nb = nb;
                    }
                }
            } else {
                int nb = (enc_ch == 1)
                             ? opus_encode_float(enc, pcm_960_mono.data(), 960, opus60, 60)
                             : opus_encode_float(enc, pcm_960_stereo.data(), 960, opus60, 60);
                if (nb > 0) {
                    if (first_toc < 0) first_toc = opus60[0];
                    if (nb < min_nb) min_nb = nb;
                    if (nb > max_nb) max_nb = nb;
                }
            }

            {
                std::lock_guard<std::mutex> lk(g_bt.mu);
                if (!g_bt.dev) break;
                uint8_t seq = g_bt.seq4;
                g_bt.seq4 = (g_bt.seq4 + 1) & 0x0Fu;
                uint8_t cnt = g_bt.pkt_counter;
                g_bt.pkt_counter = static_cast<uint8_t>(g_bt.pkt_counter + 2);
                const bool headset = ctx->headset_plugged.load(std::memory_order_relaxed);

                // Use 0x32 (142B, 6.66 KB/s, avg 0.4ms) speaker-only so ZERO BT congestion interferes with pure codec listening!
                std::memset(pkt32, 0, sizeof(pkt32));
                pkt32[0] = DS5_BT_REPORT_32_ID;
                pkt32[1] = static_cast<uint8_t>((seq & 0x0Fu) << 4);
                pkt32[2] = 0x91u;
                pkt32[3] = 6u;
                pkt32[4] = 0x7Eu;
                pkt32[5] = 48u;
                pkt32[6] = 48u;
                pkt32[7] = 48u;
                pkt32[8] = 48u;
                pkt32[9] = cnt;
                if (st.frame_ms == 10) {
                    pkt32[10] = static_cast<uint8_t>((headset ? 0x16u : 0x13u) | 0x40u | 0x80u); // 0xD3 (2x30B)
                    pkt32[11] = 30u;
                    std::memcpy(pkt32 + 12, opus60, 60u);
                } else {
                    pkt32[10] = static_cast<uint8_t>((headset ? 0x16u : 0x13u) | 0x80u); // 0x93 (1x60B 20ms!)
                    pkt32[11] = 60u;
                    std::memcpy(pkt32 + 12, opus60, 60u);
                }
                ds5_fill_crc32_bt(pkt32, sizeof(pkt32));

                auto w0 = clock::now();
                IOReturn rc = bt_send_raw_locked(ctx, pkt32, sizeof(pkt32));
                double wms = std::chrono::duration<double, std::milli>(clock::now() - w0).count();
                if (rc == kIOReturnSuccess) {
                    ++ok;
                    sum_ms += wms;
                } else {
                    ++err;
                }
            }
            if (err >= 2) break;

            next_tick += kPeriod;
            auto now_tp = clock::now();
            if (next_tick > now_tp) {
                std::this_thread::sleep_until(next_tick);
            } else if (now_tp - next_tick > std::chrono::milliseconds(60)) {
                next_tick = now_tp;
            }
        }

        double total_s = std::chrono::duration<double>(clock::now() - t0).count();
        char line[256];
        std::snprintf(line, sizeof(line),
                      "  %-44s | ok=%3d/%3d err=%d | %4.1f Hz | lat=%4.2f ms | TOC=0x%02x bytes=%d..%d\n",
                      st.label, ok, kTicks, err, ok / std::max(total_s, 0.01),
                      ok > 0 ? (sum_ms / ok) : 0.0, first_toc & 0xFF, min_nb == 999 ? 0 : min_nb, max_nb);
        oss << line;
        BPDS_LOG(BPDS_LOG_BT, "OPUS-PROBE: %s", line);
        opus_encoder_destroy(enc);
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
    }

    BPDS_LOG(BPDS_LOG_BT, "5-stage Opus 24kbps codec probe complete.");
    return oss.str();
}

void bt_audio_worker_loop(DaemonContext* ctx) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    int err_full = 0, err_compact = 0, err_ultra = 0;
    OpusEncoder* enc_full = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_CELT, &err_full);
    if (enc_full && err_full == OPUS_OK) {
        opus_encoder_ctl(enc_full, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
        opus_encoder_ctl(enc_full, OPUS_SET_BITRATE(160000)); // Exact 200 bytes / 10ms frame
        opus_encoder_ctl(enc_full, OPUS_SET_VBR(0));
        opus_encoder_ctl(enc_full, OPUS_SET_COMPLEXITY(5));
    }

    // 48 kbps Hard CBR Fullband Mono (exact 60B / 10ms, short=0, c=0!) for speaker-only 0x32
    // IMPORTANT: Hybrid (0x70) and CELT (0xF0) read tail bits backwards from the end of the packet!
    // Hard CBR (VBR=0) guarantees exact 60B with ZERO trailing-zero tail corruption AND ZERO c=3 frames.
    OpusEncoder* enc_compact = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err_compact);
    if (enc_compact && err_compact == OPUS_OK) {
        opus_encoder_ctl(enc_compact, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
        opus_encoder_ctl(enc_compact, OPUS_SET_BITRATE(static_cast<opus_int32>(DS5_OPUS_COMPACT_SIZE * 8 * 100)));
        opus_encoder_ctl(enc_compact, OPUS_SET_VBR(0));
        opus_encoder_ctl(enc_compact, OPUS_SET_COMPLEXITY(10));
        opus_encoder_ctl(enc_compact, OPUS_SET_FORCE_CHANNELS(1));
        opus_encoder_ctl(enc_compact, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));
        opus_encoder_ctl(enc_compact, OPUS_SET_SIGNAL(OPUS_AUTO));
        opus_encoder_ctl(enc_compact, OPUS_SET_DTX(0));
        opus_encoder_ctl(enc_compact, OPUS_SET_INBAND_FEC(0));
        opus_encoder_ctl(enc_compact, OPUS_SET_PACKET_LOSS_PERC(0));
        opus_encoder_ctl(enc_compact, OPUS_SET_LSB_DEPTH(24));
    }

    // 24 kbps Hard CBR Hybrid Fullband Mono (exact 30B / 10ms, TOC=0x70/0xF0, short=0, c=0!)
    // Hybrid/CELT absorbs all 30 bytes natively in Hard CBR without ever emitting c=3 padding (unlike pure SILK),
    // eliminating the bubbly "토통톹" artifacts caused by VBR trailing-zero padding in CELT tail bits!
    OpusEncoder* enc_ultra = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err_ultra);
    if (enc_ultra && err_ultra == OPUS_OK) {
        opus_encoder_ctl(enc_ultra, OPUS_SET_EXPERT_FRAME_DURATION(OPUS_FRAMESIZE_10_MS));
        opus_encoder_ctl(enc_ultra, OPUS_SET_BITRATE(static_cast<opus_int32>(DS5_OPUS_ULTRA_SIZE * 8 * 100)));
        opus_encoder_ctl(enc_ultra, OPUS_SET_VBR(0));
        opus_encoder_ctl(enc_ultra, OPUS_SET_COMPLEXITY(10));
        opus_encoder_ctl(enc_ultra, OPUS_SET_FORCE_CHANNELS(1));
        opus_encoder_ctl(enc_ultra, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));
        opus_encoder_ctl(enc_ultra, OPUS_SET_SIGNAL(OPUS_AUTO));
        opus_encoder_ctl(enc_ultra, OPUS_SET_DTX(0));
        opus_encoder_ctl(enc_ultra, OPUS_SET_INBAND_FEC(0));
        opus_encoder_ctl(enc_ultra, OPUS_SET_PACKET_LOSS_PERC(0));
        opus_encoder_ctl(enc_ultra, OPUS_SET_LSB_DEPTH(24));
    }

    using clock = std::chrono::steady_clock;
    constexpr auto kDoublePeriod = std::chrono::nanoseconds(21333333); // 1024 / 48000 = 21.333 ms (46.875 Hz)
    constexpr size_t kChunkFrames = 1024;

    std::vector<float> spk_chunk(kChunkFrames * 2, 0.0f);
    std::vector<float> hap_chunk(kChunkFrames * 2, 0.0f);
    std::vector<float> opus_in(480 * 2, 0.0f);
    uint8_t hap_bytes[2 * DS5_HAPTICS_BLOCK_SIZE]{};
    uint8_t hap_half[DS5_HAPTICS_BLOCK_SIZE]{};
    uint8_t opus_full[2 * DS5_OPUS_FULL_SIZE]{};
    uint8_t opus_compact[2 * DS5_OPUS_COMPACT_SIZE]{};
    uint8_t opus_ultra[2 * DS5_OPUS_ULTRA_SIZE]{};

    float prev_spk_l = 0.0f, prev_spk_r = 0.0f;
    uint64_t last_spk_nz_ms = 0;
    uint64_t last_hap_nz_ms = 0;
    uint64_t full33_pkt_count = 0;
    uint64_t asym_pkt_count = 0;
    uint64_t spk_only_pkt_count = 0;
    uint64_t hap_only_pkt_count = 0;
    uint64_t congestion_fallbacks = 0;
    int      congestion_strikes = 0;
    uint64_t asym_fallback_until_ms = 0;
    auto next_tick = clock::now();

    while (!g_bt.worker_stop.load(std::memory_order_acquire) && ctx->running.load(std::memory_order_acquire)) {
        int preq = g_bt.probe_req.load(std::memory_order_acquire);
        if (preq != 0) {
            std::string rep = (preq == 2)
                                  ? run_opus_codec_probe(ctx)
                                  : run_live_active_probe(ctx, enc_full, enc_compact, enc_ultra, prev_spk_l, prev_spk_r);
            {
                std::lock_guard<std::mutex> lk(g_bt.probe_mu);
                g_bt.probe_report = std::move(rep);
                g_bt.probe_done = true;
                g_bt.probe_req.store(0, std::memory_order_release);
            }
            g_bt.probe_cv.notify_all();
            next_tick = clock::now();
            continue;
        }

        uint8_t tr = ctx->active_transport.load(std::memory_order_acquire);
        if (tr != BPDS_TRANSPORT_BT_L2CAP && tr != BPDS_TRANSPORT_BT_HID) {
            g_bt.audio_active.store(false, std::memory_order_relaxed);
            AudioEngine::instance().set_mac_speaker_fallback_enabled(false);
            prev_spk_l = prev_spk_r = 0.0f;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            next_tick = clock::now();
            continue;
        }

        Config cfg = ctx->snapshot_config();
        const bool is_l2cap = (tr == BPDS_TRANSPORT_BT_L2CAP);
        const bool route_spk_to_mac = (!is_l2cap &&
                                       (cfg.bt_speaker_mode == BtSpeakerMode::Auto ||
                                        cfg.bt_speaker_mode == BtSpeakerMode::MacAudio));
        const bool route_spk_bt_exp = (!is_l2cap && cfg.bt_speaker_mode == BtSpeakerMode::BtExperimental);
        const bool route_spk_l2cap  = is_l2cap && (cfg.bt_speaker_mode != BtSpeakerMode::Off &&
                                                   cfg.bt_speaker_mode != BtSpeakerMode::MacAudio);

        AudioEngine::instance().set_mac_speaker_fallback_enabled(route_spk_to_mac);

        const uint64_t t_now = steady_now_ms();
        const uint64_t rx_age = t_now - AudioEngine::instance().last_audio_rx_ms();

        // Pull speaker audio ONLY if BT transport consumes it (otherwise Mac fallback AudioQueue consumes spk_ring)
        size_t got_spk = 0;
        if (route_spk_l2cap || route_spk_bt_exp) {
            got_spk = AudioEngine::instance().pull_speaker(spk_chunk.data(), kChunkFrames, nullptr);
            if (got_spk < kChunkFrames) {
                std::fill_n(spk_chunk.data() + got_spk * 2, (kChunkFrames - got_spk) * 2, 0.0f);
            }
        } else if (cfg.bt_speaker_mode == BtSpeakerMode::Off) {
            // Drain & discard speaker ring if muted
            AudioEngine::instance().pull_speaker(spk_chunk.data(), kChunkFrames, nullptr);
        }

        size_t got_hap = AudioEngine::instance().pull_haptics(hap_chunk.data(), kChunkFrames);
        if (got_hap < kChunkFrames) {
            std::fill_n(hap_chunk.data() + got_hap * 2, (kChunkFrames - got_hap) * 2, 0.0f);
        }

        const bool tail_active = (last_spk_nz_ms != 0 && (t_now - last_spk_nz_ms) < 220) ||
                                 (last_hap_nz_ms != 0 && (t_now - last_hap_nz_ms) < 200);
        if (got_spk == 0 && got_hap == 0 && !tail_active) {
            if (rx_age > 400) {
                g_bt.audio_active.store(false, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            next_tick = clock::now();
            continue;
        }

        g_bt.audio_active.store(true, std::memory_order_relaxed);

        bool any_hap = false;
        bool any_spk = false;
        // Preserve 1:1 original dynamics (soft ceiling only above 0.92); volume controlled purely by hardware vol/preamp
        const float spk_gain = std::clamp(static_cast<float>(cfg.speaker_volume) / 100.0f, 0.0f, 1.0f);

        for (int b = 0; b < 2; ++b) {
            bool b_hap = false;
            AudioEngine::downsample_haptics_512_to_32(
                hap_chunk.data() + b * 1024, cfg.haptics_gain,
                reinterpret_cast<int8_t*>(hap_bytes + b * DS5_HAPTICS_BLOCK_SIZE), b_hap);
            if (b_hap) {
                any_hap = true;
                ctx->metrics.hap_nz_blocks.fetch_add(1, std::memory_order_relaxed);
            }

            if (route_spk_l2cap && enc_full) {
                bool b_spk = false;
                AudioEngine::resample_speaker_512_to_480(
                    spk_chunk.data() + b * 1024, prev_spk_l, prev_spk_r, spk_gain, opus_in.data(), b_spk);
                if (b_spk) {
                    any_spk = true;
                    ctx->metrics.spk_nz_blocks.fetch_add(1, std::memory_order_relaxed);
                }
                int nb = opus_encode_float(enc_full, opus_in.data(), 480,
                                           opus_full + b * DS5_OPUS_FULL_SIZE, DS5_OPUS_FULL_SIZE);
                if (nb > 0 && static_cast<size_t>(nb) < DS5_OPUS_FULL_SIZE) {
                    std::memset(opus_full + b * DS5_OPUS_FULL_SIZE + nb, 0, DS5_OPUS_FULL_SIZE - static_cast<size_t>(nb));
                } else if (nb <= 0) {
                    std::memset(opus_full + b * DS5_OPUS_FULL_SIZE, 0, DS5_OPUS_FULL_SIZE);
                }
            } else if (route_spk_bt_exp && enc_compact && enc_ultra) {
                bool b_spk = false;
                AudioEngine::resample_speaker_512_to_480(
                    spk_chunk.data() + b * 1024, prev_spk_l, prev_spk_r, spk_gain, opus_in.data(), b_spk);
                if (b_spk) {
                    any_spk = true;
                    ctx->metrics.spk_nz_blocks.fetch_add(1, std::memory_order_relaxed);
                }
                // Encode 60B (48kbps) for speaker-only 0xD3 AND 30B (24kbps) for simultaneous 0x92+0xD3!
                int nb = opus_encode_float(enc_compact, opus_in.data(), 480,
                                           opus_compact + b * DS5_OPUS_COMPACT_SIZE, DS5_OPUS_COMPACT_SIZE);
                if (nb > 0 && static_cast<size_t>(nb) < DS5_OPUS_COMPACT_SIZE) {
                    std::memset(opus_compact + b * DS5_OPUS_COMPACT_SIZE + nb, 0,
                                DS5_OPUS_COMPACT_SIZE - static_cast<size_t>(nb));
                } else if (nb <= 0) {
                    std::memset(opus_compact + b * DS5_OPUS_COMPACT_SIZE, 0, DS5_OPUS_COMPACT_SIZE);
                }
                int nb_u = opus_encode_float(enc_ultra, opus_in.data(), 480,
                                             opus_ultra + b * DS5_OPUS_ULTRA_SIZE, DS5_OPUS_ULTRA_SIZE);
                if (nb_u > 0 && static_cast<size_t>(nb_u) < DS5_OPUS_ULTRA_SIZE) {
                    std::memset(opus_ultra + b * DS5_OPUS_ULTRA_SIZE + nb_u, 0,
                                DS5_OPUS_ULTRA_SIZE - static_cast<size_t>(nb_u));
                } else if (nb_u <= 0) {
                    std::memset(opus_ultra + b * DS5_OPUS_ULTRA_SIZE, 0, DS5_OPUS_ULTRA_SIZE);
                }
            }
        }

        if (any_hap) last_hap_nz_ms = t_now;
        if (any_spk) last_spk_nz_ms = t_now;

        const bool spk_alive = any_spk || (last_spk_nz_ms != 0 && (t_now - last_spk_nz_ms) < 220);
        const bool hap_alive = any_hap || (last_hap_nz_ms != 0 && (t_now - last_hap_nz_ms) < 200);
        const bool headset   = ctx->headset_plugged.load(std::memory_order_relaxed);

        if (spk_alive || hap_alive) {
            std::lock_guard<std::mutex> lk(g_bt.mu);
            if (g_bt.dev) {
                uint8_t seq = g_bt.seq4;
                g_bt.seq4 = (g_bt.seq4 + 1) & 0x0Fu;
                uint8_t cnt = g_bt.pkt_counter;
                g_bt.pkt_counter = static_cast<uint8_t>(g_bt.pkt_counter + 2);

                if (route_spk_l2cap && spk_alive && g_bt.l2cap_active) {
                    // Tier-1: Full 547B 0x39 Double-block (2x200B 160kbps Opus + 2x64B 3kHz HD Haptics) over L2CAP!
                    uint8_t pkt[DS5_BT_REPORT_39_SIZE];
                    ds5_build_bt_39_full(pkt, seq, cnt, 48, headset, hap_bytes, opus_full);
                    if (bt_send_raw_locked(ctx, pkt, sizeof(pkt)) == kIOReturnSuccess) {
                        ctx->metrics.bt_39_sent.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (route_spk_bt_exp && spk_alive && hap_alive) {
                    if (t_now >= asym_fallback_until_ms) {
                        // Primary Active-Mode Simultaneous 0x33 (206B @ 46.875Hz = 9.66 KB/s):
                        // 100% ZERO-LOSS 3 kHz HD Haptics (0xD2 2x64B) + 100% Continuous 24kbps Wideband Opus (0xD3 2x30B)!
                        uint8_t pkt33[DS5_BT_REPORT_33_SIZE];
                        ds5_build_bt_33_full_hap_24k_spk(pkt33, seq, cnt, 48, headset, hap_bytes, opus_ultra);
                        auto w0 = clock::now();
                        IOReturn rc = bt_send_raw_locked(ctx, pkt33, sizeof(pkt33));
                        double wms = std::chrono::duration<double, std::milli>(clock::now() - w0).count();
                        if (rc == kIOReturnSuccess) {
                            ctx->metrics.bt_33_sent.fetch_add(1, std::memory_order_relaxed);
                            ++full33_pkt_count;
                            if (full33_pkt_count == 1 || (full33_pkt_count % 250u) == 0) {
                                BPDS_LOG(BPDS_LOG_BT,
                                         "BT 0x33 FULL 0xD2(2x64B)+0xD3(2x30B) sent (full33=%llu asym32=%llu spkOnly=%llu hapOnly=%llu fallbacks=%llu lastLat=%.2fms)",
                                         (unsigned long long)full33_pkt_count,
                                         (unsigned long long)asym_pkt_count,
                                         (unsigned long long)spk_only_pkt_count,
                                         (unsigned long long)hap_only_pkt_count,
                                         (unsigned long long)congestion_fallbacks, wms);
                            }
                        }
                        if (rc != kIOReturnSuccess || wms > 15.0) {
                            ++congestion_strikes;
                            if (congestion_strikes >= 2) {
                                asym_fallback_until_ms = t_now + 450u;
                                congestion_strikes = 0;
                                ++congestion_fallbacks;
                                BPDS_LOG(BPDS_LOG_BT,
                                         "BT 0x33 congestion guard triggered (lat=%.2fms rc=0x%08x) -> 0x32 asym relief for 450ms (total=%llu)",
                                         wms, static_cast<unsigned>(rc), (unsigned long long)congestion_fallbacks);
                            }
                        } else if (wms <= 10.0) {
                            congestion_strikes = 0;
                        }
                    } else {
                        // Congestion Relief Fallback 0x32 (142B @ 46.875Hz = 6.66 KB/s):
                        // 0x92 (1x64B Hann + 1.45x RMS compensated) + 0xD3 (2x30B 100%-rate 24kbps speaker)
                        int e0 = 0, e1 = 0;
                        const auto* h0 = reinterpret_cast<const int8_t*>(hap_bytes);
                        const auto* h1 = reinterpret_cast<const int8_t*>(hap_bytes + DS5_HAPTICS_BLOCK_SIZE);
                        for (size_t i = 0; i < DS5_HAPTICS_BLOCK_SIZE; ++i) {
                            e0 += std::abs(static_cast<int>(h0[i]));
                            e1 += std::abs(static_cast<int>(h1[i]));
                        }
                        const int8_t* chosen = (e1 > e0) ? h1 : h0;
                        static constexpr float kHann5[5] = {0.0955f, 0.3455f, 0.6545f, 0.9045f, 0.9904f};
                        static constexpr float kHalfDutyGain = 1.45f;
                        auto soft_hap = [](float x) -> int8_t {
                            float ax = std::fabs(x);
                            float y = (ax <= 96.0f) ? x : std::copysign(96.0f + 31.0f * std::tanh((ax - 96.0f) / 31.0f), x);
                            return static_cast<int8_t>(std::clamp(static_cast<int>(std::lround(y)), -127, 127));
                        };
                        auto* dst_h = reinterpret_cast<int8_t*>(hap_half);
                        for (int f = 0; f < 32; ++f) {
                            float env = 1.0f;
                            if (f < 5) env = kHann5[f];
                            else if (f >= 27) env = kHann5[31 - f];
                            dst_h[f * 2 + 0] = soft_hap(static_cast<float>(chosen[f * 2 + 0]) * kHalfDutyGain * env);
                            dst_h[f * 2 + 1] = soft_hap(static_cast<float>(chosen[f * 2 + 1]) * kHalfDutyGain * env);
                        }
                        uint8_t pkt[DS5_BT_REPORT_32_SIZE];
                        ds5_build_bt_32_half_haptics_full_speaker(pkt, seq, cnt, 48, headset, hap_half, opus_ultra);
                        if (bt_send_raw_locked(ctx, pkt, sizeof(pkt)) == kIOReturnSuccess) {
                            ctx->metrics.bt_32_sent.fetch_add(1, std::memory_order_relaxed);
                            ++asym_pkt_count;
                        }
                    }
                } else if (route_spk_bt_exp && spk_alive) {
                    // Speaker-only 0x32 (142B @ 46.875Hz): full 2x60B 48kbps Wideband Opus
                    uint8_t pkt[DS5_BT_REPORT_32_SIZE];
                    ds5_build_bt_32_speaker_double(pkt, seq, cnt, 48, headset, opus_compact);
                    if (bt_send_raw_locked(ctx, pkt, sizeof(pkt)) == kIOReturnSuccess) {
                        ctx->metrics.bt_32_sent.fetch_add(1, std::memory_order_relaxed);
                        ++spk_only_pkt_count;
                    }
                } else if (hap_alive) {
                    // Haptics-only 0x32 (142B @ 46.875Hz): full 2x64B 3kHz HD Haptics (0% drops!)
                    uint8_t pkt[DS5_BT_REPORT_32_SIZE];
                    ds5_build_bt_32_haptics_double(pkt, seq, cnt, 48, hap_bytes);
                    if (bt_send_raw_locked(ctx, pkt, sizeof(pkt)) == kIOReturnSuccess) {
                        ctx->metrics.bt_32_sent.fetch_add(1, std::memory_order_relaxed);
                        ++hap_only_pkt_count;
                    }
                }
            }
        }

        // Gentle micro-catch-up: if ring backlog drifts > 64ms (3072 frames) after a BT jitter spike,
        // tighten tick by 1.8ms (19.5ms vs 21.33ms) so lag drains smoothly with ZERO audible drops!
        const size_t spk_q = AudioEngine::instance().speaker_avail_frames();
        const size_t hap_q = AudioEngine::instance().haptics_avail_frames();
        const bool need_catchup = (spk_q > 3072u) || (hap_q > 3072u);
        next_tick += need_catchup ? std::chrono::nanoseconds(19500000) : kDoublePeriod;
        auto now_tp = clock::now();
        if (next_tick > now_tp) {
            std::this_thread::sleep_until(next_tick);
        } else if (now_tp - next_tick > std::chrono::milliseconds(60)) {
            next_tick = now_tp;
        }
    }

    AudioEngine::instance().set_mac_speaker_fallback_enabled(false);
    if (enc_full) opus_encoder_destroy(enc_full);
    if (enc_compact) opus_encoder_destroy(enc_compact);
    if (enc_ultra) opus_encoder_destroy(enc_ultra);
}

} // namespace

BtTransport& BtTransport::instance() {
    static BtTransport inst;
    return inst;
}

void BtTransport::init(DaemonContext* ctx) {
    ctx_ = ctx;
}

void BtTransport::start_worker() {
    g_bt.worker_stop.store(false, std::memory_order_release);
    if (!g_bt.worker.joinable()) {
        g_bt.worker = std::thread(bt_audio_worker_loop, ctx_);
    }
}

void BtTransport::stop_worker() {
    g_bt.worker_stop.store(true, std::memory_order_release);
    if (g_bt.worker.joinable()) g_bt.worker.join();
    std::lock_guard<std::mutex> lk(g_bt.mu);
    close_l2cap_locked();
}

void BtTransport::attach(IOHIDDeviceRef dev, bool is_edge, const std::string& bt_addr) {
    if (!dev) return;
    bool l2cap_ok = false;
    {
        std::lock_guard<std::mutex> lk(g_bt.mu);
        if (g_bt.dev == dev) return;
        if (g_bt.dev) CFRelease(g_bt.dev);
        CFRetain(dev);
        g_bt.dev = dev;
        g_bt.is_edge = is_edge;
        g_bt.bt_addr = bt_addr;
        g_bt.seq4 = 0;
        g_bt.pkt_counter = 0;
        g_bt.has_right_trig = false;
        g_bt.has_left_trig = false;
        g_bt.has_last_47 = false;

        // IMPORTANT: Do NOT open IOBluetoothL2CAPChannel PSM 0x0013 automatically on attach!
        // On macOS, calling openL2CAPChannelSync(PSM 0x0013) on a paired DualSense tears down
        // Apple's IOBluetoothHIDDriver interrupt channel and kills all controller input reports.
        // Only attempt L2CAP when the user explicitly selects bt_transport=l2cap.
        Config cfg = ctx_ ? ctx_->snapshot_config() : Config{};
        if (cfg.bt_transport == BtTransportPref::L2CAP) {
            l2cap_ok = try_open_l2cap_interrupt_locked(bt_addr);
        }
    }

    attached_.store(true, std::memory_order_release);
    if (ctx_) ctx_->bt_l2cap_ready.store(l2cap_ok, std::memory_order_release);
    BPDS_LOG(BPDS_LOG_BT, "BT DualSense attached (edge=%d addr=%s tier=%s)",
             is_edge ? 1 : 0, bt_addr.c_str(), l2cap_ok ? "Tier1-L2CAP" : "Tier2-IOHID");
    send_audio_init();
}

void BtTransport::detach(IOHIDDeviceRef dev) {
    std::lock_guard<std::mutex> lk(g_bt.mu);
    if (g_bt.dev && g_bt.dev == dev) {
        close_l2cap_locked();
        CFRelease(g_bt.dev);
        g_bt.dev = nullptr;
        attached_.store(false, std::memory_order_release);
        if (ctx_) ctx_->bt_l2cap_ready.store(false, std::memory_order_release);
        BPDS_LOG(BPDS_LOG_BT, "BT DualSense detached");
    }
}

void BtTransport::send_audio_init() {
    uint8_t sony47[47]{};
    Config cfg = ctx_ ? ctx_->snapshot_config() : Config{};
    uint8_t path = (ctx_ && ctx_->headset_plugged.load(std::memory_order_relaxed))
                       ? DS5_AUDIO_PATH_HEADSET
                       : DS5_AUDIO_PATH_SPEAKER;
    const bool bt_spk_hw_active = g_bt.l2cap_active || (cfg.bt_speaker_mode == BtSpeakerMode::BtExperimental);
    const uint8_t eff_spk_vol = bt_spk_hw_active ? cfg.speaker_volume : 0u;
    const uint8_t eff_preamp  = bt_spk_hw_active ? cfg.speaker_preamp : 0u;
    // Preserve bit 1 (0x02 = motor rumble select) when caller explicitly sends legacy rumble (0x03)
    // and no 4ch voice-coil audio haptics stream is active; otherwise keep voice-coil haptics enabled!
    const bool audio_hap_active = ctx_ && (ctx_->metrics.hap_nz_blocks.load(std::memory_order_relaxed) > 0);
    const bool keep_audio_hap = audio_hap_active || ((sony47[0] & 0x03u) != 0x03u);
    ds5_apply_audio_preamp_47(sony47, path, eff_spk_vol, 0x7Fu, eff_preamp,
                              cfg.trigger_reduction, cfg.bt_mic_mute, keep_audio_hap);
    send_common47(sony47, true);
    BPDS_LOG(BPDS_LOG_BT, "BT 0x31 audio/preamp init sent (btSpkHw=%d vol=%u preamp=%u micMute=%d)",
             bt_spk_hw_active ? 1 : 0, eff_spk_vol, eff_preamp, cfg.bt_mic_mute ? 1 : 0);
}

bool BtTransport::send_common47(const uint8_t in47[47], bool force_send) {
    if (!in47) return false;
    // Pause in-game 0x31 output during isolated Opus codec listening probe (keep BT input 100% active!)
    if (!force_send && g_bt.probe_req.load(std::memory_order_acquire) == 2) {
        return true;
    }
    std::lock_guard<std::mutex> lk(g_bt.mu);
    if (!g_bt.dev) return false;

    uint8_t sony47[47];
    std::memcpy(sony47, in47, 47);
    const uint64_t now = steady_now_ms();

    // Adaptive Trigger persistence + transition telemetry
    if ((sony47[0] & 0x04u) != 0) {
        if (!g_bt.has_right_trig || std::memcmp(g_bt.cached_right_trig, sony47 + 10, 11) != 0) {
            uint64_t dt = g_bt.last_r_trig_ms ? (now - g_bt.last_r_trig_ms) : 0;
            g_bt.last_r_trig_ms = now;
            BPDS_LOG(BPDS_LOG_TRIGGERS, "BT Trigger R -> mode=0x%02x (%02x %02x %02x %02x) dt=%llums",
                     sony47[10], sony47[11], sony47[12], sony47[13], sony47[14], (unsigned long long)dt);
        }
        std::memcpy(g_bt.cached_right_trig, sony47 + 10, 11);
        g_bt.has_right_trig = true;
    } else if (g_bt.has_right_trig && ds5_is_trigger_active_mode(g_bt.cached_right_trig[0])) {
        std::memcpy(sony47 + 10, g_bt.cached_right_trig, 11);
        sony47[0] |= 0x04u;
    }

    if ((sony47[0] & 0x08u) != 0) {
        if (!g_bt.has_left_trig || std::memcmp(g_bt.cached_left_trig, sony47 + 21, 11) != 0) {
            uint64_t dt = g_bt.last_l_trig_ms ? (now - g_bt.last_l_trig_ms) : 0;
            g_bt.last_l_trig_ms = now;
            BPDS_LOG(BPDS_LOG_TRIGGERS, "BT Trigger L -> mode=0x%02x (%02x %02x %02x %02x) dt=%llums",
                     sony47[21], sony47[22], sony47[23], sony47[24], sony47[25], (unsigned long long)dt);
        }
        std::memcpy(g_bt.cached_left_trig, sony47 + 21, 11);
        g_bt.has_left_trig = true;
    } else if (g_bt.has_left_trig && ds5_is_trigger_active_mode(g_bt.cached_left_trig[0])) {
        std::memcpy(sony47 + 21, g_bt.cached_left_trig, 11);
        sony47[0] |= 0x08u;
    }

    Config cfg = ctx_ ? ctx_->snapshot_config() : Config{};
    uint8_t path = (ctx_ && ctx_->headset_plugged.load(std::memory_order_relaxed))
                       ? DS5_AUDIO_PATH_HEADSET
                       : DS5_AUDIO_PATH_SPEAKER;
    const bool bt_spk_hw_active = g_bt.l2cap_active || (cfg.bt_speaker_mode == BtSpeakerMode::BtExperimental);
    const uint8_t eff_spk_vol = bt_spk_hw_active ? cfg.speaker_volume : 0u;
    const uint8_t eff_preamp  = bt_spk_hw_active ? cfg.speaker_preamp : 0u;
    // Preserve bit 1 (0x02 = motor rumble select) when caller explicitly sends legacy rumble (0x03)
    // and no 4ch voice-coil audio haptics stream is active; otherwise keep voice-coil haptics enabled!
    const bool audio_hap_active = ctx_ && (ctx_->metrics.hap_nz_blocks.load(std::memory_order_relaxed) > 0);
    const bool keep_audio_hap = audio_hap_active || ((sony47[0] & 0x03u) != 0x03u);
    ds5_apply_audio_preamp_47(sony47, path, eff_spk_vol, 0x7Fu, eff_preamp,
                              cfg.trigger_reduction, cfg.bt_mic_mute, keep_audio_hap);

    const bool trig_active = (g_bt.has_right_trig && ds5_is_trigger_active_mode(g_bt.cached_right_trig[0])) ||
                             (g_bt.has_left_trig && ds5_is_trigger_active_mode(g_bt.cached_left_trig[0]));
    // DualSense latches trigger effects & audio config in firmware; any state change still sends immediately (0ms),
    // while identical keepalive resends are kept sparse (2.5s/5.0s) so 0x31 never steals BT ACL budget from 0x33!
    const uint64_t dedup_ms = trig_active ? 2500u : 5000u;

    if (!force_send && g_bt.has_last_47 &&
        std::memcmp(g_bt.last_47, sony47, 47) == 0 &&
        (now - g_bt.last_31_send_ms) < dedup_ms) {
        if (ctx_) ctx_->metrics.hid_dedup.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    uint8_t pkt[DS5_BT_REPORT_31_SIZE];
    uint8_t seq = g_bt.seq4;
    g_bt.seq4 = (g_bt.seq4 + 1) & 0x0Fu;
    ds5_build_bt_31(pkt, seq, sony47);

    IOReturn rc = bt_send_raw_locked(ctx_, pkt, sizeof(pkt));
    if (rc == kIOReturnSuccess) {
        std::memcpy(g_bt.last_47, sony47, 47);
        g_bt.has_last_47 = true;
        g_bt.last_31_send_ms = now;
        if (ctx_) ctx_->metrics.bt_31_sent.fetch_add(1, std::memory_order_relaxed);
        BPDS_LOG(BPDS_LOG_HID, "BT 0x31 sent OK (seq=%u f0=0x%02x f1=0x%02x spk=%u preamp=%u)",
                 seq, sony47[0], sony47[1], sony47[5], sony47[37]);
        return true;
    }
    BPDS_LOG(BPDS_LOG_BT, "BT 0x31 send failed rc=0x%08x", static_cast<unsigned>(rc));
    return false;
}

void BtTransport::run_trigger_test() {
    uint8_t s[47]{};
    s[0] = 0x0Cu;
    s[10] = 0x01; s[11] = 0x20; s[12] = 0xFF;
    s[21] = 0x01; s[22] = 0x20; s[23] = 0xFF;
    send_common47(s, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    std::memset(s, 0, sizeof(s));
    s[0] = 0x0Cu;
    s[10] = 0x02; s[11] = 0x20; s[12] = 0x60; s[13] = 0xFF;
    s[21] = 0x02; s[22] = 0x20; s[23] = 0x60; s[24] = 0xFF;
    send_common47(s, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    std::memset(s, 0, sizeof(s));
    s[0] = 0x0Cu;
    s[10] = 0x06; s[11] = 0x10; s[12] = 0xFF; s[13] = 0x28;
    s[21] = 0x06; s[22] = 0x10; s[23] = 0xFF; s[24] = 0x28;
    send_common47(s, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    std::memset(s, 0, sizeof(s));
    s[0] = 0x0Cu;
    s[10] = 0x05;
    s[21] = 0x05;
    send_common47(s, true);
}

std::string BtTransport::probe_bt_diagnostics() {
    std::ostringstream oss;
    std::lock_guard<std::mutex> lk(g_bt.mu);
    if (!g_bt.dev) {
        oss << "No Bluetooth DualSense currently attached.\n";
        return oss.str();
    }
    oss << "Bluetooth DualSense attached (edge=" << (g_bt.is_edge ? 1 : 0)
        << ", addr=" << (g_bt.bt_addr.empty() ? "unknown" : g_bt.bt_addr) << ")\n";

    // 1. Report L2CAP state safely (do NOT call openL2CAPChannelSync in probe-bt by default,
    //    because opening PSM 0x0013 on macOS disrupts IOBluetoothHIDDriver input reports!)
    Config cfg = ctx_ ? ctx_->snapshot_config() : Config{};
    if (g_bt.l2cap_active) {
        oss << "L2CAP PSM 0x0013: active (Tier-1)\n";
    } else if (cfg.bt_transport == BtTransportPref::L2CAP) {
        std::string l2cap_diag;
        try_open_l2cap_interrupt_locked(g_bt.bt_addr, &l2cap_diag);
        if (ctx_) ctx_->bt_l2cap_ready.store(g_bt.l2cap_active, std::memory_order_release);
        oss << l2cap_diag;
    } else {
        oss << "BT Transport: Tier-2 IOHID (safe mode; L2CAP PSM 0x0013 untouched to preserve 100% native BT input)\n";
    }

    // 2. Measure IOHIDDeviceSetReport burst & sustained throughput for 0x32 (142B) and 0x39 (547B)
    auto bench_hid = [&](uint8_t id, size_t sz, int count) {
        std::vector<uint8_t> pkt(sz, 0);
        int ok = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < count; ++i) {
            pkt[0] = id;
            pkt[1] = static_cast<uint8_t>(((g_bt.seq4++) & 0x0Fu) << 4);
            pkt[2] = 0x91; pkt[3] = 4; pkt[4] = 0x66;
            ds5_fill_crc32_bt(pkt.data(), sz);
            if (IOHIDDeviceSetReport(g_bt.dev, kIOHIDReportTypeOutput, id, pkt.data(), static_cast<CFIndex>(sz)) == kIOReturnSuccess) {
                ++ok;
            }
        }
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        char buf[160];
        std::snprintf(buf, sizeof(buf), "IOHID 0x%02x (%3zuB) x%d: %d/%d ok, avg=%.2f ms (%.1f Hz)\n",
                      id, sz, count, ok, count, ms / count, (count * 1000.0) / std::max(ms, 0.01));
        oss << buf;
    };

    bench_hid(DS5_BT_REPORT_32_ID, DS5_BT_REPORT_32_SIZE, 20);
    bench_hid(DS5_BT_REPORT_36_ID, DS5_BT_REPORT_36_SIZE, 5);
    bench_hid(DS5_BT_REPORT_39_ID, DS5_BT_REPORT_39_SIZE, 5);

    BPDS_LOG(BPDS_LOG_BT, "probe-bt completed:\n%s", oss.str().c_str());
    return oss.str();
}

// The live active-mode sweep runs several report formats back to back and was
// measured at ~50 s on real hardware; the old 35 s wait reported a timeout even
// though the probe completed. Leave generous headroom.
static constexpr std::chrono::seconds kProbeActiveTimeout{90};

std::string BtTransport::probe_active_bt_formats() {
    if (!attached_.load(std::memory_order_acquire)) {
        return "No Bluetooth DualSense currently attached.\n";
    }
    {
        std::lock_guard<std::mutex> lk(g_bt.probe_mu);
        g_bt.probe_done = false;
        g_bt.probe_report.clear();
        g_bt.probe_req.store(1, std::memory_order_release);
    }
    std::unique_lock<std::mutex> lk(g_bt.probe_mu);
    bool ok = g_bt.probe_cv.wait_for(lk, kProbeActiveTimeout, []() { return g_bt.probe_done; });
    if (!ok) {
        g_bt.probe_req.store(0, std::memory_order_release);
        return "Timed out waiting for live active-mode BT format benchmark.\n";
    }
    return g_bt.probe_report;
}

std::string BtTransport::probe_opus_codecs() {
    if (!attached_.load(std::memory_order_acquire)) {
        return "No Bluetooth DualSense currently attached.\n";
    }
    {
        std::lock_guard<std::mutex> lk(g_bt.probe_mu);
        g_bt.probe_done = false;
        g_bt.probe_report.clear();
        g_bt.probe_req.store(2, std::memory_order_release);
    }
    std::unique_lock<std::mutex> lk(g_bt.probe_mu);
    bool ok = g_bt.probe_cv.wait_for(lk, std::chrono::seconds(30), []() { return g_bt.probe_done; });
    if (!ok) {
        g_bt.probe_req.store(0, std::memory_order_release);
        return "Timed out waiting for Opus codec probe.\n";
    }
    return g_bt.probe_report;
}

} // namespace bpds
