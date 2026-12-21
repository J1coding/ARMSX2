// GameplayOverlayModel.swift — The game screen's pause card route and child panel state
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

/// `.hidden` is gameplay, `.paused` the pause card, `.pausedPresenting` a child screen over it.
enum OverlayRoute: Equatable {
    case hidden
    case paused
    case pausedPresenting(QuickMenuDestination)
}

struct GameplayMacroTest: Sendable {
    let button: PadMacroButton?
    let sessionID: UUID
    let checkpoint: String
    var rapidFireDraft: PadRapidFireDraft? = nil
}

/// Owns a single take. Sampling stays in the native input pump; the UI only drains batches.
@MainActor
@Observable
final class GameplayMacroRecorder {
    let slot: SaveStateSlot?
    let options: PadMacroRecordOptions
    private(set) var steps: [PadMacroStep] = []
    private(set) var current: PadMacroRecordSample?
    private(set) var manualJoysticks = PadMacroStep.neutralSticks
    private(set) var elapsed = 0
    private(set) var recording = false
    private(set) var holdingForEdit = false
    private(set) var full = false
    var selected: UUID?
    @ObservationIgnored private var buffer: PadMacroRecordingBuffer
    @ObservationIgnored private var polling: Task<Void, Never>?
    @ObservationIgnored private var segmentBaseMS = 0
    @ObservationIgnored var pendingMacro: PadMacro?

    init(slot: SaveStateSlot?, options: PadMacroRecordOptions) {
        self.slot = slot
        self.options = options
        buffer = PadMacroRecordingBuffer(trimTrailingWait: options.trimTrailingWait)
    }

    var macro: PadMacro? {
        let macro = PadMacro(name: "Recorded Macro", steps: steps)
        return macro.isValid ? macro : nil
    }

    func start() {
        guard !recording, !ARMSX2Bridge.isRetroAchievementsHardcoreActive() else { return }
        steps.removeAll()
        selected = nil
        elapsed = 0
        full = false
        current = nil
        manualJoysticks = PadMacroStep.neutralSticks
        buffer = PadMacroRecordingBuffer(trimTrailingWait: options.trimTrailingWait)
        segmentBaseMS = 0
        startSegment()
    }

    private func startSegment() {
        holdingForEdit = false
        recording = true
        ARMSX2Bridge.beginMacroRecording(sticks: options.recordSticks, step: options.stickStep,
                                        maxMilliseconds: UInt32(max(0, options.limitSeconds * 1000 - segmentBaseMS)))
        polling = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                do { try await Task.sleep(for: .milliseconds(50)); try Task.checkCancellation() }
                catch { return }
                guard let self, recording else { return }
                drain(stopping: false)
                if full || elapsed >= options.limitSeconds * 1000 ||
                    !ARMSX2Bridge.isVMRunning() || ARMSX2Bridge.isRetroAchievementsHardcoreActive() {
                    stop()
                    return
                }
            }
        }
    }

    func stop() {
        holdingForEdit = false
        endSegment()
    }

    func pauseForEdit() {
        guard recording else { return }
        endSegment(trimTail: false)
        holdingForEdit = true
    }

    func resumeAfterEdit() {
        guard holdingForEdit, !recording else { return }
        holdingForEdit = false
        guard remainingMilliseconds >= 1_000, !full,
              !ARMSX2Bridge.isRetroAchievementsHardcoreActive() else { return }
        startSegment()
    }

    private var remainingMilliseconds: Int { options.limitSeconds * 1000 - segmentBaseMS }

    private func endSegment(trimTail: Bool = true) {
        guard recording else { return }
        polling?.cancel()
        polling = nil
        drain(stopping: true, trimTail: trimTail)
        segmentBaseMS = elapsed
        recording = false
        manualJoysticks = PadMacroStep.neutralSticks
    }

    func reset() {
        stop()
        steps.removeAll()
        current = nil
        elapsed = 0
        full = false
        selected = nil
    }

    func edit(_ step: PadMacroStep) {
        guard step.isValid else { return }
        buffer.edit(step)
        steps = buffer.steps
    }

    func setJoystick(_ joystick: PadMacroJoystick, direction: PadMacroJoystickDirection?) {
        guard recording, options.recordSticks else { return }
        let axes = direction?.axes ?? 0x7f7f
        manualJoysticks = joystick.setting(axes, in: manualJoysticks)
        ARMSX2Bridge.setMacroRecordingJoystick(UInt(joystick.rawValue), axes: axes)
    }

    func remove(_ id: UUID) {
        buffer.remove(id)
        steps = buffer.steps
        if selected == id { selected = nil }
    }

    private func drain(stopping: Bool, trimTail: Bool = true) {
        var segmentElapsed: UInt32 = 0
        let samples = PadMacroRecordSample.decode(
            ARMSX2Bridge.drainMacroRecording(stopping: stopping, elapsedMilliseconds: &segmentElapsed))
        elapsed = segmentBaseMS + Int(segmentElapsed)
        buffer.ingest(samples.map { sample in
            var shifted = sample
            shifted.timeMS += segmentBaseMS
            return shifted
        })
        if stopping { buffer.stop(at: elapsed, trimTail: trimTail) }
        if steps != buffer.steps { steps = buffer.steps }
        current = buffer.current
        full = buffer.full
    }
}

