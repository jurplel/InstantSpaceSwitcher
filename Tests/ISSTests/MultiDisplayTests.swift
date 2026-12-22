import XCTest
import ISS
@testable import InstantSpaceSwitcher

@_silgen_name("iss_space_is_closing")
private func iss_space_is_closing(_ space: CFDictionary) -> Bool

@_silgen_name("iss_switch_progress")
private func iss_switch_progress(_ from: UInt32, _ goal: UInt32, _ current: UInt32) -> ISSSwitchProgress
@_silgen_name("iss_deferred_target")
private func iss_deferred_target(
    _ target: UnsafePointer<UInt32>?, _ steps: Int32, _ current: UInt32, _ spaceCount: UInt32) -> UInt32

final class SwitchCheckTests: XCTestCase {
    func testProgressTowardsTheGoal() {
        XCTAssertEqual(iss_switch_progress(1, 4, 1), ISSSwitchNotStarted)
        XCTAssertEqual(iss_switch_progress(1, 4, 3), ISSSwitchOnItsWay)
        XCTAssertEqual(iss_switch_progress(1, 4, 4), ISSSwitchArrived)
        XCTAssertEqual(iss_switch_progress(4, 1, 2), ISSSwitchOnItsWay)
    }

    func testASpaceOffTheWayMeansSomeoneElseSwitched() {
        XCTAssertEqual(iss_switch_progress(1, 4, 0), ISSSwitchElsewhere)
        XCTAssertEqual(iss_switch_progress(1, 4, 5), ISSSwitchElsewhere)
        XCTAssertEqual(iss_switch_progress(4, 1, 5), ISSSwitchElsewhere)
    }

    func testDeferredStepsCountFromWhereTheOverlayLeavesUs() {
        XCTAssertEqual(iss_deferred_target(nil, 1, 1, 3), 2)
        XCTAssertEqual(iss_deferred_target(nil, -1, 1, 3), 0)
        XCTAssertEqual(iss_deferred_target(nil, 0, 1, 3), 1)
    }

    func testDeferredStepsStopAtTheEdges() {
        XCTAssertEqual(iss_deferred_target(nil, 5, 1, 3), 2)
        XCTAssertEqual(iss_deferred_target(nil, -5, 1, 3), 0)
    }

    func testDeferredTargetIsAbsolute() {
        var target: UInt32 = 2
        XCTAssertEqual(iss_deferred_target(&target, 0, 0, 3), 2)
        XCTAssertEqual(iss_deferred_target(&target, -1, 0, 3), 1)
        target = 7
        XCTAssertEqual(iss_deferred_target(&target, 0, 0, 3), 2)
    }
}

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
