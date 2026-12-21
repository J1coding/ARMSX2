// GameplayShortcutCoordinator.swift — the controller's quick save, load, undo and speed shortcuts
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

@MainActor
@Observable
final class GameplayShortcutCoordinator {
    private var saveStateShortcutOperationActive = false
    @ObservationIgnored private var capturingFrame = false
    @ObservationIgnored private var macroPlayback: Task<Void, Never>?
    @ObservationIgnored private var macroGestures: [UUID: PadMacroGestureRecognizer] = [:]
    @ObservationIgnored private var macroDeadlines: [UUID: Task<Void, Never>] = [:]
    @ObservationIgnored private var macroDeadlineIDs: [UUID: UUID] = [:]
    @ObservationIgnored private let macroClock = ContinuousClock()
    @ObservationIgnored private let macroEpoch = ContinuousClock.now
    private(set) var activeMacroButton: UUID?
    private(set) var lastMacroGesture: PadMacroGesture?
    // Render-only state: never changes touch ownership or sends a second pad input.
    private(set) var displayedMacroMask: UInt32 = 0
    private(set) var displayedMacroSticks: UInt32?
    @ObservationIgnored private var activeMacroIsHeld = false
    private let saveStateUndo = SaveStateUndoModel.shared
    private let session = GameSession.shared
    private let settings = SettingsStore.shared
    private let feedback: GameplayFeedback

    /// True while a quick save or load runs. The view keeps the VM paused and owns the menu input.
    var operationActive: Bool { saveStateShortcutOperationActive }

    init(feedback: GameplayFeedback) {
        self.feedback = feedback
    }

    func handlePadFunction(_ function: PadFunction) {
        guard !operationActive, ARMSX2Bridge.isVMRunning() else { return }
        switch function {
        case .recordMacro:
            // The full gameplay view owns recorder presentation and its checkpoint.
            feedback.presentImportantStatusMessage("Exit Emulation Only Mode to record a macro.")
        case .save: handleEmulationControllerShortcut(.saveLastState)
        case .load: handleEmulationControllerShortcut(.loadLastState)
        case .undo:
            guard let item = saveStateUndo.item else {
                feedback.presentStatusMessage(settings.localized("Nothing to undo."))
                return
            }
            if case .load = item.action, ARMSX2Bridge.isRetroAchievementsHardcoreActive() {
                feedback.presentStatusMessage(settings.localized("Hardcore mode blocks loading save states."))
                return
            }
            handleEmulationControllerShortcut(.undoSaveState)
        case .normal: handleEmulationControllerShortcut(.disableFastForward)
        case .turbo: handleEmulationControllerShortcut(.enableFastForward)
        case .screenshot: captureScreenshot()
        case .eePlus, .eeMinus:
            ARMSX2Bridge.stepRuntimeEECycleRate(function == .eePlus ? 1 : -1) { [weak self] rate in
                Task { @MainActor in
                    guard let self else { return }
                    self.feedback.presentStatusMessage("\(self.settings.localized("EE Cycle Rate")): \(rate)")
                }
            }
        case .slower, .faster:
            if function == .slower, ARMSX2Bridge.limiterMode() == 1, settings.fastForwardScalar <= 1.25 {
                handleEmulationControllerShortcut(.disableFastForward)
            } else {
                handleEmulationControllerShortcut(function == .faster ? .increaseSpeed : .decreaseSpeed)
            }
        case .osd: Self.cycleOsdPreset(feedback: feedback)
        case .skipMPEG:
            ARMSX2Bridge.toggleRuntimeSkipMPEG { [weak self] enabled in
                Task { @MainActor in
                    guard let self else { return }
                    let status = self.settings.localized(enabled ? "ON" : "OFF")
                    self.feedback.presentStatusMessage("\(self.settings.localized("Skip MPEG Hack")): \(status)")
                }
            }
        }
    }

