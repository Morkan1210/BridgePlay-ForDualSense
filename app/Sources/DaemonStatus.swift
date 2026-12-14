import Foundation

/// A parsed snapshot of `bpds status`.
struct DaemonStatus: Equatable {
    var controller: String = "Disconnected"
    var connected: Bool = false
    /// "USB", "Bluetooth" or "" when disconnected.
    var transport: String = ""
    var batteryPercent: Int? = nil
    var charging: Bool = false
    var headsetPlugged: Bool = false
    var game: String? = nil
    var settings: [String: String] = [:]   // vol, preamp, hapGain, trigRed, usbMode, btSpk
}

struct ProfileEntry: Equatable, Identifiable {
    var id: String { name }
    let name: String
    let isBuiltin: Bool
    let isCurrent: Bool
}

enum StatusParser {
    /// Parses the text returned by the daemon's `status` command. Unknown lines are ignored so a newer
    /// daemon with extra lines still works.
    static func parseStatus(_ text: String) -> DaemonStatus? {
        guard text.contains("BridgePlay-ForDualSense Daemon") else { return nil }
        var s = DaemonStatus()
        for raw in text.split(separator: "\n") {
            let line = raw.trimmingCharacters(in: .whitespaces)
            guard let colon = line.firstIndex(of: ":") else { continue }
            let key = line[..<colon].trimmingCharacters(in: .whitespaces)
            let value = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
            switch key {
            case "Controller":
                s.controller = value
                s.connected = value != "Disconnected"
            case "Transport":
                let first = value.split(separator: " ").first.map(String.init) ?? ""
                if first == "USB" { s.transport = "USB" }
                else if first.hasPrefix("BT") { s.transport = "Bluetooth" }
                else { s.transport = "" }
            case "Battery":
                let digits = value.prefix { $0.isNumber }
                s.batteryPercent = Int(digits)
                s.charging = value.contains("charging")
            case "3.5mm Jack":
                s.headsetPlugged = value.contains("headset=YES")
            case "Active Game":
                s.game = (value == "none" || value.isEmpty) ? nil : value
            case "Audio Config":
                for token in value.split(separator: " ") {
                    let kv = token.split(separator: "=", maxSplits: 1)
                    if kv.count == 2 { s.settings[String(kv[0])] = String(kv[1]) }
                }
            default:
                break
            }
        }
        if !s.connected { s.transport = ""; s.batteryPercent = nil; s.charging = false }
        return s
    }

    /// True when the daemon does not know a command (older build without that feature).
    static func isUnknownCommand(_ response: String) -> Bool {
        response.hasPrefix("Unknown command")
    }

    /// Parses `bpds profile` (list) output. Returns [] if the text is not a profile listing.
    static func parseProfiles(_ text: String) -> [ProfileEntry] {
        var out: [ProfileEntry] = []
        var builtin = true
        var inList = false
        for raw in text.split(separator: "\n", omittingEmptySubsequences: true) {
            let line = String(raw)
            if line.hasPrefix("Built-in profiles:") { builtin = true; inList = true; continue }
            if line.hasPrefix("Your profiles:") { builtin = false; inList = true; continue }
            guard inList, line.hasPrefix("  ") else { continue }
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.hasPrefix("(") { continue }  // "(none; create one with ...)"
            guard let name = trimmed.split(separator: " ").first.map(String.init), !name.isEmpty else { continue }
            out.append(ProfileEntry(name: name, isBuiltin: builtin, isCurrent: trimmed.contains("(current)")))
        }
        return out
    }
}
