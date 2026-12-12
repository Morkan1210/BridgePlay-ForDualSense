import Foundation

// Fixtures are real `bpds status` / `bpds profile` output captured from a DualSense.
let usbStatus = """
BridgePlay-ForDualSense Daemon (PID 11810)
  Controller:      DualSense
  Transport:       USB (Daemon 0-prebuffer 4ch Quadraphonic)
  Battery:         100% (charging)
  3.5mm Jack:      headset=no, mic=no
  Active Game:     none
  Audio Config:    vol=100 preamp=4 hapGain=1 trigRed=0 usbMode=daemon btSpk=bt_experimental
  BT Spk Output:   MacBook Pro Speakers (System Default) (pref="default")
  Packet Stats:    usb02=3 bt31=5 bt32=0 bt33=0 bt36=0 bt39=0 dedup=0
"""
let btStatus = """
BridgePlay-ForDualSense Daemon (PID 12782)
  Controller:      DualSense Edge
  Transport:       BT_HID
  Battery:         85%
  3.5mm Jack:      headset=YES, mic=no
  Active Game:     Hades.exe (PID 4242)
  Audio Config:    vol=60 preamp=2 hapGain=0.5 trigRed=4 usbMode=direct btSpk=auto
"""
let offStatus = """
BridgePlay-ForDualSense Daemon (PID 1)
  Controller:      Disconnected
  Transport:       NONE
  Battery:         0%
"""
let profileList = """
Built-in profiles:
  default  - project defaults
  subtle  (current)  - half-strength haptics
  strong  - 1.5x haptics
Your profiles:
  my-game  - haptics_gain=0.50 trigger_reduction=0 speaker_volume=100 speaker_preamp=4
Current: haptics_gain=0.50 trigger_reduction=0 speaker_volume=100 speaker_preamp=4
"""
let noUserProfiles = """
Built-in profiles:
  default  (current)  - project defaults
Your profiles:
  (none; create one with: bpds profile save <name>)
Current: haptics_gain=1.00 trigger_reduction=0 speaker_volume=100 speaker_preamp=4
"""

var failures = 0
func check(_ cond: Bool, _ msg: String, line: Int = #line) {
    if !cond { print("FAIL (line \(line)): \(msg)"); failures += 1 }
}

let usb = StatusParser.parseStatus(usbStatus)!
check(usb.connected && usb.controller == "DualSense", "usb controller")
check(usb.transport == "USB", "usb transport")
check(usb.batteryPercent == 100 && usb.charging, "usb battery")
check(!usb.headsetPlugged && usb.game == nil, "usb jack/game")
check(usb.settings["hapGain"] == "1" && usb.settings["usbMode"] == "daemon" && usb.settings["trigRed"] == "0", "usb settings")

let bt = StatusParser.parseStatus(btStatus)!
check(bt.controller == "DualSense Edge" && bt.transport == "Bluetooth", "bt transport")
check(bt.batteryPercent == 85 && !bt.charging, "bt battery")
check(bt.headsetPlugged, "bt headset")
check(bt.game == "Hades.exe (PID 4242)", "game string")
check(bt.settings["hapGain"] == "0.5" && bt.settings["trigRed"] == "4", "bt settings")

let off = StatusParser.parseStatus(offStatus)!
check(!off.connected && off.transport == "" && off.batteryPercent == nil && !off.charging, "disconnected clears fields")

check(StatusParser.parseStatus("garbage") == nil, "non-status text rejected")
check(StatusParser.parseStatus("") == nil, "empty rejected")
let extra = StatusParser.parseStatus(usbStatus + "\n  Future Line:     whatever: with colon\n")!
check(extra == usb, "unknown lines ignored")

check(StatusParser.isUnknownCommand("Unknown command: profile\n"), "unknown command detected")
check(!StatusParser.isUnknownCommand("Built-in profiles:\n"), "known command not flagged")

let profiles = StatusParser.parseProfiles(profileList)
check(profiles.map(\.name) == ["default", "subtle", "strong", "my-game"], "profile names \(profiles.map(\.name))")
check(profiles.filter(\.isCurrent).map(\.name) == ["subtle"], "current profile")
check(profiles.first { $0.name == "my-game" }?.isBuiltin == false, "user profile not builtin")
check(profiles.first { $0.name == "default" }?.isBuiltin == true, "builtin flag")
let none = StatusParser.parseProfiles(noUserProfiles)
check(none.map(\.name) == ["default"] && none[0].isCurrent, "no user profiles, placeholder skipped")
check(StatusParser.parseProfiles("Unknown command: profile\n").isEmpty, "unknown yields empty")

check(LoginItemText.toggleIsOn(.enabled), "enabled is on")
check(LoginItemText.toggleIsOn(.requiresApproval), "pending approval shows on")
check(!LoginItemText.toggleIsOn(.notRegistered), "not registered is off")
check(!LoginItemText.toggleIsOn(.unavailable), "unavailable is off")
check(LoginItemText.describe(.enabled) == "enabled", "describe enabled")
check(LoginItemText.describe(.notRegistered) == "disabled", "describe disabled")
check(LoginItemText.describe(.requiresApproval).contains("System Settings"), "describe approval")
check(LoginItemText.describe(.unavailable).contains("--install"), "describe unavailable hints at --install")

// Client against a missing socket reports notRunning (path is fixed; only meaningful when daemon is down,
// so just verify it either connects or throws the expected error type).
do { _ = try DaemonClient().send("status") } catch DaemonError.notRunning { } catch { check(false, "unexpected error \(error)") }

if failures == 0 { print("PASS: app parser tests") } else { print("\(failures) failure(s)"); exit(1) }
