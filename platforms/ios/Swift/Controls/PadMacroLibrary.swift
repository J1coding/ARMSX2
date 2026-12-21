// PadMacroLibrary.swift — saved controller sequences and their Virtual Pad bindings
// SPDX-License-Identifier: GPL-3.0+

import Foundation
import Observation

/// Keeps unfinished edits local to an editor, including when a draft is tested in-game.
struct PadEditorHistory<Value: Equatable>: Equatable {
    private(set) var value: Value
    private var past: [Value] = []
    private var future: [Value] = []
    private var group: String?
    private var groupStart: Value?
    private var limit: Int { 64 }

    init(_ value: Value) { self.value = value }

    var canUndo: Bool { !past.isEmpty || groupStart.map { $0 != value } == true }
    var canRedo: Bool { !future.isEmpty && groupStart.map { $0 == value } != false }

    mutating func replace(_ next: Value, grouping key: String? = nil) {
        guard value != next else { return }
        if key != group || key == nil { finishGroup() }
        if let key {
            if groupStart == nil { groupStart = value }
            group = key
        } else {
            record(value)
        }
        value = next
    }

    mutating func finishGroup() {
        if let groupStart, groupStart != value { record(groupStart) }
        groupStart = nil
        group = nil
    }

    mutating func undo() {
        finishGroup()
        guard let previous = past.popLast() else { return }
        future.append(value)
        value = previous
    }

    mutating func redo() {
        finishGroup()
        guard let next = future.popLast() else { return }
        past.append(value)
        value = next
    }

    private mutating func record(_ previous: Value) {
        past.append(previous)
        if past.count > limit { past.removeFirst() }
        future.removeAll()
    }
}

extension PadEditorHistory: Identifiable where Value: Identifiable {
    var id: Value.ID { value.id }
}

extension PadEditorHistory: Sendable where Value: Sendable {}

enum PadMacroKey: Int, Codable, CaseIterable, Identifiable, Sendable {
    case up, down, left, right, cross, circle, square, triangle
    case l1, r1, l2, r2, start, select, l3, r3

    var id: Int { rawValue }
    var mask: UInt32 { 1 << rawValue }
    var title: String {
        ["Up", "Down", "Left", "Right", "Cross", "Circle", "Square", "Triangle",
         "L1", "R1", "L2", "R2", "Start", "Select", "L3", "R3"][rawValue]
    }
    var glyph: String {
        ["↑", "↓", "←", "→", "×", "○", "□", "△", "L1", "R1", "L2", "R2",
         "START", "SELECT", "L3", "R3"][rawValue]
    }
}

struct PadMacroStep: Identifiable, Codable, Equatable, Sendable {
    var id = UUID()
    var keys: [PadMacroKey] = []
    var holdMS = 100
    var delayMS = 60
    // Packed left X/Y and right X/Y, low byte first. Nil preserves live sticks.
    var sticks: UInt32?
    static let neutralSticks: UInt32 = 0x7f7f7f7f
    static let minHold = 10
    var mask: UInt32 { keys.reduce(0) { $0 | $1.mask } }
    static let maxHold = 5_000
    static let maxDelay = 10_000
    static let maxSteps = 512

    var hasInput: Bool { !keys.isEmpty || (sticks != nil && sticks != Self.neutralSticks) }
    var durationMS: Int { (hasInput ? holdMS : 0) + delayMS }
    var joystickDirections: [(PadMacroJoystick, PadMacroJoystickDirection)] {
        guard let sticks else { return [] }
        return PadMacroJoystick.allCases.compactMap { joystick in
            PadMacroJoystickDirection.nearest(to: joystick.axes(in: sticks)).map { (joystick, $0) }
        }
    }
    var glyphs: String {
        (keys.map(\.glyph) + joystickDirections.map { $0.0.abbreviation + $0.1.glyph }).joined(separator: " ")
    }
    var isValid: Bool {
        (Self.minHold...Self.maxHold).contains(holdMS) && (0...Self.maxDelay).contains(delayMS)
        && keys.count == Set(keys).count
    }
}

