import XCTest
import ISS
@testable import InstantSpaceSwitcher

@_silgen_name("iss_space_is_closing")
private func iss_space_is_closing(_ space: CFDictionary) -> Bool

final class MultiDisplayTests: XCTestCase {
    // MARK: - Last Space, per display

    func testHistoryIsKeptPerDisplay() {
        var history = SpaceHistory()
        history.record(1, on: "A")
        history.record(10, on: "B")
        XCTAssertNil(history.previousSpace(on: "A"))

        history.record(2, on: "A")
        history.record(10, on: "B")
        XCTAssertEqual(history.previousSpace(on: "A"), 1)
        XCTAssertNil(history.previousSpace(on: "B"), "a switch on A must not show up on B")
    }

    func testHistoryTogglesAndIgnoresRepeats() {
        var history = SpaceHistory()
        for space: UInt64 in [1, 2, 2, 2] { history.record(space, on: "A") }
        XCTAssertEqual(history.previousSpace(on: "A"), 1)
        history.record(1, on: "A")
        XCTAssertEqual(history.previousSpace(on: "A"), 2)
    }

    // MARK: - ISSSpaceInfo

    func testInfoAccessors() {
        var info = ISSSpaceInfo()
        XCTAssertEqual(info.display, "")
        XCTAssertNil(info.currentSpace)

        info.spaceCount = 2
        info.currentIndex = 1
        info.spaceIds.0 = 7
        info.spaceIds.1 = 9
        withUnsafeMutableBytes(of: &info.displayID) { $0.copyBytes(from: Array("Main".utf8)) }
        XCTAssertEqual(info.ids, [7, 9])
        XCTAssertEqual(info.currentSpace, 9)
        XCTAssertEqual(info.display, "Main")
    }

    func testInfoWithMoreSpacesThanRecorded() {
        var info = ISSSpaceInfo()
        info.spaceCount = 70
        info.currentIndex = 66
        XCTAssertEqual(info.ids.count, Int(ISS_MAX_SPACES))
        XCTAssertNil(info.currentSpace)
    }

    func testUnknownDisplaysAreNotAimedAt() {
        _ = CGMainDisplayID()  // connects to the window server, as the app has long done by then
        // "Main" stands for all displays when they share their Spaces.
        for id in ["Main", "", "not a display", "00000000-0000-0000-0000-000000000000"] {
            XCTAssertEqual(iss_display_for_id(id), kCGNullDirectDisplay, id)
        }
        XCTAssertEqual(iss_display_for_id(nil), kCGNullDirectDisplay)
    }

    func testConnectedDisplaysAreFound() {
        for info in ISSSpaceInfo.all() where info.display.count == 36 {
            XCTAssertNotEqual(iss_display_for_id(info.display), kCGNullDirectDisplay, info.display)
        }
    }

    // MARK: - Closing full-screen Spaces

    func testFullScreenSpaceWithoutProcessIsClosing() {
        XCTAssertTrue(iss_space_is_closing(["type": 4, "id64": 298, "fs_wid": 3259] as CFDictionary))
        XCTAssertFalse(iss_space_is_closing(["type": 4, "id64": 22, "pid": 4684] as CFDictionary))
        // Split View lists both processes.
        XCTAssertFalse(iss_space_is_closing(["type": 4, "id64": 22, "pid": [1, 2]] as CFDictionary))
        XCTAssertFalse(iss_space_is_closing(["type": 0, "id64": 3] as CFDictionary))
        XCTAssertFalse(iss_space_is_closing([:] as CFDictionary))
    }
}
