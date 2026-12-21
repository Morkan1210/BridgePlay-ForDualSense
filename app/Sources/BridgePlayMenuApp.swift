import AppKit
import SwiftUI

@MainActor let sharedModel = AppModel()

@main
struct BridgePlayMenuApp: App {
    @ObservedObject private var model = sharedModel

    init() {
        // `BridgePlayMenu --dump-status` prints one parsed poll and exits (used for headless checks).
        if CommandLine.arguments.contains("--dump-status") {
            Self.dumpStatusAndExit()
        }
        Task { @MainActor in sharedModel.start() }
    }

    var body: some Scene {
        MenuBarExtra {
            MenuContent(model: model)
        } label: {
            MenuLabel(model: model)
        }
        .menuBarExtraStyle(.menu)
    }

    private static func dumpStatusAndExit() -> Never {
        let client = DaemonClient()
        do {
            let text = try client.send("status")
            if let s = StatusParser.parseStatus(text) {
                print("daemon: running")
                print("controller: \(s.controller)  transport: \(s.transport.isEmpty ? "-" : s.transport)")
                print("battery: \(s.batteryPercent.map(String.init) ?? "-")  charging: \(s.charging)")
                print("settings: \(s.settings.sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" }.joined(separator: " "))")
            } else {
                print("daemon: unexpected reply")
            }
            let p = try client.send("profile")
            if StatusParser.isUnknownCommand(p) {
                print("profiles: not supported by this daemon")
            } else {
                let entries = StatusParser.parseProfiles(p)
                print("profiles: " + entries.map { ($0.isCurrent ? "*" : "") + $0.name }.joined(separator: ", "))
            }
            exit(0)
        } catch {
            print("daemon: not running")
            exit(1)
        }
    }
}

struct MenuLabel: View {
    @ObservedObject var model: AppModel

    var body: some View {
        HStack(spacing: 3) {
            Image(systemName: model.status?.connected == true ? "gamecontroller.fill" : "gamecontroller")
            if let pct = model.status?.batteryPercent, model.status?.connected == true {
                Text("\(pct)%")
            }
        }
    }
}

struct MenuContent: View {
    @ObservedObject var model: AppModel

    var body: some View {
        if !model.daemonRunning {
            Text("BridgePlay daemon is not running")
            Text("Run: bpds install-daemon")
        } else if let s = model.status, s.connected {
            Text("\(s.controller) · \(s.transport)")
            Label(batteryText(s), systemImage: batterySymbol(s))
            if let game = s.game { Text("Game: \(game)") }
            if let hap = s.settings["hapGain"], let trig = s.settings["trigRed"] {
                Text("Haptics gain \(hap) · Trigger reduction \(trig)")
            }
        } else {
            Text("No controller connected")
        }

        if model.daemonRunning {
            Divider()
            let connected = model.status?.connected == true
            Button("Test Haptics") { model.run("test-haptics") }.disabled(!connected)
            Button("Test Speaker") { model.run("test-speaker") }.disabled(!connected)
            Button("Test Triggers") { model.run("test-triggers") }.disabled(!connected)

            if model.profilesSupported && !model.profiles.isEmpty {
                Divider()
                Menu("Profile") {
                    ForEach(model.profiles.filter(\.isBuiltin)) { profileItem($0) }
                    if model.profiles.contains(where: { !$0.isBuiltin }) {
                        Divider()
                        ForEach(model.profiles.filter { !$0.isBuiltin }) { profileItem($0) }
                    }
                }
            }
        }

        if let msg = model.message {
            Divider()
            Text(msg)
        }

        Divider()
        Button("Open Log Folder") {
            let url = FileManager.default.homeDirectoryForCurrentUser
                .appendingPathComponent("Library/Logs/BridgePlay-ForDualSense")
            NSWorkspace.shared.open(url)
        }
        Button("Quit BridgePlay Menu") { NSApplication.shared.terminate(nil) }
            .keyboardShortcut("q")
    }

    @ViewBuilder
    private func profileItem(_ p: ProfileEntry) -> some View {
        Toggle(p.name, isOn: Binding(get: { p.isCurrent }, set: { _ in model.applyProfile(p.name) }))
    }

    private func batteryText(_ s: DaemonStatus) -> String {
        guard let pct = s.batteryPercent else { return "Battery unknown" }
        return "Battery \(pct)%" + (s.charging ? " (charging)" : "")
    }

    private func batterySymbol(_ s: DaemonStatus) -> String {
        guard let pct = s.batteryPercent else { return "battery.0percent" }
        let level = pct >= 88 ? 100 : pct >= 63 ? 75 : pct >= 38 ? 50 : pct >= 13 ? 25 : 0
        return "battery.\(level)percent" + (s.charging ? ".bolt" : "")
    }
}
