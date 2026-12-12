#import <Foundation/Foundation.h>

#include "protocol/bpds_ipc.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <csignal>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string home_dir() {
    const char* h = std::getenv("HOME");
    return h ? std::string(h) : std::string("/tmp");
}

std::string base_log_dir() {
    return home_dir() + "/Library/Logs/BridgePlay-ForDualSense";
}

std::string today_str() {
    std::time_t now = std::time(nullptr);
    std::tm lt{};
    localtime_r(&now, &lt);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    return buf;
}

std::string repo_root_from_argv0(const char* argv0) {
    @autoreleasepool {
        NSString* p = [[NSString stringWithUTF8String:argv0] stringByResolvingSymlinksInPath];
        if (![p hasPrefix:@"/"]) {
            NSString* cwd = [[NSFileManager defaultManager] currentDirectoryPath];
            p = [cwd stringByAppendingPathComponent:p];
        }
        p = [p stringByStandardizingPath];
        // Expect <repo>/build/macos/bpds -> go up 3 levels if inside build/macos
        NSString* dir = [p stringByDeletingLastPathComponent];
        if ([[dir lastPathComponent] isEqualToString:@"macos"]) {
            dir = [[dir stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
        }
        // Fallback to standard repo path if installed in /usr/local/bin or ~/bin
        NSString* probe = [dir stringByAppendingPathComponent:@"build/win64/bpds_core.dll"];
        if ([[NSFileManager defaultManager] fileExistsAtPath:probe]) {
            return std::string([dir UTF8String]);
        }
        return home_dir() + "/GitHub/BridgePlay-ForDualSense";
    }
}

bool send_daemon_cmd(const std::string& cmd, std::string& out_resp) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, BPDS_CTRL_SOCK_PATH, sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    ssize_t w = write(fd, cmd.data(), cmd.size());
    (void)w;
    shutdown(fd, SHUT_WR);

    char buf[4096];
    ssize_t n = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        out_resp.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return true;
}

std::string merge_dlloverrides_line(const std::string& existing, bool add_bpds) {
    std::vector<std::string> tokens;
    std::stringstream ss(existing);
    std::string tok;
    while (std::getline(ss, tok, ';')) {
        if (tok.empty()) continue;
        if (tok == "hid=n,b" || tok == "mmdevapi=n,b") continue;
        tokens.push_back(tok);
    }
    if (add_bpds) {
        tokens.push_back("hid=n,b");
        tokens.push_back("mmdevapi=n,b");
    }
    std::string out;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i) out += ";";
        out += tokens[i];
    }
    return out;
}

bool update_bridgeplay_gamefix(const std::string& conf_path, bool enable) {
    std::vector<std::string> lines;
    {
        std::ifstream in(conf_path);
        if (!in.is_open()) {
            if (!enable) return true;
        } else {
            std::string line;
            while (std::getline(in, line)) lines.push_back(line);
        }
    }

    bool found = false;
    for (auto& line : lines) {
        if (line.rfind("DLLOVERRIDES=", 0) == 0) {
            std::string merged = merge_dlloverrides_line(line.substr(13), enable);
            if (merged.empty()) {
                line.clear();
            } else {
                line = "DLLOVERRIDES=" + merged;
            }
            found = true;
            break;
        }
    }
    if (!found && enable) {
        lines.push_back("DLLOVERRIDES=hid=n,b;mmdevapi=n,b");
    }

    std::ofstream out(conf_path, std::ios::trunc);
    if (!out.is_open()) return false;
    for (const auto& l : lines) {
        if (!l.empty()) out << l << "\n";
    }
    return true;
}

std::string resolve_steam_appid_dir(const std::string& appid) {
    std::string manifest = home_dir() + "/Library/Application Support/Steam/steamapps/appmanifest_" + appid + ".acf";
    std::ifstream in(manifest);
    if (!in.is_open()) return {};
    std::string line;
    while (std::getline(in, line)) {
        auto pos = line.find("\"installdir\"");
        if (pos != std::string::npos) {
            auto q1 = line.find('"', pos + 12);
            auto q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1) : std::string::npos;
            if (q1 != std::string::npos && q2 != std::string::npos) {
                std::string dir = line.substr(q1 + 1, q2 - q1 - 1);
                return home_dir() + "/Library/Application Support/Steam/steamapps/common/" + dir;
            }
        }
    }
    return {};
}

