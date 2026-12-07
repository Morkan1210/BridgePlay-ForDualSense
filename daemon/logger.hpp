#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "protocol/bpds_ipc.h"

namespace bpds {

// ---------------------------------------------------------------------------
// Async Non-Blocking Daily Logger (Default OFF -> zero overhead in normal play)
// Consolidates daemon + Win64 game telemetry + JSONL metrics into:
//   ~/Library/Logs/BridgePlay-ForDualSense/YYYY-MM-DD/
// ---------------------------------------------------------------------------
class Logger {
public:
    static Logger& instance();

    void start();
    void stop();

    void set_enabled(bool enabled, uint32_t category_mask);
    bool is_enabled() const { return enabled_.load(std::memory_order_relaxed); }
    uint32_t category_mask() const { return mask_.load(std::memory_order_relaxed); }

    bool should_log(uint32_t category) const {
        return enabled_.load(std::memory_order_relaxed) &&
               ((mask_.load(std::memory_order_relaxed) & category) != 0u);
    }

    // Always printed to stderr (critical startup / fatal errors only)
    void critical(const char* fmt, ...) __attribute__((format(printf, 2, 3)));

    // Detailed category-gated logging (zero cost when disabled)
    void log(uint32_t category, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

    // Consolidated Win64 remote log event -> YYYY-MM-DD/win64-<exe>-pid<pid>.log
    void log_win64(uint32_t pid, uint32_t category, const char* exe_name, const char* message);

    // Periodic / session metrics JSON line -> YYYY-MM-DD/metrics-YYYY-MM-DD.jsonl
    void log_metrics_json(const std::string& json_line);

    static std::string base_log_dir();
    static std::string today_log_dir();
    static std::string date_string_now();
    static const char* category_name(uint32_t cat);

private:
    Logger() = default;
    std::atomic<bool> enabled_{false};
    std::atomic<uint32_t> mask_{BPDS_LOG_ALL};
};

#define BPDS_LOG(cat, fmt, ...) \
    do { \
        if (::bpds::Logger::instance().should_log(cat)) { \
            ::bpds::Logger::instance().log((cat), (fmt), ##__VA_ARGS__); \
        } \
    } while (0)

} // namespace bpds