/// The pause card route, its child panels and the VM pause they hold. GameScreenView owns it as
/// @State, so none of it outlives the screen.
@MainActor
@Observable
final class GameplayOverlayModel {
    var overlayRoute: OverlayRoute = .hidden {
        // The sheet binding's setter never runs for a teardown, so the request goes with the route.
        didSet {
            if overlayRoute != .pausedPresenting(.reportProblem) { reportRequest = nil }
            if overlayRoute == .hidden {
                discardPauseCapture()
                gsCapture.ranSincePause = false
            }
        }
    }
    // The pause menu child last opened. Its row takes focus when the card returns.
    var pauseMenuChild: QuickMenuDestination?
    var pauseCardFoldMemory: QuickMenuFoldMemory?
    var reportRequest: ReportSheetRequest?
    private var reportCapture: Task<Void, Never>?
    var cheatsSession = CheatsPatchesSession()
    var runtimePerGameSettingsEntry: ISOEntry?
    var runtimePerGameSettings: [ARMSX2PerGameKey: Any]?
    var runtimePerGameStartsInGameController = false
    var runtimePerGameStartsInShaders = false
    var runtimePerGameLivePreviewPresentation:
        PerGameLivePreviewPresentation = .editing
    var runtimePerGameLivePreviewDismissRequest: UInt64 = 0
    // Optional, so the per-game panel's observable state goes when the panel closes.
    var runtimePerGameLivePreviewToast:
        PerGameLivePreviewToastState?
    var resumeGameplayTask: Task<Void, Never>?
    private var quickMenuResourceReleaseTask: Task<Void, Never>?
    var runtimePadLayoutIdentity: PadLayoutGameIdentity?
    private(set) var runtimeOverlayPauseActive = false
    /// Runs the game for a graphics capture; the pause rule below lets it.
    let gsCapture = GSCaptureController()
    /// The pause menu's own capture, until it is reported, kept or the menu closes.
    var pauseCapture: PauseCaptureState? {
        didSet { if pauseCapture != .running { pauseCaptureResumeRefused = false } }
    }
    /// Resume was refused while the pause menu's capture ran; the menu says it is finishing.
    var pauseCaptureResumeRefused = false
    var pauseCaptureSharing: ShareSheetItem?
    /// Handed to the next Report a Problem sheet ("Report it").
    var reportCaptureFiles: GSCaptureFiles?
    private(set) var macroTest: GameplayMacroTest?
    private(set) var macroTestBusy = false
    private(set) var macroTestRestoreFailed = false
    var macroButtonDraftAfterTest: PadMacroButton?
    var rapidFireDraftAfterTest: PadRapidFireDraft?
    var macroDraftAfterRecording: PadMacro?
    private(set) var macroRecorder: GameplayMacroRecorder?
    private(set) var macroRewinding = false
    private(set) var macroReplayElapsed: Int?
    private(set) var macroReplayPreparing = false
    private(set) var macroTakePreparing = false
    @ObservationIgnored private var macroTakeCheckpoint: String?
    @ObservationIgnored private var macroReplayTask: Task<Void, Never>?
    @ObservationIgnored private var macroTestIsRestoring = false
    @ObservationIgnored private var macroTestGeneration: UUID?

    private let feedback: GameplayFeedback
    private let shortcuts: GameplayShortcutCoordinator
    private let session = GameSession.shared
    private let settings = SettingsStore.shared
    private let appState = AppState.shared

    init(feedback: GameplayFeedback, shortcuts: GameplayShortcutCoordinator) {
        self.feedback = feedback
        self.shortcuts = shortcuts
        gsCapture.onRunsGameChange = { [weak self] in self?.updateRuntimeOverlayPause() }
    }