struct PadMacro: Identifiable, Codable, Equatable, Sendable {
    var id = UUID()
    var name = ""
    var steps: [PadMacroStep] = []
    static let maxDuration = 120_000
    var durationMS: Int { steps.reduce(0) { $0 + $1.durationMS } }

    var isValid: Bool {
        !name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty && name.count <= 80
        && !steps.isEmpty && steps.count <= PadMacroStep.maxSteps
        && Set(steps.map(\.id)).count == steps.count && steps.allSatisfy(\.isValid)
        && steps.contains(where: \.hasInput) && durationMS <= Self.maxDuration
    }
}

/// The visual editor and preview share this projection of the saved hold/wait sequence.
struct PadMacroPreviewPlan {
    struct Clip: Identifiable {
        let step: PadMacroStep
        let startMS: Int
        var id: UUID { step.id }
        var holdMS: Int { step.hasInput ? step.holdMS : 0 }
        var releaseMS: Int { startMS + holdMS }
        var endMS: Int { startMS + step.durationMS }
    }

    let clips: [Clip]
    let durationMS: Int

    init(steps: [PadMacroStep]) {
        var elapsed = 0
        clips = steps.compactMap { step in
            guard step.durationMS > 0 else { return nil }
            let clip = Clip(step: step, startMS: elapsed)
            elapsed = clip.endMS
            return clip
        }
        durationMS = elapsed
    }

    func clip(at elapsedMS: Double) -> Clip? {
        guard elapsedMS >= 0 && elapsedMS < Double(durationMS) else { return nil }
        var low = 0
        var high = clips.count
        while low < high {
            let middle = (low + high) / 2
            if Double(clips[middle].endMS) <= elapsedMS { low = middle + 1 }
            else { high = middle }
        }
        return clips[low]
    }

    func pressedKeys(at elapsedMS: Double) -> Set<PadMacroKey> {
        Set(heldInput(at: elapsedMS)?.keys ?? [])
    }

    func heldInput(at elapsedMS: Double) -> PadMacroStep? {
        guard let clip = clip(at: elapsedMS), elapsedMS < Double(clip.releaseMS) else { return nil }
        return clip.step
    }

    /// The live take uses the same poll clock to replay held input and idle waits.
    var recordingReplayPhases: Data {
        var words: [UInt32] = []
        words.reserveCapacity(clips.count * 6)
        for clip in clips {
            if clip.holdMS > 0 {
                let step = clip.step
                words.append(contentsOf: [UInt32(clip.holdMS),
                                          step.mask | (step.sticks == nil ? 0 : 1 << 16),
                                          step.sticks ?? PadMacroStep.neutralSticks])
            }
            if clip.step.delayMS > 0 {
                words.append(contentsOf: [UInt32(clip.step.delayMS), 0, 0])
            }
        }
        return words.withUnsafeBytes { Data($0) }
    }
}

enum PadMacroJoystick: Int, CaseIterable, Identifiable {
    case left, right
    var id: Self { self }
    var title: String { self == .left ? "Left Joystick" : "Right Joystick" }
    var shortTitle: String { self == .left ? "Left" : "Right" }
    var abbreviation: String { self == .left ? "LS" : "RS" }
    var shift: Int { rawValue * 16 }

    func axes(in packed: UInt32) -> UInt16 { UInt16(truncatingIfNeeded: packed >> shift) }

    func setting(_ axes: UInt16, in packed: UInt32) -> UInt32 {
        (packed & ~(0xffff << shift)) | (UInt32(axes) << shift)
    }
}

enum PadMacroJoystickDirection: Int, CaseIterable, Identifiable {
    case up, upRight, right, downRight, down, downLeft, left, upLeft
    var id: Self { self }
    var title: String {
        ["Up", "Up-Right", "Right", "Down-Right", "Down", "Down-Left", "Left", "Up-Left"][rawValue]
    }
    var glyph: String { ["↑", "↗", "→", "↘", "↓", "↙", "←", "↖"][rawValue] }
    // Diagonals use a circular gate, so they have the same push magnitude as cardinal moves.
    var axes: UInt16 { [0x007f, 0x25da, 0x7fff, 0xdada, 0xff7f, 0xda25, 0x7f00, 0x2525][rawValue] }

