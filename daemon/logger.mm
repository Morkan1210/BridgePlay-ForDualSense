#import <Foundation/Foundation.h>

#include "daemon/logger.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <pthread/qos.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace bpds {

namespace {

enum class LogTarget : uint8_t {
    Daemon = 0,
    Win64  = 1,
    Metrics = 2,
    CloseAll = 3,
};

struct LogEntry {
    LogTarget   target;
    uint32_t    category;
    uint32_t    pid;
    std::string date_str;
    std::string time_str;
    std::string exe_name;
    std::string text;
};

struct LoggerImpl {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<LogEntry> queue;
    bool running = false;
    std::thread writer;
    static constexpr size_t kMaxQueue = 8192;
};

LoggerImpl g_impl;

void now_date_time(std::string& date_out, std::string& time_out) {
    using namespace std::chrono;
    auto tp = system_clock::now();
    auto ms = duration_cast<milliseconds>(tp.time_since_epoch()).count() % 1000;
    std::time_t tt = system_clock::to_time_t(tp);
    std::tm lt{};
    localtime_r(&tt, &lt);

    char dbuf[16];
    std::snprintf(dbuf, sizeof(dbuf), "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    date_out = dbuf;

    char tbuf[24];
    std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d.%03d", lt.tm_hour, lt.tm_min, lt.tm_sec, static_cast<int>(ms));
    time_out = tbuf;
}

std::string sanitize_filename(const char* raw) {
    if (!raw || !*raw) return "unknown";
    std::string s;
    for (const char* p = raw; *p && s.size() < 32; ++p) {
        unsigned char c = static_cast<unsigned char>(*p);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            s.push_back(static_cast<char>(c));
        } else {
            s.push_back('_');
        }
    }
    return s.empty() ? "unknown" : s;
}

void ensure_dir_exists(const std::string& dir) {
    @autoreleasepool {
        [[NSFileManager defaultManager]
            createDirectoryAtPath:[NSString stringWithUTF8String:dir.c_str()]
      withIntermediateDirectories:YES
                       attributes:nil
                            error:nil];
    }
}

void writer_loop() {
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    std::string open_date;
    std::unordered_map<std::string, FILE*> files;

    auto close_all = [&]() {
        for (auto& kv : files) {
            if (kv.second) std::fclose(kv.second);
        }
        files.clear();
    };

    auto get_file = [&](const std::string& date_str, const std::string& filename) -> FILE* {
        std::string dir = Logger::base_log_dir() + "/" + date_str;
        if (date_str != open_date || ::access(dir.c_str(), W_OK) != 0) {
            close_all();
            open_date = date_str;
            ensure_dir_exists(dir);
        }
        auto it = files.find(filename);
        if (it != files.end() && it->second) {
            return it->second;
        }
        std::string full = dir + "/" + filename;
        FILE* fp = std::fopen(full.c_str(), "a");
        if (!fp) {
            ensure_dir_exists(dir);
            fp = std::fopen(full.c_str(), "a");
        }
        if (fp) {
            files[filename] = fp;
        }
        return fp;
    };

    while (true) {
        std::deque<LogEntry> batch;
        {
            std::unique_lock<std::mutex> lk(g_impl.mu);
            g_impl.cv.wait(lk, [&]() { return !g_impl.running || !g_impl.queue.empty(); });
            if (!g_impl.running && g_impl.queue.empty()) break;
            batch.swap(g_impl.queue);
        }

        for (const auto& e : batch) {
            if (e.target == LogTarget::CloseAll) {
                close_all();
                open_date.clear();
                continue;
            }
            if (e.target == LogTarget::Daemon) {
                FILE* fp = get_file(e.date_str, "daemon.log");
                if (fp) {
                    std::fprintf(fp, "%s [%s] %s\n", e.time_str.c_str(), Logger::category_name(e.category), e.text.c_str());
                }
            } else if (e.target == LogTarget::Win64) {
                char fn[96];
                std::snprintf(fn, sizeof(fn), "win64-%s-pid%u.log", e.exe_name.c_str(), e.pid);
                FILE* fp = get_file(e.date_str, fn);
                if (fp) {
                    std::fprintf(fp, "%s [%s] %s\n", e.time_str.c_str(), Logger::category_name(e.category), e.text.c_str());
                }
            } else if (e.target == LogTarget::Metrics) {
                std::string fn = "metrics-" + e.date_str + ".jsonl";
                FILE* fp = get_file(e.date_str, fn);
                if (fp) {
                    std::fprintf(fp, "%s\n", e.text.c_str());
                }
            }
        }
        for (auto& kv : files) {
            if (kv.second) std::fflush(kv.second);
        }
    }

    close_all();
}

void enqueue(LogEntry&& e) {
    {
        std::lock_guard<std::mutex> lk(g_impl.mu);
        if (!g_impl.running) return;
        if (g_impl.queue.size() >= LoggerImpl::kMaxQueue) {
            g_impl.queue.pop_front();
        }
        g_impl.queue.push_back(std::move(e));
    }
    g_impl.cv.notify_one();
}

} // namespace

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

