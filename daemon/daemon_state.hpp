#pragma once

#include <IOKit/hid/IOHIDDevice.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "daemon/config.hpp"
#include "protocol/bpds_ipc.h"
#include "protocol/ds5_hid_protocol.h"

namespace bpds {

inline uint64_t steady_now_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// Canonical deterministic GUID: {D5B70001-504E-5900-4453-35415544494F}
inline constexpr uint8_t kCanonicalContainerGuid[16] = {
    0x01, 0x00, 0xB7, 0xD5, 0x4E, 0x50, 0x00, 0x59,
    0x44, 0x53, 0x35, 0x41, 0x55, 0x44, 0x49, 0x4F
};

struct DaemonMetrics {
    std::atomic<uint64_t> usb_02_sent{0};
    std::atomic<uint64_t> bt_31_sent{0};
    std::atomic<uint64_t> bt_32_sent{0};
    std::atomic<uint64_t> bt_33_sent{0};
    std::atomic<uint64_t> bt_36_sent{0};
    std::atomic<uint64_t> bt_39_sent{0};
    std::atomic<uint64_t> hid_dedup{0};
    std::atomic<uint64_t> audio_rx_frames{0};
    std::atomic<uint64_t> spk_nz_blocks{0};
    std::atomic<uint64_t> hap_nz_blocks{0};
    std::atomic<uint64_t> spk_drops{0};
    std::atomic<uint64_t> spk_underruns{0};
    std::atomic<uint64_t> bt_write_us_sum{0};
    std::atomic<uint64_t> bt_write_us_max{0};
    std::atomic<uint64_t> bt_write_count{0};
    std::atomic<uint64_t> usb_audio_callbacks{0};
};

// Shared runtime state accessed by all daemon subsystems
struct DaemonContext {
    std::mutex cfg_mutex;
    Config cfg{};

    std::atomic<bool> running{true};

    // Active controller state
    std::atomic<uint8_t> active_transport{BPDS_TRANSPORT_NONE};
    std::atomic<bool>    is_edge{false};
    std::atomic<bool>    usb_audio_ready{false};
    std::atomic<bool>    bt_l2cap_ready{false};
    std::atomic<bool>    headset_plugged{false};
    std::atomic<bool>    mic_plugged{false};
    std::atomic<uint8_t> battery_percent{0};
    std::atomic<bool>    battery_charging{false};
    std::atomic<uint8_t> default_audio_epoch{0};

    // Game-reported audio control state
    std::atomic<uint8_t> game_audio_path{DS5_AUDIO_PATH_SPEAKER};
    std::atomic<uint8_t> game_spk_vol{0x64};
    std::atomic<uint8_t> game_hp_vol{0x7F};
    std::atomic<uint8_t> game_hap_vol{0x7F};

    // Last active game process info (from BPDS_MSG_HELLO)
    std::mutex game_mutex;
    uint32_t last_game_pid = 0;
    std::string last_game_exe;
    uint64_t last_game_hello_ms = 0;

    DaemonMetrics metrics;

    Config snapshot_config() {
        std::lock_guard<std::mutex> lk(cfg_mutex);
        return cfg;
    }
};

// Subsystem entry points
class AudioEngine {
public:
    static AudioEngine& instance();

    void init(DaemonContext* ctx);
    void shutdown();

    void push_4ch_pcm(const int16_t* pcm4ch, uint16_t frame_count, uint8_t ch_flags);

    // Pull interleaved float frames (count frames = count*2 floats) for USB CoreAudio or BT workers
    size_t pull_speaker(float* out_lr, size_t max_frames, bool* out_primed = nullptr);
    size_t pull_speaker_lowlatency(float* out_lr, size_t max_frames); // 0-prebuffer for USB daemon fallback
    size_t pull_haptics(float* out_lr, size_t max_frames);
    size_t speaker_avail_frames();
    size_t haptics_avail_frames();
    uint64_t last_audio_rx_ms() const { return last_audio_rx_ms_.load(std::memory_order_relaxed); }
    uint64_t last_spk_rx_ms() const { return last_spk_rx_ms_.load(std::memory_order_relaxed); }
    uint64_t last_hap_rx_ms() const { return last_hap_rx_ms_.load(std::memory_order_relaxed); }