    static func nearest(to axes: UInt16) -> Self? {
        let x = Double(Int(axes & 0xff) - 127)
        let y = Double(Int(axes >> 8) - 127)
        guard x != 0 || y != 0 else { return nil }
        let sector = Int((atan2(x, -y) / (.pi / 4)).rounded())
        return Self(rawValue: (sector + 8) % 8)
    }
}

struct PadMacroRecordOptions: Equatable {
    var recordSticks = true
    var stickStep: UInt8 = 24
    var trimTrailingWait = true
    var countdown = 0
    var limitSeconds = 30
}

struct PadMacroRecordSample: Equatable {
    var timeMS: Int
    var mask: UInt32
    var sticks: UInt32
    var hasInput: Bool { mask != 0 || sticks != PadMacroStep.neutralSticks }

    static func decode(_ data: Data) -> [Self] {
        data.withUnsafeBytes { bytes in
            stride(from: 0, to: bytes.count - bytes.count % 12, by: 12).map { offset in
                func word(_ index: Int) -> UInt32 {
                    UInt32(littleEndian: bytes.loadUnaligned(fromByteOffset: offset + index, as: UInt32.self))
                }
                return Self(timeMS: Int(word(0)), mask: word(4), sticks: word(8))
            }
        }
    }
}

/// Builds editable holds, chords and waits without keeping a frame-by-frame file.
struct PadMacroRecordingBuffer {
    private(set) var steps: [PadMacroStep] = []
    private(set) var current: PadMacroRecordSample?
    private(set) var full = false
    let trimTrailingWait: Bool
    private var totalMS = 0

    mutating func ingest(_ samples: [PadMacroRecordSample]) {
        for sample in samples {
            guard !full else { break }
            if let current, sample.timeMS >= current.timeMS {
                append(current, length: sample.timeMS - current.timeMS)
            }
            current = sample
        }
    }

    mutating func stop(at endMS: Int, trimTail: Bool = true) {
        if let current, (!trimTrailingWait || !trimTail || current.hasInput) {
            append(current, length: max(0, endMS - current.timeMS))
        }
        current = nil
    }

    mutating func edit(_ step: PadMacroStep) {
        guard let index = steps.firstIndex(where: { $0.id == step.id }) else { return }
        totalMS += step.durationMS - steps[index].durationMS
        steps[index] = step
    }

    mutating func remove(_ id: UUID) {
        guard let index = steps.firstIndex(where: { $0.id == id }) else { return }
        totalMS -= steps.remove(at: index).durationMS
    }

    private mutating func append(_ sample: PadMacroRecordSample, length: Int) {
        guard length > 0, !full else { return }
        // Leading silence is part of the take's timing relative to its save state.
        var remaining = min(length, max(0, PadMacro.maxDuration - totalMS))
        if !sample.hasInput, var last = steps.last {
            let extra = min(remaining, PadMacroStep.maxDelay - last.delayMS)
            last.delayMS += extra
            totalMS += extra
            steps[steps.count - 1] = last
            remaining -= extra
        }
        let keys = PadMacroKey.allCases.filter { sample.mask & $0.mask != 0 }
        while remaining > 0 {
            guard steps.count < PadMacroStep.maxSteps else { full = true; return }
            var take = min(remaining, sample.hasInput ? PadMacroStep.maxHold : PadMacroStep.maxDelay)
            if sample.hasInput {
                // Don't round up a short split at the editor's per-step limit.
                if (1..<PadMacroStep.minHold).contains(remaining - take) {
                    take = remaining - PadMacroStep.minHold
                }
                let hold = max(PadMacroStep.minHold, take)
                guard totalMS + hold <= PadMacro.maxDuration else { full = true; return }
                steps.append(PadMacroStep(keys: keys, holdMS: hold, delayMS: 0,
                                          sticks: sample.sticks == PadMacroStep.neutralSticks ? nil : sample.sticks))
                totalMS += hold
            } else {
                steps.append(PadMacroStep(delayMS: take))
                totalMS += take
            }
            remaining -= take
        }
        if totalMS >= PadMacro.maxDuration { full = true }
    }
}

