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
  /// Called with the AX element of the newly focused window.
  var onFocusedWindow: ((AXUIElement) -> Void)?

  private var observer: AXObserver?
  private var appElement: AXUIElement?
  private var observedPid: pid_t = 0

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
    guard AXObserverAddNotification(
      created, app, kAXFocusedWindowChangedNotification as CFString, refcon) == .success
    else {
      return
    }

    CFRunLoopAddSource(
      CFRunLoopGetMain(), AXObserverGetRunLoopSource(created), .defaultMode)
    observer = created
    appElement = app
    observedPid = pid
  }

  func teardown() {
    if let observer {
      if let appElement {
        AXObserverRemoveNotification(
          observer, appElement, kAXFocusedWindowChangedNotification as CFString)
      }
      CFRunLoopSourceInvalidate(AXObserverGetRunLoopSource(observer))
    }
    observer = nil
    appElement = nil
    observedPid = 0
  }
}
