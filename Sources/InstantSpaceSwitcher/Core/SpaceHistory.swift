import Foundation
import ISS

/// Remembers the previous Space of each display, for the last-Space shortcut.
///
/// Spaces are remembered by id: indices shift when one is added or closed.
struct SpaceHistory {
  private var current: [String: UInt64] = [:]
  private var previous: [String: UInt64] = [:]

  mutating func record(_ space: UInt64, on display: String) {
    if let old = current[display], old != space {
      previous[display] = old
    }
    current[display] = space
  }

  func previousSpace(on display: String) -> UInt64? {
    previous[display]
  }
}

extension ISSSpaceInfo {
  var display: String {
    withUnsafeBytes(of: displayID) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
  }

  /// Ids in switching order; ISS_MAX_SPACES at most.
  var ids: [UInt64] {
    withUnsafeBytes(of: spaceIds) {
      Array($0.bindMemory(to: UInt64.self).prefix(Int(spaceCount)))
    }
  }

  var currentSpace: UInt64? {
    ids.indices.contains(Int(currentIndex)) ? ids[Int(currentIndex)] : nil
  }

  /// One entry per display.
  static func all() -> [ISSSpaceInfo] {
    var infos = [ISSSpaceInfo](repeating: ISSSpaceInfo(), count: Int(ISS_MAX_DISPLAYS))
    let count = iss_get_all_space_info(&infos, UInt32(infos.count))
    return Array(infos.prefix(Int(count)))
  }
}