    func updateRuntimeOverlayPause() {
        // A save-state macro keeps the VM paused until its CPU-thread work is done.
        let perGameEditorIsVisible: Bool
        if case .pausedPresenting(let destination) = overlayRoute {
            perGameEditorIsVisible = destination == .perGame
                || destination == .gameController
                || destination == .shaders
        } else {
            perGameEditorIsVisible = false
        }
        let previewRunsGame = perGameEditorIsVisible
            && runtimePerGameLivePreviewPresentation.runsGame
        let shouldPause = (overlayRoute != .hidden && !previewRunsGame && !gsCapture.runsGame) || macroTestBusy || macroTestRestoreFailed
            || (macroRecorder != nil && macroTest != nil && macroRecorder?.recording != true
                && macroReplayElapsed == nil && !macroRecorderRestoreRecovery)
            || shortcuts.operationActive
        guard runtimeOverlayPauseActive != shouldPause else { return }

        runtimeOverlayPauseActive = shouldPause
        if ARMSX2Bridge.isVMRunning() {
            ARMSX2Bridge.setVMPaused(shouldPause)
        }
    }

    func beginMacroTest(button: PadMacroButton, slot: SaveStateSlot) {
        beginMacroWorkspace(button: button, slot: slot, options: nil)
    }

    func beginRapidFireTest(draft: PadRapidFireDraft, slot: SaveStateSlot) {
        beginMacroWorkspace(button: draft.value, slot: slot, options: nil, rapidFireDraft: draft)
    }

    func beginMacroRecording(slot: SaveStateSlot, options: PadMacroRecordOptions) {
        guard PadMacroLibrary.shared.macros.count < PadMacroLibrary.maxMacros else {
            feedback.presentImportantStatusMessage("Macro Studio is full. Delete a macro before recording another.")
            return
        }
        beginMacroWorkspace(button: nil, slot: slot, options: options)
    }

    /// The pad shortcut uses the current game as its starting point, without touching any slot.
    func toggleDirectMacroRecording() {
        if let macroRecorder {
            if macroRecorder.recording { stopMacroTake() }
            else if macroRecorder.steps.isEmpty { startMacroTake() }
            return
        }
        guard overlayRoute == .hidden, !runtimeOverlayPauseActive, !macroTestBusy, macroTest == nil,
              let sessionID = session.emulationSessionID, ARMSX2Bridge.isVMRunning() else { return }
        guard !ARMSX2Bridge.isRetroAchievementsHardcoreActive() else {
            feedback.presentImportantStatusMessage("Hardcore Mode disables macro recording.")
            return
        }
        guard PadMacroLibrary.shared.macros.count < PadMacroLibrary.maxMacros else {
            feedback.presentImportantStatusMessage("Macro Studio is full. Delete a macro before recording another.")
            return
        }
        let generation = UUID()
        macroTestGeneration = generation
        macroTestBusy = true
        session.cancelEmulationOnlyTransition()
        shortcuts.cancelPadMacro()
        updateRuntimeOverlayPause()
        ARMSX2Bridge.captureMacroRecordingCheckpoint { [self] path in
            Task { @MainActor in
                guard macroTestGeneration == generation, session.emulationSessionID == sessionID,
                      overlayRoute == .hidden, appState.currentScreen == .playing,
                      UIApplication.shared.applicationState == .active else {
                    if let path { ARMSX2Bridge.discardUndoLoadState(atPath: path) }
                    if macroTestGeneration == generation { abandonMacroTest(); updateRuntimeOverlayPause() }
                    return
                }
                macroTestBusy = false
                guard let path else {
                    macroTestGeneration = nil
                    updateRuntimeOverlayPause()
                    feedback.presentImportantStatusMessage("Couldn’t start recording. Try again once the game and memory card are ready.")
                    return
                }
                macroTest = GameplayMacroTest(button: nil, sessionID: sessionID, checkpoint: path)
                var options = PadMacroRecordOptions()
                options.recordSticks = settings.controller.macroRecordJoysticks
                macroRecorder = GameplayMacroRecorder(slot: nil, options: options)
                // This checkpoint also serves as the rollback point for a direct recording.
                macroRecorder?.start()
                updateRuntimeOverlayPause()
            }
        }
    }

