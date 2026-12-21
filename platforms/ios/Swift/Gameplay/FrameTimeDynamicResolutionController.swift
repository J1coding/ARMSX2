// FrameTimeDynamicResolutionController.swift — opt-in adaptive internal resolution driven by frame-time history
// SPDX-License-Identifier: GPL-3.0+

import Foundation

/// Adjust only after two consistent performance windows at the same cadence.
/// The nominal PS2 refresh and a presentation-only cap are different clocks.
@MainActor
@Observable
final class FrameTimeDynamicResolutionController {
    static let shared = FrameTimeDynamicResolutionController()

    /// Drives the timer start/stop lifecycle. Bound to
    /// `SettingsStore.adaptiveResolutionEnabled`; the per-game override is
    /// read inside `poll()`.
    var enabled: Bool = false

    // MARK: - Tuning

    /// Polling interval (~30 frames at 60 Hz). Kept well above the 120 ms
    /// graphics-apply debounce so the timer can't fight a settings reload.
    private static let pollInterval: TimeInterval = 0.5
    /// Minimum interval between resolution changes, to avoid texture-cache
    /// thrash and GS pipeline stalls.
    private static let minChangeInterval: TimeInterval = 0.5
    private static let step: Float = 0.25
    /// Min clamp — never below native PS2.
    private static let minMultiplier: Float = 1.0
    @ObservationIgnored private var lastSequence: UInt32 = 0
    @ObservationIgnored private var lastBudget: Float = 0
    @ObservationIgnored private var pendingStep: Float = 0
    /// Window after one of our own writes during which an observed change is
    /// treated as our echo rather than a manual user change.
    private static let ownWriteEchoWindow: TimeInterval = 1.0
    /// A change larger than this multiple of `step` between two polls (outside
    /// the echo window) is treated as a manual user change.
    private static let manualChangeStepMultiple: Float = 1.5
    private static let perGameSection = "ARMSX2iOS/FramePacing"
    private static let perGameKey = "DynamicResolution"

    // MARK: - Internal state (not part of the observable surface)

    /// Max clamp — captured from the current UpscaleMultiplier on enable, and
    /// raised if the user raises it manually; never lowered otherwise.
    @ObservationIgnored private var maxMultiplier: Float = 1.0
    @ObservationIgnored private var lastChangeAt: Date = .distantPast
    @ObservationIgnored private var lastObservedMultiplier: Float = 1.0
    /// Used by the manual-change detector: if the observed value moves by
    /// more than a step from this and we didn't write recently, the user
    /// changed it.
    @ObservationIgnored private var lastWrittenValue: Float = 1.0
    @ObservationIgnored private var lastWriteAt: Date = .distantPast
    @ObservationIgnored private var pollTimer: Timer?
    @ObservationIgnored private var suspendedForEmulationOnlyMode = false
    /// A graphics capture is running: the upscale must not change in the middle of its dump.
    @ObservationIgnored var heldForCapture = false

    private init() {}

    // MARK: - Lifecycle

    /// Called from `SettingsStore.adaptiveResolutionEnabled.didSet` on toggle,
    /// and after init once the persisted value has been read back. Idempotent.
    func setEnabled(_ newValue: Bool) {
        guard newValue != enabled else {
            if enabled && !suspendedForEmulationOnlyMode {
                startTimer()
            }
            return
        }
        enabled = newValue
        if enabled {
            // Capture the user's current UpscaleMultiplier as the max clamp.
            // The controller only rescues from drops below it.
            let current = SettingsStore.shared.upscaleMultiplier
            maxMultiplier = max(Self.minMultiplier, current)
            lastObservedMultiplier = current
            lastWrittenValue = current
            // Allow an immediate change on the first qualifying poll instead
            // of forcing a 500 ms wait after toggling.
            lastChangeAt = .distantPast
            lastWriteAt = .distantPast
            if !suspendedForEmulationOnlyMode {
                startTimer()
            }
        } else {
            stopTimer()
        }
    }