    func handlePadMacro(_ button: PadMacroButton, edge: PadMacroButtonEdge) {
        if let pattern = button.rapidFire {
            handleRapidFire(button, pattern: pattern, edge: edge)
            return
        }
        if edge == .cancel {
            macroGestures.removeValue(forKey: button.id)
            macroDeadlines.removeValue(forKey: button.id)?.cancel()
            macroDeadlineIDs.removeValue(forKey: button.id)
            if activeMacroButton == button.id, activeMacroIsHeld { clearMacroPlayback() }
            return
        }
        guard canPlayMacro else {
            cancelPadMacro()
            if edge == .down && ARMSX2Bridge.isRetroAchievementsHardcoreActive() {
                feedback.presentImportantStatusMessage(settings.localized("Hardcore Mode disables timed macros."))
            }
            return
        }

        let id = button.id
        var recognizer = macroGestures[id] ?? PadMacroGestureRecognizer(settings: button.trigger)
        let effects = recognizer.respond(to: edge, at: macroTime)
        macroDeadlines.removeValue(forKey: id)?.cancel()
        macroDeadlineIDs.removeValue(forKey: id)
        if recognizer.phase == .idle { macroGestures.removeValue(forKey: id) }
        else { macroGestures[id] = recognizer }
        applyMacroEffects(effects, button: button, forceOneShot: edge == .activate)
        guard let deadline = recognizer.deadline else { return }
        let generation = UUID()
        macroDeadlineIDs[id] = generation
        macroDeadlines[id] = Task { @MainActor [weak self] in
            guard let self else { return }
            do {
                try await macroClock.sleep(until: macroEpoch + .milliseconds(deadline))
                try Task.checkCancellation()
            } catch { return }
            guard macroDeadlineIDs[id] == generation,
                  var current = macroGestures[id] else { return }
            macroDeadlineIDs.removeValue(forKey: id)
            macroDeadlines.removeValue(forKey: id)
            guard canPlayMacro else { cancelPadMacro(); return }
            let effects = current.expire(at: max(deadline, macroTime))
            if current.phase == .idle { macroGestures.removeValue(forKey: id) }
            else { macroGestures[id] = current }
            applyMacroEffects(effects, button: button, forceOneShot: false)
        }
    }

    private var macroTime: Int {
        let duration = macroEpoch.duration(to: macroClock.now).components
        return Int(duration.seconds) * 1_000 + Int(duration.attoseconds / 1_000_000_000_000_000)
    }

    private func handleRapidFire(_ button: PadMacroButton, pattern: PadRapidFire, edge: PadMacroButtonEdge) {
        if edge == .cancel || edge == .up {
            if activeMacroButton == button.id, edge == .cancel || activeMacroIsHeld { clearMacroPlayback() }
            return
        }
        guard button.enabled, pattern.isValid, canPlayMacro, let sessionID = session.emulationSessionID else {
            if ARMSX2Bridge.isRetroAchievementsHardcoreActive() {
                feedback.presentImportantStatusMessage("Hardcore Mode disables Rapid Fire.")
            }
            return
        }
        if activeMacroButton == button.id, pattern.activation == .toggle, edge != .activate {
            clearMacroPlayback()
            return
        }
        // No delayed four-state gesture may take over the pad after Rapid Fire starts.
        cancelPadMacro()
        let gaps = pattern.effectiveGaps
        let pulseLimit = edge == .activate ? 1 : pattern.activation == .burst ? pattern.burstCount : 0
        guard ARMSX2Bridge.startPadRapidFire(pattern.mask, pressMS: pattern.pressMS,
                                          lowerGapMS: gaps.lowerBound, upperGapMS: gaps.upperBound,
                                          pulseLimit: UInt32(pulseLimit)) else { return }
        activeMacroButton = button.id
        activeMacroIsHeld = pattern.activation == .hold && edge != .activate
        macroPlayback = Task { @MainActor [weak self] in
            guard let self else { return }
            defer { if !Task.isCancelled { finishMacroPlayback() } }
            while !Task.isCancelled && canPlayMacro && session.emulationSessionID == sessionID {
                let status = ARMSX2Bridge.padRapidFireStatus()
                if status == 0 { return }
                displayedMacroMask = status & 0xffff
                do { try await Task.sleep(for: .milliseconds(16)) }
                catch { return }
            }
        }
    }

    private var canPlayMacro: Bool {
        !operationActive && session.emulationSessionID != nil &&
            AppState.shared.currentScreen == .playing && UIApplication.shared.applicationState == .active &&
            ARMSX2Bridge.isVMRunning() && !ARMSX2Bridge.isRetroAchievementsHardcoreActive()
    }