    private func beginMacroWorkspace(button: PadMacroButton?, slot: SaveStateSlot, options: PadMacroRecordOptions?,
                                     rapidFireDraft: PadRapidFireDraft? = nil) {
        guard overlayRoute == .pausedPresenting(.functionButtons), !macroTestBusy, macroTest == nil,
              let sessionID = session.emulationSessionID, slot.occupied,
              ARMSX2Bridge.isVMRunning(), !ARMSX2Bridge.isRetroAchievementsHardcoreActive() else { return }
        let generation = UUID()
        macroTestGeneration = generation
        macroTestBusy = true
        macroRecorder = options.map { GameplayMacroRecorder(slot: slot, options: $0) }
        session.cancelEmulationOnlyTransition()
        shortcuts.cancelPadMacro()
        updateRuntimeOverlayPause()
        ARMSX2Bridge.loadMacroTestState(fromSlot: slot.slot, expectedModified: slot.modifiedDate) { [self] loaded, checkpoint in
            Task { @MainActor in
                guard session.emulationSessionID == sessionID, appState.currentScreen == .playing,
                      ARMSX2Bridge.isVMRunning() else {
                    if let checkpoint { ARMSX2Bridge.discardUndoLoadState(atPath: checkpoint) }
                    if macroTestGeneration == generation { abandonMacroTest() }
                    return
                }
                guard macroTestGeneration == generation,
                      overlayRoute == .pausedPresenting(.functionButtons) else {
                    if let checkpoint, macroTestGeneration == generation {
                        macroTest = GameplayMacroTest(button: button, sessionID: sessionID, checkpoint: checkpoint,
                                                      rapidFireDraft: rapidFireDraft)
                        finishMacroTest()
                    } else if let checkpoint {
                        ARMSX2Bridge.discardUndoLoadState(atPath: checkpoint)
                    }
                    return
                }
                guard let checkpoint else {
                    macroRecorder = nil
                    macroTestBusy = false
                    macroTestGeneration = nil
                    updateRuntimeOverlayPause()
                    feedback.presentImportantStatusMessage("Could not open this save state for a macro test.")
                    return
                }
                macroTest = GameplayMacroTest(button: button, sessionID: sessionID, checkpoint: checkpoint,
                                              rapidFireDraft: rapidFireDraft)
                if !loaded || UIApplication.shared.applicationState != .active {
                    finishMacroTest()
                    if !loaded { feedback.presentImportantStatusMessage("Could not load the selected save state.") }
                    return
                }
                macroTestBusy = false
                overlayRoute = .hidden
                updateRuntimeOverlayPause()
            }
        }
    }

    func finishMacroTest() {
        guard let test = macroTest, let generation = macroTestGeneration,
              !macroTestIsRestoring, !macroReplayPreparing, !macroTakePreparing else { return }
        stopMacroTakePlayback()
        guard session.emulationSessionID == test.sessionID, ARMSX2Bridge.isVMRunning() else {
            abandonMacroTest()
            return
        }
        macroTestBusy = true
        macroRecorder?.stop()
        macroRecorderRestoreRecovery = false
        macroTestIsRestoring = true
        macroTestRestoreFailed = false
        shortcuts.cancelPadMacro()
        updateRuntimeOverlayPause()
        ARMSX2Bridge.undoLoadState(fromPath: test.checkpoint) { [self] restored in
            Task { @MainActor in
                guard macroTestGeneration == generation else { return }
                macroTestIsRestoring = false
                if restored {
                    discardMacroTakeCheckpoint()
                    macroButtonDraftAfterTest = test.rapidFireDraft == nil ? test.button : nil
                    rapidFireDraftAfterTest = test.rapidFireDraft
                    if let macro = macroRecorder?.pendingMacro {
                        macroDraftAfterRecording = macro
                    }
                    macroRecorder = nil
                    macroTest = nil
                    macroTestGeneration = nil
                    overlayRoute = .pausedPresenting(.functionButtons)
                } else {
                    macroTestRestoreFailed = true
                    // Keep the VM paused and the checkpoint available for another attempt.
                    overlayRoute = .hidden
                }
                macroTestBusy = false
                updateRuntimeOverlayPause()
            }
        }
    }

    func abandonMacroTest() {
        clearMacroReplay()
        discardMacroTakeCheckpoint()
        macroRecorder?.stop()
        macroRecorder = nil
        macroDraftAfterRecording = nil
        macroRewinding = false
        macroRecorderRestoreRecovery = false
        if let macroTest { ARMSX2Bridge.discardUndoLoadState(atPath: macroTest.checkpoint) }
        macroTest = nil
        macroButtonDraftAfterTest = nil
        rapidFireDraftAfterTest = nil
        macroTestBusy = false
        macroTestRestoreFailed = false
        macroTestIsRestoring = false
        macroTakePreparing = false
        macroTestGeneration = nil
    }

    func resumeMacroTestAfterRestoreFailure() {
        guard macroTest != nil, macroTestRestoreFailed, !macroTestBusy else { return }
        macroTestRestoreFailed = false
        if macroRecorder != nil {
            // Let the PS2 finish its card work without changing the recorded take.
            macroRecorderRestoreRecovery = true
        }
        updateRuntimeOverlayPause()
    }

    private(set) var macroRecorderRestoreRecovery = false