bool install_into_game_dir(const std::string& root, const std::string& target_dir, const std::string& optional_appid) {
    @autoreleasepool {
        NSFileManager* fm = [NSFileManager defaultManager];
        NSString* dstDir = [NSString stringWithUTF8String:target_dir.c_str()];
        BOOL isDir = NO;
        if (![fm fileExistsAtPath:dstDir isDirectory:&isDir] || !isDir) {
            std::fprintf(stderr, "Error: directory not found: %s\n", target_dir.c_str());
            return false;
        }

        const char* dlls[] = {"bpds_core.dll", "hid.dll", "mmdevapi.dll"};
        for (const char* name : dlls) {
            NSString* src = [NSString stringWithFormat:@"%s/build/win64/%s", root.c_str(), name];
            NSString* dst = [dstDir stringByAppendingPathComponent:[NSString stringWithUTF8String:name]];
            NSString* bak = [dst stringByAppendingString:@".bpds.bak"];
            if (![fm fileExistsAtPath:src]) {
                std::fprintf(stderr, "Error: missing built DLL: %s (run ./build.sh first)\n", [src UTF8String]);
                return false;
            }
            if ([fm fileExistsAtPath:dst] && ![fm fileExistsAtPath:bak]) {
                // Only back up if not already our own DLL (check size heuristic or backup once)
                [fm moveItemAtPath:dst toPath:bak error:nil];
            } else {
                [fm removeItemAtPath:dst error:nil];
            }
            NSError* err = nil;
            if (![fm copyItemAtPath:src toPath:dst error:&err]) {
                std::fprintf(stderr, "Error copying %s -> %s: %s\n", [src UTF8String], [dst UTF8String],
                             err ? err.localizedDescription.UTF8String : "unknown");
                return false;
            }
        }

        std::string gf_dir = home_dir() + "/Library/Application Support/bridgeplay/gamefixes";
        if (!optional_appid.empty()) {
            std::string gf_conf = gf_dir + "/" + optional_appid + ".conf";
            update_bridgeplay_gamefix(gf_conf, true);
            std::printf("Updated Bridgeplay gamefix: %s\n", gf_conf.c_str());
        } else {
            // Also ensure global default.conf includes hid=n,b;mmdevapi=n,b
            std::string def_conf = gf_dir + "/default.conf";
            if ([fm fileExistsAtPath:[NSString stringWithUTF8String:def_conf.c_str()]]) {
                update_bridgeplay_gamefix(def_conf, true);
                std::printf("Updated Bridgeplay global defaults: %s\n", def_conf.c_str());
            }
        }

        std::printf("Installed BridgePlay-ForDualSense (bpds_core.dll, hid.dll, mmdevapi.dll) -> %s\n", target_dir.c_str());
        return true;
    }
}

bool uninstall_from_game_dir(const std::string& target_dir, const std::string& optional_appid) {
    @autoreleasepool {
        NSFileManager* fm = [NSFileManager defaultManager];
        NSString* dstDir = [NSString stringWithUTF8String:target_dir.c_str()];
        const char* dlls[] = {"bpds_core.dll", "hid.dll", "mmdevapi.dll"};
        for (const char* name : dlls) {
            NSString* dst = [dstDir stringByAppendingPathComponent:[NSString stringWithUTF8String:name]];
            NSString* bak = [dst stringByAppendingString:@".bpds.bak"];
            [fm removeItemAtPath:dst error:nil];
            if ([fm fileExistsAtPath:bak]) {
                [fm moveItemAtPath:bak toPath:dst error:nil];
            }
        }
        if (!optional_appid.empty()) {
            std::string gf_conf = home_dir() + "/Library/Application Support/bridgeplay/gamefixes/" + optional_appid + ".conf";
            update_bridgeplay_gamefix(gf_conf, false);
        }
        std::printf("Uninstalled BridgePlay-ForDualSense from %s\n", target_dir.c_str());
        return true;
    }
}