    /// Stops the optional 500 ms frame-history poll without changing the
    /// persisted Dynamic Resolution preference or the emulator's essential
    /// frame limiter/audio-video timing.
    func suspendForEmulationOnlyMode() {
        suspendedForEmulationOnlyMode = true
        stopTimer()
    }

    /// A new full gameplay presentation owns the optional monitor again.
    /// Idempotent, so normal sessions pay no extra timer or observer cost.
    func resumeAfterEmulationOnlyMode() {
        guard suspendedForEmulationOnlyMode else { return }
        suspendedForEmulationOnlyMode = false
        if enabled {
            startTimer()
        }
    }

    private func startTimer() {
        guard pollTimer == nil else { return }
        // Timer + .common run-loop mode so the tick keeps firing during
        // tracking (e.g. a pad drag). The Task hop preserves actor isolation.
        let timer = Timer(timeInterval: Self.pollInterval, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.poll() }
        }
        RunLoop.main.add(timer, forMode: .common)
        pollTimer = timer
    }

    private func stopTimer() {
        lastSequence = 0
        pendingStep = 0
        pollTimer?.invalidate()
        pollTimer = nil
    }

    deinit {
        MainActor.assumeIsolated {
            pollTimer?.invalidate()
        }
    }

    // MARK: - Poll

    private func poll() {
        guard !heldForCapture else { return }
        // Let core auto-tune own resolution during its trials and measurements.
        guard !SettingsStore.shared.autoTune,
              ARMSX2Bridge.perGameINIBoolIfPresent(Self.perGameSection, key: Self.perGameKey,
                                                   forISO: nil)?.boolValue != false else {
            pendingStep = 0
            return
        }

        let window = ARMSX2Bridge.resolutionWindow()
        guard window.sequence != 0, window.frameMs > 0, window.budgetMs > 0 else {
            pendingStep = 0
            return
        }
        guard window.sequence != lastSequence else { return }
        if window.sequence != lastSequence &+ 1 || abs(window.budgetMs - lastBudget) > 0.1 {
            pendingStep = 0
        }
        lastSequence = window.sequence
        lastBudget = window.budgetMs

        // Manual-change tracking: if UpscaleMultiplier moved by more than a
        // step-and-a-half from our last write and we didn't write recently,
        // the user changed it — adopt the new value as the ceiling.
        let currentMultiplier = SettingsStore.shared.upscaleMultiplier
        let now = Date()
        let insideOwnEchoWindow = now.timeIntervalSince(lastWriteAt) < Self.ownWriteEchoWindow
        let movedByMoreThanOneStep =
            abs(currentMultiplier - lastWrittenValue) > Self.step * Self.manualChangeStepMultiple
        if movedByMoreThanOneStep && !insideOwnEchoWindow {
            maxMultiplier = max(maxMultiplier, currentMultiplier)
        }
        lastObservedMultiplier = currentMultiplier

        let canChange = now.timeIntervalSince(lastChangeAt) >= Self.minChangeInterval

        let ratio = window.frameMs / window.budgetMs
        let gpuKnown = window.gpuUsage >= 0
        let gpuBound = gpuKnown ? window.gpuUsage >= 80 : window.cpuUsage < 85
        let canRecover = gpuKnown ? ratio < 1.05 && window.gpuUsage < 65 : ratio < 0.84
        let change: Float = ratio > 1.32 && gpuBound ? -Self.step : (canRecover ? Self.step : 0)
        guard canChange, change != 0, pendingStep == change else {
            pendingStep = change
            return
        }
        pendingStep = 0
        let newValue = min(maxMultiplier, max(Self.minMultiplier, currentMultiplier + change))
        guard newValue != currentMultiplier else { return }
        commitChange(newValue: newValue, now: now)
    }

    /// Sets the new multiplier on SettingsStore, so the Graphics tab and Q-Menu
    /// track the change live. Its didSet writes the INI key and requests a
    /// debounced graphics-apply, which coalesces the GS reload.
    private func commitChange(newValue: Float, now: Date) {
        SettingsStore.shared.upscaleMultiplier = newValue
        lastWrittenValue = newValue
        lastObservedMultiplier = newValue
        lastChangeAt = now
        lastWriteAt = now
    }
}
