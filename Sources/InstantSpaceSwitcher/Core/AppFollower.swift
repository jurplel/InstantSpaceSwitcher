import AppKit
import ApplicationServices
import ISS

/// Follows the active app to its Space: Cmd-Tab, Dock clicks, and windows that
/// come to the front on another Space.
///
/// Only meaningful with the Dock's workspaces-auto-swoosh off, which the
/// settings toggle manages; macOS then activates apps without switching Space,
/// and this fills the gap instantly.
///
/// macOS also activates apps as a side effect of Space changes it makes itself.
/// Such an app is by definition visible on the new Space, so following it is a
/// no-op -- provided the question is asked once the change is complete. Nothing
/// here waits for a guessed amount of time. Every decision either reads the
/// settled state or is held until the event that settles it:
///
/// - The Dock is mid-switch: wait for its reply (iss_sync_with_dock).
/// - Our own switch is still on its way, or the Space of a full-screen app that
///   quit is closing: hold until macOS reports the Space change.
/// - Mission Control or App Exposé is open, where macOS does the switching:
///   hold until it closes.
///
/// Failures are silent: activation is ambient, unlike a deliberate hotkey press.
@MainActor
final class AppFollower {
  /// Called after following, so the menu bar and last-Space hotkey stay right.
  var onFollow: (() -> Void)?

  private enum Target {
    case app
    case window(AXUIElement)
  }

  private struct Candidate {
    let pid: pid_t
    let target: Target
  }

  private let focusObserver = FocusedWindowObserver()
  private var isEnabled = false
  private var observers: [Any] = []

  private var activePid: pid_t = 0
  /// The app that was active before; its Space may be the one closing.
  private var previousPid: pid_t = 0
  /// Waiting for the event that settles the state it depends on.
  private var held: Candidate?
  /// The active app if it had no window anywhere yet when it was activated.
  private var windowlessPid: pid_t?

  func setEnabled(_ enabled: Bool) {
    guard enabled != isEnabled else { return }
    isEnabled = enabled
    if enabled {
      start()
    } else {
      stop()
    }
  }

  private func start() {
    focusObserver.onFocusedWindow = { [weak self] element, pid in
      self?.consider(Candidate(pid: pid, target: .window(element)))
    }
    focusObserver.onAttached = { [weak self] pid in
      // A launching app has no windows when it is activated; by now it does.
      guard let self, self.windowlessPid == pid else { return }
      self.consider(Candidate(pid: pid, target: .app))
    }

    let center = NSWorkspace.shared.notificationCenter
    observers = [
      center.addObserver(
        forName: NSWorkspace.didActivateApplicationNotification, object: nil, queue: .main
      ) { [weak self] notification in
        let app =
          notification.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
        MainActor.assumeIsolated {
          if let app { self?.activated(app) }
        }
      },
      center.addObserver(
        forName: NSWorkspace.activeSpaceDidChangeNotification, object: nil, queue: .main
      ) { [weak self] _ in
        MainActor.assumeIsolated {
          iss_reset_predictions()
          self?.reconsider()
        }
      },
    ]

    if let app = NSWorkspace.shared.frontmostApplication {
      activePid = app.processIdentifier
      focusObserver.retarget(app)
    }
  }

  private func stop() {
    observers.forEach(NSWorkspace.shared.notificationCenter.removeObserver)
    observers = []
    focusObserver.teardown()
    held = nil
    windowlessPid = nil
  }

  private func activated(_ app: NSRunningApplication) {
    let pid = app.processIdentifier
    if pid != activePid {
      previousPid = activePid
      activePid = pid
    }
    held = nil
    windowlessPid = nil

    // Observe every app, accessory ones included: their window-level events (a
    // status-item app opening its main window) are what activation cannot see.
    focusObserver.retarget(app)

    // Follow only regular apps. Cmd-Tab does not list accessory apps and they
    // have no Dock icon, so activating one is a status-item click whose popover
    // opens right here; its parked windows must not pull the user away.
    if app.activationPolicy == .regular {
      consider(Candidate(pid: pid, target: .app))
    }
  }

  private func consider(_ candidate: Candidate) {
    guard isEnabled, candidate.pid != ProcessInfo.processInfo.processIdentifier else { return }
    held = nil

    iss_sync_with_dock()

    if iss_is_overlay_open() {
      hold(candidate, "Mission Control is open")
      let context = Unmanaged.passUnretained(self).toOpaque()
      _ = iss_notify_when_overlay_closes(
        { context in
          guard let context else { return }
          let follower = Unmanaged<AppFollower>.fromOpaque(context).takeUnretainedValue()
          MainActor.assumeIsolated { follower.reconsider() }
        }, context)
      return
    }
    if iss_is_full_screen_space_closing(previousPid) {
      hold(candidate, "a full-screen Space is closing")
      return
    }
    if iss_is_switch_pending() {
      hold(candidate, "a switch is under way")
      return
    }

    let found: Bool
    switch candidate.target {
    case .app:
      found = iss_switch_to_app(candidate.pid)
      windowlessPid = found ? nil : candidate.pid
      DebugLog.log("app \(candidate.pid): \(found ? "on its Space" : "no window yet")")
    case .window(let element):
      var windowId: UInt32 = 0
      found =
        iss_window_id_for_ax_element(
          UnsafeRawPointer(Unmanaged.passUnretained(element).toOpaque()), &windowId)
        && iss_switch_to_window(windowId)
      DebugLog.log("window \(windowId) of \(candidate.pid): \(found ? "on its Space" : "not on any Space")")
    }
    if found { onFollow?() }
  }

  private func hold(_ candidate: Candidate, _ reason: String) {
    DebugLog.log("holding \(candidate.pid): \(reason)")
    held = candidate
  }

  /// The state a held candidate was waiting for may have settled.
  private func reconsider() {
    guard let candidate = held else { return }
    held = nil
    guard NSWorkspace.shared.frontmostApplication?.processIdentifier == candidate.pid else { return }
    consider(candidate)
  }
}