    func startMacroTake() {
        guard let macroRecorder, let test = macroTest, let generation = macroTestGeneration,
              !macroRecorder.recording, !macroTestBusy, !macroTestRestoreFailed,
              macroReplayElapsed == nil, !ARMSX2Bridge.isRetroAchievementsHardcoreActive() else { return }
        macroRecorderRestoreRecovery = false
        macroTakePreparing = true
        macroTestBusy = true
        shortcuts.cancelPadMacro()
        updateRuntimeOverlayPause()
        ARMSX2Bridge.captureMacroRecordingCheckpoint { [self] path in
            Task { @MainActor in
                guard macroTestGeneration == generation, session.emulationSessionID == test.sessionID else {
                    if let path { ARMSX2Bridge.discardUndoLoadState(atPath: path) }
                    if macroTestGeneration == generation { abandonMacroTest() }
                    return
                }
                macroTakePreparing = false
                macroTestBusy = false
                guard UIApplication.shared.applicationState == .active else {
                    if let path { ARMSX2Bridge.discardUndoLoadState(atPath: path) }
                    finishMacroTest()
                    return
                }
                guard let path else {
                    updateRuntimeOverlayPause()
                    feedback.presentImportantStatusMessage("Couldn’t save the take’s starting point. Try again once the memory card is ready.")
                    return
                }
                discardMacroTakeCheckpoint()
                macroTakeCheckpoint = path
                macroRecorder.start()
                updateRuntimeOverlayPause()
            }
        }
    }

    private func discardMacroTakeCheckpoint() {
        guard let path = macroTakeCheckpoint else { return }
        ARMSX2Bridge.discardUndoLoadState(atPath: path)
        macroTakeCheckpoint = nil
    }

    func stopMacroTake() {
        macroRecorder?.stop()
        updateRuntimeOverlayPause()
    }

    func pauseMacroTakeForEdit() {
        macroRecorder?.pauseForEdit()
        updateRuntimeOverlayPause()
    }

    func resumeMacroTakeAfterEdit() {
        guard !macroTestBusy, !macroTestRestoreFailed, UIApplication.shared.applicationState == .active else { return }
        macroRecorder?.resumeAfterEdit()
        updateRuntimeOverlayPause()
    }

    func rewindMacroTake() {
        guard let recorder = macroRecorder, let generation = macroTestGeneration, let test = macroTest,
              !macroTestBusy, macroReplayElapsed == nil,
              !ARMSX2Bridge.isRetroAchievementsHardcoreActive() else { return }
        recorder.stop()
        macroRecorderRestoreRecovery = false
        macroTestBusy = true
        macroRewinding = true
        updateRuntimeOverlayPause()
        let completion: @Sendable (Bool) -> Void = { [self] loaded in
            Task { @MainActor in
                guard macroTestGeneration == generation else { return }
                macroTestBusy = false
                macroRewinding = false
                if loaded { recorder.reset() }
                else { feedback.presentImportantStatusMessage("Couldn’t rewind. The current take was kept.") }
                updateRuntimeOverlayPause()
            }
        }
        loadMacroStartingPoint(recorder, test: test, completion: completion)
    }

    func playMacroTake() {
        guard let recorder = macroRecorder, let take = recorder.macro, let test = macroTest,
              let generation = macroTestGeneration, !recorder.recording, !macroTestBusy,
              !macroTestRestoreFailed, macroReplayElapsed == nil else { return }
        guard !ARMSX2Bridge.isRetroAchievementsHardcoreActive() else {
            feedback.presentImportantStatusMessage("Hardcore Mode disables macro playback.")
            return
        }
        macroTestBusy = true
        macroReplayPreparing = true
        macroRecorderRestoreRecovery = false
        shortcuts.cancelPadMacro()
        updateRuntimeOverlayPause()
        loadMacroStartingPoint(recorder, test: test) { [self] loaded in
            Task { @MainActor in
                guard macroTestGeneration == generation else { return }
                macroReplayPreparing = false
                macroTestBusy = false
                guard loaded else {
                    updateRuntimeOverlayPause()
                    feedback.presentImportantStatusMessage("Couldn’t load the start of this take. The recording was kept.")
                    return
                }
                guard UIApplication.shared.applicationState == .active else {
                    finishMacroTest()
                    return
                }
                let plan = PadMacroPreviewPlan(steps: take.steps)
                // Arm before resuming so poll zero cannot pass without the take's first input.
                guard ARMSX2Bridge.armMacroRecordingReplay(plan.recordingReplayPhases) else {
                    updateRuntimeOverlayPause()
                    feedback.presentImportantStatusMessage("Couldn’t start playback. The recording was kept.")
                    return
                }
                macroReplayElapsed = 0
                shortcuts.displayRecordingReplayInput(plan.heldInput(at: 0))
                updateRuntimeOverlayPause()
                macroReplayTask = Task { @MainActor [weak self] in
                    guard let self else { return }
                    while macroTestGeneration == generation, session.emulationSessionID == test.sessionID,
                          ARMSX2Bridge.isVMRunning() {
                        let status = ARMSX2Bridge.macroRecordingReplayStatus()
                        guard status != 0 else { break }
                        let elapsed = Int(status & 0x7fff_ffff)
                        macroReplayElapsed = elapsed
                        shortcuts.displayRecordingReplayInput(plan.heldInput(at: Double(elapsed)))
                        do { try await Task.sleep(for: .milliseconds(16)); try Task.checkCancellation() }
                        catch { return }
                    }
                    guard macroTestGeneration == generation else { return }
                    clearMacroReplay()
                    updateRuntimeOverlayPause()
                }
            }
        }
    }