    private func applyMacroEffects(_ effects: [PadMacroGestureRecognizer.Effect],
                                   button: PadMacroButton, forceOneShot: Bool) {
        for effect in effects {
            switch effect {
            case .release:
                if activeMacroButton == button.id, activeMacroIsHeld { clearMacroPlayback() }
            case .play(let gesture):
                guard button.enabled,
                      let macroID = button.macroID(for: gesture),
                      let macro = PadMacroLibrary.shared.macros.first(where: { $0.id == macroID && $0.isValid }),
                      let sessionID = session.emulationSessionID else { continue }
                clearMacroPlayback()
                let held = gesture.isHeld && !forceOneShot
                let trigger = button.trigger
                activeMacroButton = button.id
                activeMacroIsHeld = held
                lastMacroGesture = gesture
                macroPlayback = Task { @MainActor [weak self] in
                    guard let self else { return }
                    defer {
                        if !Task.isCancelled { finishMacroPlayback() }
                    }
                    do {
                        repeat {
                            guard try await runMacroSteps(macro, sessionID: sessionID) else { return }
                            if held && trigger.repeatWhileHeld {
                                try await Task.sleep(for: .milliseconds(trigger.repeatGapMS))
                            }
                        } while held && trigger.repeatWhileHeld
                    } catch { /* Input ownership was cancelled by the button or gameplay lifecycle. */ }
                }
            }
        }
    }

    /// Native playback owns the pad; the SwiftUI buttons reflect its current step.
    func displayRecordingReplayInput(_ step: PadMacroStep?) {
        displayedMacroMask = step?.mask ?? 0
        displayedMacroSticks = step?.sticks
    }

    private func runMacroSteps(_ macro: PadMacro, sessionID: UUID) async throws -> Bool {
        for step in macro.steps {
            try Task.checkCancellation()
            guard canPlayMacro, session.emulationSessionID == sessionID,
                  ARMSX2Bridge.setTimedMacroButtons(step.mask, sticks: step.sticks ?? PadMacroStep.neutralSticks,
                                                   useSticks: step.hasInput && step.sticks != nil) else { return false }
            displayedMacroMask = step.mask
            displayedMacroSticks = step.hasInput ? step.sticks : nil
            if step.hasInput {
                try await Task.sleep(for: .milliseconds(step.holdMS))
                try Task.checkCancellation()
                releaseDisplayedMacroInput()
            }
            if step.delayMS > 0 { try await Task.sleep(for: .milliseconds(step.delayMS)) }
        }
        return true
    }

    private func clearMacroPlayback() {
        macroPlayback?.cancel()
        finishMacroPlayback()
    }

    private func finishMacroPlayback() {
        if macroPlayback != nil { releaseDisplayedMacroInput() }
        macroPlayback = nil
        activeMacroButton = nil
        activeMacroIsHeld = false
    }

    func releaseDisplayedMacroInput() {
        _ = ARMSX2Bridge.setTimedMacroButtons(0)
        displayedMacroMask = 0
        displayedMacroSticks = nil
    }

    func displaysPress(_ button: ARMSX2PadButton) -> Bool {
        let bit = Int(button.rawValue)
        return bit < PadMacroKey.allCases.count && displayedMacroMask & (1 << bit) != 0
    }

    func cancelPadMacro() {
        macroDeadlines.values.forEach { $0.cancel() }
        macroDeadlines.removeAll()
        macroDeadlineIDs.removeAll()
        macroGestures.removeAll()
        clearMacroPlayback()
        lastMacroGesture = nil
    }
    private func captureScreenshot() {
        guard !capturingFrame else { return }
        capturingFrame = true
        Task {
            defer { capturingFrame = false }
            do {
                // The bridge snapshots the GS output, before UIKit composites the pad.
                guard let png = await ARMSX2Bridge.capturePausedFrame(), !png.isEmpty else {
                    throw CocoaError(.fileReadUnknown)
                }
                try await Self.saveFrame(png)
                feedback.presentStatusMessage(settings.localized("PNG saved to Screenshots"))
            } catch {
                feedback.presentImportantStatusMessage(settings.localized("Could not save screenshot."))
            }
        }
    }