int cmd_install_daemon(const std::string& root) {
    @autoreleasepool {
        NSFileManager* fm = [NSFileManager defaultManager];
        std::string bin_dir = home_dir() + "/bin";
        [fm createDirectoryAtPath:[NSString stringWithUTF8String:bin_dir.c_str()]
            withIntermediateDirectories:YES attributes:nil error:nil];

        // Symlink CLI into ~/bin/bpds (and /usr/local/bin/bpds if writable)
        std::string cli_src = root + "/build/macos/bpds";
        std::string cli_dst = bin_dir + "/bpds";
        unlink(cli_dst.c_str());
        symlink(cli_src.c_str(), cli_dst.c_str());
        if (access("/usr/local/bin", W_OK) == 0) {
            unlink("/usr/local/bin/bpds");
            symlink(cli_src.c_str(), "/usr/local/bin/bpds");
        }

        // Install LaunchAgent plist
        std::string agents_dir = home_dir() + "/Library/LaunchAgents";
        [fm createDirectoryAtPath:[NSString stringWithUTF8String:agents_dir.c_str()]
            withIntermediateDirectories:YES attributes:nil error:nil];
        std::string plist_dst = agents_dir + "/com.bridgeplay.dualsense.plist";

        std::ofstream out(plist_dst, std::ios::trunc);
        out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            << "<plist version=\"1.0\">\n<dict>\n"
            << "  <key>Label</key><string>com.bridgeplay.dualsense</string>\n"
            << "  <key>ProgramArguments</key>\n"
            << "  <array><string>" << root << "/build/macos/bpds-daemon</string></array>\n"
            << "  <key>ProcessType</key><string>Interactive</string>\n"
            << "  <key>RunAtLoad</key><true/>\n"
            << "  <key>KeepAlive</key><true/>\n"
            << "  <key>StandardErrorPath</key><string>/tmp/bpds-daemon-stderr.log</string>\n"
            << "</dict>\n</plist>\n";
        out.close();

        std::string uid = std::to_string(getuid());
        std::string cmd = "launchctl bootout gui/" + uid + "/com.bridgeplay.dualsense 2>/dev/null || true; "
                          "launchctl bootstrap gui/" + uid + " \"" + plist_dst + "\" && "
                          "launchctl kickstart -k gui/" + uid + "/com.bridgeplay.dualsense";
        int rc = std::system(cmd.c_str());
        if (rc == 0) {
            std::printf("Installed & started LaunchAgent com.bridgeplay.dualsense (CLI symlinked at %s)\n", cli_dst.c_str());
        }
        return rc == 0 ? 0 : 1;
    }
}

int cmd_uninstall_daemon() {
    std::string uid = std::to_string(getuid());
    std::string agents_dir = home_dir() + "/Library/LaunchAgents";
    std::string plist_dst = agents_dir + "/com.bridgeplay.dualsense.plist";
    std::string cmd = "launchctl bootout gui/" + uid + "/com.bridgeplay.dualsense 2>/dev/null || true; "
                      "rm -f \"" + plist_dst + "\"";
    int rc = std::system(cmd.c_str());
    unlink((home_dir() + "/bin/bpds").c_str());
    if (access("/usr/local/bin/bpds", W_OK) == 0) {
        unlink("/usr/local/bin/bpds");
    }
    std::printf("Uninstalled LaunchAgent com.bridgeplay.dualsense and removed CLI symlinks.\n");
    return rc == 0 ? 0 : 1;
}