enum PadMacroTriggerMode: String, Codable, CaseIterable, Identifiable, Sendable {
    case singleTap, hold, fourState
    var id: Self { self }
    var title: String {
        switch self {
        case .singleTap: "Single Tap"
        case .hold: "Hold"
        case .fourState: "4-State (Increases Latency)"
        }
    }
}

enum PadMacroGesture: String, CaseIterable, Identifiable {
    case tap, hold, doubleTap, doubleHold
    var id: Self { self }
    var title: String {
        switch self {
        case .tap: "Single Tap"
        case .hold: "Tap and Hold"
        case .doubleTap: "Double Tap"
        case .doubleHold: "Tap, Then Tap and Hold"
        }
    }
    var isHeld: Bool { self == .hold || self == .doubleHold }
}

struct PadMacroTriggerSettings: Codable, Equatable, Sendable {
    var mode: PadMacroTriggerMode = .singleTap
    var holdThresholdMS = 250
    var doubleTapWindowMS = 240
    var repeatWhileHeld = true
    var repeatGapMS = 60
    var holdMacroID: UUID?
    var doubleTapMacroID: UUID?
    var doubleHoldMacroID: UUID?

    static let holdRange = 100...600
    static let doubleRange = 100...500
    static let gapRange = 30...1_000

    var normalized: Self {
        var settings = self
        settings.holdThresholdMS = min(max(holdThresholdMS, Self.holdRange.lowerBound), Self.holdRange.upperBound)
        settings.doubleTapWindowMS = min(max(doubleTapWindowMS, Self.doubleRange.lowerBound), Self.doubleRange.upperBound)
        settings.repeatGapMS = min(max(repeatGapMS, Self.gapRange.lowerBound), Self.gapRange.upperBound)
        return settings
    }
}

struct PadRapidFire: Codable, Equatable, Sendable {
    enum Activation: String, Codable, CaseIterable, Identifiable, Sendable {
        case hold, toggle, burst
        var id: Self { self }
        var title: String { rawValue.capitalized }
    }

    static let timingRange = 0.01...1_000.0 // milliseconds
    var keys: [PadMacroKey] = []
    var holdTogether = false
    var activation = Activation.hold
    var pressMS = 34.0
    var gapMS = 65.0
    var randomized = false
    var lowerGapMS = 40.0
    var upperGapMS = 90.0
    var burstCount = 3

    var mask: UInt32 { keys.reduce(0) { $0 | $1.mask } }
    var isValid: Bool {
        !keys.isEmpty && keys.count == Set(keys).count && (holdTogether || keys.count == 1)
            && [pressMS, gapMS, lowerGapMS, upperGapMS].allSatisfy { Self.timingRange.contains($0) }
            && lowerGapMS <= upperGapMS && (1...30).contains(burstCount)
    }
    var effectiveGaps: ClosedRange<Double> { randomized ? lowerGapMS...upperGapMS : gapMS...gapMS }

    /// The visual test is a short sample; live tests use the game's actual poll rate.
    var auditionSteps: [PadMacroStep] {
        let frameMS = 1000.0 / 60
        let duration: (Double) -> Int = { Int((ceil($0 / frameMS) * frameMS).rounded()) }
        let gaps = effectiveGaps
        return (0..<(activation == .burst ? burstCount : 4)).map { index in
            PadMacroStep(keys: keys, holdMS: duration(pressMS),
                         delayMS: duration(index.isMultiple(of: 2) ? gaps.lowerBound : gaps.upperBound))
        }
    }

    static func sliderPosition(_ milliseconds: Double) -> Double {
        (log10(milliseconds) + 2) / 5
    }

    static func milliseconds(at position: Double) -> Double {
        let value = pow(10, min(max(position, 0), 1) * 5 - 2)
        return min(max((value * 100).rounded() / 100, timingRange.lowerBound), timingRange.upperBound)
    }
}

