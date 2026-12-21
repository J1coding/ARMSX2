// GameScreenView.swift — Unified game screen (Metal + Virtual Pad + Menu)
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI
import UIKit
import GameController
import Observation

extension View {
    /// Compact controls that leave their live content visible and interactive.
    func liveEditingPanel() -> some View {
        padding(10)
            .frame(maxWidth: 430)
            .background(.regularMaterial, in: .rect(cornerRadius: 14))
            .padding(.horizontal, 12)
            .padding(.top, 6)
    }
}

private struct GameplayMacroRecorderPanel: View {
    let recorder: GameplayMacroRecorder
    let overlay: GameplayOverlayModel
    @State private var countdown: Int?
    @State private var editing = false
    @State private var confirmRewind = false
    @State private var confirmDiscard = false
    @State private var showJoysticks = false

    var body: some View {
        let liveStep = activeStep
        let plan = PadMacroPreviewPlan(steps: liveStep.map { recorder.steps + [$0] } ?? recorder.steps)
        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Label(recorder.recording ? "Recording" : overlay.macroReplayElapsed != nil ? "Playing Take" : "Macro Recorder",
                      systemImage: recorder.recording ? "record.circle.fill" : overlay.macroReplayElapsed != nil ? "play.fill" : "waveform")
                    .foregroundStyle(recorder.recording ? Color.red : Color.primary)
                    .font(.caption.bold())
                Spacer()
                Text("\(recorder.elapsed / 1000).\(recorder.elapsed % 1000 / 100) s")
                    .font(.caption.monospacedDigit())
                Button {
                    countdown = nil
                    if recorder.recording || !recorder.steps.isEmpty { confirmDiscard = true }
                    else { overlay.finishMacroTest() }
                } label: {
                    Image(systemName: "xmark.circle.fill")
                }
                .accessibilityLabel("Exit Recorder")
                .disabled(overlay.macroTestBusy || overlay.macroTestRestoreFailed)
            }
            if overlay.macroTestBusy {
                ProgressView(overlay.macroTakePreparing ? "Saving Starting Point…" :
                                overlay.macroReplayPreparing ? "Preparing Playback…" :
                                overlay.macroRewinding ? "Rewinding…" : "Restoring Game…").font(.caption)
            } else if overlay.macroTestRestoreFailed {
                Text("Restore failed. If a memory card is busy, let the game run briefly before retrying.")
                    .font(.caption2)
                HStack {
                    Button("Retry Restore") { overlay.finishMacroTest() }
                    Button("Continue Test") { overlay.resumeMacroTestAfterRestoreFailure() }
                }
                .buttonStyle(.bordered)
            } else {
                controls
                timeline(plan)
                if recorder.recording && recorder.options.recordSticks && showJoysticks {
                    PadMacroJoystickOctagons(axes: recorder.manualJoysticks, liveAxes: recorder.current?.sticks,
                                             onSelect: recorder.setJoystick)
                }
                if recorder.full {
                    Text("Step limit reached. Trim this take or use a lower stick detail on the next one.")
                        .font(.caption2).foregroundStyle(.orange)
                } else if recorder.recording, let liveStep {
                    Text(liveStep.glyphs).font(.caption.monospaced()).lineLimit(1)
                        .foregroundStyle(.secondary)
                } else if overlay.macroRecorderRestoreRecovery {
                    Text("The game is running to finish memory-card work. Try Save or Rewind again shortly.")
                        .font(.caption2).foregroundStyle(.secondary)
                }
            }
        }
        .liveEditingPanel()
        .task(id: countdown != nil) {
            guard let initial = countdown else { return }
            for value in stride(from: initial, through: 1, by: -1) {
                countdown = value
                do { try await Task.sleep(for: .seconds(1)); try Task.checkCancellation() }
                catch { return }
            }
            countdown = nil
            overlay.startMacroTake()
        }
        .alert("Rewind This Take?", isPresented: $confirmRewind) {
            Button("Rewind", role: .destructive) { overlay.rewindMacroTake() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("This restores the start of the take and clears the recording when the reload succeeds.")
        }
        .alert("Discard Recording?", isPresented: $confirmDiscard) {
            Button("Discard Take", role: .destructive) { overlay.finishMacroTest() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Your previous game position will be restored.")
        }
        .sheet(isPresented: $editing, onDismiss: overlay.resumeMacroTakeAfterEdit) { editTake }
    }

    @ViewBuilder
    private func timeline(_ plan: PadMacroPreviewPlan) -> some View {
        if let replayElapsed = overlay.macroReplayElapsed {
            let elapsed = Double(replayElapsed)
            PadMacroTimelineBar(plan: plan, selection: recorder.selected, elapsed: elapsed,
                                playing: true, activePreviewStep: plan.clip(at: elapsed)?.id) { _ in }
        } else {
            PadMacroTimelineBar(plan: plan, selection: recorder.selected,
                                elapsed: recorder.recording ? Double(plan.durationMS) : nil,
                                playing: recorder.recording, canSelectWhilePlaying: true) { id in
                guard recorder.steps.contains(where: { $0.id == id }) else { return }
                recorder.selected = id
                if recorder.recording { overlay.pauseMacroTakeForEdit() }
                editing = true
            }
            .accessibilityHidden(recorder.recording)
        }
    }

    private var activeStep: PadMacroStep? {
        guard recorder.recording, let sample = recorder.current else { return nil }
        let length = max(1, recorder.elapsed - sample.timeMS)
        if sample.hasInput {
            return PadMacroStep(id: liveStepID, keys: PadMacroKey.allCases.filter { sample.mask & $0.mask != 0 },
                                holdMS: length, delayMS: 0, sticks: sample.sticks)
        }
        return PadMacroStep(id: liveStepID, delayMS: length)
    }

    @State private var liveStepID = UUID()

    private var controls: some View {
        HStack(spacing: 8) {
            if let countdown {
                Button("Cancel \(countdown)", systemImage: "timer") { self.countdown = nil }
            } else if overlay.macroReplayElapsed != nil {
                Button("Stop Playback", systemImage: "stop.fill") { overlay.stopMacroTakePlayback() }
            } else if recorder.recording {
                Button("Stop", systemImage: "stop.fill") { overlay.stopMacroTake() }
                    .tint(.red)
                Button("Edit", systemImage: "slider.horizontal.3") {
                    overlay.pauseMacroTakeForEdit()
                    editing = true
                }
                .disabled(recorder.steps.isEmpty && recorder.current?.hasInput != true)
                if recorder.options.recordSticks {
                    Button("Sticks", systemImage: "circle.grid.cross") { showJoysticks.toggle() }
                        .accessibilityLabel(showJoysticks ? "Hide Joystick Directions" : "Show Joystick Directions")
                }
            } else {
                Button("Record", systemImage: "record.circle") {
                    if recorder.options.countdown > 0 { countdown = recorder.options.countdown }
                    else { overlay.startMacroTake() }
                }
                .tint(.red)
                .disabled(!recorder.steps.isEmpty || overlay.macroRecorderRestoreRecovery)
                Button { overlay.playMacroTake() } label: { Image(systemName: "play.fill") }
                    .disabled(recorder.macro == nil)
                    .accessibilityLabel("Play Take")
                    .accessibilityHint("Reloads the starting point and plays the recorded inputs.")
                Button {
                    if recorder.steps.isEmpty { overlay.rewindMacroTake() }
                    else { confirmRewind = true }
                } label: { Image(systemName: "backward.end.fill") }
                    .accessibilityLabel("Rewind to Save State")
                Button { editing = true } label: { Image(systemName: "slider.horizontal.3") }
                    .disabled(recorder.steps.isEmpty)
                    .accessibilityLabel("Edit Recorded Inputs")
                Spacer(minLength: 0)
                Button("Edit Recorded Macro", systemImage: "pencil") { overlay.editRecordedMacro() }
                    .disabled(recorder.macro == nil)
            }
        }
        .buttonStyle(.bordered)
        .controlSize(.small)
    }

    private var editTake: some View {
        NavigationStack {
            Form {
                Picker("Step", selection: Binding(get: { recorder.selected }, set: { recorder.selected = $0 })) {
                    Text("Select a step").tag(nil as UUID?)
                    ForEach(Array(recorder.steps.enumerated()), id: \.element.id) { index, step in
                        Text("\(index + 1). \(step.hasInput ? step.glyphs : "Wait")").tag(Optional(step.id))
                    }
                }
                if let step = recorder.steps.first(where: { $0.id == recorder.selected }) {
                    Section("Timing") {
                        if step.hasInput {
                            Stepper("Hold: \(step.holdMS) ms", value: binding(step, \.holdMS),
                                    in: PadMacroStep.minHold...PadMacroStep.maxHold, step: 10)
                        }
                        Stepper("Wait: \(step.delayMS) ms", value: binding(step, \.delayMS),
                                in: 0...PadMacroStep.maxDelay, step: 10)
                    }
                    Section("Controller") {
                        PadMacroControllerPalette(
                            selectedKeys: Set(step.keys),
                            selectedSticks: step.sticks,
                            onTap: { key in toggleTakeKey(key, step: step) },
                            onJoystick: { joystick, direction in updateTakeJoystick(joystick, direction: direction, step: step) }
                        )
                        if let sticks = step.sticks {
                            PadMacroStickFineAdjustments(sticks: sticks) { binding(step, \.sticks).wrappedValue = $0 }
                        }
                        Button("Delete Step", role: .destructive) { recorder.remove(step.id) }
                    }
                }
            }
            .navigationTitle("Edit Take")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) { Button("Done") { editing = false } }
            }
            .onAppear { if recorder.selected == nil { recorder.selected = recorder.steps.first?.id } }
        }
    }

    private func toggleTakeKey(_ key: PadMacroKey, step: PadMacroStep) {
        var updated = step
        if updated.keys.contains(key) { updated.keys.removeAll { $0 == key } }
        else { updated.keys.append(key) }
        recorder.edit(updated)
    }

    private func updateTakeJoystick(_ joystick: PadMacroJoystick, direction: PadMacroJoystickDirection?, step: PadMacroStep) {
        let axes = joystick.setting(direction?.axes ?? 0x7f7f, in: step.sticks ?? PadMacroStep.neutralSticks)
        binding(step, \.sticks).wrappedValue = axes == PadMacroStep.neutralSticks ? nil : axes
    }

    private func binding<T>(_ step: PadMacroStep, _ key: WritableKeyPath<PadMacroStep, T>) -> Binding<T> {
        Binding(get: { recorder.steps.first(where: { $0.id == step.id })?[keyPath: key] ?? step[keyPath: key] },
                set: { value in
                    guard var current = recorder.steps.first(where: { $0.id == step.id }) else { return }
                    current[keyPath: key] = value
                    recorder.edit(current)
                })
    }
}