int cmd_log_local(int argc, char** argv) {
    std::string sub = (argc >= 3) ? argv[2] : "status";
    if (sub == "path") {
        std::string date = (argc >= 4) ? argv[3] : today_str();
        std::printf("%s/%s\n", base_log_dir().c_str(), date.c_str());
        return 0;
    }
    if (sub == "clean") {
        int keep_days = 7;
        for (int i = 3; i + 1 < argc; ++i) {
            if (std::strcmp(argv[i], "--keep-days") == 0) keep_days = std::max(0, std::atoi(argv[i + 1]));
        }
        @autoreleasepool {
            NSFileManager* fm = [NSFileManager defaultManager];
            NSString* base = [NSString stringWithUTF8String:base_log_dir().c_str()];
            NSArray<NSString*>* dirs = [fm contentsOfDirectoryAtPath:base error:nil];
            NSDate* cutoff = [NSDate dateWithTimeIntervalSinceNow:-(keep_days * 86400.0)];
            int removed = 0;
            for (NSString* name in dirs) {
                NSString* full = [base stringByAppendingPathComponent:name];
                NSDictionary* attrs = [fm attributesOfItemAtPath:full error:nil];
                NSDate* mod = attrs[NSFileModificationDate];
                if (mod && [mod compare:cutoff] == NSOrderedAscending) {
                    if ([fm removeItemAtPath:full error:nil]) ++removed;
                }
            }
            std::printf("Cleaned %d log archive folder(s) older than %d day(s) in %s\n",
                        removed, keep_days, base_log_dir().c_str());
        }
        return 0;
    }
    if (sub == "tail") {
        std::string dir = base_log_dir() + "/" + today_str();
        std::string mode = (argc >= 4) ? argv[3] : "--all";
        std::string pattern = dir + "/*.log";
        if (mode == "--daemon") pattern = dir + "/daemon.log";
        else if (mode == "--game") pattern = dir + "/win64-*.log";
        else if (mode == "--metrics") pattern = dir + "/metrics-*.jsonl";
        std::string cmd = "tail -n 40 -F " + pattern;
        return std::system(cmd.c_str());
    }

    // on / off / status -> talk to daemon
    std::string req = "log " + sub;
    if (sub == "on") {
        std::string cats = "all";
        for (int i = 3; i + 1 < argc; ++i) {
            if (std::strcmp(argv[i], "--cat") == 0) cats = argv[i + 1];
        }
        req += " " + cats;
    }
    std::string resp;
    if (!send_daemon_cmd(req, resp)) {
        std::fprintf(stderr, "Error: bpds-daemon is not running. Run 'bpds install-daemon' first.\n");
        return 1;
    }
    std::fputs(resp.c_str(), stdout);
    if (sub == "status") {
        // Also list today's log files and sizes if directory exists
        @autoreleasepool {
            NSString* today = [NSString stringWithUTF8String:(base_log_dir() + "/" + today_str()).c_str()];
            NSFileManager* fm = [NSFileManager defaultManager];
            NSArray<NSString*>* files = [fm contentsOfDirectoryAtPath:today error:nil];
            if (files && files.count > 0) {
                std::printf("Today's recorded files:\n");
                for (NSString* f in [files sortedArrayUsingSelector:@selector(compare:)]) {
                    NSDictionary* a = [fm attributesOfItemAtPath:[today stringByAppendingPathComponent:f] error:nil];
                    std::printf("  - %-36s (%llu bytes)\n", f.UTF8String, [a[NSFileSize] unsignedLongLongValue]);
                }
            } else {
                std::printf("Today's recorded files: none\n");
            }
        }
    }
    return 0;
}

