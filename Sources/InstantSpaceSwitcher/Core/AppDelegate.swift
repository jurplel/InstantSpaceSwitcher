import AppKit
import ApplicationServices
import Combine
import ISS

/// Opt-in diagnostic log of follow decisions, written to /tmp/iss-debug.log.
///
/// Off unless the `debugLogging` default is set, and read once at launch so a
/// disabled log costs a single boolean test per decision:
///
///     defaults write com.interversehq.InstantSpaceSwitcher debugLogging -bool true
///
/// Useful when following does something unexpected: every decision records
/// which rule allowed or blocked it.
enum DebugLog {
  private nonisolated(unsafe) static var handle: FileHandle?

  /// Opens the log if the default is set. Call once at startup.
  static func startIfEnabled() {
    guard UserDefaults.standard.bool(forKey: "debugLogging") else { return }
    let path = "/tmp/iss-debug.log"
    if !FileManager.default.fileExists(atPath: path) {
      FileManager.default.createFile(atPath: path, contents: nil)
    }
    handle = FileHandle(forWritingAtPath: path)
    handle?.seekToEndOfFile()
  }

  static func log(_ message: @autoclosure () -> String) {
    guard let handle else { return }
    let stamp = ISO8601DateFormatter().string(from: Date())
    if let data = "\(stamp) \(message())\n".data(using: .utf8) {
      handle.write(data)
    }
  }
}

/// When ISS last initiated a space switch itself./// When ISS last initiated a space switch itself. Written from the C switch
/// callback (which cannot capture state) and read by the space-change
/// observer; both run on the main thread.
private enum SelfSwitchClock {
  nonisolated(unsafe) static var last: Date = .distantPast
}

