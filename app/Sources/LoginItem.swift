import Foundation
import ServiceManagement

enum LoginItemState: Equatable {
    case enabled
    case requiresApproval   // registered, but the user must allow it in System Settings > Login Items
    case notRegistered
    case unavailable        // the system cannot find or register this app (e.g. not in a stable location)
}

protocol LoginItemControlling {
    var state: LoginItemState { get }
    func setEnabled(_ on: Bool) throws
}

/// Registers the running app as a login item through ServiceManagement (macOS 13+).
struct SystemLoginItem: LoginItemControlling {
    var state: LoginItemState {
        switch SMAppService.mainApp.status {
        case .enabled: return .enabled
        case .requiresApproval: return .requiresApproval
        case .notRegistered: return .notRegistered
        case .notFound:
            // macOS also reports "not found" for an app that was never registered. Only call it
            // unavailable when the app is not in an Applications folder (unstable location).
            return Bundle.main.bundlePath.contains("/Applications/") ? .notRegistered : .unavailable
        @unknown default: return .unavailable
        }
    }

    func setEnabled(_ on: Bool) throws {
        if on { try SMAppService.mainApp.register() }
        else { try SMAppService.mainApp.unregister() }
    }
}

enum LoginItemText {
    /// One-line description used by `--login-item status` and the menu.
    static func describe(_ state: LoginItemState) -> String {
        switch state {
        case .enabled: return "enabled"
        case .requiresApproval: return "requires approval in System Settings > Login Items"
        case .notRegistered: return "disabled"
        case .unavailable: return "unavailable (run ./app/build-app.sh --install so the app lives in ~/Applications)"
        }
    }

    /// Toggle should read "on" for both enabled and waiting-for-approval (the request is registered).
    static func toggleIsOn(_ state: LoginItemState) -> Bool {
        state == .enabled || state == .requiresApproval
    }
}