void print_usage() {
    std::printf(
        "BridgePlay-ForDualSense CLI (bpds)\n\n"
        "Usage:\n"
        "  bpds status                                  Show controller, transport, battery, jack & live stats\n"
        "  bpds install <game-dir|appid>                Install Win64 DualSense hooks into a game\n"
        "  bpds uninstall <game-dir|appid>              Remove hooks and restore backups\n"
        "  bpds install-daemon                          Install & start com.bridgeplay.dualsense LaunchAgent\n"
        "  bpds uninstall-daemon                        Stop & remove com.bridgeplay.dualsense LaunchAgent\n"
        "  bpds probe-bt                                Benchmark BT L2CAP (PSM 0x0013) vs IOHID throughput\n"
        "  bpds probe-active                            Live in-game Active-Mode BT 0x32/33/34/36/39 sweep\n"
        "  bpds test-speaker [--freq 440 --sec 1.5]     Play continuous speaker test tone (verifies preamp)\n"
        "  bpds test-haptics                            Run left->right 3 kHz HD haptics sweep\n"
        "  bpds test-triggers                           Run 3-stage adaptive trigger test on L2/R2\n"
        "  bpds touch [--watch]                         Show touchpad fingers and click (live grid with --watch)\n"
        "  bpds config [key value]                      Inspect or live-update config.json\n"
        "  bpds audio-devices                           List macOS CoreAudio output devices (for speaker_output_device)\n"
        "  bpds reload                                  Hot-reload config.json into running daemon\n"
        "  bpds log on [--cat all|usb,bt,audio,hid,triggers,wasapi,scepad,ipc]\n"
        "  bpds log off                                 Disable global detailed logging immediately\n"
        "  bpds log status                              Show global logging state & today's log files\n"
        "  bpds log tail [--daemon|--game|--metrics]    Live-tail today's logs\n"
        "  bpds log path [YYYY-MM-DD]                   Print log archive path for date\n"
        "  bpds log clean [--keep-days 7]               Clean archived daily logs older than N days\n");
}

struct TouchSample {
    int have = 0, click = 0;
    int d[2] = {0, 0};
    unsigned id[2] = {0, 0}, x[2] = {0, 0}, y[2] = {0, 0};
    unsigned long long age_ms = 0;
};

bool fetch_touch(TouchSample& t, std::string& err) {
    std::string resp;
    if (!send_daemon_cmd("touch", resp)) {
        err = "bpds-daemon is not running. Run 'bpds install-daemon' first.";
        return false;
    }
    int n = std::sscanf(resp.c_str(), "touch %d %d %d %u %u %u %d %u %u %u %llu", &t.have, &t.click, &t.d[0],
                        &t.id[0], &t.x[0], &t.y[0], &t.d[1], &t.id[1], &t.x[1], &t.y[1], &t.age_ms);
    if (n != 11) {
        err = resp.empty() ? "empty reply from daemon" : resp;
        while (!err.empty() && (err.back() == '\n' || err.back() == '\r')) err.pop_back();
        return false;
    }
    return true;
}

volatile std::sig_atomic_t g_touch_stop = 0;
void touch_on_signal(int) { g_touch_stop = 1; }

