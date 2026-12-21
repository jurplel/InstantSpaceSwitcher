import AppKit
import ApplicationServices
import ISS

/// Watches the frontmost application's focused window through an AXObserver.
///
/// App-activation notifications cannot see two things: an already-active app
/// ordering a window front (e.g. a status-item app's "Open ..." command), and
/// focus moving between one app's windows on different spaces. Both arrive
/// here as kAXFocusedWindowChanged events -- the same window-level signal the
/// Dock's native auto-swoosh acts on.
///
/// Attaching and detaching happen in the background, because both block until
/// the app answers, and one that is busy launching or frozen may take a while.
/// The run-loop source lives on the main run loop, so callbacks arrive on the
/// main thread.
@MainActor
final class FocusedWindowObserver {
  /// Called with the AX element of the newly focused (or created) window.
  var onFocusedWindow: ((AXUIElement, pid_t) -> Void)?

  /// Called once the app is being observed, and hence is up and running.
  var onAttached: ((pid_t) -> Void)?

  /// Both are needed: some apps do not emit a focus *change* for their first
  /// window (creation is not a change), so kAXWindowCreated fills the gap of
  /// e.g. a status-item app opening its main window from scratch.
  private nonisolated static let notifications = [
    kAXFocusedWindowChangedNotification,
    kAXWindowCreatedNotification,
  ]

  /// Concurrent, so an app that does not answer only holds up itself.
  private static let queue = DispatchQueue(
    label: "InstantSpaceSwitcher.focus", qos: .userInitiated, attributes: .concurrent)

  /// The app to observe, which may still be attaching.
  private var target: NSRunningApplication?
  private var launchObservation: NSKeyValueObservation?
  private var attachment: Attachment?

  /// Focus an accessory app is already known to have; see focusChanged.
  private var knownFocus: UInt32 = 0

  /// What attaching in the background produces.
  private struct Attachment: @unchecked Sendable {
    let observer: AXObserver
    let app: AXUIElement
    let focusedWindow: UInt32
  }

  /// Points the observer at an application. No-ops when already observing it.
  func retarget(_ app: NSRunningApplication) {
    guard app.processIdentifier > 0, app.processIdentifier != target?.processIdentifier else {
      return
    }
    teardown()
    target = app
    attach(to: app, waitForLaunch: true)
  }

  func teardown() {
    launchObservation = nil
    if let attachment {
      CFRunLoopSourceInvalidate(AXObserverGetRunLoopSource(attachment.observer))
      // Detaching blocks on the app just as attaching does.
      Self.queue.async {
        for notification in Self.notifications {
          AXObserverRemoveNotification(
            attachment.observer, attachment.app, notification as CFString)
        }
      }
    }
    attachment = nil
    target = nil
    knownFocus = 0
  }

  private func attach(to app: NSRunningApplication, waitForLaunch: Bool) {
    let pid = app.processIdentifier
    let refcon = UInt(bitPattern: Unmanaged.passUnretained(self).toOpaque())
    Self.queue.async { [weak self] in
      let result = Self.connect(to: pid, refcon: refcon)
      DispatchQueue.main.async {
        MainActor.assumeIsolated {
          // Another app may have become active in the meantime.
          guard let self, self.target?.processIdentifier == pid else { return }
          if let result {
            self.finish(result, pid: pid)
          } else if waitForLaunch {
            self.attachOnceLaunched(app)
          } else {
            DebugLog.log("cannot observe \(pid)")
          }
        }
      }
    }
  }

  /// An app that is still launching refuses at once; macOS announces when it is
  /// ready to be asked again. One that had finished by now is asked right away.
  private func attachOnceLaunched(_ app: NSRunningApplication) {
    launchObservation = app.observe(\.isFinishedLaunching, options: [.initial, .new]) {
      [weak self] app, _ in
      guard app.isFinishedLaunching else { return }
      DispatchQueue.main.async {
        MainActor.assumeIsolated {
          guard let self, self.launchObservation != nil,
            self.target?.processIdentifier == app.processIdentifier
          else { return }
          self.launchObservation = nil
          self.attach(to: app, waitForLaunch: false)
        }
      }
    }
  }

  private func finish(_ result: Attachment, pid: pid_t) {
    attachment = result
    knownFocus = result.focusedWindow
    CFRunLoopAddSource(
      CFRunLoopGetMain(), AXObserverGetRunLoopSource(result.observer), .defaultMode)
    DebugLog.log("observing \(pid)")
    onAttached?(pid)
  }

  /// Runs in the background; blocks until the app answers.
  private nonisolated static func connect(to pid: pid_t, refcon: UInt) -> Attachment? {
    let callback: AXObserverCallback = { _, element, _, refcon in
      guard let refcon else { return }
      let this = Unmanaged<FocusedWindowObserver>.fromOpaque(refcon).takeUnretainedValue()
      // The run-loop source is registered on the main run loop.
      MainActor.assumeIsolated {
        this.focusChanged(to: element)
      }
    }
    var created: AXObserver?
    guard AXObserverCreate(pid, callback, &created) == .success, let created else { return nil }

    let app = AXUIElementCreateApplication(pid)
    AXUIElementSetMessagingTimeout(app, 30)
    let context = UnsafeMutableRawPointer(bitPattern: refcon)
    // Focus-changed is the essential one; window-created is best-effort
    // (a few apps never emit it).
    guard AXObserverAddNotification(created, app, notifications[0] as CFString, context) == .success else {
      return nil
    }
    _ = AXObserverAddNotification(created, app, notifications[1] as CFString, context)

    var focused: UInt32 = 0
    var value: CFTypeRef?
    if AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute as CFString, &value) == .success,
      let value, CFGetTypeID(value) == AXUIElementGetTypeID() {
      _ = iss_window_id_for_ax_element(
        UnsafeRawPointer(Unmanaged.passUnretained(value).toOpaque()), &focused)
    }
    return Attachment(observer: created, app: app, focusedWindow: focused)
  }

  /// Passes on focus changes, except an accessory app reporting the window it
  /// already had. That is just where some parked window happens to live -- a
  /// window switcher's preferences, a status-item app's hidden panel -- and
  /// following it would pull the user away in the middle of using an overlay.
  private func focusChanged(to element: AXUIElement) {
    guard let target else { return }
    if target.activationPolicy != .regular {
      var window: UInt32 = 0
      _ = iss_window_id_for_ax_element(
        UnsafeRawPointer(Unmanaged.passUnretained(element).toOpaque()), &window)
      if window != 0, window == knownFocus {
        DebugLog.log("window \(window) of \(target.processIdentifier): already had focus")
        return
      }
      knownFocus = window
    }
    onFocusedWindow?(element, target.processIdentifier)
  }
}