    func stopMacroTakePlayback() {
        guard macroReplayElapsed != nil else { return }
        clearMacroReplay()
        updateRuntimeOverlayPause()
    }

    private func clearMacroReplay() {
        macroReplayTask?.cancel()
        if macroReplayElapsed != nil { shortcuts.releaseDisplayedMacroInput() }
        macroReplayTask = nil
        macroReplayPreparing = false
        macroReplayElapsed = nil
    }

    private func loadMacroStartingPoint(_ recorder: GameplayMacroRecorder, test: GameplayMacroTest,
                                        completion: @escaping @Sendable (Bool) -> Void) {
        if let macroTakeCheckpoint {
            ARMSX2Bridge.rewindMacroRecordingCheckpoint(macroTakeCheckpoint, completion: completion)
        } else if let slot = recorder.slot {
            ARMSX2Bridge.rewindMacroTestState(fromSlot: slot.slot, expectedModified: slot.modifiedDate, completion: completion)
        } else {
            ARMSX2Bridge.rewindMacroRecordingCheckpoint(test.checkpoint, completion: completion)
        }
    }

    func editRecordedMacro() {
        guard let recorder = macroRecorder, let macro = recorder.macro, !macroTestBusy,
              macroReplayElapsed == nil else { return }
        recorder.pendingMacro = macro
        finishMacroTest()
    }

    /// Drops a closed destination's data once its removal animation ends, so none of it stays while the VM runs.
    @MainActor
    func scheduleInactiveQuickMenuResourceRelease(
        for route: OverlayRoute,
        reduceMotion: Bool
    ) {
        quickMenuResourceReleaseTask?.cancel()
        quickMenuResourceReleaseTask = Task { @MainActor in
            if reduceMotion {
                await Task.yield()
            } else {
                try? await Task.sleep(for: .milliseconds(220))
            }
            guard !Task.isCancelled, overlayRoute == route else { return }
            releaseInactiveQuickMenuPresentationResources(for: route)
            quickMenuResourceReleaseTask = nil
        }
    }

    @MainActor
    private func releaseInactiveQuickMenuPresentationResources(
        for route: OverlayRoute
    ) {
        let activeDestination: QuickMenuDestination?
        if case .pausedPresenting(let destination) = route {
            activeDestination = destination
        } else {
            activeDestination = nil
        }

        if activeDestination != .perGame
            && activeDestination != .gameController
            && activeDestination != .shaders {
            releasePerGamePresentationResources()
        }
        if activeDestination != .cheats {
            PatchStore.shared.releasePresentationResources()
        }
    }

    @MainActor
    private func releasePerGamePresentationResources() {
        ARMSX2Bridge.setPerGameLivePreviewAudioMuted(false)
        runtimePerGameSettingsEntry = nil
        runtimePerGameSettings = nil
        runtimePerGameStartsInGameController = false
        runtimePerGameStartsInShaders = false
        runtimePerGameLivePreviewPresentation = .editing
        runtimePerGameLivePreviewDismissRequest = 0
        runtimePerGameLivePreviewToast?.clear()
        runtimePerGameLivePreviewToast = nil
    }

    @MainActor
    func releaseAllQuickMenuPresentationResources() {
        quickMenuResourceReleaseTask?.cancel()
        quickMenuResourceReleaseTask = nil
        releasePerGamePresentationResources()
        PatchStore.shared.releasePresentationResources()
    }