int cmd_touch(int argc, char** argv) {
    bool watch = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--watch") == 0 || std::strcmp(argv[i], "-w") == 0) watch = true;
        else { std::fprintf(stderr, "Usage: bpds touch [--watch]\n"); return 1; }
    }
    TouchSample t;
    std::string err;
    if (!watch) {
        if (!fetch_touch(t, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
        if (!t.have) { std::puts("No touchpad data yet (touch the pad, or check 'bpds status')."); return 0; }
        for (int f = 0; f < 2; ++f) {
            if (t.d[f]) std::printf("finger %d: down  id=%u  x=%u  y=%u\n", f + 1, t.id[f], t.x[f], t.y[f]);
            else        std::printf("finger %d: up\n", f + 1);
        }
        std::printf("click: %s%s\n", t.click ? "pressed" : "released", t.age_ms > 1000 ? "   (stale: no recent reports)" : "");
        return 0;
    }

    constexpr int kCols = 64, kRows = 16;
    std::signal(SIGINT, touch_on_signal);
    std::signal(SIGTERM, touch_on_signal);
    std::printf("\x1b[2J\x1b[?25l");  // clear screen, hide cursor
    while (!g_touch_stop) {
        if (!fetch_touch(t, err)) {
            std::printf("\x1b[?25h\n%s\n", err.c_str());
            return 1;
        }
        std::string frame = "\x1b[H";
        frame += "bpds touch --watch   (Ctrl-C to quit)\x1b[K\n";
        char hdr[160];
        std::string l1 = t.d[0] ? "(" + std::to_string(t.x[0]) + "," + std::to_string(t.y[0]) + ")" : "up";
        std::string l2 = t.d[1] ? "(" + std::to_string(t.x[1]) + "," + std::to_string(t.y[1]) + ")" : "up";
        std::snprintf(hdr, sizeof(hdr), "click: %-8s  f1: %-14s  f2: %-14s%s\x1b[K\n", t.click ? "PRESSED" : "-",
                      l1.c_str(), l2.c_str(), t.age_ms > 1000 ? "  [stale]" : "");
        frame += hdr;
        std::vector<std::string> grid(kRows, std::string(kCols, ' '));
        for (int f = 0; f < 2; ++f) {
            if (!t.d[f]) continue;
            int cx = std::min<int>(kCols - 1, static_cast<int>(t.x[f] * kCols / 1920u));
            int cy = std::min<int>(kRows - 1, static_cast<int>(t.y[f] * kRows / 1080u));
            grid[cy][cx] = static_cast<char>('1' + f);
        }
        frame += "+" + std::string(kCols, '-') + "+\x1b[K\n";
        for (const auto& row : grid) frame += "|" + row + "|\x1b[K\n";
        frame += "+" + std::string(kCols, '-') + "+\x1b[K\n";
        std::fputs(frame.c_str(), stdout);
        std::fflush(stdout);
        usleep(33000);
    }
    std::printf("\x1b[?25h\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 0;
    }

    std::string root = repo_root_from_argv0(argv[0]);
    std::string cmd = argv[1];

    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        print_usage();
        return 0;
    }
    if (cmd == "install-daemon") {
        return cmd_install_daemon(root);
    }
    if (cmd == "uninstall-daemon") {
        return cmd_uninstall_daemon();
    }
    if (cmd == "install" || cmd == "uninstall") {
        if (argc < 3) {
            std::fprintf(stderr, "Usage: bpds %s <game-dir|steam-appid>\n", cmd.c_str());
            return 1;
        }
        std::string arg = argv[2];
        std::string target_dir = arg;
        std::string appid;
        bool all_digits = !arg.empty() && std::all_of(arg.begin(), arg.end(), [](unsigned char c) { return std::isdigit(c); });
        if (all_digits) {
            appid = arg;
            target_dir = resolve_steam_appid_dir(appid);
            if (target_dir.empty()) {
                std::fprintf(stderr, "Error: Steam AppID %s not found in steamapps manifests.\n", appid.c_str());
                return 1;
            }
        }
        bool ok = (cmd == "install")
                      ? install_into_game_dir(root, target_dir, appid)
                      : uninstall_from_game_dir(target_dir, appid);
        return ok ? 0 : 1;
    }
    if (cmd == "log") {
        return cmd_log_local(argc, argv);
    }
    if (cmd == "touch") {
        return cmd_touch(argc, argv);
    }

    // Forward remaining commands to running daemon via Unix control socket
    std::string wire = cmd;
    if (cmd == "test-speaker") {
        float freq = 440.0f, sec = 1.5f;
        for (int i = 2; i + 1 < argc; ++i) {
            if (std::strcmp(argv[i], "--freq") == 0) freq = std::stof(argv[i + 1]);
            else if (std::strcmp(argv[i], "--sec") == 0) sec = std::stof(argv[i + 1]);
        }
        wire = "test-speaker " + std::to_string(freq) + " " + std::to_string(sec);
    } else {
        for (int i = 2; i < argc; ++i) {
            wire += " ";
            wire += argv[i];
        }
    }

    std::string resp;
    if (!send_daemon_cmd(wire, resp)) {
        std::fprintf(stderr, "Error: bpds-daemon is not running. Run 'bpds install-daemon' first.\n");
        return 1;
    }
    std::fputs(resp.c_str(), stdout);
    return 0;
}
