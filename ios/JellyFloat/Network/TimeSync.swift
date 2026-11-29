import Foundation

/// Keeps the offset between the phone's clock and the AP's clock.
///
/// Each STATE line carries the AP's time when it was sent; on arrival, `apTime - localTime` is
/// the true offset minus the network delay. The delay only ever makes that value smaller, and an
/// iPhone's Wi-Fi power saving holds packets back by 10 to 300 ms at random, so the best guess is
/// the largest value of the last few seconds (the packet that was delayed least). The offset
/// slews toward it; it only jumps when the AP's clock itself jumped (another jelly became the AP,
/// or the AP restarted), which is far more than any delay.
struct TimeSync {
    private(set) var offsetUs: Int64 = 0
    private(set) var hasOffset = false
    /// The last samples (one per STATE line, about one a second).
    private var samples: [Int64] = []
    /// Samples in a row far below the offset: one late packet must not pull the clock back.
    private var lowStreak = 0
    private static let window = 16
    private static let jumpUs: Int64 = 500_000

    /// Microseconds of the local monotonic clock.
    static func nowUs() -> Int64 { Int64(DispatchTime.now().uptimeNanoseconds / 1000) }

    mutating func update(apTimeUs: Int64, receivedAtUs rx: Int64) {
        let fresh = apTimeUs &- rx
        // Delay only ever makes `fresh` smaller: a big step up is the AP's clock jumping, so
        // follow at once; a big step down is usually one packet held back for a while, so only
        // follow when three in a row say so (another AP with a younger clock).
        let jumpedUp = fresh &- offsetUs > Self.jumpUs
        let jumpedDown = offsetUs &- fresh > Self.jumpUs
        lowStreak = jumpedDown ? lowStreak + 1 : 0
        if !hasOffset || jumpedUp || lowStreak >= 3 {
            samples = [fresh]
            offsetUs = fresh
            hasOffset = true
            lowStreak = 0
            return
        }
        if jumpedDown { return }
        samples.append(fresh)
        if samples.count > Self.window { samples.removeFirst(samples.count - Self.window) }
        let best = samples.max() ?? fresh
        offsetUs += (best - offsetUs) / 4
    }

    mutating func reset() { offsetUs = 0; hasOffset = false; samples = []; lowStreak = 0 }

    /// The AP's clock, in microseconds, as best we know it.
    func masterNowUs() -> Int64 { TimeSync.nowUs() &+ offsetUs }
}