/// When a space change ISS did NOT initiate was last observed. App
/// activations that arrive just after one are side-effects of that switch
/// (the newly revealed app becoming frontmost), not user intent -- and CGS
/// still reports the pre-switch space, so following them computes a relative
/// move from a stale base and overshoots.
private enum ExternalSwitchClock {
  nonisolated(unsafe) static var last: Date = .distantPast
}

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
  private let menuBarController = MenuBarController()
  private let hotkeyStore = HotkeyStore.shared
  private lazy var preferencesWindowController = PreferencesWindowController()
  private var currentSpaceIndex: UInt32?
  private var lastSpaceIndex: UInt32?
  private var cancellables = Set<AnyCancellable>()
  private var spaceChangeObserver: Any?
  private var appActivationObserver: Any?
  private var followAppActivation = false
  private let focusObserver = FocusedWindowObserver()
  private var focusRetry: DispatchWorkItem?

  func applicationWillFinishLaunching(_ notification: Notification) {
    NSAppleEventManager.shared().setEventHandler(
      self,
      andSelector: #selector(handleReopen),
      forEventClass: kCoreEventClass,
      andEventID: kAEReopenApplication
    )
  }

  @objc private func handleReopen(_ event: NSAppleEventDescriptor, withReplyEvent replyEvent: NSAppleEventDescriptor) {
    preferencesWindowController.present()
  }

  func applicationDidFinishLaunching(_ notification: Notification) {
    ensureAccessibilityPermission()

    if !iss_init() {
      print("Failed to initialize ISS event tap")
      retryIssInit()
    }

    if UserDefaults.standard.bool(forKey: "swipeOverride") {
      iss_set_swipe_override(true)
    }

    let gestureSpeed = UserDefaults.standard.double(forKey: "gestureSpeed")
    if gestureSpeed > 0 {
      iss_set_gesture_speed(gestureSpeed)
    }

    if UserDefaults.standard.object(forKey: "overlayDetectionEnabled") as? Bool ?? true {
      iss_set_overlay_detection_enabled(true)
    }

    DebugLog.startIfEnabled()
    followAppActivation = UserDefaults.standard.bool(forKey: "followAppActivation")
    focusObserver.onFocusedWindow = { [weak self] element in
      self?.followFocusedWindow(element)
    }
    if followAppActivation {
      DockAutoSwoosh.reassertDisabledIfNeeded()
      if let frontmost = NSWorkspace.shared.frontmostApplication {
        focusObserver.retarget(pid: frontmost.processIdentifier)
      }
    }

    iss_set_switch_callback { newSpaceIndex in
      SelfSwitchClock.last = Date()
      DispatchQueue.main.async {
        OSDWindow.shared.show(message: "\(newSpaceIndex + 1)")
      }
    }

    setupMainMenu()
    menuBarController.delegate = self
    menuBarController.setup()

    if UserDefaults.standard.bool(forKey: "hideMenuBarIcon") {
      menuBarController.setIconVisible(false)
    }

    bindHotkeys()
    observeSpaceChanges()
    observeAppActivation()
    refreshSpaceInfo()

    if let appIcon = Bundle.main.image(forResource: "ISS") ?? NSImage(named: "ISS") {
      NSApp.applicationIconImage = appIcon
    }
  }

  func applicationWillTerminate(_ notification: Notification) {
    iss_destroy()
    stopObservingSpaceChanges()
    stopObservingAppActivation()
  }

  private func retryIssInit() {
    guard !iss_init() else { return }
    DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { [weak self] in
      self?.retryIssInit()
    }
  }

  private func ensureAccessibilityPermission() {
    guard !AXIsProcessTrusted() else { return }

    if let bundleId = Bundle.main.bundleIdentifier {
      let task = Process()
      task.executableURL = URL(fileURLWithPath: "/usr/bin/tccutil")
      task.arguments = ["reset", "Accessibility", bundleId]
      try? task.run()
      task.waitUntilExit()
    }

    let promptKey = kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String
    let options = [promptKey: true] as CFDictionary
    _ = AXIsProcessTrustedWithOptions(options)
  }

  private func setupMainMenu() {
    let mainMenu = NSMenu()

    // App menu
    let appMenuItem = NSMenuItem()
    mainMenu.addItem(appMenuItem)

    let appMenu = NSMenu(title: Constants.appName)
    appMenuItem.submenu = appMenu

    let aboutItem = NSMenuItem(
      title: "About", action: #selector(openAbout(_:)), keyEquivalent: "")
    aboutItem.target = self
    aboutItem.image = NSImage(systemSymbolName: "info.circle", accessibilityDescription: nil)
    appMenu.addItem(aboutItem)

    appMenu.addItem(NSMenuItem.separator())

    let preferencesItem = NSMenuItem(
      title: "Settings…", action: #selector(openPreferences(_:)), keyEquivalent: ",")
    preferencesItem.target = self
    preferencesItem.image = NSImage(systemSymbolName: "gearshape", accessibilityDescription: nil)
    appMenu.addItem(preferencesItem)

    appMenu.addItem(NSMenuItem.separator())

    let servicesItem = NSMenuItem(title: "Services", action: nil, keyEquivalent: "")
    let servicesMenu = NSMenu()
    servicesItem.submenu = servicesMenu
    NSApp.servicesMenu = servicesMenu
    appMenu.addItem(servicesItem)

    appMenu.addItem(NSMenuItem.separator())

    let hideItem = NSMenuItem(
      title: "Hide \(Constants.appName)", action: #selector(NSApplication.hide(_:)),
      keyEquivalent: "h")
    hideItem.target = NSApp
    appMenu.addItem(hideItem)

    let hideOthersItem = NSMenuItem(
      title: "Hide Others", action: #selector(NSApplication.hideOtherApplications(_:)),
      keyEquivalent: "h")
    hideOthersItem.keyEquivalentModifierMask = [.command, .option]
    hideOthersItem.target = NSApp
    appMenu.addItem(hideOthersItem)

    let showAllItem = NSMenuItem(
      title: "Show All", action: #selector(NSApplication.unhideAllApplications(_:)),
      keyEquivalent: "")
    showAllItem.target = NSApp
    appMenu.addItem(showAllItem)

    appMenu.addItem(NSMenuItem.separator())

    let quitItem = NSMenuItem(
      title: "Quit", action: #selector(NSApplication.terminate(_:)),
      keyEquivalent: "q")
    quitItem.target = NSApp
    appMenu.addItem(quitItem)

    // File menu
    let fileMenuItem = NSMenuItem()
    mainMenu.addItem(fileMenuItem)

    let fileMenu = NSMenu(title: "File")
    fileMenuItem.submenu = fileMenu

    let closeItem = NSMenuItem(
      title: "Close Window", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
    fileMenu.addItem(closeItem)

    NSApp.mainMenu = mainMenu
  }

  @objc private func openPreferences(_ sender: Any?) {
    preferencesWindowController.present()
  }

  @objc private func openAbout(_ sender: Any?) {
    NSApp.activate(ignoringOtherApps: true)
    NSApp.orderFrontStandardAboutPanel(sender)
    // Ensure window comes to front if already open
    NSApp.windows.first(where: { $0.title.contains("About") })?.makeKeyAndOrderFront(nil)
  }

  private func bindHotkeys() {
    hotkeyStore.$leftHotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .left, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$rightHotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .right, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space1Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space1, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space2Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space2, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space3Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space3, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space4Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space4, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space5Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space5, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space6Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space6, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space7Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space7, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space8Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space8, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space9Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space9, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space10Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space10, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space11Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space11, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space12Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space12, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space13Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space13, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space14Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space14, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space15Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space15, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$space16Hotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .space16, combination: $0)
    }.store(in: &cancellables)
    hotkeyStore.$spaceLastSpaceHotkey.receive(on: RunLoop.main).sink { [weak self] in
      self?.registerHotkey(for: .lastSpace, combination: $0)
    }.store(in: &cancellables)

    hotkeyStore.$enabledStates.receive(on: RunLoop.main).sink { [weak self] _ in
      guard let self = self else { return }
      for identifier in HotkeyIdentifier.allCases {
        self.registerHotkey(
          for: identifier, combination: self.hotkeyStore.combination(for: identifier))
      }
    }.store(in: &cancellables)
  }

  func setMenuBarIconVisible(_ visible: Bool) {
    menuBarController.setIconVisible(visible)
  }

  func setFollowAppActivation(_ enabled: Bool) {
    followAppActivation = enabled
    if enabled {
      DockAutoSwoosh.disableRememberingPrior()
      if let frontmost = NSWorkspace.shared.frontmostApplication {
        focusObserver.retarget(pid: frontmost.processIdentifier)
      }
    } else {
      DockAutoSwoosh.restorePrior()
      focusObserver.teardown()
    }
  }

  func reregisterAllHotkeys() {
    for identifier in HotkeyIdentifier.allCases {
      let combination = hotkeyStore.combination(for: identifier)
      menuBarController.applyHotkey(combination, to: identifier)
      registerHotkey(for: identifier, combination: combination)
    }
  }

  private func registerHotkey(for identifier: HotkeyIdentifier, combination: HotkeyCombination) {
    menuBarController.applyHotkey(combination, to: identifier)

    guard hotkeyStore.isEnabled(identifier) else {
      HotKeyManager.shared.unregister(identifier: identifier)
      return
    }

    HotKeyManager.shared.register(identifier: identifier, combination: combination) { [weak self] in
      guard let self else { return }
      switch identifier {
      case .left:
        self.performSpaceSwitch(ISSDirectionLeft)
      case .right:
        self.performSpaceSwitch(ISSDirectionRight)
      case .space1:
        self.performSpaceSwitchToIndex(0)
      case .space2:
        self.performSpaceSwitchToIndex(1)
      case .space3:
        self.performSpaceSwitchToIndex(2)
      case .space4:
        self.performSpaceSwitchToIndex(3)
      case .space5:
        self.performSpaceSwitchToIndex(4)
      case .space6:
        self.performSpaceSwitchToIndex(5)
      case .space7:
        self.performSpaceSwitchToIndex(6)
      case .space8:
        self.performSpaceSwitchToIndex(7)
      case .space9:
        self.performSpaceSwitchToIndex(8)
      case .space10:
        self.performSpaceSwitchToIndex(9)
      case .space11:
        self.performSpaceSwitchToIndex(10)
      case .space12:
        self.performSpaceSwitchToIndex(11)
      case .space13:
        self.performSpaceSwitchToIndex(12)
      case .space14:
        self.performSpaceSwitchToIndex(13)
      case .space15:
        self.performSpaceSwitchToIndex(14)
      case .space16:
        self.performSpaceSwitchToIndex(15)
      case .lastSpace:
        self.performSpaceLastSpace()
      }
    }
  }

  private func performSpaceSwitch(_ direction: ISSDirection) {
    if !iss_switch(direction) {
      NSSound.beep()
      return
    }
    refreshSpaceInfo()
  }

  private func performSpaceSwitchToIndex(_ index: UInt32) {
    if !iss_switch_to_index(index) {
      NSSound.beep()
      return
    }
    refreshSpaceInfo()
  }

  private func performSpaceLastSpace() {
    guard let lastSpaceIndex, lastSpaceIndex != currentSpaceIndex else {
      NSSound.beep()
      return
    }

    performSpaceSwitchToIndex(lastSpaceIndex)
  }

  private func refreshSpaceInfo() {
    var info = ISSSpaceInfo()
    if iss_get_menubar_space_info(&info) {
      if currentSpaceIndex != info.currentIndex {
        lastSpaceIndex = currentSpaceIndex
        currentSpaceIndex = info.currentIndex
      }

      menuBarController.updateWithSpaceInfo(info)
    } else {
      menuBarController.updateWithSpaceInfo(nil)
    }
  }

  private func observeSpaceChanges() {
    stopObservingSpaceChanges()
    spaceChangeObserver = NSWorkspace.shared.notificationCenter.addObserver(
      forName: NSWorkspace.activeSpaceDidChangeNotification,
      object: nil,
      queue: .main
    ) { [weak self] _ in
      Task { @MainActor [weak self] in
        guard let self else { return }
        self.refreshSpaceInfo()
        // Reset predictions only for space changes ISS did not initiate.
        // Right after our own switch, CGS still reports the pre-switch space
        // for a while (it settles asynchronously); the prediction cache is
        // the fresher source then, and resetting it made a quick follow-up
        // switch resolve against the stale space and wrongly no-op.
        // Classify with ground truth, not timing alone: when another tool or
        // a Mission Control gesture is driving, the change is not ours even
        // if we also switched a moment ago. Misreading those as ours kept a
        // prediction cache that now points at the wrong space, which is what
        // sent follows cascading during a Mac Mouse Fix drag.
        let drivenByOthers = iss_recent_foreign_space_gesture(1.5)
          || iss_recent_mission_control_gesture(2.0)
        let ourOwn = !drivenByOthers
          && Date().timeIntervalSince(SelfSwitchClock.last) <= 1.5
        if !ourOwn {
          iss_reset_predictions()
          ExternalSwitchClock.last = Date()
        }
        self.menuBarController.scheduleRefresh(after: 0.2)
      }
    }
  }

  private func stopObservingSpaceChanges() {
    if let observer = spaceChangeObserver {
      NSWorkspace.shared.notificationCenter.removeObserver(observer)
      spaceChangeObserver = nil
    }
  }

  private func observeAppActivation() {
    stopObservingAppActivation()
    appActivationObserver = NSWorkspace.shared.notificationCenter.addObserver(
      forName: NSWorkspace.didActivateApplicationNotification,
      object: nil,
      queue: .main
    ) { [weak self] notification in
      // Extract what we need before hopping actors; Notification is not Sendable.
      // Only regular apps qualify: Cmd-Tab does not list accessory apps and
      // they have no Dock icon, so an accessory activation is a status-item
      // click (Mullvad, 1Password, ...) whose popover opens on the current
      // space -- following their parked windows would yank the user away.
      let activatedApp = notification.userInfo?[NSWorkspace.applicationUserInfoKey]
        as? NSRunningApplication
      let observedPid = activatedApp?.processIdentifier
      let activatedPid = activatedApp?.activationPolicy == .regular
        ? activatedApp?.processIdentifier : nil
      Task { @MainActor [weak self] in
        guard let self else { return }
        // The focus observer tracks every active app, accessory ones
        // included: their window-level events (a status-item app ordering
        // its main window front) are exactly what activation cannot see.
        if self.followAppActivation, let observedPid {
          self.focusObserver.retarget(pid: observedPid)
        }
        self.followAppActivationIfNeeded(activatedPid)
        self.menuBarController.scheduleRefresh(after: 0.1)
      }
    }
  }

  /// Jump to the activated app's space (Cmd-Tab, Dock clicks, other
  /// switchers). Only meaningful with the Dock's workspaces-auto-swoosh
  /// disabled, which the settings toggle manages; macOS then activates the
  /// app without switching, and this fills the gap instantly. Failures are
  /// silent: activation is ambient, unlike a deliberate hotkey press.
  /// Conditions under which neither follow path should act. Both paths infer
  /// user intent from signals macOS also emits for its own reasons, so each
  /// of these marks a window where that inference is unreliable.
  private func followIsSafeRightNow(_ reason: String) -> Bool {
    // A keystroke is deliberate user intent. The suppressions below all exist
    // for activations with no input behind them -- system churn, another
    // tool's space change, our own switch's aftermath -- so a recent keypress
    // overrides every one of them.
    if iss_keystroke_is_latest_intent(1.5) {
      DebugLog.log("\(reason) ALLOWED by keystroke-latest")
      return true
    }
    // Ground truth from the event tap: a vertical/Mission Control gesture just
    // happened, so the activation and focus churn that follows is the system's,
    // not the user's. Checked before the overlay heuristics because those are
    // calibrated per macOS release and fail silently when Apple moves Dock
    // window layers (they stopped matching on macOS 27).
    if iss_recent_mission_control_gesture(2.0) {
      DebugLog.log("\(reason) BLOCKED by mc-gesture")
      return false
    }
    // Another tool is driving space changes right now.
    if iss_recent_foreign_space_gesture(1.5) {
      DebugLog.log("\(reason) BLOCKED by foreign")
      return false
    }
    if iss_is_mission_control_active() || iss_is_expose_active() {
      DebugLog.log("\(reason) BLOCKED by overlay")
      return false
    }
    // Post-external-switch grace: see ExternalSwitchClock.
    if Date().timeIntervalSince(ExternalSwitchClock.last) < 2.0 {
      DebugLog.log("\(reason) BLOCKED by external-switch")
      return false
    }
    return true
  }

  private func followAppActivationIfNeeded(_ pid: pid_t?) {
    guard followAppActivation, let pid, pid != ProcessInfo.processInfo.processIdentifier else {
      return
    }
    guard followIsSafeRightNow("fastpath") else { return }
    if iss_switch_to_app(pid) {
      // Keep currentSpaceIndex/lastSpaceIndex coherent for the last-space
      // hotkey, mirroring the other switch paths.
      refreshSpaceInfo()
    }
  }

  /// Follows a newly focused window to its space -- the window-level signal
  /// that covers what app activation cannot: an already-active app ordering
  /// a window front, and focus moving between one app's windows that live on
  /// different spaces.
  private func followFocusedWindow(_ element: AXUIElement, isRetry: Bool = false) {
    guard followAppActivation else { return }
    guard followIsSafeRightNow("axfollow") else { return }

    // An accessory app's FIRST focused-window report after it activates is
    // just where some parked window happens to live -- a window switcher's
    // preferences window, a status-item app's hidden panel. Following it
    // yanks the user away mid-overlay (observed with AltTab). Real intents
    // from accessory apps (1Password's "Open" click) arrive well after
    // activation and still follow; regular apps are unaffected.
    if Date().timeIntervalSince(focusObserver.lastRetargetAt) < 0.5,
      let observedApp = NSRunningApplication(processIdentifier: focusObserver.observedPid),
      observedApp.activationPolicy != .regular {
      return
    }

    focusRetry?.cancel()
    focusRetry = nil

    var windowId: UInt32 = 0
    let resolved = iss_window_id_for_ax_element(
      UnsafeRawPointer(Unmanaged.passUnretained(element).toOpaque()), &windowId)
      && iss_switch_to_window(windowId)

    if resolved {
      refreshSpaceInfo()
      return
    }
    if isRetry { return }

    // A window that was just created can reach us before CGS has assigned it
    // to a space, resolving to nothing. Retry once against the app's
    // *then-current* focused window, but only if the user is still there.
    let observedPid = focusObserver.observedPid
    let retry = DispatchWorkItem { [weak self] in
      MainActor.assumeIsolated {
        guard let self,
          self.followAppActivation,
          NSWorkspace.shared.frontmostApplication?.processIdentifier == observedPid,
          let window = self.focusObserver.focusedWindowElement()
        else { return }
        self.followFocusedWindow(window, isRetry: true)
      }
    }
    focusRetry = retry
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.3, execute: retry)
  }

  private func stopObservingAppActivation() {
    if let observer = appActivationObserver {
      NSWorkspace.shared.notificationCenter.removeObserver(observer)
      appActivationObserver = nil
    }
  }

}

extension AppDelegate: MenuBarControllerDelegate {
  func menuBarControllerDidRequestSwitchLeft(_ controller: MenuBarController) {
    performSpaceSwitch(ISSDirectionLeft)
  }

  func menuBarControllerDidRequestSwitchRight(_ controller: MenuBarController) {
    performSpaceSwitch(ISSDirectionRight)
  }

  func menuBarControllerDidRequestPreferences(_ controller: MenuBarController) {
    preferencesWindowController.present()
  }

  func menuBarController(
    _ controller: MenuBarController, didRequestSwitchToSpaceAtIndex index: UInt32
  ) {
    if !iss_switch_to_index(index) {
      NSSound.beep()
    }
    controller.scheduleRefresh(after: 0.25)
  }

  func menuBarControllerDidRequestRefresh(_ controller: MenuBarController) {
    refreshSpaceInfo()
  }
}
