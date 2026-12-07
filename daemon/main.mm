#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>

#include "daemon/config.hpp"
#include "daemon/daemon_state.hpp"
#include "daemon/logger.hpp"

#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bpds::DaemonContext g_ctx;
time_t g_last_cfg_mtime = 0;

void on_signal(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        g_ctx.running.store(false, std::memory_order_release);
        CFRunLoopStop(CFRunLoopGetMain());
    }
}

void check_config_reload() {
    struct stat st{};
    std::string p = bpds::ConfigManager::config_path();
    if (stat(p.c_str(), &st) == 0 && st.st_mtime != g_last_cfg_mtime) {
        g_last_cfg_mtime = st.st_mtime;
        bpds::Config next = bpds::ConfigManager::load_or_create();
        {
            std::lock_guard<std::mutex> lk(g_ctx.cfg_mutex);
            g_ctx.cfg = next;
        }
        bpds::Logger::instance().set_enabled(next.debug_logging, next.debug_categories);
    }
}

} // namespace

int main() {
    @autoreleasepool {
        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        std::signal(SIGPIPE, SIG_IGN);

        id latency_activity = [[NSProcessInfo processInfo]
            beginActivityWithOptions:(NSActivityUserInitiated | NSActivityLatencyCritical)
                              reason:@"BridgePlay-ForDualSense Real-Time USB/BT Audio & Haptics"];
        (void)latency_activity;

        g_ctx.cfg = bpds::ConfigManager::load_or_create();
        struct stat st{};
        if (stat(bpds::ConfigManager::config_path().c_str(), &st) == 0) {
            g_last_cfg_mtime = st.st_mtime;
        }

        bpds::Logger::instance().start();
        bpds::Logger::instance().set_enabled(g_ctx.cfg.debug_logging, g_ctx.cfg.debug_categories);
        bpds::Logger::instance().critical("Starting BridgePlay-ForDualSense daemon (PID=%d, debug_logging=%s)",
                                          getpid(), g_ctx.cfg.debug_logging ? "ON" : "OFF");

        bpds::AudioEngine::instance().init(&g_ctx);
        bpds::UsbAudioEngine::instance().init(&g_ctx);
        bpds::UsbHidTransport::instance().init(&g_ctx);
        bpds::BtTransport::instance().init(&g_ctx);
        bpds::DeviceManager::instance().init(&g_ctx);
        bpds::IpcServer::instance().init(&g_ctx);

        bpds::BtTransport::instance().start_worker();
        bpds::DeviceManager::instance().start();
        bpds::IpcServer::instance().start();

        CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
            kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 1.0, 1.0, 0, 0,
            [](CFRunLoopTimerRef, void*) { check_config_reload(); }, nullptr);
        CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopDefaultMode);

        CFRunLoopRun();

        CFRunLoopTimerInvalidate(timer);
        CFRelease(timer);

        bpds::IpcServer::instance().stop();
        bpds::DeviceManager::instance().stop();
        bpds::BtTransport::instance().stop_worker();
        bpds::AudioEngine::instance().shutdown();
        bpds::Logger::instance().stop();
    }
    return 0;
}
