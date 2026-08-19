import AppKit
import ApplicationServices

/// Watches the frontmost application's focused window through an AXObserver.
///
/// App-activation notifications cannot see two things: an already-active app
/// ordering a window front (e.g. a status-item app's "Open ..." command), and
/// focus moving between one app's windows on different spaces. Both arrive
/// here as kAXFocusedWindowChanged events -- the same window-level signal the
/// Dock's native auto-swoosh acts on.
///
/// The observer is retargeted to whichever app is active and its run-loop
/// source lives on the main run loop, so callbacks arrive on the main thread.
@MainActor
final class FocusedWindowObserver {
  /// Called with the AX element of the newly focused (or created) window.
  var onFocusedWindow: ((AXUIElement) -> Void)?

  /// The pid currently being observed (0 when torn down).
  private(set) var observedPid: pid_t = 0

  /// When the observer last switched to a new app.
  private(set) var lastRetargetAt: Date = .distantPast

  /// Both are needed: some apps do not emit a focus *change* for their first
  /// window (creation is not a change), so kAXWindowCreated fills the gap of
  /// e.g. a status-item app opening its main window from scratch.
  private static let notifications: [CFString] = [
    kAXFocusedWindowChangedNotification as CFString,
    kAXWindowCreatedNotification as CFString,
  ]

  private var observer: AXObserver?
  private var appElement: AXUIElement?

  /// Points the observer at an application. No-ops when already observing it.
  func retarget(pid: pid_t) {
    guard pid > 0, pid != observedPid else { return }
    teardown()

    var created: AXObserver?
    let callback: AXObserverCallback = { _, element, _, refcon in
      guard let refcon else { return }
      let this = Unmanaged<FocusedWindowObserver>.fromOpaque(refcon).takeUnretainedValue()
      // The run-loop source is registered on the main run loop.
      MainActor.assumeIsolated {
        this.onFocusedWindow?(element)
      }
    }
    guard AXObserverCreate(pid, callback, &created) == .success, let created else {
      return
    }

    let app = AXUIElementCreateApplication(pid)
    let refcon = Unmanaged.passUnretained(self).toOpaque()
    // Focus-changed is the essential one; window-created is best-effort
    // (a few apps never emit it).
    guard AXObserverAddNotification(
      created, app, Self.notifications[0], refcon) == .success
    else {
      return
    }
    _ = AXObserverAddNotification(created, app, Self.notifications[1], refcon)

    CFRunLoopAddSource(
      CFRunLoopGetMain(), AXObserverGetRunLoopSource(created), .defaultMode)
    observer = created
    appElement = app
    observedPid = pid
    lastRetargetAt = Date()
  }

  func teardown() {
    if let observer {
      if let appElement {
        for notification in Self.notifications {
          AXObserverRemoveNotification(observer, appElement, notification)
        }
      }
      CFRunLoopSourceInvalidate(AXObserverGetRunLoopSource(observer))
    }
    observer = nil
    appElement = nil
    observedPid = 0
  }

  /// The observed app's focused window right now, queried fresh -- for
  /// retries after an event arrived before CGS had the window registered.
  func focusedWindowElement() -> AXUIElement? {
    guard let appElement else { return nil }
    var value: CFTypeRef?
    guard AXUIElementCopyAttributeValue(
      appElement, kAXFocusedWindowAttribute as CFString, &value) == .success
    else {
      return nil
    }
    guard let value, CFGetTypeID(value) == AXUIElementGetTypeID() else { return nil }
    return (value as! AXUIElement)
  }
}
