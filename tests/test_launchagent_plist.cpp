#include "daemon/launchagent_plist.hpp"

#include <cassert>
#include <cstdio>

using namespace bpds;

static bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }

int main() {
    // Escaping
    assert(xml_escape("plain") == "plain");
    assert(xml_escape("a&b") == "a&amp;b");
    assert(xml_escape("<x>") == "&lt;x&gt;");
    assert(xml_escape("\"q\" 'a'") == "&quot;q&quot; &apos;a&apos;");
    assert(xml_escape("&amp;") == "&amp;amp;");   // no double-decoding assumptions

    // Required keys and values
    std::string p = render_launchagent_plist("/Users/me/BridgePlay/build/macos/bpds-daemon");
    assert(has(p, "<key>Label</key><string>com.bridgeplay.dualsense</string>"));
    assert(has(p, "<array><string>/Users/me/BridgePlay/build/macos/bpds-daemon</string></array>"));
    assert(has(p, "<key>RunAtLoad</key><true/>"));
    assert(has(p, "<key>KeepAlive</key><true/>"));
    assert(has(p, "<key>ProcessType</key><string>Interactive</string>"));
    assert(p.rfind("<?xml", 0) == 0);
    assert(has(p, "</dict>\n</plist>\n"));

    // Hostile path: spaces and XML metacharacters stay one well-formed string element
    std::string q = render_launchagent_plist("/Users/me/R&D <v2>/build/macos/bpds-daemon");
    assert(has(q, "<string>/Users/me/R&amp;D &lt;v2&gt;/build/macos/bpds-daemon</string>"));
    assert(!has(q, "R&D <v2>"));

    // Custom label is escaped too
    assert(has(render_launchagent_plist("/x", "a&b"), "<string>a&amp;b</string>"));

    // PID parsing
    assert(parse_daemon_pid("BridgePlay-ForDualSense Daemon (PID 11810)\n  Controller: x\n") == 11810);
    assert(parse_daemon_pid("BridgePlay-ForDualSense Daemon (PID 1)\n") == 1);
    assert(parse_daemon_pid("") == 0);
    assert(parse_daemon_pid("Unknown command: status\n") == 0);
    assert(parse_daemon_pid("Daemon (PID )") == 0);
    assert(parse_daemon_pid("Daemon (PID abc)") == 0);

    std::printf("PASS: test_launchagent_plist (escaping, required keys, hostile path, pid parse)\n");
    return 0;
}
