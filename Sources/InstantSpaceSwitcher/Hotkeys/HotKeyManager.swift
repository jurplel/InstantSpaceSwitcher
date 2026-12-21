import AppKit
import Carbon

/// Registers the global shortcuts.
///
/// Shortcuts go through Carbon's RegisterEventHotKey wherever it can express
/// them: the window server matches those itself, so they keep working while an
/// app holds Secure Input (password fields, a terminal's secure keyboard
/// entry), and ISS never sees the user's typing. An event tap sees nothing at
/// all under Secure Input.
///
/// Carbon cannot tell the left Option key from the right one, which matters
/// for shortcuts where right Option (AltGr) would type a character. Only those
/// use an event tap, and it exists only while one of them is registered.
class HotKeyManager {
  static let shared = HotKeyManager()

  private struct Registration {
    let id: UInt32
    var reference: EventHotKeyRef?
  }

  private struct TapEntry {
    let combination: HotkeyCombination
    let handler: () -> Void
  }

  // Carbon
  private var handlers: [UInt32: () -> Void] = [:]
  private var registrations: [HotkeyIdentifier: Registration] = [:]
  private var currentId: UInt32 = 1

  // Event tap
  private var tapEntries: [HotkeyIdentifier: TapEntry] = [:]
  private var eventTap: CFMachPort?
  private var runLoopSource: CFRunLoopSource?
  private var retryScheduled = false

  private init() {
    installEventHandler()
  }

  /// Whether a shortcut depends on which Option key is held.
  static func needsEventTap(_ combination: HotkeyCombination) -> Bool {
    if combination.optionKeyKind == .right { return true }
    let hasOption = combination.modifiers & UInt32(optionKey) != 0
    let hasCommandOrControl = combination.modifiers & UInt32(cmdKey | controlKey) != 0
    return hasOption && !hasCommandOrControl
  }

  func register(
    identifier: HotkeyIdentifier, combination: HotkeyCombination, handler: @escaping () -> Void
  ) {
    unregister(identifier: identifier)

    if Self.needsEventTap(combination) {
      tapEntries[identifier] = TapEntry(combination: combination, handler: handler)
      installEventTap()
      return
    }

    let id = currentId
    currentId &+= 1

    var hotKeyRef: EventHotKeyRef?
    let hotKeyID = EventHotKeyID(signature: 0x1111, id: id)
    let status = RegisterEventHotKey(
      combination.keyCode, combination.registrationModifiers, hotKeyID,
      GetEventDispatcherTarget(), 0, &hotKeyRef)

    guard status == noErr else {
      print("Failed to register hotkey for \(identifier) status=\(status)")
      return
    }

    handlers[id] = handler
    registrations[identifier] = Registration(id: id, reference: hotKeyRef)
  }

  func unregister(identifier: HotkeyIdentifier) {
    if tapEntries.removeValue(forKey: identifier) != nil, tapEntries.isEmpty {
      removeEventTap()
    }
    guard let registration = registrations.removeValue(forKey: identifier) else { return }
    handlers.removeValue(forKey: registration.id)
    if let reference = registration.reference {
      UnregisterEventHotKey(reference)
    }
  }

  func unregisterAll() {
    for (_, registration) in registrations {
      if let reference = registration.reference {
        UnregisterEventHotKey(reference)
      }
    }
    registrations.removeAll()
    handlers.removeAll()
    tapEntries.removeAll()
    removeEventTap()
  }

  // MARK: - Carbon

  private func installEventHandler() {
    var eventSpec = EventTypeSpec(
      eventClass: OSType(kEventClassKeyboard), eventKind: UInt32(kEventHotKeyPressed))

    InstallEventHandler(
      GetEventDispatcherTarget(),
      { (_, event, _) -> OSStatus in
        var hotKeyID = EventHotKeyID()
        GetEventParameter(
          event, EventParamName(kEventParamDirectObject), EventParamType(typeEventHotKeyID), nil,
          MemoryLayout<EventHotKeyID>.size, nil, &hotKeyID)

        if let handler = HotKeyManager.shared.handlers[hotKeyID.id] {
          handler()
        }

        return noErr
      }, 1, &eventSpec, nil, nil)
  }

  // MARK: - Event tap

  private func installEventTap() {
    if let eventTap {
      if CFMachPortIsValid(eventTap) { return }
      removeEventTap()
    }

    guard
      let eventTap = CGEvent.tapCreate(
        tap: .cgSessionEventTap,
        place: .headInsertEventTap,
        options: .defaultTap,
        eventsOfInterest: CGEventMask(1 << CGEventType.keyDown.rawValue),
        callback: { _, type, event, userInfo in
          guard let userInfo else { return Unmanaged.passUnretained(event) }
          let manager = Unmanaged<HotKeyManager>.fromOpaque(userInfo).takeUnretainedValue()

          if type == .tapDisabledByTimeout || type == .tapDisabledByUserInput {
            if let eventTap = manager.eventTap {
              CGEvent.tapEnable(tap: eventTap, enable: true)
            }
            return Unmanaged.passUnretained(event)
          }

          if type == .keyDown, manager.dispatch(event: event) {
            return nil
          }
          return Unmanaged.passUnretained(event)
        },
        userInfo: Unmanaged.passUnretained(self).toOpaque()
      )
    else {
      print("Failed to install hotkey event tap")
      scheduleEventTapRetry()
      return
    }

    self.eventTap = eventTap
    runLoopSource = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, eventTap, 0)
    if let runLoopSource {
      CFRunLoopAddSource(CFRunLoopGetMain(), runLoopSource, .commonModes)
    }
    CGEvent.tapEnable(tap: eventTap, enable: true)
  }

  private func removeEventTap() {
    if let runLoopSource {
      CFRunLoopRemoveSource(CFRunLoopGetMain(), runLoopSource, .commonModes)
    }
    if let eventTap {
      CGEvent.tapEnable(tap: eventTap, enable: false)
      CFMachPortInvalidate(eventTap)
    }
    runLoopSource = nil
    eventTap = nil
  }

  private func scheduleEventTapRetry() {
    guard !retryScheduled else { return }
    retryScheduled = true

    DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { [weak self] in
      guard let self else { return }
      self.retryScheduled = false
      if !self.tapEntries.isEmpty {
        self.installEventTap()
      }
    }
  }

  private func dispatch(event: CGEvent) -> Bool {
    let keyCode = UInt32(event.getIntegerValueField(.keyboardEventKeycode))
    let combinations = tapEntries.values.map(\.combination)
    guard
      let selected = Self.preferredCombination(
        from: combinations, keyCode: keyCode, eventModifierFlags: event.flags.rawValue),
      let handler = tapEntries.values.first(where: { $0.combination == selected })?.handler
    else { return false }

    DispatchQueue.main.async { handler() }
    return true
  }

  static func preferredCombination(
    from combinations: [HotkeyCombination], keyCode: UInt32, eventModifierFlags flags: UInt64
  ) -> HotkeyCombination? {
    combinations.filter {
      $0.keyCode == keyCode && $0.matches(eventModifierFlags: flags)
    }.max {
      priority(for: $0) < priority(for: $1)
    }
  }

  private static func priority(for combination: HotkeyCombination) -> Int {
    combination.optionKeyKind == .right ? 1 : 0
  }
}
