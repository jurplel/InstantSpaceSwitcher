import XCTest
import ISS

// Unit tests for the pure helpers behind iss_get_space_index_for_app:
// iss_copy_layer0_windows_for_pid / iss_space_index_for_id.
// Access non-static, header-omitted C functions via @_silgen_name, following
// the OverlayDetectionTests precedent. No Accessibility permission required.

@_silgen_name("iss_copy_layer0_windows_for_pid")
private func iss_copy_layer0_windows_for_pid(
    _ windowList: CFArray, _ pid: Int32) -> Unmanaged<CFMutableArray>?

@_silgen_name("iss_space_index_for_id")
private func iss_space_index_for_id(
    _ spaceIds: UnsafePointer<UInt64>, _ spaceCount: UInt32,
    _ spaceId: UInt64, _ outIndex: UnsafeMutablePointer<UInt32>) -> Bool

final class AppSpaceLookupTests: XCTestCase {

    // MARK: - Helpers

    /// Build a fake window dictionary matching CGWindowListCopyWindowInfo output.
    private func window(pid: Int, layer: Int, number: Int) -> NSDictionary {
        return [
            "kCGWindowOwnerPID": NSNumber(value: pid),
            "kCGWindowLayer": NSNumber(value: layer),
            "kCGWindowNumber": NSNumber(value: number),
        ]
    }

    private func windowIds(_ list: NSArray, pid: Int32) -> [Int]? {
        guard let result = iss_copy_layer0_windows_for_pid(list as CFArray, pid) else {
            return nil
        }
        let array = result.takeRetainedValue() as NSArray
        return array.compactMap {
            (($0 as? NSDictionary)?["kCGWindowNumber"] as? NSNumber)?.intValue
        }
    }

    // MARK: - Window filtering

    func testFiltersByPid() {
        let list: NSArray = [
            window(pid: 100, layer: 0, number: 11),
            window(pid: 200, layer: 0, number: 21),
            window(pid: 100, layer: 0, number: 12),
        ]
        XCTAssertEqual(windowIds(list, pid: 100), [11, 12])
        XCTAssertEqual(windowIds(list, pid: 200), [21])
    }

    func testFiltersByLayer() {
        let list: NSArray = [
            window(pid: 100, layer: 25, number: 11),          // status-bar level
            window(pid: 100, layer: 0, number: 12),
            window(pid: 100, layer: -2147483624, number: 13), // dock background level
            window(pid: 100, layer: 0, number: 14),
        ]
        XCTAssertEqual(windowIds(list, pid: 100), [12, 14])
    }

    func testPreservesListOrder() {
        let list: NSArray = [
            window(pid: 100, layer: 0, number: 3),
            window(pid: 200, layer: 0, number: 99),
            window(pid: 100, layer: 0, number: 1),
            window(pid: 100, layer: 0, number: 2),
        ]
        XCTAssertEqual(windowIds(list, pid: 100), [3, 1, 2])
    }

    func testNoMatchReturnsNil() {
        let list: NSArray = [
            window(pid: 200, layer: 0, number: 21),
            window(pid: 100, layer: 25, number: 11),
        ]
        XCTAssertNil(windowIds(list, pid: 100))
    }

    func testEmptyListReturnsNil() {
        XCTAssertNil(windowIds(NSArray(), pid: 100))
    }

    func testMalformedEntriesAreSkipped() {
        let list: NSArray = [
            "not a dictionary",
            ["kCGWindowOwnerPID": NSNumber(value: 100)] as NSDictionary,  // no layer
            [
                "kCGWindowOwnerPID": NSNumber(value: 100),
                "kCGWindowLayer": NSNumber(value: 0),
            ] as NSDictionary,                                            // no number
            window(pid: 100, layer: 0, number: 7),
        ]
        XCTAssertEqual(windowIds(list, pid: 100), [7])
    }

    // MARK: - Space id resolution

    func testResolvesIdToIndex() {
        let ids: [UInt64] = [1, 160, 221, 165]
        var index: UInt32 = 0
        XCTAssertTrue(iss_space_index_for_id(ids, 4, 221, &index))
        XCTAssertEqual(index, 2)
        XCTAssertTrue(iss_space_index_for_id(ids, 4, 1, &index))
        XCTAssertEqual(index, 0)
    }

    func testUnknownIdNotFound() {
        let ids: [UInt64] = [1, 160, 221, 165]
        var index: UInt32 = 0
        XCTAssertFalse(iss_space_index_for_id(ids, 4, 999, &index))
    }

    func testZeroIdNeverMatches() {
        // Zero marks unrecorded slots in the snapshot table.
        let ids: [UInt64] = [0, 160, 0]
        var index: UInt32 = 0
        XCTAssertFalse(iss_space_index_for_id(ids, 3, 0, &index))
    }

    func testZeroCountNotFound() {
        let ids: [UInt64] = [160]
        var index: UInt32 = 0
        XCTAssertFalse(iss_space_index_for_id(ids, 0, 160, &index))
    }

    func testScanIsCappedAtMaxSpaces() {
        // Entry beyond ISS_MAX_SPACES (64) must not be reachable even when
        // spaceCount claims more.
        var ids = [UInt64](repeating: 0, count: 200)
        ids[100] = 777
        var index: UInt32 = 0
        XCTAssertFalse(iss_space_index_for_id(ids, 200, 777, &index))
    }
}
