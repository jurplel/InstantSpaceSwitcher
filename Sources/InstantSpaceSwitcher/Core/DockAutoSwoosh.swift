import Foundation

/// Manages the Dock's `workspaces-auto-swoosh` preference, which controls
/// whether macOS itself switches space when an application is activated.
///
/// The follow-app-activation feature needs it OFF: with it on, the Dock's own
/// animated transition races the instant synthetic switch (the failure mode
/// that sank earlier attempts at Cmd-Tab support). ISS remembers the value it
/// found so disabling the feature restores the user's original setting.
enum DockAutoSwoosh {
  private static let dockDomain = "com.apple.dock" as CFString
  private static let dockKey = "workspaces-auto-swoosh" as CFString
  /// ISS-side memory of the value found before disabling: "unset" | "true" | "false".
  private static let priorKey = "priorAutoSwooshValue"

  /// The Dock preference as currently stored; nil when unset (macOS default,
  /// which behaves as true).
  static func currentValue() -> Bool? {
    guard let value = CFPreferencesCopyAppValue(dockKey, dockDomain) else {
      return nil
    }
    return (value as? NSNumber)?.boolValue
  }

  /// Turns the Dock behavior off, remembering what it was for restorePrior().
  static func disableRememberingPrior() {
    // Never overwrite an existing memory: if a crash or relaunch left the
    // feature mid-enabled, the recorded value is the user's, ours is not.
    if UserDefaults.standard.string(forKey: priorKey) == nil {
      let prior: String
      switch currentValue() {
      case .none: prior = "unset"
      case .some(true): prior = "true"
      case .some(false): prior = "false"
      }
      UserDefaults.standard.set(prior, forKey: priorKey)
    }
    write(false)
  }

  /// Restores the value recorded by disableRememberingPrior().
  static func restorePrior() {
    switch UserDefaults.standard.string(forKey: priorKey) {
    case "true": write(true)
    case "false": write(false)
    default: write(nil)  // was unset -> remove the key entirely
    }
    UserDefaults.standard.removeObject(forKey: priorKey)
  }

  /// Launch-time guard while the feature is enabled: re-assert off if some
  /// other tool or a Dock reset re-enabled it. Skips the Dock restart when
  /// the value is already correct, so ordinary launches touch nothing.
  /// Also records the prior value when none is stored yet (e.g. the
  /// preference was seeded from outside the settings UI), so a later
  /// disable still restores the user's original setting.
  static func reassertDisabledIfNeeded() {
    disableRememberingPrior()
  }

  private static func write(_ value: Bool?) {
    guard currentValue() != value else { return }
    CFPreferencesSetAppValue(dockKey, value.map { $0 ? kCFBooleanTrue : kCFBooleanFalse }, dockDomain)
    // The relaunched Dock reads through cfprefsd; the write must be fully
    // synchronized before the restart or the old value can win.
    CFPreferencesAppSynchronize(dockDomain)

    // macOS 27 can silently drop cross-application preference writes from
    // this process while accepting them from a shell. Verify the write took;
    // fall back to defaults(1), then verify again -- a toggle that cannot
    // deliver must not pretend it did.
    if currentValue() != value {
      runDefaults(value)
      CFPreferencesAppSynchronize(dockDomain)
    }
    guard currentValue() == value else {
      NSLog("ISS: unable to change com.apple.dock %@ (blocked by the OS?); run manually: %@",
            dockKey as String, value == nil
              ? "defaults delete com.apple.dock workspaces-auto-swoosh && killall Dock"
              : "defaults write com.apple.dock workspaces-auto-swoosh -bool \(value!) && killall Dock")
      return
    }
    restartDock()
  }

  private static func runDefaults(_ value: Bool?) {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/defaults")
    if let value {
      process.arguments = ["write", "com.apple.dock", dockKey as String, "-bool", value ? "true" : "false"]
    } else {
      process.arguments = ["delete", "com.apple.dock", dockKey as String]
    }
    try? process.run()
    process.waitUntilExit()
  }

  private static func restartDock() {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/killall")
    process.arguments = ["Dock"]
    try? process.run()
  }
}
