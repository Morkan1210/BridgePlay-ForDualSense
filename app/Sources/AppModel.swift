import Foundation
import SwiftUI

/// Observable state for the menu: polls the daemon every couple of seconds and runs actions.
@MainActor
final class AppModel: ObservableObject {
    @Published var daemonRunning = false
    @Published var status: DaemonStatus?
    @Published var profiles: [ProfileEntry] = []
    @Published var profilesSupported = false
    @Published var message: String?
    @Published var loginState: LoginItemState = .notRegistered

    private let client = DaemonClient()
    private let loginItem: LoginItemControlling = SystemLoginItem()
    private var pollTask: Task<Void, Never>?
    private var messageTask: Task<Void, Never>?
    private var profilesProbed = false

    func start() {
        guard pollTask == nil else { return }
        pollTask = Task { [weak self] in
            while !Task.isCancelled {
                await self?.refresh()
                try? await Task.sleep(nanoseconds: 2_000_000_000)
            }
        }
    }

    func refresh() async {
        loginState = loginItem.state
        let client = self.client
        let probe = !profilesProbed || profilesSupported
        let result = await Task.detached(priority: .utility) { () -> (String?, String?) in
            let status = try? client.send("status")
            let profiles = (status != nil && probe) ? (try? client.send("profile")) : nil
            return (status, profiles)
        }.value

        guard let text = result.0, let parsed = StatusParser.parseStatus(text) else {
            daemonRunning = false
            status = nil
            profiles = []
            profilesSupported = false
            profilesProbed = false   // re-probe when the daemon comes back (it may be a newer build)
            return
        }
        daemonRunning = true
        status = parsed
        if let p = result.1 {
            profilesProbed = true
            if StatusParser.isUnknownCommand(p) {
                profilesSupported = false
                profiles = []
            } else {
                profilesSupported = true
                profiles = StatusParser.parseProfiles(p)
            }
        }
    }

    /// Sends a command and shows the first lines of the reply under the menu.
    func run(_ command: String) {
        let client = self.client
        Task {
            let reply = await Task.detached(priority: .userInitiated) { () -> String in
                do { return try client.send(command) }
                catch DaemonError.notRunning { return "Daemon is not running. Run: bpds install-daemon" }
                catch { return "Error: \(error)" }
            }.value
            show(reply)
            await refresh()
        }
    }

    func applyProfile(_ name: String) { run("profile apply \(name)") }

    func setStartAtLogin(_ on: Bool) {
        do {
            try loginItem.setEnabled(on)
        } catch {
            show("Could not change Start at Login: \(error.localizedDescription)")
        }
        loginState = loginItem.state
    }

    private func show(_ reply: String) {
        let lines = reply.split(separator: "\n").prefix(2).map(String.init)
        message = lines.joined(separator: "\n")
        messageTask?.cancel()
        messageTask = Task { [weak self] in
            try? await Task.sleep(nanoseconds: 8_000_000_000)
            if !Task.isCancelled { self?.message = nil }
        }
    }
}