private struct GameScreenSizePreferenceKey: PreferenceKey {
    static let defaultValue: CGSize = .zero
    static func reduce(value: inout CGSize, nextValue: () -> CGSize) {
        value = nextValue()
    }
}

struct GameScreenView: View {
    let showsGameplayControllerShortcutHelp: Bool

    init(showsGameplayControllerShortcutHelp: Bool) {
        self.showsGameplayControllerShortcutHelp = showsGameplayControllerShortcutHelp
        // Built together so the coordinator and the overlay raise their toasts on the banners this view shows.
        let feedback = GameplayFeedback()
        let shortcuts = GameplayShortcutCoordinator(feedback: feedback)
        _feedback = State(initialValue: feedback)
        _shortcuts = State(initialValue: shortcuts)
        _overlay = State(initialValue: GameplayOverlayModel(feedback: feedback, shortcuts: shortcuts))
    }

    @State private var appState = AppState.shared
    @State private var session = GameSession.shared
    @State private var settings = SettingsStore.shared
    @State private var dynamicSettings = SettingsStore.shared.dynamicThumbsticks
    @State private var layoutPresets = PadLayoutPresetStore.shared
    @State private var skinLibrary = VPadSkinLibraryStore.shared
    @State private var touchActionSession = VirtualPadTouchActionSession()
    @Environment(\.menuControllerInputRouter) private var controllerInput
    @State private var externalControllerConnected = false
    @State private var fullScreen = false
    @State private var menuButtonHidden = false
    @State private var vmMenuAvailable = false
    @State private var gameMenuAvailable = false
    @State private var feedback: GameplayFeedback
    @State private var shortcuts: GameplayShortcutCoordinator
    @State private var overlay: GameplayOverlayModel
    private let saveStateUndo = SaveStateUndoModel.shared
    @State private var previousHideHomeIndicator = false
    @State private var previousHideStatusBar = false
    @State private var wasBackgrounded = false
    // Bumped when the pad editor closes, so the pad is rebuilt with fresh UIKit controls.
    @State private var padRebuildToken = 0
    // A tap on the game shows the hidden menu button for a moment.
    @State private var menuButtonRevealed = false
    @State private var menuRevealTask: Task<Void, Never>?
    // Only the pause menu is keyed on this. The per-game panel holds unsaved edits.
    @State private var screenIsLandscape = true

    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        gameplayWithDeviceHooks
            .onChange(of: overlay.macroRecorder?.recording) { _, _ in
                overlay.updateRuntimeOverlayPause()
            }
            .onChange(of: session.emulationSessionID) { _, _ in
                shortcuts.cancelPadMacro()
                if overlay.macroTest != nil || overlay.macroTestBusy {
                    overlay.abandonMacroTest()
                    overlay.updateRuntimeOverlayPause()
                }
            }
            .persistentSystemOverlays(.hidden)
    }

    private var gameplayDecorated: some View {
        gameplayLayout
        // Gameplay must not move when an overlay raises a keyboard.
        .ignoresSafeArea(.keyboard)
        .accessibilityHidden(overlay.overlayRoute != .hidden)
        .overlay { gameplayFeedbackOverlay }
        .overlay { gameplayMenuOverlay }
        .overlay(alignment: .top) { saveStateUndoOverlay }
        .overlay(alignment: .top) { macroTestOverlay }
        .animation(reduceMotion ? nil : .easeInOut(duration: 0.2), value: overlay.overlayRoute)
        .onAppear(perform: startPresentation)
        .onDisappear(perform: stopPresentation)
    }

    private var gameplayLayout: some View {
        GeometryReader { geo in
            // The window.
            let screen = CGSize(
                width: geo.size.width + geo.safeAreaInsets.leading + geo.safeAreaInsets.trailing,
                height: geo.size.height + geo.safeAreaInsets.top + geo.safeAreaInsets.bottom
            )
            let isLandscape = screen.width > screen.height

            Group {
                if isLandscape {
                    let padInsets = landscapePadInsets(geo, screen: screen)
                    let pad = effectiveVirtualPadVisible ? landscapePad(
                        geo,
                        screen: screen,
                        layout: effectivePadLayoutSnapshot ?? PadLayoutStore.shared.snapshot(),
                        skin: effectivePadSkinDescriptor,
                        analogStickScale: settings.controller.analogStickScale
                    ) : nil
                    // Landscape: full-screen layout so pad coordinates match the layout editor.
                    ZStack {
                        PhoneGameSurface()
                            .onTapGesture { revealMenuButtonBriefly() }
                            .accessibilityElement(children: .ignore)
                            .accessibilityLabel(Text("Game display"))
                            .accessibilityAddTraits(.isImage)
                            .accessibilityHint(Text("VoiceOver image recognition can read on-screen text."))
                            .overlay { menuRevealTapCatcher }
                        AccessibilityHUDMirror()
                        if let pad {
                            VirtualControllerView(
                                isLandscape: true,
                                layoutSnapshot: pad.layout,
                                skinDescriptor: effectivePadSkinDescriptor,
                                touchActionSession: touchActionSession,
                                largeLayout: usesLargeLayout(windowSize: screen),
                                fitScale: pad.scale,
                                onFunction: performPadFunction,
                                onMacro: performPadMacro,
                                testMacroButton: testMacroButton
                            )
                            .padding(padInsets)
                            .environment(\.macroPlaybackArtwork, shortcuts)
                            .id(padRebuildToken)
                            .gameplayLaunchChrome(visible: session.gameplayLaunchControlsVisible)
                        }
                        dynamicCrosshairOverlay
                        menuButtonOverlay
                            .environment(\.layoutDirection, .leftToRight)
                            .padding(padInsets)
                            .gameplayLaunchChrome(visible: session.gameplayLaunchControlsVisible)
                    }
                    .ignoresSafeArea()
                } else {
                    // Portrait: the game below the Dynamic Island, the pad deck down to the home indicator.
                    VStack(spacing: 0) {
                        // The deck ignores the bottom inset, so it runs to the foot of the window.
                        let deckHeight = screen.height - geo.safeAreaInsets.top
                        // Tabletop only: a fold running down a portrait window leaves the layout alone.
                        let fold = geo.activeFold(book: false)
                        let (gameHeight, pad, _) = portraitGameSplit(
                            width: geo.size.width,
                            deckHeight: deckHeight,
                            bottomInset: geo.safeAreaInsets.bottom,
                            fold: fold,
                            layout: effectiveVirtualPadVisible ? effectivePadLayoutSnapshot ?? PadLayoutStore.shared.snapshot() : nil,
                            skin: effectivePadSkinDescriptor,
                            analogStickScale: settings.controller.analogStickScale
                        )
                        PhoneGameSurface()
                            .frame(height: gameHeight)
                            .clipped()
                            .onTapGesture { revealMenuButtonBriefly() }
                            .accessibilityElement(children: .ignore)
                            .accessibilityLabel(Text("Game display"))
                            .accessibilityAddTraits(.isImage)
                            .accessibilityHint(Text("VoiceOver image recognition can read on-screen text."))
                            .overlay {
                                ZStack {
                                    menuRevealTapCatcher
                                    AccessibilityHUDMirror()
                                    dynamicCrosshairOverlay
                                }
                            }
                        if let fold {
                            Color.black.frame(height: fold.height)
                        }

                        if let pad {
                            ZStack {
                                Color.black
                                VirtualControllerView(
                                    layoutSnapshot: pad.layout,
                                    skinDescriptor: effectivePadSkinDescriptor,
                                    touchActionSession: touchActionSession,
                                    largeLayout: usesLargeLayout(windowSize: screen),
                                    fitScale: pad.scale,
                                    onFunction: performPadFunction,
                                    onMacro: performPadMacro,
                                    testMacroButton: testMacroButton
                                )
                                .frame(maxWidth: .infinity, maxHeight: .infinity)
                                .environment(\.macroPlaybackArtwork, shortcuts)
                                .gameplayLaunchChrome(visible: session.gameplayLaunchControlsVisible)
                            }
                            .frame(maxWidth: .infinity, maxHeight: .infinity)
                            .id(padRebuildToken)
                        }
                    }
                    .overlay(alignment: .topTrailing) {
                        if !menuButtonHidden || menuButtonRevealed {
                            menuButton()
                                .padding(.top, 8)
                                .padding(.trailing, 4)
                                .gameplayLaunchChrome(visible: session.gameplayLaunchControlsVisible)
                        }
                    }
                    .ignoresSafeArea(.container, edges: .bottom)
                    // Black fills the top safe area the game stays out of. The root is black only after a boot.
                    .background(Color.black.ignoresSafeArea())
                }
            }
            .preference(key: GameScreenSizePreferenceKey.self, value: screen)
            // Off the safe region, not the preference: the status bar moves one, not the other.
            .onChange(of: geo.size) { _, _ in syncFullscreenStateFromWindow() }
        }
        .onPreferenceChange(GameScreenSizePreferenceKey.self) { size in
            // The window, so only a real rotation reaches this.
            let landscape = size.width > size.height
            if screenIsLandscape != landscape {
                screenIsLandscape = landscape
            }
        }
    }

    private var gameplayFeedbackOverlay: some View {
        GameplayToastOverlays(feedback: feedback, livePreviewToast: overlay.runtimePerGameLivePreviewToast)
        .overlay {
            if showsGameplayControllerShortcutHelp, overlay.overlayRoute == .hidden {
                GameplayControllerShortcutHelpOverlay(
                    settings: settings,
                    controllerInput: controllerInput
                )
                    .transition(.opacity.combined(with: .scale(scale: 0.96)))
            }
        }
    }

    private var gameplayMenuOverlay: some View {
        GameplayOverlayHost(
                overlay: overlay,
                feedback: feedback,
                userVirtualPadVisible: $session.userVirtualPadVisible,
                fullScreen: $fullScreen,
                menuButtonHidden: $menuButtonHidden,
                vmMenuAvailable: vmMenuAvailable,
                gameMenuAvailable: gameMenuAvailable,
                virtualPadHiddenByController: virtualPadHiddenByController,
                activePadLayoutDisplayName: activePadLayoutDisplayName,
                effectivePadSkinDescriptor: effectivePadSkinDescriptor,
                runtimePadLayoutEditorContext: runtimePadLayoutEditorContext,
                screenIsLandscape: screenIsLandscape,
                applyControllerSkin: applyControllerSkin,
                finishRuntimePadLayoutEditing: finishRuntimePadLayoutEditing
        )
    }

    private func startPresentation() {
            let nativeEmulationOnlyMode = ARMSX2Bridge.isEmulationOnlyModeActive()
            // Back on a stripped VM, do not recreate what Emulation-Only Mode released.
            if !session.isEmulationOnlyMode && nativeEmulationOnlyMode {
                if session.restoreEmulationOnlyPresentation(makeEmulationOnlyPresentation) {
                    finishEmulationOnlyActivation()
                }
            } else if !session.isEmulationOnlyMode {
                FrameTimeDynamicResolutionController.shared.resumeAfterEmulationOnlyMode()
            }
            enterGameplaySystemChromeMode()
            syncFullscreenStateFromWindow()
            applyInitialFullscreenPreference()
            refreshExternalControllerConnectionState()
            refreshRuntimeMenuState()
            feedback.consumePendingRetroAchievementsToast()
            enterEmulationOnlyModeIfReady()
    }

    private func stopPresentation() {
            shortcuts.cancelPadMacro()
            overlay.abandonMacroTest()
            overlay.resumeGameplayTask?.cancel()
            overlay.resumeGameplayTask = nil
            overlay.releaseAllQuickMenuPresentationResources()
            session.dropEmulationOnlyTransition()
            feedback.statusBanner.cancelDismiss()
            feedback.achievementsBanner.cancelDismiss()
            cancelMenuButtonReveal()
            leaveGameplaySystemChromeMode()
    }

    private var gameplayWithSessionHooks: some View {
        gameplayDecorated
        // Pause ownership also covers a stopped take and save-state I/O.
        .onChange(of: overlay.overlayRoute) { _, route in
            if route != .hidden { shortcuts.cancelPadMacro() }
            if route == .hidden { (overlay.pauseMenuChild, overlay.pauseCardFoldMemory) = (nil, nil) }
            if route == .paused {
                // Child dismissal and background re-entry reach the card without an open action.
                refreshRuntimeMenuState()
            }
            overlay.updateRuntimeOverlayPause()
            updateRuntimeControllerMenuOwnership()
            overlay.scheduleInactiveQuickMenuResourceRelease(for: route, reduceMotion: reduceMotion)
        }
        .onChange(of: shortcuts.operationActive) { _, active in
            if active { shortcuts.cancelPadMacro() }
            overlay.updateRuntimeOverlayPause()
            updateRuntimeControllerMenuOwnership()
        }
        .onChange(of: controllerInput?.latestQuickPauseRequest) { _, request in
            guard request != nil,
                  overlay.overlayRoute == .hidden,
                  !shortcuts.operationActive else { return }
            if overlay.macroTest != nil { overlay.finishMacroTest(); return }
            if settings.controller.hapticFeedback { GameEventHaptics.shared.medium.impactOccurred() }
            controllerInput?.setMenuActive(true)
            controllerInput?.playFeedback(.tabTransition)
            refreshRuntimeMenuState()
            overlay.overlayRoute = .paused
        }
        .onChange(of: controllerInput?.latestEmulationShortcutRequest) { _, request in
            guard let request, overlay.overlayRoute == .hidden, overlay.macroTest == nil else { return }
            shortcuts.handleEmulationControllerShortcut(request.shortcut)
        }
        // Not scenePhase: this view lives in SDL's UIKit scene, where it stays .background.
        .onReceive(NotificationCenter.default.publisher(for: UIApplication.didEnterBackgroundNotification)) { _ in
            shortcuts.cancelPadMacro()
            if overlay.macroTest != nil { overlay.finishMacroTest() }
            wasBackgrounded = true
        }
        .onReceive(NotificationCenter.default.publisher(for: UIApplication.didBecomeActiveNotification)) { _ in
            syncFullscreenStateFromWindow()
            // Back from the background, open the pause menu so resuming is deliberate.
            if wasBackgrounded && overlay.overlayRoute == .hidden && overlay.macroTest == nil {
                refreshRuntimeMenuState()
                overlay.overlayRoute = .paused
            }
            wasBackgrounded = false
        }
    }

    private var gameplayWithChromeHooks: some View {
        gameplayWithSessionHooks
        .onChange(of: fullScreen) { _, isEnabled in
            applyFullscreenState(isEnabled)
        }
        .onChange(of: session.gameplayLaunchTransition?.id) { previous, current in
            // Keep system chrome still until the launch card's transition has faded away.
            guard previous != nil, current == nil else { return }
            applyFullscreenState(fullScreen)
        }
        .onChange(of: settings.appearance.hideGameplayStatusBar) { _, _ in
            updateGameplayStatusBar(forFullscreen: fullScreen)
        }
        .onChange(of: settings.controller.hideMenuButton) { _, isHidden in
            if menuButtonHidden != isHidden {
                menuButtonHidden = isHidden
            }
            cancelMenuButtonReveal()
        }
        .onChange(of: settings.emulationOnlyModeEnabled) { _, isEnabled in
            if isEnabled {
                enterEmulationOnlyModeIfReady()
            } else {
                session.cancelEmulationOnlyTransition()
            }
        }
        .onChange(of: session.emulationOnlyStartupReady) { _, isReady in
            if isReady {
                enterEmulationOnlyModeIfReady()
            }
        }
    }

    private var gameplayWithDeviceHooks: some View {
        gameplayWithChromeHooks
        .onReceive(NotificationCenter.default.publisher(for: .ARMSX2iOSRuntimeMenuStateChanged)) { _ in
            refreshRuntimeMenuState()
        }
        .onReceive(
            NotificationCenter.default.publisher(
                for: .ARMSX2iOSEmulationOnlyResourcesReleased
            )
        ) { _ in
            finishEmulationOnlyActivation()
        }
        .onReceive(NotificationCenter.default.publisher(for: .GCControllerDidConnect)) { _ in
            refreshExternalControllerConnectionState()
            enterEmulationOnlyModeIfReady()
        }
        .onReceive(NotificationCenter.default.publisher(for: .GCControllerDidDisconnect)) { _ in
            refreshExternalControllerConnectionState()
        }
        .onReceive(NotificationCenter.default.publisher(for: gameplaySurfaceTapNotification)) { _ in
            revealMenuButtonBriefly()
        }
        .onReceive(NotificationCenter.default.publisher(for: .ARMSX2RetroAchievements)) { _ in
            feedback.consumePendingRetroAchievementsToast()
        }
    }

    @ViewBuilder
    private var menuButtonOverlay: some View {
        if !menuButtonHidden || menuButtonRevealed {
            VStack {
                HStack {
                    Spacer()
                    menuButton()
                }
                .padding([.top, .trailing], 8)
                Spacer()
            }
        }
    }

    private func menuButton() -> some View {
        Button {
            if overlay.macroTest != nil { overlay.finishMacroTest(); return }
            controllerInput?.setMenuActive(true)
            MenuAudioPackManager.shared.playEvent(.tabTransition)
            if settings.controller.hapticFeedback { GameEventHaptics.shared.light.impactOccurred() }
            refreshRuntimeMenuState()
            overlay.overlayRoute = .paused
        } label: {
            menuButtonLabel
        }
        .accessibilityLabel(settings.localized("Pause Menu"))
        .accessibilityHint(settings.localized("Opens the pause menu"))
    }

    private func enterEmulationOnlyModeIfReady() {
        guard overlay.macroTest == nil, !overlay.macroTestBusy else { return }
        session.enterEmulationOnlyModeIfReady(presentation: makeEmulationOnlyPresentation)
    }

    @MainActor
    private func makeEmulationOnlyPresentation() -> EmulationOnlyPresentation {
        let hasExternalController = !GCController.controllers().isEmpty
        let keepsVirtualControls =
            !hasExternalController ||
            (!settings.emulationOnlyDisableVirtualControls && effectiveVirtualPadVisible)
        let keepsQuickMenu = !settings.emulationOnlyDisableQuickMenu
        return EmulationOnlyPresentation(
            showsVirtualControls: keepsVirtualControls,
            showsQuickMenu: keepsQuickMenu,
            padLayoutSnapshot: keepsVirtualControls ? effectivePadLayoutSnapshot : nil,
            padSkinDescriptor: keepsVirtualControls ? effectivePadSkinDescriptor : nil
        )
    }

    @MainActor
    private func finishEmulationOnlyActivation() {
        guard let presentation = session.takeEmulationOnlyActivation() else { return }
        overlay.overlayRoute = .hidden
        if presentation.showsQuickMenu {
            menuButtonHidden = false
        }
        feedback.statusBanner.cancelDismiss()
        feedback.achievementsBanner.cancelDismiss()
        cancelMenuButtonReveal()

        overlay.releaseAllQuickMenuPresentationResources()
        overlay.runtimePadLayoutIdentity = nil
        session.finishEmulationOnlyActivation(presentation)
    }

    private var dynamicCrosshairOverlay: some View {
        DynamicAimCrosshairOverlay(
            settings: dynamicSettings,
            leftRuntime: touchActionSession.left.crosshairState,
            rightRuntime: touchActionSession.right.crosshairState
        )
        .gameplayLaunchChrome(visible: session.gameplayLaunchControlsVisible)
    }

    // The render view is non-interactive on iOS 27, so the reveal tap needs a SwiftUI surface.
    private var menuRevealTapCatcher: some View {
        Color.clear
            .contentShape(Rectangle())
            .onTapGesture { revealMenuButtonBriefly() }
            .accessibilityHidden(true)
    }

    @ViewBuilder
    private var menuButtonLabel: some View {
        // An SF Symbol: a bundled PNG loaded fine but was nearly invisible over gameplay.
        Image(systemName: "pause.circle.fill")
            .font(.system(size: 22, weight: .semibold))
            .symbolRenderingMode(.hierarchical)
            .foregroundStyle(.white)
            .frame(width: 30, height: 30)
            .padding(7)
            .background(.black.opacity(0.40), in: Circle())
    }

    private func applyControllerSkin(_ skin: VPadSkinDescriptor) {
        if let identity = overlay.runtimePadLayoutIdentity {
            layoutPresets.setSkin(
                skin.id,
                for: identity,
                using: skinLibrary
            )
        }

        let serial = PadLayoutGameIdentity.normalizedSerial(
            overlay.runtimePadLayoutIdentity?.serial ?? session.gameplayPadSerial
        )
        if !serial.isEmpty {
            layoutPresets.setAutomaticSkin(
                skin.id,
                forSerial: serial,
                using: skinLibrary
            )
        } else {
            // BIOS and serial-less ELF sessions have no per-game key, so keep the Global Default.
            skinLibrary.selectSkin(id: skin.id)
            settings.controller.virtualPadSkin = skin.virtualPadSkin
        }

        // UIKit controls cache their artwork and hit masks, so rebuild the pad now.
        padRebuildToken &+= 1
    }

    private func enterGameplaySystemChromeMode() {
        previousHideHomeIndicator = appState.hideHomeIndicator
        previousHideStatusBar = appState.hideStatusBar
        appState.hideHomeIndicator = true
        UIApplication.shared.isIdleTimerDisabled = true
    }

    private func leaveGameplaySystemChromeMode() {
        if case .menu = appState.currentScreen {
            appState.hideHomeIndicator = false
            appState.hideStatusBar = settings.appearance.hideMenuStatusBar
        } else {
            appState.hideHomeIndicator = previousHideHomeIndicator
            appState.hideStatusBar = previousHideStatusBar
        }
        UIApplication.shared.isIdleTimerDisabled = false
    }

    /// Keeps the SDL window, the status bar policy and the toggle in step, so Full Screen applies at once.
    private func applyFullscreenState(_ enabled: Bool) {
        // SDL's call can change system chrome itself, so it waits while the card zooms.
        if !enabled || session.gameplayLaunchTransition == nil {
            ARMSX2Bridge.setFullScreen(enabled)
        }
        updateGameplayStatusBar(forFullscreen: enabled)
    }

    private func applyInitialFullscreenPreference() {
        menuButtonHidden = settings.controller.hideMenuButton
        // Reconciled on every game entry, so a changed setting applies on the next boot.
        let desired = settings.controller.autoFullscreen
        if fullScreen != desired {
            fullScreen = desired
        }
        applyFullscreenState(desired)
    }

    private func syncFullscreenStateFromWindow() {
        let sdlFullscreen = ARMSX2Bridge.isSDLFullscreen()
        if fullScreen != sdlFullscreen {
            fullScreen = sdlFullscreen
        }
        updateGameplayStatusBar(forFullscreen: sdlFullscreen)
    }

    private func updateGameplayStatusBar(forFullscreen isFullscreen: Bool) {
        let shouldHide = settings.appearance.hideGameplayStatusBar
            && isFullscreen
            && session.gameplayLaunchTransition == nil
        if appState.hideStatusBar != shouldHide {
            appState.hideStatusBar = shouldHide
        }
    }

    private func revealMenuButtonBriefly() {
        guard menuButtonHidden else { return }
        menuRevealTask?.cancel()
        withAnimation(.easeOut(duration: 0.18)) { menuButtonRevealed = true }
        menuRevealTask = Task { @MainActor in
            try? await Task.sleep(for: .seconds(4))
            guard !Task.isCancelled else { return }
            withAnimation(.easeIn(duration: 0.18)) { menuButtonRevealed = false }
        }
    }

    private func cancelMenuButtonReveal() {
        menuRevealTask?.cancel()
        menuRevealTask = nil
        menuButtonRevealed = false
    }

    private func updateRuntimeControllerMenuOwnership() {
        controllerInput?.setMenuActive(overlay.overlayRoute != .hidden)
    }

    private func refreshRuntimeMenuState() {
        let vmRunning = ARMSX2Bridge.isVMRunning()
        let runtimeSettings = vmRunning
            ? ARMSX2Bridge.gameSettingsForCurrentGame()
            : nil
        let identity = runtimePadLayoutIdentity(from: runtimeSettings)
        // Some titles report their settings serial before save states are ready.
        let gameReady = identity != nil || ARMSX2Bridge.hasValidSaveStateGame()
        if vmMenuAvailable != vmRunning {
            vmMenuAvailable = vmRunning
        }
        if gameMenuAvailable != gameReady {
            gameMenuAvailable = gameReady
        }
        if let identity {
            AutomaticCustomSkinManager.shared.materializeAcceptedAssignment(
                for: identity
            )
        }
        if overlay.runtimePadLayoutIdentity != identity {
            overlay.runtimePadLayoutIdentity = identity
        }
    }

    private func refreshExternalControllerConnectionState() {
        let connected = !GCController.controllers().isEmpty
        if externalControllerConnected != connected {
            externalControllerConnected = connected
        }
    }

    /// The editor's only dismissal path. An onDisappear could land after Resume and leave a touch-eating overlay.
    private func finishRuntimePadLayoutEditing() {
        guard overlay.overlayRoute == .pausedPresenting(.padLayout) else { return }
        touchActionSession.reset()
        EmulatorBridge.shared.resetVirtualPadAnalogInput()
        padRebuildToken &+= 1
        overlay.overlayRoute = .paused
    }

    /// Over gameplay the toast sits at the top; inside Save States, at the bottom of the panel.
    @ViewBuilder
    private var saveStateUndoOverlay: some View {
        Group {
            if saveStateUndo.item != nil, overlay.overlayRoute != .pausedPresenting(.saveStates) {
                SaveStateUndoToast(
                    undo: saveStateUndo,
                    settings: settings,
                    hint: externalControllerConnected
                        ? ControllerHintLine(parts: [.init(settings.controller.controllerMacroUndoSaveState, settings.localized("Undo"))])
                        : nil,
                    onUndo: shortcuts.undoSaveStateAction
                )
                .padding(.horizontal, 16)
                .padding(.top, 14)
                .transition(.move(edge: .top).combined(with: .opacity))
            }
        }
        .onChange(of: saveStateUndo.item?.id) { _, id in
            controllerInput?.saveStateUndoPending = id != nil
        }
        .onChange(of: controllerInput?.saveStateUndoRequest) { _, _ in
            shortcuts.undoSaveStateAction()
        }
        .task(id: session.emulationSessionID) {
            SaveStateAutoSave.shared.restart()
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(5))
                // Only play counts: not the pause card, the live preview, or time in the library.
                if overlay.overlayRoute == .hidden, !overlay.runtimeOverlayPauseActive, overlay.macroTest == nil,
                   appState.currentScreen == .playing,
                   UIApplication.shared.applicationState == .active, ARMSX2Bridge.isVMRunning() {
                    SaveStateAutoSave.shared.tick(5)
                }
            }
        }
    }

    @ViewBuilder
    private var macroTestOverlay: some View {
        if let test = overlay.macroTest, overlay.overlayRoute == .hidden {
            if let recorder = overlay.macroRecorder {
                GameplayMacroRecorderPanel(recorder: recorder, overlay: overlay)
            } else {
            VStack(spacing: 5) {
                HStack(spacing: 10) {
                    Label(test.button?.rapidFire == nil ? "Macro Test" : "Rapid Fire Test",
                          systemImage: "gamecontroller.fill")
                        .font(.caption.bold())
                    if overlay.macroTestBusy {
                        ProgressView().controlSize(.small).accessibilityLabel("Restoring game")
                    } else {
                        Button(overlay.macroTestRestoreFailed ? "Retry Restore" : "End Test") {
                            overlay.finishMacroTest()
                        }
                        .buttonStyle(.borderedProminent)
                        .controlSize(.small)
                    }
                }
                Text(macroTestStatus(test))
                    .font(.caption2)
                    .multilineTextAlignment(.center)
                    .foregroundStyle(.secondary)
                if overlay.macroTestRestoreFailed {
                    Button("Continue Test") { overlay.resumeMacroTestAfterRestoreFailure() }
                        .font(.caption)
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 7)
            .background(.regularMaterial, in: .rect(cornerRadius: 14))
            .padding(.top, 6)
            }
        }
    }

    private func macroTestStatus(_ test: GameplayMacroTest) -> String {
        if overlay.macroTestBusy { return "Restoring your previous game position…" }
        if overlay.macroTestRestoreFailed { return "If the card is busy, continue the test briefly, then try ending it again." }
        if let button = test.button, let pattern = button.rapidFire {
            return "\(pattern.activation.title) · " + (shortcuts.activeMacroButton == button.id
                ? "Pulsing…" : "Try the highlighted \(button.title) button.")
        }
        if let gesture = shortcuts.lastMacroGesture {
            return shortcuts.activeMacroButton != nil ? "Playing: \(gesture.title)" : "Last input: \(gesture.title)"
        }
        return "Try the highlighted \(test.button?.title ?? "macro") button."
    }

    private func performPadMacro(_ button: PadMacroButton, _ edge: PadMacroButtonEdge) {
        if edge == .cancel { shortcuts.handlePadMacro(button, edge: edge); return }
        guard overlay.overlayRoute == .hidden, !overlay.runtimeOverlayPauseActive,
              appState.currentScreen == .playing else { return }
        if let test = overlay.macroTest, test.button?.id != button.id { return }
        shortcuts.handlePadMacro(button, edge: edge)
    }

    private func performPadFunction(_ function: PadFunction) {
        if function == .recordMacro, overlay.overlayRoute == .hidden, appState.currentScreen == .playing {
            overlay.toggleDirectMacroRecording()
            return
        }
        guard overlay.overlayRoute == .hidden, !overlay.runtimeOverlayPauseActive,
              appState.currentScreen == .playing else { return }
        if overlay.macroTest != nil {
            feedback.presentStatusMessage("Function shortcuts are disabled during a macro test.")
            return
        }
        shortcuts.handlePadFunction(function)
    }

    private var effectiveVirtualPadVisible: Bool {
        if overlay.macroTest != nil { return true }
        if session.isEmulationOnlyMode {
            return session.emulationOnlyPresentation.showsVirtualControls
        }
        return session.userVirtualPadVisible &&
            (!settings.controller.autoHideVirtualPadWhenControllerConnected || !externalControllerConnected) &&
            overlay.overlayRoute != .pausedPresenting(.padLayout)
    }

    private var testMacroButton: PadMacroButton? {
        guard var button = overlay.macroTest?.button else { return nil }
        button.enabled = true
        return button
    }

    private var effectivePadLayoutSnapshot: PadLayoutSnapshot? {
        layoutPresets.effectiveSnapshot(
            for: overlay.runtimePadLayoutIdentity ?? session.gameplayPadIdentity,
            fallbackSerial: session.gameplayPadSerial
        )
    }

    private var activePadLayoutDisplayName: String {
        if let preset = layoutPresets.effectivePreset(
            for: overlay.runtimePadLayoutIdentity ?? session.gameplayPadIdentity,
            fallbackSerial: session.gameplayPadSerial
        ) {
            return preset.displayName
        }
        return settings.localized("Current Layout")
    }

    private var effectivePadSkinDescriptor: VPadSkinDescriptor {
        layoutPresets.effectiveSkinDescriptor(
            for: overlay.runtimePadLayoutIdentity ?? session.gameplayPadIdentity,
            fallbackSerial: session.gameplayPadSerial,
            using: skinLibrary
        )
    }

    private var runtimePadLayoutEditorContext: PadLayoutEditorContext {
        PadLayoutEditorContext.forGame(
            overlay.runtimePadLayoutIdentity ?? session.gameplayPadIdentity,
            fallbackSerial: session.gameplayPadSerial,
            store: layoutPresets,
            skinDescriptor: effectivePadSkinDescriptor
        )
    }

    private func runtimePadLayoutIdentity(
        from info: [ARMSX2PerGameKey: Any]?
    ) -> PadLayoutGameIdentity? {
        guard let info else { return nil }
        return PadLayoutGameIdentity(
            serial: info[.serial] as? String,
            crc: info[.crc] as? String
        )
    }

    private var virtualPadHiddenByController: Bool {
        session.userVirtualPadVisible && settings.controller.autoHideVirtualPadWhenControllerConnected && externalControllerConnected
    }
}