    nonisolated private static func saveFrame(_ png: Data) async throws {
        let directory = URL.documentsDirectory.appending(path: "Screenshots", directoryHint: .isDirectory)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let stamp = Date.now.ISO8601Format().replacingOccurrences(of: ":", with: "-")
        let file = "ARMSX2-\(stamp)-\(UUID().uuidString.prefix(8)).png"
        try png.write(to: directory.appending(path: file), options: .atomic)
    }

    static func cycleOsdPreset(feedback: GameplayFeedback) {
        let settings = SettingsStore.shared
        let allPresets: [OsdPreset] = OsdPreset.allCases
        guard let currentIndex = allPresets.firstIndex(of: settings.osdPreset) else {
            return
        }
        let nextIndex = (currentIndex + 1) % allPresets.count
        let nextPreset = allPresets[nextIndex]

        settings.osdPreset = nextPreset
        ARMSX2Bridge.setPerformanceOverlayVisible(nextPreset != .off)

        let label = nextPreset != .off
            ? settings.localized(nextPreset.label)
            : settings.localized("OFF")
        feedback.presentStatusMessage("OSD: \(label)")
    }

    func handleEmulationControllerShortcut(
        _ shortcut: EmulationControllerShortcut
    ) {
        guard !saveStateShortcutOperationActive,
              ARMSX2Bridge.isVMRunning() else { return }

        switch shortcut {
        case .saveLastState:
            requestSaveToLastState()
        case .loadLastState:
            requestLoadFromLastState()
        case .increaseSpeed:
            if let percent = adjustActiveEmulationSpeed(byPercent: 25) {
                feedback.presentStatusMessage(
                    "\(settings.localized("Emulation Speed")): \(percent)%"
                )
            }
        case .decreaseSpeed:
            if let percent = adjustActiveEmulationSpeed(byPercent: -25) {
                feedback.presentStatusMessage(
                    "\(settings.localized("Emulation Speed")): \(percent)%"
                )
            }
        case .enableFastForward:
            settings.fastForwardScalar = 10.0
            settings.setRuntimeFastForwardEnabled(true)
            feedback.presentStatusMessage(settings.localized("Fast Forward: ON (1000%)"))
        case .disableFastForward:
            session.runtimeShortcutSpeedPercent = 100
            settings.setRuntimeFastForwardEnabled(false)
            feedback.presentStatusMessage(settings.localized("Fast Forward: OFF (100%)"))
        case .undoSaveState:
            undoSaveStateAction()
        }
    }

    @discardableResult
    private func adjustActiveEmulationSpeed(byPercent delta: Int) -> Int? {
        if ARMSX2Bridge.limiterMode() == 1 {
            let currentPercent = Int((settings.fastForwardScalar * 100).rounded())
            let nextPercent = min(
                max(currentPercent + delta, 125),
                1_000
            )
            guard nextPercent != currentPercent else { return nil }
            settings.fastForwardScalar = Float(nextPercent) / 100.0
            settings.setRuntimeFastForwardEnabled(true)
            return nextPercent
        }

        let storedPercent = Int((SettingsStore.storedNominalScalar * 100).rounded())
        let currentPercent = session.runtimeShortcutSpeedPercent ?? storedPercent
        let minimumPercent = ARMSX2Bridge.isRetroAchievementsHardcoreActive()
            ? 100
            : 25
        let nextPercent = min(
            max(currentPercent + delta, minimumPercent),
            1_000
        )
        guard nextPercent != currentPercent else { return nil }
        session.runtimeShortcutSpeedPercent = nextPercent
        ARMSX2Bridge.setRuntimeEmulationSpeedPercent(Int32(nextPercent))
        return nextPercent
    }

