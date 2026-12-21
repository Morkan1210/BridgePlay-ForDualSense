#import <Foundation/Foundation.h>

#include "daemon/daemon_state.hpp"
#include "daemon/logger.hpp"

#include <arpa/inet.h>
#include <launch.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <thread>

namespace bpds {

namespace {

struct IpcImpl {
    int udp_fd = -1;
    int ctrl_fd = -1;
    bool udp_from_launchd = false;
    bool ctrl_from_launchd = false;
    std::thread udp_thr;
    std::thread ctrl_thr;
    std::thread metrics_thr;
    std::thread rumble_thr;
    std::atomic<bool> stop{false};
};

IpcImpl g_ipc;

const char* transport_name(uint8_t t) {
    switch (t) {
        case BPDS_TRANSPORT_USB:      return "USB";
        case BPDS_TRANSPORT_BT_L2CAP: return "BT_L2CAP";
        case BPDS_TRANSPORT_BT_HID:   return "BT_HID";
        default:                      return "NONE";
    }
}

std::string build_status_text(DaemonContext* ctx) {
    Config cfg = ctx->snapshot_config();
    uint8_t tr = ctx->active_transport.load(std::memory_order_acquire);
    uint64_t wc = ctx->metrics.bt_write_count.load(std::memory_order_relaxed);
    double avg_ms = wc ? (static_cast<double>(ctx->metrics.bt_write_us_sum.load(std::memory_order_relaxed)) / wc / 1000.0) : 0.0;
    double max_ms = static_cast<double>(ctx->metrics.bt_write_us_max.load(std::memory_order_relaxed)) / 1000.0;

    std::string game_str = "none";
    {
        std::lock_guard<std::mutex> lk(ctx->game_mutex);
        if (!ctx->last_game_exe.empty() && (steady_now_ms() - ctx->last_game_hello_ms) < 5000) {
            game_str = ctx->last_game_exe + " (PID " + std::to_string(ctx->last_game_pid) + ")";
        }
    }

    std::ostringstream oss;
    oss << "BridgePlay-ForDualSense Daemon (PID " << getpid() << ")\n"
        << "  Controller:      " << (tr == BPDS_TRANSPORT_NONE ? "Disconnected" : (ctx->is_edge.load() ? "DualSense Edge" : "DualSense")) << "\n"
        << "  Transport:       " << transport_name(tr)
        << (tr == BPDS_TRANSPORT_USB
                ? (cfg.usb_audio_mode == UsbAudioMode::Direct
                       ? (ctx->usb_audio_ready.load() ? " (Direct 0-hop Wine 4ch Quadraphonic)" : " (Direct 0-hop, waiting CoreAudio)")
                       : (ctx->usb_audio_ready.load() ? " (Daemon 0-prebuffer 4ch Quadraphonic)" : " (Daemon mode, waiting CoreAudio)"))
                : "") << "\n"
        << "  Battery:         " << static_cast<int>(ctx->battery_percent.load()) << "%"
        << (ctx->battery_charging.load() ? " (charging)" : "") << "\n"
        << "  3.5mm Jack:      headset=" << (ctx->headset_plugged.load() ? "YES" : "no")
        << ", mic=" << (ctx->mic_plugged.load() ? "YES" : "no") << "\n"
        << "  Active Game:     " << game_str << "\n"
        << "  Audio Config:    vol=" << static_cast<int>(cfg.speaker_volume)
        << " preamp=" << static_cast<int>(cfg.speaker_preamp)
        << " hapGain=" << cfg.haptics_gain
        << " trigRed=" << static_cast<int>(cfg.trigger_reduction)
        << " usbMode=" << ConfigManager::usb_audio_mode_str(cfg.usb_audio_mode)
        << " btSpk=" << ConfigManager::bt_speaker_mode_str(cfg.bt_speaker_mode)
        << " vHid=" << ConfigManager::virtual_hid_mode_str(cfg.virtual_usb_hid) << "\n"
        << "  BT Spk Output:   " << AudioEngine::instance().active_speaker_output_summary()
        << " (pref=\"" << cfg.speaker_output_device << "\")\n"
        << "  Detailed Logs:   " << (cfg.debug_logging ? "ON" : "OFF")
        << " (categories=" << ConfigManager::format_categories(cfg.debug_categories) << ")\n"
        << "  Log Directory:   " << Logger::today_log_dir() << "\n"
        << "  Packet Stats:    usb02=" << ctx->metrics.usb_02_sent.load()
        << " bt31=" << ctx->metrics.bt_31_sent.load()
        << " bt32=" << ctx->metrics.bt_32_sent.load()
        << " bt33=" << ctx->metrics.bt_33_sent.load()
        << " bt36=" << ctx->metrics.bt_36_sent.load()
        << " bt39=" << ctx->metrics.bt_39_sent.load()
        << " dedup=" << ctx->metrics.hid_dedup.load() << "\n"
        << "  Audio Stats:     rxFrames=" << ctx->metrics.audio_rx_frames.load()
        << " spkNZ=" << ctx->metrics.spk_nz_blocks.load()
        << " hapNZ=" << ctx->metrics.hap_nz_blocks.load()
        << " spkDrops=" << ctx->metrics.spk_drops.load()
        << " spkUnder=" << ctx->metrics.spk_underruns.load()
        << " usbCB=" << ctx->metrics.usb_audio_callbacks.load()
        << " shmIn=" << ctx->metrics.shm_inputs.load() << "\n"
        << "  BT Write Lat:    avg=" << avg_ms << " ms, max=" << max_ms << " ms (n=" << wc << ")\n";
    return oss.str();
}

// In USB "direct" mode the daemon's CoreAudio path is bypassed (Wine games write
// straight to the controller), so the injected test tone never reaches the device.
std::string direct_usb_test_warning(DaemonContext* ctx) {
    if (ctx->active_transport.load() == BPDS_TRANSPORT_USB &&
        ctx->snapshot_config().usb_audio_mode == UsbAudioMode::Direct) {
        return "Warning: usb_audio_mode is 'direct', so this test will not reach the controller.\n"
               "  Run: bpds config usb_audio_mode daemon   (restore with: bpds config usb_audio_mode direct)\n";
    }
    return "";
}

std::string handle_ctrl_command(DaemonContext* ctx, const std::string& raw_cmd) {
    std::istringstream iss(raw_cmd);
    std::string cmd;
    iss >> cmd;

    if (cmd == "status") {
        return build_status_text(ctx);
    }
    if (cmd == "audio-devices") {
        return AudioEngine::instance().list_output_devices_text();
    }
    if (cmd == "reload") {
        Config next = ConfigManager::load_or_create();
        {
            std::lock_guard<std::mutex> lk(ctx->cfg_mutex);
            ctx->cfg = next;
        }
        Logger::instance().set_enabled(next.debug_logging, next.debug_categories);
        AudioEngine::instance().refresh_mac_speaker_output_device();
        DeviceManager::instance().refresh_active_transport();
        if (UsbHidTransport::instance().is_attached()) UsbHidTransport::instance().send_audio_init();
        if (BtTransport::instance().is_attached()) BtTransport::instance().send_audio_init();
        return "Config reloaded from " + ConfigManager::config_path() + "\n";
    }
    if (cmd == "log") {
        std::string sub;
        iss >> sub;
        if (sub == "on") {
            std::string cats = "all";
            iss >> cats;
            uint32_t mask = ConfigManager::parse_categories(cats);
            Config next;
            {
                std::lock_guard<std::mutex> lk(ctx->cfg_mutex);
                ctx->cfg.debug_logging = true;
                ctx->cfg.debug_categories = mask;
                next = ctx->cfg;
            }
            ConfigManager::save(next);
            Logger::instance().set_enabled(true, mask);
            return "Detailed logging ON (categories=" + ConfigManager::format_categories(mask) +
                   ")\nToday's logs: " + Logger::today_log_dir() + "\n";
        }
        if (sub == "off") {
            Config next;
            {
                std::lock_guard<std::mutex> lk(ctx->cfg_mutex);
                ctx->cfg.debug_logging = false;
                next = ctx->cfg;
            }
            ConfigManager::save(next);
            Logger::instance().set_enabled(false, next.debug_categories);
            return "Detailed logging OFF (flushed cleanly).\n";
        }
        Config cfg = ctx->snapshot_config();
        return std::string("Detailed logging: ") + (cfg.debug_logging ? "ON" : "OFF") +
               " (categories=" + ConfigManager::format_categories(cfg.debug_categories) +
               ")\nLog path: " + Logger::today_log_dir() + "\n";
    }
    if (cmd == "config") {
        std::string key, val;
        if (!(iss >> key) || !std::getline(iss >> std::ws, val) || val.empty()) {
            Config cfg = ctx->snapshot_config();
            std::ostringstream oss;
            oss << "Config file: " << ConfigManager::config_path() << "\n"
                << "  speaker_volume        = " << static_cast<int>(cfg.speaker_volume) << "\n"
                << "  speaker_preamp        = " << static_cast<int>(cfg.speaker_preamp) << "\n"
                << "  haptics_gain          = " << cfg.haptics_gain << "\n"
                << "  trigger_reduction     = " << static_cast<int>(cfg.trigger_reduction) << "\n"
                << "  usb_audio_mode        = " << ConfigManager::usb_audio_mode_str(cfg.usb_audio_mode) << "\n"
                << "  bt_transport          = " << ConfigManager::bt_transport_str(cfg.bt_transport) << "\n"
                << "  bt_speaker_mode       = " << ConfigManager::bt_speaker_mode_str(cfg.bt_speaker_mode) << "\n"
                << "  virtual_usb_hid       = " << ConfigManager::virtual_hid_mode_str(cfg.virtual_usb_hid) << "\n"
                << "  speaker_output_device = " << cfg.speaker_output_device << "\n"
                << "  bt_mic_mute           = " << (cfg.bt_mic_mute ? "true" : "false") << "\n"
                << "  debug_logging         = " << (cfg.debug_logging ? "true" : "false") << "\n"
                << "  debug_categories      = " << ConfigManager::format_categories(cfg.debug_categories) << "\n";
            return oss.str();
        }
        while (!val.empty() && (val.back() == '\n' || val.back() == '\r' || val.back() == ' ' || val.back() == '\t')) {
            val.pop_back();
        }
        Config next;
        {
            std::lock_guard<std::mutex> lk(ctx->cfg_mutex);
            if (key == "speaker_volume") ctx->cfg.speaker_volume = static_cast<uint8_t>(std::clamp(std::stoi(val), 0, 100));
            else if (key == "speaker_preamp") ctx->cfg.speaker_preamp = static_cast<uint8_t>(std::clamp(std::stoi(val), 0, 7));
            else if (key == "haptics_gain") ctx->cfg.haptics_gain = std::clamp(std::stof(val), 0.0f, 2.0f);
            else if (key == "trigger_reduction") ctx->cfg.trigger_reduction = static_cast<uint8_t>(std::clamp(std::stoi(val), 0, 7));
            else if (key == "usb_audio_mode") {
                ctx->cfg.usb_audio_mode = (val == "daemon") ? UsbAudioMode::Daemon : UsbAudioMode::Direct;
            } else if (key == "bt_transport") {
                if (val == "l2cap") ctx->cfg.bt_transport = BtTransportPref::L2CAP;
                else if (val == "hid") ctx->cfg.bt_transport = BtTransportPref::HID;
                else ctx->cfg.bt_transport = BtTransportPref::Auto;
            } else if (key == "bt_speaker_mode") {
                if (val == "mac_audio") ctx->cfg.bt_speaker_mode = BtSpeakerMode::MacAudio;
                else if (val == "bt_experimental") ctx->cfg.bt_speaker_mode = BtSpeakerMode::BtExperimental;
                else if (val == "off") ctx->cfg.bt_speaker_mode = BtSpeakerMode::Off;
                else ctx->cfg.bt_speaker_mode = BtSpeakerMode::Auto;
            } else if (key == "virtual_usb_hid") {
                if (val == "off" || val == "0" || val == "false") ctx->cfg.virtual_usb_hid = BPDS_VHID_OFF;
                else if (val == "on" || val == "1" || val == "true") ctx->cfg.virtual_usb_hid = BPDS_VHID_ON;
                else ctx->cfg.virtual_usb_hid = BPDS_VHID_AUTO;
            } else if (key == "speaker_output_device") {
                ctx->cfg.speaker_output_device = val.empty() ? "default" : val;
            } else if (key == "bt_mic_mute") {
                ctx->cfg.bt_mic_mute = (val == "true" || val == "1" || val == "on");
            } else if (key == "debug_logging") {
                ctx->cfg.debug_logging = (val == "true" || val == "1" || val == "on");
            } else if (key == "debug_categories") {
                ctx->cfg.debug_categories = ConfigManager::parse_categories(val);
            } else {
                return "Unknown config key: " + key + "\n";
            }
            next = ctx->cfg;
        }
        ConfigManager::save(next);
        Logger::instance().set_enabled(next.debug_logging, next.debug_categories);
        AudioEngine::instance().refresh_mac_speaker_output_device();
        DeviceManager::instance().refresh_active_transport();
        if (UsbHidTransport::instance().is_attached()) UsbHidTransport::instance().send_audio_init();
        if (BtTransport::instance().is_attached()) BtTransport::instance().send_audio_init();
        return "Updated " + key + " = " + val + " (applied live).\n";
    }
    if (cmd == "probe-bt") {
        return BtTransport::instance().probe_bt_diagnostics();
    }
    if (cmd == "probe-active") {
        return BtTransport::instance().probe_active_bt_formats();
    }
    if (cmd == "probe-opus") {
        return BtTransport::instance().probe_opus_codecs();
    }
    if (cmd == "test-speaker") {
        float freq = 440.0f, sec = 1.5f;
        iss >> freq >> sec;
        if (ctx->active_transport.load() == BPDS_TRANSPORT_NONE) {
            return "No DualSense connected.\n";
        }
        std::thread([freq, sec]() {
            AudioEngine::instance().inject_test_tone(freq, sec, 0.50f, false);
        }).detach();
        return direct_usb_test_warning(ctx) +
               "Playing speaker test tone (" + std::to_string(static_cast<int>(freq)) + " Hz, " +
               std::to_string(sec) + "s) on " + transport_name(ctx->active_transport.load()) + "...\n";
    }
    if (cmd == "test-haptics") {
        if (ctx->active_transport.load() == BPDS_TRANSPORT_NONE) {
            return "No DualSense connected.\n";
        }
        std::thread([]() {
            AudioEngine::instance().inject_test_tone(80.0f, 1.5f, 0.75f, true);
        }).detach();
        return direct_usb_test_warning(ctx) +
               "Playing left->right 3 kHz HD haptics sweep (1.5s) on " +
               std::string(transport_name(ctx->active_transport.load())) + "...\n";
    }
    if (cmd == "test-triggers") {
        if (ctx->active_transport.load() == BPDS_TRANSPORT_NONE) {
            return "No DualSense connected.\n";
        }
        std::thread([]() { DeviceManager::instance().run_trigger_test(); }).detach();
        return "Running 3-stage adaptive trigger test (Continuous -> Weapon -> Vibration -> Reset)...\n";
    }
    return "Unknown command: " + cmd + "\n";
}

void udp_loop(DaemonContext* ctx) {
    if (g_ipc.udp_fd < 0) {
        g_ipc.udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (g_ipc.udp_fd < 0) {
            Logger::instance().critical("Failed to create UDP socket");
            return;
        }
        int reuse = 1;
        setsockopt(g_ipc.udp_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        int rcvbuf = 524288;
        setsockopt(g_ipc.udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(BPDS_IPC_UDP_PORT);
        if (bind(g_ipc.udp_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            Logger::instance().critical("Failed to bind UDP 127.0.0.1:%u", BPDS_IPC_UDP_PORT);
            close(g_ipc.udp_fd);
            g_ipc.udp_fd = -1;
            return;
        }
        Logger::instance().critical("UDP IPC listening on 127.0.0.1:%u", BPDS_IPC_UDP_PORT);
    } else {
        int rcvbuf = 524288;
        setsockopt(g_ipc.udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        Logger::instance().critical("UDP IPC inherited from launchd on 127.0.0.1:%u", BPDS_IPC_UDP_PORT);
    }

    uint8_t buf[8192];
    while (!g_ipc.stop.load(std::memory_order_acquire) && ctx->running.load(std::memory_order_acquire)) {
        struct pollfd pfd{};
        pfd.fd = g_ipc.udp_fd;
        pfd.events = POLLIN;
        int prc = poll(&pfd, 1, 200);
        if (prc <= 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        ssize_t n = recvfrom(g_ipc.udp_fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&peer), &plen);
        if (n < static_cast<ssize_t>(sizeof(BpdsHeader))) continue;
        auto* hdr = reinterpret_cast<const BpdsHeader*>(buf);
        if (hdr->magic != BPDS_IPC_MAGIC) continue;

        if (hdr->type != BPDS_MSG_GOODBYE) {
            ctx->last_ipc_activity_ms.store(steady_now_ms(), std::memory_order_release);
            ctx->last_goodbye_ms.store(0, std::memory_order_release);
        }

        switch (hdr->type) {
            case BPDS_MSG_HELLO: {
                if (n >= static_cast<ssize_t>(sizeof(BpdsMsgHello))) {
                    auto* hi = reinterpret_cast<const BpdsMsgHello*>(buf);
                    char exe[65]{};
                    std::memcpy(exe, hi->exe_name, 64);
                    std::lock_guard<std::mutex> lk(ctx->game_mutex);
                    bool changed = (ctx->last_game_pid != hi->pid);
                    ctx->last_game_pid = hi->pid;
                    ctx->last_game_exe = exe;
                    ctx->last_game_hello_ms = steady_now_ms();
                    if (changed) {
                        BPDS_LOG(BPDS_LOG_IPC, "Win64 game attached: %s (PID %u)", exe, hi->pid);
                    }
                }
                BpdsMsgStatus st{};
                st.hdr.magic = BPDS_IPC_MAGIC;
                st.hdr.version = BPDS_IPC_VERSION;
                st.hdr.type = BPDS_MSG_STATUS;
                st.hdr.flags = static_cast<uint8_t>(ctx->snapshot_config().virtual_usb_hid);
                st.hdr.reserved = ctx->default_audio_epoch.load(std::memory_order_acquire);
                st.hdr.payload_size = sizeof(BpdsMsgStatus) - sizeof(BpdsHeader);

                uint8_t tr = ctx->active_transport.load(std::memory_order_acquire);
                Config cfg = ctx->snapshot_config();
                st.connected = (tr != BPDS_TRANSPORT_NONE) ? 1 : 0;
                st.transport = tr;
                st.is_edge = ctx->is_edge.load(std::memory_order_relaxed) ? 1 : 0;
                st.speaker_supported = (tr == BPDS_TRANSPORT_USB ||
                                        tr == BPDS_TRANSPORT_BT_L2CAP ||
                                        (tr == BPDS_TRANSPORT_BT_HID && cfg.bt_speaker_mode != BtSpeakerMode::Off)) ? 1 : 0;
                st.headset_plugged = ctx->headset_plugged.load(std::memory_order_relaxed) ? 1 : 0;
                st.mic_plugged = ctx->mic_plugged.load(std::memory_order_relaxed) ? 1 : 0;
                st.battery_percent = ctx->battery_percent.load(std::memory_order_relaxed);
                st.battery_charging = ctx->battery_charging.load(std::memory_order_relaxed) ? 1 : 0;
                bool direct_usb = (tr == BPDS_TRANSPORT_USB && cfg.usb_audio_mode == UsbAudioMode::Direct);
                st.usb_audio_managed = (!direct_usb && ctx->usb_audio_ready.load(std::memory_order_acquire)) ? 1 : 0;
                st.usb_direct_passthrough = direct_usb ? 1 : 0;
                st.usb_hid_tuning = static_cast<uint8_t>(0x80u | ((cfg.trigger_reduction & 0x07u) << 4) | (cfg.speaker_preamp & 0x07u));
                st.log_enabled = Logger::instance().is_enabled() ? 1 : 0;
                st.log_category_mask = Logger::instance().category_mask();
                std::memcpy(st.container_guid, kCanonicalContainerGuid, 16);

                sendto(g_ipc.udp_fd, &st, sizeof(st), 0, reinterpret_cast<sockaddr*>(&peer), plen);
                break;
            }
            case BPDS_MSG_HID_OUTPUT: {
                if (n >= static_cast<ssize_t>(sizeof(BpdsMsgHidOutput))) {
                    auto* m = reinterpret_cast<const BpdsMsgHidOutput*>(buf);
                    size_t rlen = std::min<size_t>(m->report_len, sizeof(m->data));
                    DeviceManager::instance().route_hid_output(m->data, rlen, m->source_api);
                }
                break;
            }
            case BPDS_MSG_AUDIO_4CH: {
                if (n >= static_cast<ssize_t>(sizeof(BpdsMsgAudio4ch))) {
                    auto* m = reinterpret_cast<const BpdsMsgAudio4ch*>(buf);
                    size_t expected = sizeof(BpdsMsgAudio4ch) + static_cast<size_t>(m->frame_count) * 4 * sizeof(int16_t);
                    if (n >= static_cast<ssize_t>(expected) && m->frame_count > 0) {
                        const auto* pcm = reinterpret_cast<const int16_t*>(buf + sizeof(BpdsMsgAudio4ch));
                        AudioEngine::instance().push_4ch_pcm(pcm, m->frame_count, m->hdr.flags);
                    }
                }
                break;
            }
            case BPDS_MSG_AUDIO_CTRL: {
                if (n >= static_cast<ssize_t>(sizeof(BpdsMsgAudioCtrl))) {
                    auto* m = reinterpret_cast<const BpdsMsgAudioCtrl*>(buf);
                    DeviceManager::instance().apply_audio_ctrl(m->audio_out_path, m->speaker_vol, m->headphone_vol, m->haptics_vol);
                }
                break;
            }
            case BPDS_MSG_LOG_EVENT: {
                if (n >= static_cast<ssize_t>(sizeof(BpdsMsgLogEvent))) {
                    auto* m = reinterpret_cast<const BpdsMsgLogEvent*>(buf);
                    char exe[33]{};
                    char msg[257]{};
                    std::memcpy(exe, m->exe_name, 32);
                    std::memcpy(msg, m->message, 256);
                    Logger::instance().log_win64(m->pid, m->category, exe, msg);
                }
                break;
            }
            case BPDS_MSG_GOODBYE: {
                ctx->last_goodbye_ms.store(steady_now_ms(), std::memory_order_release);
                BPDS_LOG(BPDS_LOG_IPC, "Win64 game sent GOODBYE");
                break;
            }
            default:
                break;
        }
    }
}

void ctrl_socket_loop(DaemonContext* ctx) {
    if (g_ipc.ctrl_fd < 0) {
        unlink(BPDS_CTRL_SOCK_PATH);
        g_ipc.ctrl_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (g_ipc.ctrl_fd < 0) return;

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, BPDS_CTRL_SOCK_PATH, sizeof(addr.sun_path) - 1);
        if (bind(g_ipc.ctrl_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            close(g_ipc.ctrl_fd);
            g_ipc.ctrl_fd = -1;
            return;
        }
        listen(g_ipc.ctrl_fd, 8);
    } else {
        Logger::instance().critical("Control Unix socket inherited from launchd (%s)", BPDS_CTRL_SOCK_PATH);
    }

    while (!g_ipc.stop.load(std::memory_order_acquire) && ctx->running.load(std::memory_order_acquire)) {
        struct pollfd pfd{};
        pfd.fd = g_ipc.ctrl_fd;
        pfd.events = POLLIN;
        int prc = poll(&pfd, 1, 200);
        if (prc <= 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        int cfd = accept(g_ipc.ctrl_fd, nullptr, nullptr);
        if (cfd < 0) continue;
        ctx->last_ipc_activity_ms.store(steady_now_ms(), std::memory_order_release);
        ctx->last_goodbye_ms.store(0, std::memory_order_release);
        char req[1024]{};
        ssize_t r = read(cfd, req, sizeof(req) - 1);
        if (r > 0) {
            std::string resp = handle_ctrl_command(ctx, std::string(req, static_cast<size_t>(r)));
            ssize_t ignored = write(cfd, resp.data(), resp.size());
            (void)ignored;
        }
        close(cfd);
    }
    if (!g_ipc.ctrl_from_launchd) {
        unlink(BPDS_CTRL_SOCK_PATH);
    }
}

void metrics_loop(DaemonContext* ctx) {
    while (!g_ipc.stop.load(std::memory_order_acquire) && ctx->running.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        if (!Logger::instance().is_enabled()) continue;

        uint64_t wc = ctx->metrics.bt_write_count.load(std::memory_order_relaxed);
        double avg_ms = wc ? (static_cast<double>(ctx->metrics.bt_write_us_sum.load(std::memory_order_relaxed)) / wc / 1000.0) : 0.0;
        double max_ms = static_cast<double>(ctx->metrics.bt_write_us_max.load(std::memory_order_relaxed)) / 1000.0;

        char jbuf[512];
        std::snprintf(
            jbuf, sizeof(jbuf),
            "{\"ts_ms\":%llu,\"transport\":\"%s\",\"edge\":%d,\"bat\":%u,\"jack\":%d,"
            "\"usb02\":%llu,\"bt31\":%llu,\"bt32\":%llu,\"bt36\":%llu,\"bt39\":%llu,"
            "\"rxFrames\":%llu,\"spkNZ\":%llu,\"hapNZ\":%llu,\"spkDrops\":%llu,\"spkUnder\":%llu,"
            "\"btAvgMs\":%.2f,\"btMaxMs\":%.2f,\"usbAudioCB\":%llu}",
            (unsigned long long)steady_now_ms(),
            transport_name(ctx->active_transport.load(std::memory_order_relaxed)),
            ctx->is_edge.load(std::memory_order_relaxed) ? 1 : 0,
            static_cast<unsigned>(ctx->battery_percent.load(std::memory_order_relaxed)),
            ctx->headset_plugged.load(std::memory_order_relaxed) ? 1 : 0,
            (unsigned long long)ctx->metrics.usb_02_sent.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.bt_31_sent.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.bt_32_sent.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.bt_36_sent.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.bt_39_sent.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.audio_rx_frames.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.spk_nz_blocks.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.hap_nz_blocks.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.spk_drops.load(std::memory_order_relaxed),
            (unsigned long long)ctx->metrics.spk_underruns.load(std::memory_order_relaxed),
            avg_ms, max_ms,
            (unsigned long long)ctx->metrics.usb_audio_callbacks.load(std::memory_order_relaxed));
        Logger::instance().log_metrics_json(jbuf);
    }
}

void rumble_bridge_loop(DaemonContext* ctx) {
    // Lightweight bridge for Wine/REFramework scripts writing "L R MS\n" (or "L R MS SEQ\n") to /tmp/bpds-rumble
    constexpr const char* kRumblePath = "/tmp/bpds-rumble";
    uint64_t last_seq = 0;
    uint8_t active_l = 0;
    uint8_t active_r = 0;
    uint64_t stop_at_ms = 0;
    struct timespec last_mtime{};

    auto send_lr = [&](uint8_t l, uint8_t r) {
        uint8_t usb[48]{};
        usb[0]  = DS5_USB_REPORT_ID;
        usb[1]  = 0x03u; // compatible rumble + motor select
        usb[3]  = r;     // right (high-freq)
        usb[4]  = l;     // left (low-freq)
        usb[39] = 0x04u; // modern BT rumble
        DeviceManager::instance().route_hid_output(usb, sizeof(usb), 3);
    };

    while (!g_ipc.stop.load(std::memory_order_acquire) && ctx->running.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        uint64_t now = steady_now_ms();
        struct stat st{};
        if (stat(kRumblePath, &st) == 0) {
            if (st.st_mtimespec.tv_sec != last_mtime.tv_sec || st.st_mtimespec.tv_nsec != last_mtime.tv_nsec) {
                last_mtime = st.st_mtimespec;
                FILE* fp = std::fopen(kRumblePath, "r");
                if (fp) {
                    unsigned l = 0, r = 0, ms = 0;
                    unsigned long long seq = 0;
                    int n = std::fscanf(fp, "%u %u %u %llu", &l, &r, &ms, &seq);
                    std::fclose(fp);
                    if (n >= 3 && (n < 4 || seq != last_seq)) {
                        ctx->last_ipc_activity_ms.store(now, std::memory_order_release);
                        ctx->last_goodbye_ms.store(0, std::memory_order_release);
                        if (n >= 4) last_seq = seq;
                        if (l > 255) l = 255;
                        if (r > 255) r = 255;
                        if (ms > 3000) ms = 3000;
                        active_l = static_cast<uint8_t>(l);
                        active_r = static_cast<uint8_t>(r);
                        stop_at_ms = (active_l || active_r) ? (now + std::max<uint64_t>(40, ms)) : 0;
                        send_lr(active_l, active_r);
                    }
                }
            }
        }
        if (stop_at_ms != 0 && now >= stop_at_ms) {
            stop_at_ms = 0;
            active_l = 0;
            active_r = 0;
            send_lr(0, 0);
        }
    }
}

} // namespace

IpcServer& IpcServer::instance() {
    static IpcServer inst;
    return inst;
}

void IpcServer::init(DaemonContext* ctx) {
    ctx_ = ctx;
}

void IpcServer::start() {
    g_ipc.stop.store(false, std::memory_order_release);
    g_ipc.udp_fd = -1;
    g_ipc.ctrl_fd = -1;
    g_ipc.udp_from_launchd = false;
    g_ipc.ctrl_from_launchd = false;

    int* fds = nullptr;
    size_t cnt = 0;
    if (launch_activate_socket("BpdsUdp", &fds, &cnt) == 0 && cnt > 0 && fds) {
        g_ipc.udp_fd = fds[0];
        for (size_t i = 1; i < cnt; ++i) close(fds[i]);
        free(fds);
        g_ipc.udp_from_launchd = true;
    }
    fds = nullptr;
    cnt = 0;
    if (launch_activate_socket("BpdsCtrl", &fds, &cnt) == 0 && cnt > 0 && fds) {
        g_ipc.ctrl_fd = fds[0];
        for (size_t i = 1; i < cnt; ++i) close(fds[i]);
        free(fds);
        g_ipc.ctrl_from_launchd = true;
    }

    ctx_->launchd_socket_activated.store(
        g_ipc.udp_from_launchd || g_ipc.ctrl_from_launchd,
        std::memory_order_release);
    ctx_->last_ipc_activity_ms.store(steady_now_ms(), std::memory_order_release);

    g_ipc.udp_thr = std::thread(udp_loop, ctx_);
    g_ipc.ctrl_thr = std::thread(ctrl_socket_loop, ctx_);
    g_ipc.metrics_thr = std::thread(metrics_loop, ctx_);
    g_ipc.rumble_thr = std::thread(rumble_bridge_loop, ctx_);
}

void IpcServer::stop() {
    g_ipc.stop.store(true, std::memory_order_release);
    if (g_ipc.udp_thr.joinable()) g_ipc.udp_thr.join();
    if (g_ipc.ctrl_thr.joinable()) g_ipc.ctrl_thr.join();
    if (g_ipc.metrics_thr.joinable()) g_ipc.metrics_thr.join();
    if (g_ipc.rumble_thr.joinable()) g_ipc.rumble_thr.join();
    // Never call shutdown() on launchd-inherited sockets (closing our fd preserves launchd's listener).
    if (g_ipc.udp_fd >= 0) { close(g_ipc.udp_fd); g_ipc.udp_fd = -1; }
    if (g_ipc.ctrl_fd >= 0) { close(g_ipc.ctrl_fd); g_ipc.ctrl_fd = -1; }
}

} // namespace bpds