struct PadMacroButton: Identifiable, Codable, Equatable, Sendable {
    var id = UUID()
    var title: String
    var icon: String
    var macroID: UUID
    var enabled = true
    // Older button archives don't contain this key and retain immediate single-tap behavior.
    var triggerSettings: PadMacroTriggerSettings?
    var rapidFire: PadRapidFire?
    var trigger: PadMacroTriggerSettings {
        get { (triggerSettings ?? PadMacroTriggerSettings()).normalized }
        set { triggerSettings = newValue.normalized }
    }

    func macroID(for gesture: PadMacroGesture) -> UUID? {
        guard trigger.mode == .fourState else { return macroID }
        return switch gesture {
        case .tap: macroID
        case .hold: trigger.holdMacroID
        case .doubleTap: trigger.doubleTapMacroID
        case .doubleHold: trigger.doubleHoldMacroID
        }
    }

    var layoutID: String { "macro-button-\(id.uuidString)" }
    static func isLayoutID(_ id: String) -> Bool {
        id.hasPrefix("macro-button-") && UUID(uuidString: String(id.dropFirst(13))) != nil
    }
    static let icons = ["play.fill", "bolt.fill", "star.fill", "target", "sparkles",
                        "flag.fill", "scope", "figure.run", "shield.fill", "flame.fill",
                        "arrow.counterclockwise", "gamecontroller.fill", "heart.fill", "wand.and.stars"]
    var symbol: String { Self.icons.contains(icon) ? icon : Self.icons[0] }
}

enum PadMacroButtonEdge { case down, up, cancel, activate }

/// A four-state recognizer driven by a monotonic timestamp. The caller schedules only its
/// next deadline; raw touch edges can resolve a missed deadline before a timer runs.
struct PadMacroGestureRecognizer {
    enum Phase { case idle, firstDown, awaitingSecond, secondDown, firedHold }
    enum Effect: Equatable { case play(PadMacroGesture), release }

    private(set) var phase: Phase = .idle
    private(set) var deadline: Int?
    let settings: PadMacroTriggerSettings

    mutating func expire(at now: Int) -> [Effect] {
        guard let deadline, now >= deadline else { return [] }
        self.deadline = nil
        switch phase {
        case .firstDown:
            phase = .firedHold
            return [.play(.hold)]
        case .awaitingSecond:
            phase = .idle
            return [.play(.tap)]
        case .secondDown:
            phase = .firedHold
            return [.play(.doubleHold)]
        default: return []
        }
    }

    mutating func respond(to edge: PadMacroButtonEdge, at now: Int) -> [Effect] {
        if edge == .cancel {
            let held = phase == .firedHold
            phase = .idle
            deadline = nil
            return held ? [.release] : []
        }
        if edge == .activate {
            phase = .idle
            deadline = nil
            return [.play(.tap)]
        }
        if settings.mode == .singleTap { return edge == .down ? [.play(.tap)] : [] }
        if settings.mode == .hold { return edge == .down ? [.play(.hold)] : [.release] }

        var effects = expire(at: now)
        switch (phase, edge) {
        case (.idle, .down):
            phase = .firstDown
            deadline = now + settings.holdThresholdMS
        case (.firstDown, .up):
            phase = .awaitingSecond
            deadline = now + settings.doubleTapWindowMS
        case (.awaitingSecond, .down):
            phase = .secondDown
            deadline = now + settings.holdThresholdMS
        case (.secondDown, .up):
            phase = .idle
            deadline = nil
            effects.append(.play(.doubleTap))
        case (.firedHold, .up):
            phase = .idle
            effects.append(.release)
        default: break
        }
        return effects
    }
}

struct PadMacroArchive: Codable {
    var version = 1
    var macros: [PadMacro]
}

@MainActor
@Observable
final class PadMacroLibrary {
    static let shared = PadMacroLibrary()
    static let maxMacros = 48
    static let maxButtons = 12
    nonisolated static let maxFileBytes = 1024 * 1024
    private static let key = "ARMSX2iOSPadMacroLibrary"
    private struct Stored: Codable {
        var macros: [PadMacro] = []
        var buttons: [PadMacroButton] = []
    }
    private var contents: Stored

