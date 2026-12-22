// PadRapidFire.swift — a pad button that presses others again and again
// SPDX-License-Identifier: GPL-3.0+

import Foundation

/// Part of the layout it was made in, so a game's own layout can have its own.
struct PadRapidFire: Codable, Equatable, Identifiable {
    enum Mode: String, Codable, CaseIterable {
        case hold, toggle, count
    }

    static let idPrefix = "rapid."
    static let limit = 12
    static let timeRange = 10...1000
    static let countRange = 1...30
    /// In `ARMSX2PadButton` order.
    static let buttonIDs = ["up", "down", "left", "right", "cross", "circle", "square", "triangle",
                            "l1", "r1", "l2", "r2", "start", "select", "l3", "r3"]
    static let symbols = ["bolt.fill", "flame.fill", "scope", "target", "burst.fill", "star.fill",
                          "heart.fill", "shield.fill", "flag.fill", "figure.run", "hare.fill", "repeat"]

    var id = Self.idPrefix + UUID().uuidString
    var name = ""
    var symbol = Self.symbols[0]
    /// Pressed together.
    var buttons: [String] = []
    var mode = Mode.hold
    var count = 3
    var pressMS = 33
    var gapMS = 66
    /// Set for a random gap, from `gapMS` to this.
    var longestGapMS: Int?

    var mask: UInt32 {
        buttons.compactMap(Self.buttonIDs.firstIndex).reduce(0) { $0 | 1 << UInt32($1) }
    }

    /// Drops what a hand-made or damaged file can hold.
    static func cleaned(_ list: [PadRapidFire]) -> [PadRapidFire] {
        func clamp(_ value: Int, _ range: ClosedRange<Int>) -> Int { min(max(value, range.lowerBound), range.upperBound) }
        var seen = Set<String>()
        return list.filter { $0.id.hasPrefix(idPrefix) && $0.mask != 0 && seen.insert($0.id).inserted }.prefix(limit).map {
            var button = $0
            button.count = clamp($0.count, countRange)
            button.pressMS = clamp($0.pressMS, timeRange)
            button.gapMS = clamp($0.gapMS, timeRange)
            button.longestGapMS = $0.longestGapMS.map { clamp($0, button.gapMS...timeRange.upperBound) }
            return button
        }
    }
}