    // Mac speaker routing (used in BT Tier-2 when bt_speaker_mode == auto/mac_audio; supports dedicated output device e.g. AirPods)
    void set_mac_speaker_fallback_enabled(bool enable);
    void refresh_mac_speaker_output_device();
    std::string active_speaker_output_summary();
    std::string list_output_devices_text();

    // Built-in CLI diagnostic generators
    void inject_test_tone(float freq_hz, float duration_sec, float amplitude, bool to_haptics);

    // DSP helpers (also unit-tested directly)
    static void downsample_haptics_512_to_32(const float* in_512_lr, float gain, int8_t* out_32_lr, bool& nonsilent);
    static void resample_speaker_512_to_480(const float* in_512_lr, float& prev_l, float& prev_r, float gain, float* out_480_lr, bool& nonsilent);

private:
    AudioEngine() = default;
    DaemonContext* ctx_ = nullptr;
    std::atomic<uint64_t> last_audio_rx_ms_{0};
    std::atomic<uint64_t> last_spk_rx_ms_{0};
    std::atomic<uint64_t> last_hap_rx_ms_{0};
};

class UsbAudioEngine {
public:
    static UsbAudioEngine& instance();
    void init(DaemonContext* ctx);
    void start_if_available();
    void configure_only_if_available(); // Zero-hop direct mode: sets 4ch Quadraphonic + 128f buf without grabbing IOProc
    void stop();
    bool is_running() const { return running_.load(std::memory_order_acquire); }
    std::string device_uid() const;

private:
    UsbAudioEngine() = default;
    DaemonContext* ctx_ = nullptr;
    std::atomic<bool> running_{false};
};

class UsbHidTransport {
public:
    static UsbHidTransport& instance();
    void init(DaemonContext* ctx);
    void attach(IOHIDDeviceRef dev, bool is_edge);
    void detach(IOHIDDeviceRef dev);
    bool is_attached() const { return attached_.load(std::memory_order_acquire); }
    bool send_common47(const uint8_t sony47[47], bool force_send);
    void send_audio_init();
    void run_trigger_test();

private:
    UsbHidTransport() = default;
    DaemonContext* ctx_ = nullptr;
    std::atomic<bool> attached_{false};
};

class BtTransport {
public:
    static BtTransport& instance();
    void init(DaemonContext* ctx);
    void start_worker();
    void stop_worker();
    void attach(IOHIDDeviceRef dev, bool is_edge, const std::string& bt_addr);
    void detach(IOHIDDeviceRef dev);
    bool is_attached() const { return attached_.load(std::memory_order_acquire); }
    bool send_common47(const uint8_t sony47[47], bool force_send);
    void send_audio_init();
    void run_trigger_test();
    std::string probe_bt_diagnostics();
    std::string probe_active_bt_formats();
    std::string probe_opus_codecs();

private:
    BtTransport() = default;
    DaemonContext* ctx_ = nullptr;
    std::atomic<bool> attached_{false};
};

class DeviceManager {
public:
    static DeviceManager& instance();
    void init(DaemonContext* ctx);
    void start();
    void stop();
    void route_hid_output(const uint8_t* raw_report, size_t len, uint8_t source_api);
    void apply_audio_ctrl(uint8_t path, uint8_t spk_vol, uint8_t hp_vol, uint8_t hap_vol);
    void refresh_active_transport();
    void run_trigger_test();
    // Push lightbar / player LED / mic LED state to the active controller.
    // `which` is a mask of DS5_LED_* groups. Returns false if no controller is attached.
    bool set_leds(uint8_t which, const uint8_t rgb[3], uint8_t player_mask, uint8_t mic_led);

private:
    DeviceManager() = default;
    DaemonContext* ctx_ = nullptr;
};

class IpcServer {
public:
    static IpcServer& instance();
    void init(DaemonContext* ctx);
    void start();
    void stop();

private:
    IpcServer() = default;
    DaemonContext* ctx_ = nullptr;
};

} // namespace bpds
