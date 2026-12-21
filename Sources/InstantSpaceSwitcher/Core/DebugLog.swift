import Foundation

/// Opt-in diagnostic log of follow decisions, written to
/// ~/Library/Logs/InstantSpaceSwitcher.log.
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

  private static let timestamps: DateFormatter = {
    let formatter = DateFormatter()
    formatter.locale = Locale(identifier: "en_US_POSIX")
    formatter.dateFormat = "yyyy-MM-dd HH:mm:ss.SSS"
    return formatter
  }()

  /// Opens the log if the default is set. Call once at startup.
  static func startIfEnabled() {
    guard UserDefaults.standard.bool(forKey: "debugLogging") else { return }
    let url = FileManager.default.homeDirectoryForCurrentUser
      .appendingPathComponent("Library/Logs/InstantSpaceSwitcher.log")
    if !FileManager.default.fileExists(atPath: url.path) {
      FileManager.default.createFile(atPath: url.path, contents: nil)
    }
    handle = try? FileHandle(forWritingTo: url)
    _ = try? handle?.seekToEnd()
  }

  static func log(_ message: @autoclosure () -> String) {
    guard let handle else { return }
    let line = "\(timestamps.string(from: Date())) \(message())\n"
    try? handle.write(contentsOf: Data(line.utf8))
  }
}