    init() {
        contents = Self.load()
    }

    var macros: [PadMacro] { contents.macros }
    var buttons: [PadMacroButton] { contents.buttons }
    var enabledButtons: [PadMacroButton] { buttons.filter(\.enabled) }
    var macroButtons: [PadMacroButton] { buttons.filter { $0.rapidFire == nil } }
    var rapidFireButtons: [PadMacroButton] { buttons.filter { $0.rapidFire != nil } }

    private static func load() -> Stored {
        guard let data = UserDefaults.standard.data(forKey: key), data.count <= maxFileBytes,
              let stored = try? JSONDecoder().decode(Stored.self, from: data) else { return Stored() }
        let macros = unique(stored.macros.filter(\.isValid), limit: maxMacros)
        let ids = Set(macros.map(\.id))
        let buttons = unique(stored.buttons.filter { button in
            button.rapidFire.map(\.isValid) ?? ids.contains(button.macroID)
        }, limit: maxButtons)
        return Stored(macros: macros, buttons: buttons)
    }

    private static func unique<T: Identifiable>(_ values: [T], limit: Int) -> [T] {
        var seen = Set<T.ID>()
        return Array(values.filter { seen.insert($0.id).inserted }.prefix(limit))
    }

    func reset() {
        contents = Stored()
        UserDefaults.standard.removeObject(forKey: Self.key)
    }

    func hideSpecialButtons() {
        for index in contents.buttons.indices { contents.buttons[index].enabled = false }
        persist()
    }

    func save(_ macro: PadMacro) -> Bool {
        guard macro.isValid else { return false }
        if let index = macros.firstIndex(where: { $0.id == macro.id }) {
            contents.macros[index] = macro
        } else {
            guard macros.count < Self.maxMacros else { return false }
            contents.macros.append(macro)
        }
        persist()
        return true
    }

    func save(_ button: PadMacroButton) -> Bool {
        guard button.rapidFire.map(\.isValid) ?? macros.contains(where: { $0.id == button.macroID }),
              !button.title.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty,
              button.title.count <= 40, PadMacroButton.icons.contains(button.icon) else { return false }
        if let index = buttons.firstIndex(where: { $0.id == button.id }) {
            contents.buttons[index] = button
        } else {
            guard buttons.count < Self.maxButtons else { return false }
            contents.buttons.append(button)
        }
        persist()
        return true
    }

    func removeMacro(id: UUID) {
        contents.macros.removeAll { $0.id == id }
        contents.buttons.removeAll { $0.rapidFire == nil && $0.macroID == id }
        for i in contents.buttons.indices {
            var trigger = contents.buttons[i].trigger
            if trigger.holdMacroID == id { trigger.holdMacroID = nil }
            if trigger.doubleTapMacroID == id { trigger.doubleTapMacroID = nil }
            if trigger.doubleHoldMacroID == id { trigger.doubleHoldMacroID = nil }
            if contents.buttons[i].triggerSettings != nil { contents.buttons[i].trigger = trigger }
        }
        persist()
    }

    func removeButton(id: UUID) {
        contents.buttons.removeAll { $0.id == id }
        persist()
    }

    func importMacros(_ data: Data) throws {
        guard data.count <= Self.maxFileBytes else { throw CocoaError(.fileReadTooLarge) }
        let archive = try JSONDecoder().decode(PadMacroArchive.self, from: data)
        guard archive.version == 1, !archive.macros.isEmpty, archive.macros.allSatisfy(\.isValid),
              macros.count + archive.macros.count <= Self.maxMacros else {
            throw CocoaError(.fileReadCorruptFile)
        }
        // Import copies, never replace a macro or invalidate existing buttons.
        contents.macros += archive.macros.map { macro in
            var copy = macro
            copy.id = UUID()
            return copy
        }
        persist()
    }

    private func persist() {
        if let data = try? JSONEncoder().encode(contents) {
            UserDefaults.standard.set(data, forKey: Self.key)
        }
    }
}