    @MainActor
    func resumeGameplayAfterControllerRelease(controllerInput: MenuControllerInputRouter?) {
        // The pause menu's capture runs the game itself and pauses it again; resuming would cut it short.
        guard pauseCapture != .running else {
            // Said in the menu: the status banner sits behind the controller shortcut bar.
            pauseCaptureResumeRefused = true
            UIAccessibility.post(notification: .announcement, argument: settings.localized("Finishing the graphics capture…"))
            return
        }
        resumeGameplayTask?.cancel()
        guard controllerInput?.pressedFaceButton == .cross else {
            overlayRoute = .hidden
            return
        }

        // Keep input until Cross is up, or the press that chose Resume reaches the VM.
        resumeGameplayTask = Task { @MainActor in
            while controllerInput?.pressedFaceButton == .cross {
                try? await Task.sleep(for: .milliseconds(8))
                guard !Task.isCancelled else { return }
            }
            try? await Task.sleep(for: .milliseconds(16))
            guard !Task.isCancelled else { return }
            resumeGameplayTask = nil
            overlayRoute = .hidden
        }
    }

    /// `.perGame` needs the VM-safe settings load. Every other destination opens over the card.
    func openPauseMenuChild(_ destination: QuickMenuDestination, gameMenuAvailable: Bool) {
        // A panel can change the game (a state load, a cheat) under the capture's open dump: drop the capture first.
        if pauseCapture == .running { discardPauseCapture() }
        pauseMenuChild = destination
        // No `default`, so a new destination without a presentation fails to compile.
        switch destination {
        case .perGame:
            MenuAudioPackManager.shared.playEvent(.uiToast)
            openPerGameSettingsForCurrentGame(gameMenuAvailable: gameMenuAvailable)
        case .gameController:
            MenuAudioPackManager.shared.playEvent(.uiToast)
            openPerGameSettingsForCurrentGame(
                gameMenuAvailable: gameMenuAvailable,
                initiallySelectingGameController: true
            )
        case .cheats:
            MenuAudioPackManager.shared.playEvent(.uiToast)
            cheatsSession = CheatsPatchesSession()
            overlayRoute = .pausedPresenting(destination)
        case .controllerSkin:
            openRuntimeControllerSkinPicker()
        case .shaders:
            MenuAudioPackManager.shared.playEvent(.uiToast)
            openPerGameSettingsForCurrentGame(
                gameMenuAvailable: gameMenuAvailable,
                initiallySelectingShaders: true
            )
        case .reportProblem:
            guard let id = SessionStore.currentID else { return }
            MenuAudioPackManager.shared.playEvent(.uiToast)
            reportRequest = nil
            overlayRoute = .pausedPresenting(destination)
            // Captured once per tap; nil opens the sheet without a frame.
            reportCapture?.cancel()
            reportCapture = Task { @MainActor in
                let png = await ARMSX2Bridge.capturePausedFrame()
                guard !Task.isCancelled, overlayRoute == .pausedPresenting(.reportProblem) else { return }
                reportRequest = ReportSheetRequest(sessionID: id, pausedFramePNG: png, capture: reportCaptureFiles)
                reportCaptureFiles = nil
            }
        case .speed, .saveStates, .retroAchievements, .padLayout, .functionButtons, .resetROM,
             .clearCache, .changeDisc:
            overlayRoute = .pausedPresenting(destination)
        }
    }

    private func openRuntimeControllerSkinPicker() {
        let serial = PadLayoutGameIdentity.normalizedSerial(
            runtimePadLayoutIdentity?.serial ?? session.gameplayPadSerial
        )
        let proposals = AutomaticCustomSkinManager.shared
            .installedProposals(forSerial: serial)
        guard !proposals.isEmpty else {
            feedback.presentImportantStatusMessage(
                settings.localized(
                    "Controller skins need a running game with a valid serial."
                )
            )
            return
        }

        MenuAudioPackManager.shared.playEvent(.uiToast)
        overlayRoute = .pausedPresenting(.controllerSkin)
    }

    func dismissRuntimeControllerSkinPicker(playsSound: Bool) {
        guard overlayRoute == .pausedPresenting(.controllerSkin) else { return }
        if playsSound {
            MenuAudioPackManager.shared.playEvent(.return)
        }
        overlayRoute = .paused
    }

    /// Presents a child sheet from the route. Dismissal returns to `.paused` unless a teardown already left it.
    func childPresentedBinding(_ child: QuickMenuDestination) -> Binding<Bool> {
        // Half open, runtimeQuickMenuOverlay hosts the child instead and a fold keeps the route.
        Binding(
            get: { [self] in overlayRoute == .pausedPresenting(child) && !appState.hingePartiallyOpen },
            set: { [self] isPresented in
                guard !isPresented, !appState.hingePartiallyOpen else { return }
                if case .pausedPresenting(let active) = overlayRoute, active == child {
                    overlayRoute = .paused
                }
            }
        )
    }