    /// Saves to Quick Save at once. Saving over the last one leaves it one Undo away.
    private func requestSaveToLastState() {
        guard let quick = ARMSX2Bridge.saveStateSlots().first(where: { $0.slot == SaveStateSlot.quickSlot }) else {
            feedback.presentRetroAchievementsToast(
                title: settings.localized("Save states are not ready yet."),
                message: settings.localized(
                    "Wait until the game has fully identified, then try again."
                ),
                badgePath: "",
                duration: nil
            )
            return
        }
        let previous = SaveStateMetadataStore.shared.metadata(for: SaveStateFile(quick))
        let fileName = quick.fileName
        let slot = quick.slot
        saveStateUndo.finishIfTouching(slot: slot)
        beginSaveStateShortcutOperation()
        ARMSX2Bridge.saveState(toSlot: slot) { [self] success, backupToken in
            Task { @MainActor in
                finishSaveStateShortcutOperation()
                guard success,
                      let saved = ARMSX2Bridge.saveStateSlots().first(where: { $0.slot == slot })
                        .map(SaveStateFile.init) else {
                    feedback.presentImportantStatusMessage(
                        "\(settings.localized("Quick Save")): \(settings.localized("Try again after gameplay has fully loaded."))"
                    )
                    return
                }
                SaveStateMetadataStore.shared.recordSave(
                    of: saved,
                    playedSeconds: ARMSX2Bridge.currentGamePlayedSeconds(),
                    fresh: backupToken == nil
                )
                SaveStateAutoSave.shared.didWrite()
                if let backupToken {
                    showQuickSaveUndo(
                        .overwrite(slot: slot, backupToken: backupToken, fileName: fileName, previous: previous),
                        verb: settings.localized("Replaced"),
                        preview: saved.preview,
                        undoLabel: "Undo save over %@"
                    )
                } else {
                    feedback.presentRetroAchievementsToast(
                        title: settings.localized("Quick Saved"),
                        message: settings.localized("Saved State Created"),
                        badgePath: "",
                        duration: nil,
                        categoryTitle: settings.localized("Save Game State"),
                        symbolName: "square.stack.3d.up.fill",
                        imageData: saved.preview
                    )
                }
            }
        }
    }

    /// Loads Quick Save at once, keeping the moment before it one Undo away.
    private func requestLoadFromLastState() {
        guard !ARMSX2Bridge.isRetroAchievementsHardcoreActive() else {
            feedback.presentRetroAchievementsToast(
                title: settings.localized("Save State Unavailable"),
                message: settings.localized(
                    "Hardcore mode blocks loading save states."
                ),
                badgePath: "",
                duration: nil
            )
            return
        }

        guard let quick = ARMSX2Bridge.saveStateSlots().first(where: { $0.slot == SaveStateSlot.quickSlot }),
              quick.occupied else {
            feedback.presentRetroAchievementsToast(
                title: settings.localized("No Quick Save yet"),
                message: settings.localized("Create one by pressing")
                    + " \(settings.controller.controllerMacroSaveGameState.title).",
                badgePath: "",
                duration: nil
            )
            return
        }
        let preview = quick.previewPNGData
        beginSaveStateShortcutOperation()
        ARMSX2Bridge.loadState(
            fromSlot: quick.slot,
            expectedModified: quick.modifiedDate,
            keepingUndo: true
        ) { [self] success, undoPath in
            Task { @MainActor in
                finishSaveStateShortcutOperation()
                if success, let undoPath {
                    SaveStateAutoSave.shared.restart()
                    showQuickSaveUndo(
                        .load(path: undoPath),
                        verb: settings.localized("Loaded"),
                        preview: preview,
                        undoLabel: "Undo load of %@"
                    )
                } else if !success {
                    feedback.presentImportantStatusMessage(
                        "\(settings.localized("Quick Save")): \(settings.localized("Make sure it has a saved state first."))"
                    )
                }
            }
        }
    }

    private func showQuickSaveUndo(
        _ action: SaveStateUndoModel.Action,
        verb: String,
        preview: Data?,
        undoLabel: String
    ) {
        let name = settings.localized("Quick Save")
        let caption = verb
        saveStateUndo.show(
            .init(
                action: action,
                caption: caption,
                name: name,
                preview: preview,
                undoLabel: String(format: settings.localized(undoLabel), name)
            ),
            announcement: String(format: settings.localized("%1$@ %2$@. Undo is available."), caption, name)
        )
    }

    func undoSaveStateAction() {
        guard saveStateUndo.item != nil else { return }
        saveStateUndo.undo { [self] ok in
            if !ok { feedback.presentImportantStatusMessage(settings.localized("Could not undo.")) }
        }
    }

    private func beginSaveStateShortcutOperation() {
        saveStateShortcutOperationActive = true
    }

    private func finishSaveStateShortcutOperation() {
        saveStateShortcutOperationActive = false
    }
}