std::string Logger::base_log_dir() {
    const char* home = std::getenv("HOME");
    std::string base = home ? home : "/tmp";
    return base + "/Library/Logs/BridgePlay-ForDualSense";
}

std::string Logger::date_string_now() {
    std::string d, t;
    now_date_time(d, t);
    return d;
}

std::string Logger::today_log_dir() {
    return base_log_dir() + "/" + date_string_now();
}

const char* Logger::category_name(uint32_t cat) {
    switch (cat) {
        case BPDS_LOG_USB:      return "USB";
        case BPDS_LOG_BT:       return "BT";
        case BPDS_LOG_AUDIO:    return "AUDIO";
        case BPDS_LOG_HID:      return "HID";
        case BPDS_LOG_TRIGGERS: return "TRIG";
        case BPDS_LOG_WASAPI:   return "WASAPI";
        case BPDS_LOG_SCEPAD:   return "SCEPAD";
        case BPDS_LOG_IPC:      return "IPC";
        default:                return "SYS";
    }
}

void Logger::start() {
    std::lock_guard<std::mutex> lk(g_impl.mu);
    if (g_impl.running) return;
    g_impl.running = true;
    g_impl.writer = std::thread(writer_loop);
}

void Logger::stop() {
    {
        std::lock_guard<std::mutex> lk(g_impl.mu);
        if (!g_impl.running) return;
        g_impl.running = false;
    }
    g_impl.cv.notify_all();
    if (g_impl.writer.joinable()) g_impl.writer.join();
}

void Logger::set_enabled(bool enabled, uint32_t category_mask) {
    bool prev = enabled_.exchange(enabled, std::memory_order_acq_rel);
    mask_.store(category_mask, std::memory_order_release);
    if (enabled && !prev) {
        ensure_dir_exists(today_log_dir());
        LogEntry e{};
        e.target = LogTarget::Daemon;
        e.category = BPDS_LOG_IPC;
        now_date_time(e.date_str, e.time_str);
        e.text = "Detailed logging ENABLED (mask=0x" + ([&]() {
            char b[16];
            std::snprintf(b, sizeof(b), "%02x", category_mask);
            return std::string(b);
        })() + ")";
        enqueue(std::move(e));
    } else if (!enabled && prev) {
        LogEntry e{};
        e.target = LogTarget::Daemon;
        e.category = BPDS_LOG_IPC;
        now_date_time(e.date_str, e.time_str);
        e.text = "Detailed logging DISABLED";
        enqueue(std::move(e));
        LogEntry c{};
        c.target = LogTarget::CloseAll;
        enqueue(std::move(c));
    }
}

void Logger::critical(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[BPDS] %s\n", buf);
    std::fflush(stderr);
    if (is_enabled()) {
        LogEntry e{};
        e.target = LogTarget::Daemon;
        e.category = BPDS_LOG_IPC;
        now_date_time(e.date_str, e.time_str);
        e.text = buf;
        enqueue(std::move(e));
    }
}

void Logger::log(uint32_t category, const char* fmt, ...) {
    if (!should_log(category)) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    LogEntry e{};
    e.target = LogTarget::Daemon;
    e.category = category;
    now_date_time(e.date_str, e.time_str);
    e.text = buf;
    enqueue(std::move(e));
}

void Logger::log_win64(uint32_t pid, uint32_t category, const char* exe_name, const char* message) {
    if (!should_log(category) || !message) return;
    LogEntry e{};
    e.target = LogTarget::Win64;
    e.category = category;
    e.pid = pid;
    e.exe_name = sanitize_filename(exe_name);
    now_date_time(e.date_str, e.time_str);
    e.text = message;
    enqueue(std::move(e));
}

void Logger::log_metrics_json(const std::string& json_line) {
    if (!is_enabled()) return;
    LogEntry e{};
    e.target = LogTarget::Metrics;
    e.category = BPDS_LOG_IPC;
    now_date_time(e.date_str, e.time_str);
    e.text = json_line;
    enqueue(std::move(e));
}

} // namespace bpds
