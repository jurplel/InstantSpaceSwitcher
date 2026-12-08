import XCTest
import ISS

private struct ISSGlobalSpaceTarget: Equatable {
  var displayArrayIndex: UInt32 = 0
  var localIndex: UInt32 = 0
  var currentLocalIndex: UInt32 = 0
  var displaySpaceCount: UInt32 = 0
}

@_silgen_name("iss_resolve_global_space_index")
private func iss_resolve_global_space_index(
  _ displaySpaceCounts: UnsafePointer<UInt32>,
  _ displayCurrentIndices: UnsafePointer<UInt32>,
  _ displayCount: UInt32,
  _ globalTargetIndex: UInt32,
  _ outTarget: UnsafeMutablePointer<ISSGlobalSpaceTarget>
) -> Bool

final class MultiDisplaySpaceTests: XCTestCase {

  func testSingleDisplayResolvesInBoundsAndRejectsOutOfBounds() {
    let counts: [UInt32] = [5]
    let currents: [UInt32] = [2]
    var target = ISSGlobalSpaceTarget()

    for idx: UInt32 in 0..<5 {
      let ok = counts.withUnsafeBufferPointer { cBuf in
        currents.withUnsafeBufferPointer { curBuf in
          iss_resolve_global_space_index(cBuf.baseAddress!, curBuf.baseAddress!, 1, idx, &target)
        }
      }
      XCTAssertTrue(ok)
      XCTAssertEqual(target, ISSGlobalSpaceTarget(
        displayArrayIndex: 0,
        localIndex: idx,
        currentLocalIndex: 2,
        displaySpaceCount: 5
      ))
    }

    let oob = counts.withUnsafeBufferPointer { cBuf in
      currents.withUnsafeBufferPointer { curBuf in
        iss_resolve_global_space_index(cBuf.baseAddress!, curBuf.baseAddress!, 1, 5, &target)
      }
    }
    XCTAssertFalse(oob)
  }

  func testTwoDisplaysFiveAndOneSpaces() {
    let counts: [UInt32] = [5, 1]
    let currents: [UInt32] = [3, 0]
    var target = ISSGlobalSpaceTarget()

    let ok0 = counts.withUnsafeBufferPointer { cBuf in
      currents.withUnsafeBufferPointer { curBuf in
        iss_resolve_global_space_index(cBuf.baseAddress!, curBuf.baseAddress!, 2, 0, &target)
      }
    }
    XCTAssertTrue(ok0)
    XCTAssertEqual(target, ISSGlobalSpaceTarget(
      displayArrayIndex: 0, localIndex: 0, currentLocalIndex: 3, displaySpaceCount: 5
    ))

    let ok4 = counts.withUnsafeBufferPointer { cBuf in
      currents.withUnsafeBufferPointer { curBuf in
        iss_resolve_global_space_index(cBuf.baseAddress!, curBuf.baseAddress!, 2, 4, &target)
      }
    }
    XCTAssertTrue(ok4)
    XCTAssertEqual(target, ISSGlobalSpaceTarget(
      displayArrayIndex: 0, localIndex: 4, currentLocalIndex: 3, displaySpaceCount: 5
    ))

    let ok5 = counts.withUnsafeBufferPointer { cBuf in
      currents.withUnsafeBufferPointer { curBuf in
        iss_resolve_global_space_index(cBuf.baseAddress!, curBuf.baseAddress!, 2, 5, &target)
      }
    }
    XCTAssertTrue(ok5)
    XCTAssertEqual(target, ISSGlobalSpaceTarget(
      displayArrayIndex: 1, localIndex: 0, currentLocalIndex: 0, displaySpaceCount: 1
    ))

    let oob = counts.withUnsafeBufferPointer { cBuf in
      currents.withUnsafeBufferPointer { curBuf in
        iss_resolve_global_space_index(cBuf.baseAddress!, curBuf.baseAddress!, 2, 6, &target)
      }
    }
    XCTAssertFalse(oob)
  }

  func testThreeDisplaysBoundaries() {
    let counts: [UInt32] = [3, 2, 4]
    let currents: [UInt32] = [1, 0, 2]
    var target = ISSGlobalSpaceTarget()

    let expected: [(UInt32, ISSGlobalSpaceTarget)] = [
      (0, ISSGlobalSpaceTarget(displayArrayIndex: 0, localIndex: 0, currentLocalIndex: 1, displaySpaceCount: 3)),
      (2, ISSGlobalSpaceTarget(displayArrayIndex: 0, localIndex: 2, currentLocalIndex: 1, displaySpaceCount: 3)),
      (3, ISSGlobalSpaceTarget(displayArrayIndex: 1, localIndex: 0, currentLocalIndex: 0, displaySpaceCount: 2)),
      (4, ISSGlobalSpaceTarget(displayArrayIndex: 1, localIndex: 1, currentLocalIndex: 0, displaySpaceCount: 2)),
      (5, ISSGlobalSpaceTarget(displayArrayIndex: 2, localIndex: 0, currentLocalIndex: 2, displaySpaceCount: 4)),
      (8, ISSGlobalSpaceTarget(displayArrayIndex: 2, localIndex: 3, currentLocalIndex: 2, displaySpaceCount: 4)),
    ]

    for (globalIdx, exp) in expected {
      let ok = counts.withUnsafeBufferPointer { cBuf in
        currents.withUnsafeBufferPointer { curBuf in
          iss_resolve_global_space_index(cBuf.baseAddress!, curBuf.baseAddress!, 3, globalIdx, &target)
        }
      }
      XCTAssertTrue(ok)
      XCTAssertEqual(target, exp)
    }

    let oob = counts.withUnsafeBufferPointer { cBuf in
      currents.withUnsafeBufferPointer { curBuf in
        iss_resolve_global_space_index(cBuf.baseAddress!, curBuf.baseAddress!, 3, 9, &target)
      }
    }
    XCTAssertFalse(oob)
  }
}