    /// Same hand-off as childPresentedBinding, but the sheet's content is the request.
    var reportRequestBinding: Binding<ReportSheetRequest?> {
        Binding(
            get: { [self] in
                overlayRoute == .pausedPresenting(.reportProblem) && !appState.hingePartiallyOpen ? reportRequest : nil
            },
            set: { [self] request in
                guard request == nil, !appState.hingePartiallyOpen else { return }
                reportRequest = nil
                if overlayRoute == .pausedPresenting(.reportProblem) { overlayRoute = .paused }
            }
        )
    }

    private func openPerGameSettingsForCurrentGame(
        gameMenuAvailable: Bool,
        initiallySelectingGameController: Bool = false,
        initiallySelectingShaders: Bool = false
    ) {
        runtimePerGameStartsInGameController =
            initiallySelectingGameController
        runtimePerGameStartsInShaders = initiallySelectingShaders
        let destination: QuickMenuDestination = initiallySelectingShaders
            ? .shaders
            : (initiallySelectingGameController ? .gameController : .perGame)
        ARMSX2Bridge.setPerGameLivePreviewAudioMuted(false)
        runtimePerGameLivePreviewPresentation = .editing
        if runtimePerGameLivePreviewToast == nil {
            runtimePerGameLivePreviewToast = PerGameLivePreviewToastState()
        } else {
            runtimePerGameLivePreviewToast?.clear()
        }
        // Use the VM-safe bridge path to avoid a disc-image scan while the game is running.
        guard let gameName = session.currentRuntimeGameName(gameMenuAvailable: gameMenuAvailable),
              let info = ARMSX2Bridge.gameSettingsForCurrentGame() else {
            runtimePerGameSettingsEntry = nil
            runtimePerGameSettings = nil
            withAnimation(.spring(response: 0.32, dampingFraction: 0.88)) {
                overlayRoute = .pausedPresenting(destination)
            }
            feedback.presentImportantStatusMessage(settings.localized("Per-game settings need a running game."))
            return
        }

        let serial = (info[.serial] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        runtimePerGameSettingsEntry = ISOEntry(
            name: gameName,
            fileURL: nil,
            bootPath: nil,
            coverURL: nil,
            coverSignature: nil,
            metadata: [.serial: serial, .crc: (info[.crc] as? String) ?? ""].filter { !$0.value.isEmpty },
            size: 0,
            isFavorite: false
        )
        runtimePerGameSettings = info
        withAnimation(.spring(response: 0.32, dampingFraction: 0.88)) {
            overlayRoute = .pausedPresenting(destination)
        }
    }

    func closePerGameSettingsOverlay() {
        ARMSX2Bridge.setPerGameLivePreviewAudioMuted(false)
        // Save/Cancel from Per-Game Settings return to the pause menu, not gameplay.
        withAnimation(.easeInOut(duration: 0.2)) {
            overlayRoute = .paused
        }
        // Cleanup waits for the fade, or the outgoing editor would show "No Game Active".
        runtimePerGameLivePreviewToast?.clear()
    }

    func resetCurrentROM() {
        // Leave the overlay first, so the pause state cannot re-pause a resetting VM.
        overlayRoute = .hidden
        session.resetCurrentVM()
        feedback.presentStatusMessage(settings.localized("Restarting ROM..."))
    }

    func clearCurrentGameCache(gameMenuAvailable: Bool) {
        guard let gameName = session.currentRuntimeGameName(gameMenuAvailable: gameMenuAvailable) else {
            feedback.presentImportantStatusMessage(settings.localized("Cache clear needs a running game."))
            return
        }

        let message = ARMSX2Bridge.clearCache(forISO: gameName)
        feedback.presentStatusMessage(message)
    }

    func changeDisc(to discName: String) {
        feedback.presentStatusMessage("Changing disc...")
        ARMSX2Bridge.changeDisc(toISO: discName) { [self] success in
            Task { @MainActor in
                if success {
                    feedback.presentStatusMessage("\(discName) inserted. Use the game's disc-swap prompt if needed.")
                } else {
                    feedback.presentImportantStatusMessage("Could not change discs. Open the game's disc-swap prompt first, or restart with the target disc.")
                }
            }
        }
    }

    func restartWithDisc(_ discName: String) {
        // Leave the overlay first, so the pause state cannot fight the teardown.
        overlayRoute = .hidden
        feedback.presentStatusMessage("Restarting with \(discName)...")
        session.shutdownAndBoot(isoName: discName)
    }

    func ejectDisc() {
        feedback.presentStatusMessage("Ejecting disc...")
        ARMSX2Bridge.ejectDisc { [self] success in
            Task { @MainActor in
                if success {
                    feedback.presentStatusMessage("Disc ejected")
                } else {
                    feedback.presentImportantStatusMessage("Could not eject the disc. Try again after the game has finished loading.")
                }
            }
        }
    }
}
