#pragma once

#include <cstdlib>
#include <string>

namespace bpds {

// Escapes the five XML special characters so a path like "/Users/me/R&D/<x>" cannot produce an
// invalid property list.
inline std::string xml_escape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        switch (c) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out += c; break;
        }
    }
    return out;
}

inline std::string render_launchagent_plist(const std::string& daemon_path,
                                            const std::string& label = "com.bridgeplay.dualsense") {
    std::string s;
    s += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    s += "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n";
    s += "<plist version=\"1.0\">\n<dict>\n";
    s += "  <key>Label</key><string>" + xml_escape(label) + "</string>\n";
    s += "  <key>ProgramArguments</key>\n";
    s += "  <array><string>" + xml_escape(daemon_path) + "</string></array>\n";
    s += "  <key>ProcessType</key><string>Interactive</string>\n";
    s += "  <key>RunAtLoad</key><true/>\n";
    s += "  <key>KeepAlive</key><true/>\n";
    s += "  <key>StandardErrorPath</key><string>/tmp/bpds-daemon-stderr.log</string>\n";
    s += "</dict>\n</plist>\n";
    return s;
}

// Extracts the PID from the first line of the daemon's `status` reply:
// "BridgePlay-ForDualSense Daemon (PID 1234)". Returns 0 if absent.
inline int parse_daemon_pid(const std::string& status_text) {
    const std::string key = "Daemon (PID ";
    size_t p = status_text.find(key);
    if (p == std::string::npos) return 0;
    p += key.size();
    long v = 0;
    size_t digits = 0;
    while (p < status_text.size() && status_text[p] >= '0' && status_text[p] <= '9' && digits < 9) {
        v = v * 10 + (status_text[p] - '0');
        ++p; ++digits;
    }
    return digits ? static_cast<int>(v) : 0;
}

} // namespace bpds
