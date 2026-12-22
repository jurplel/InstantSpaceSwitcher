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
/// macOS also activates apps as a side effect of a Space change: one that is
/// visible on the new Space, or Finder if that is an empty desktop. Following it
/// is a no-op -- provided the question is asked once the change is complete.
/// Nothing here waits for a guessed amount of time. Every decision either reads
/// the settled state or is held until the event that settles it:
///
/// - The Dock is mid-switch: wait for its reply (iss_sync_with_dock).
/// - A switch is on its way or not announced yet, or the Space of a full-screen
///   app that quit is closing: hold until macOS announces the Space change.
/// - Mission Control or App Exposé is open, where macOS does the switching:
///   hold until it closes.
///
/// In case that event never comes, a held follow is looked at again; see
/// watchForSilence. ISS itself makes sure that its switches happen.
///
/// A held follow is dropped once the user switches Space themselves: they have
/// moved on. All displays count, and the pointer stays where it is.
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
    /// To tell whether the user has switched Space since.
    let userSwitches = iss_user_switch_count()
  }

  private let focusObserver = FocusedWindowObserver()
  private var isEnabled = false
  private var observers: [Any] = []

  /// Waiting for the event that settles the state it depends on.
  private var held: Candidate?
  private var silenceCheck: DispatchWorkItem?
  /// The active app if it had no window anywhere yet when it was activated.
  private var windowlessPid: pid_t?
  /// The current Space of each display when macOS last announced a change.
  private var announcedSpaces: [String: UInt64] = [:]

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
          self?.announcedSpaces = Self.currentSpaces()
          self?.reconsider()
        }
      },
      NotificationCenter.default.addObserver(
        forName: NSApplication.didChangeScreenParametersNotification, object: nil, queue: .main
      ) { [weak self] _ in
        // A display that comes or goes changes Spaces without announcing it.
        MainActor.assumeIsolated {
          self?.announcedSpaces = Self.currentSpaces()
          self?.reconsider()
        }
      },
    ]
    announcedSpaces = Self.currentSpaces()

    if let app = NSWorkspace.shared.frontmostApplication {
      focusObserver.retarget(app)
    }
  }

  private func stop() {
    observers.forEach(NSWorkspace.shared.notificationCenter.removeObserver)
    observers.forEach(NotificationCenter.default.removeObserver)
    observers = []
    focusObserver.teardown()
    forgetCandidate()
    windowlessPid = nil
  }

  private func activated(_ app: NSRunningApplication) {
    let pid = app.processIdentifier
    forgetCandidate()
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
    forgetCandidate()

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
    if iss_is_full_screen_space_closing() {
      hold(candidate, "a full-screen Space is closing")
      return
    }
    if isSwitchUnderWay() {
      hold(candidate, "a switch is under way")
      watchForSilence()
      return
    }

    let found: Bool
    switch candidate.target {
    case .app:
      found = !isFinderShowingDesktop(candidate.pid) && iss_switch_to_app(candidate.pid)
      windowlessPid = found ? nil : candidate.pid
      DebugLog.log("app \(candidate.pid): \(found ? "on its Space" : "no window to follow")")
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

  private func forgetCandidate() {
    held = nil
    silenceCheck?.cancel()
    silenceCheck = nil
  }

  /// macOS announces every Space change, but not one that never happened, nor
  /// always one that comes with a display. Once nothing moves, that is settled.
  private func watchForSilence() {
    let before = Self.currentSpaces()
    let check = DispatchWorkItem { [weak self] in
      MainActor.assumeIsolated {
        guard let self, self.held != nil else { return }
        let now = Self.currentSpaces()
        guard now == before, !iss_is_switch_pending() else {
          self.watchForSilence()
          return
        }
        DebugLog.log("no Space change was announced")
        self.announcedSpaces = now
        self.reconsider()
      }
    }
    silenceCheck = check
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.25, execute: check)
  }

  private func hold(_ candidate: Candidate, _ reason: String) {
    DebugLog.log("holding \(candidate.pid): \(reason)")
    held = candidate
  }

  /// The state a held candidate was waiting for may have settled.
  private func reconsider() {
    guard let candidate = held else { return }
    held = nil
    guard candidate.userSwitches == iss_user_switch_count(),
      NSWorkspace.shared.frontmostApplication?.processIdentifier == candidate.pid
    else {
      DebugLog.log("dropping \(candidate.pid): no longer wanted")
      return
    }
    consider(candidate)
  }

  /// Whether a switch of ours has yet to happen, or a display already shows
  /// another Space than macOS last announced. Until the announcement it is not
  /// settled which app the change activates, nor what Finder shows.
  private func isSwitchUnderWay() -> Bool {
    iss_is_switch_pending()
      || Self.currentSpaces().contains { display, space in
        announcedSpaces[display].map { $0 != space } ?? false
      }
  }

  private static func currentSpaces() -> [String: UInt64] {
    ISSSpaceInfo.all().reduce(into: [:]) { $0[$1.display] = $1.currentSpace }
  }

  /// Finder is also active when it only shows the desktop: after a click on it,
  /// or a switch to an empty Space. It may have a window on another Space, but
  /// then does not report that one as focused.
  private func isFinderShowingDesktop(_ pid: pid_t) -> Bool {
    guard
      NSRunningApplication(processIdentifier: pid)?.bundleIdentifier == "com.apple.finder"
    else { return false }
    let finder = AXUIElementCreateApplication(pid)
    var focused: CFTypeRef?
    var role: CFTypeRef?
    guard
      AXUIElementCopyAttributeValue(finder, kAXFocusedWindowAttribute as CFString, &focused)
        == .success,
      let focused, CFGetTypeID(focused) == AXUIElementGetTypeID(),
      AXUIElementCopyAttributeValue(
        focused as! AXUIElement, kAXRoleAttribute as CFString, &role) == .success
    else { return true }
    return role as? String != kAXWindowRole
  }
}
