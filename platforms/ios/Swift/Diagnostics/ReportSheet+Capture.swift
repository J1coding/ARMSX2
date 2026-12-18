// ReportSheet+Capture.swift — the Graphics capture section of the report sheet: capture, save state, Capture again
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

/// What one report sheet captured. The game itself is run by `GSCaptureController`; this only asks.
@MainActor
@Observable
final class ReportCaptureModel {
    static let delay: Duration = .milliseconds(1500)
    static let discordLimit: Int64 = 100_000_000  // the ARMSX2 Discord server's upload limit (boosted)

    let controller: GSCaptureController
    private(set) var captureOn = true
    var flicker = false
    private(set) var stateOn = true
    private(set) var files: GSCaptureFiles?
    private(set) var picture: UIImage?
    private(set) var state: GSCaptureState?
    private(set) var stateFailed = false
    /// The one plain line about the last try that failed.
    private(set) var message: String?
    /// Inside the wait after the last chip change.
    private(set) var waiting = false
    private(set) var running = false
    /// Share Zip was tapped while the capture ran: the share goes on when it ends.
    var pendingShare = false
    /// Captures tried in this sheet, failed ones too (in hardcore a failed try uses up the one capture).
    private(set) var captures = 0
    /// Stop or the sheet's end came before the capture step started: the run skips it.
    @ObservationIgnored private var cancelled = false
    /// The sheet is gone: a run still saving a state removes the folder when it ends.
    @ObservationIgnored private var discarded = false
    @ObservationIgnored var beforeRun: () -> Void = {}
    @ObservationIgnored var afterRun: () -> Void = {}
    @ObservationIgnored var buttonsHeld: () -> Bool = { false }
    @ObservationIgnored private var delayTask: Task<Void, Never>?
    @ObservationIgnored private let stateFolder = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
        .appendingPathComponent("ARMSX2-report-state-\(UUID().uuidString)", isDirectory: true)

    /// A capture made from the pause menu ran the game before this sheet opened, so a state now is from after it.
    @ObservationIgnored private let firstStateTiming: GSCaptureState.Timing

    init(controller: GSCaptureController, attached: GSCaptureFiles?) {
        self.controller = controller
        firstStateTiming = attached == nil ? .pausedMoment : .afterCapture
        if let attached {
            setFiles(attached)
            captures = 1
        }
    }

    func showsCapture(_ kinds: [ReportKind]) -> Bool { kinds.contains(.graphics) || kinds.contains(.slow) }
    func showsState(_ kinds: [ReportKind]) -> Bool { showsCapture(kinds) || kinds.contains(.freeze) }
    /// Hardcore allows one capture per sheet, and no Capture again or flicker capture.
    var limited: Bool { controller.hardcore && captures > 0 }

    func sizeText(_ bytes: Int64) -> String { ByteCountFormatter.string(fromByteCount: bytes, countStyle: .file) }

    /// The spoken and shown state of the capture, e.g. "Ready · 3.2 MB".
    var statusText: String {
        let settings = SettingsStore.shared
        if running, files == nil || controller.busy {
            return settings.localized(controller.live == .packing ? "Packing…" : "Capturing…")
        }
        if let files { return "\(settings.localized("Ready")) · \(sizeText(files.bytes))" }
        return message.map(settings.localized) ?? ""
    }

    func kindsChanged(_ kinds: [ReportKind]) {
        delayTask?.cancel()
        waiting = needsWork(kinds)
        guard waiting else { return }
        delayTask = Task { [weak self] in
            try? await Task.sleep(for: Self.delay)
            guard !Task.isCancelled else { return }
            self?.run(kinds)
        }
    }

    func needsWork(_ kinds: [ReportKind]) -> Bool {
        guard !running else { return false }
        // A failed try waits for Capture again: Share would otherwise start it again and again.
        let capture = showsCapture(kinds) && captureOn && files == nil && message == nil && !limited
        let saveState = showsState(kinds) && stateOn && state == nil && !stateFailed
        return capture || saveState
    }

    /// Share Zip inside the wait starts at once, never a silent wait.
    func startNow(_ kinds: [ReportKind]) {
        delayTask?.cancel()
        if needsWork(kinds) { run(kinds) } else { waiting = false }
    }

    func captureAgain(_ kinds: [ReportKind]) {
        guard !running, !limited else { return }
        clearFiles()
        run(kinds, again: true)
    }

    func setCaptureOn(_ on: Bool, kinds: [ReportKind]) {
        captureOn = on
        if !on { clearFiles() } else { kindsChanged(kinds) }
    }

    func setStateOn(_ on: Bool, kinds: [ReportKind]) {
        stateOn = on
        if on { kindsChanged(kinds) }
    }

    /// Ends a running capture; `afterRun` still runs when it is over.
    func stop() {
        delayTask?.cancel()
        waiting = false
        pendingShare = false
        cancelled = true
        controller.interrupt(.stopped)
    }

    /// The sheet is gone: what it kept in temporary files goes too (the report zip has its own copies).
    func discard() {
        delayTask?.cancel()
        pendingShare = false
        cancelled = true
        discarded = true
        controller.interrupt(.stopped)
        clearFiles()
        try? FileManager.default.removeItem(at: stateFolder)
    }

    func clearFiles() {
        if let files { try? FileManager.default.removeItem(at: files.folder) }
        files = nil
        picture = nil
    }

    // Android's order: the state first, while the game is still where the tester paused it; the capture runs
    // the game; a state a busy memory card refused is tried again after that run.
    private func run(_ kinds: [ReportKind], again: Bool = false) {
        waiting = false
        guard !running else { return }
        running = true
        cancelled = false
        beforeRun()
        Task { [weak self] in
            guard let self else { return }
            defer {
                running = false
                if discarded { try? FileManager.default.removeItem(at: stateFolder) }
                afterRun()
            }
            var stateBusy = false
            if showsState(kinds), stateOn, state == nil, !stateFailed {
                // Once a capture ran the game, a state taken now is no longer the paused moment.
                let timing = captures == 0 ? firstStateTiming : .afterCapture
                switch await controller.saveState(into: stateFolder, timing: timing) {
                case .success(let saved): state = saved
                case .failure(.busy): stateBusy = true
                case .failure: stateFailed = true
                }
            }
            if showsCapture(kinds), captureOn, files == nil, !limited, !cancelled {
                message = nil
                let result = await controller.capture(
                    frames: flicker && kinds.contains(.graphics) && !controller.hardcore ? GSCaptureController.flickerFrames : 1,
                    from: again ? state : nil,
                    stopAtBytes: flicker ? GSCaptureController.flickerStopBytes : nil,
                    buttonsHeld: buttonsHeld)
                switch result {
                case .success(let captured):
                    setFiles(captured)
                    captures += 1
                case .failure(let failure):
                    message = failure.message
                    // Too soon never asked the core, so it isn't a try.
                    if failure != .tooSoon { captures += 1 }
                }
            }
            if stateBusy, !cancelled {
                switch await controller.saveState(into: stateFolder, timing: .afterPause) {
                case .success(let saved): state = saved
                case .failure: stateFailed = true
                }
            }
        }
    }

    private func setFiles(_ captured: GSCaptureFiles) {
        files = captured
        picture = (try? Data(contentsOf: captured.picture)).flatMap(ReportAttachments.thumbnail(of:))
    }

    /// summary.md lines for what goes in the zip (English, like the rest of summary.md).
    func summaryBlock(capture: GSCaptureFiles?, state: GSCaptureState?) -> String {
        var lines: [String] = []
        if let capture { lines += capture.summaryLines() }
        if let state {
            lines.append("Save state: savestate/\(state.url.lastPathComponent), \(state.timing.rawValue)")
            lines.append("Save state BIOS: \(ARMSX2Bridge.defaultBIOSName()), disc: \(ARMSX2Bridge.currentDiscIdentity())")
        } else if stateFailed, stateOn {
            lines.append("Save state: could not be made")
        }
        // English on purpose: summary.md is read by the team.
        guard !lines.isEmpty else { return "" }
        return (["", "## Graphics capture"] + lines).joined(separator: "\n") + "\n"
    }
}

struct ReportCaptureSection: View {
    let model: ReportCaptureModel
    let kinds: [ReportKind]
    let pausedFrame: UIImage?
    let settings: SettingsStore
    @Environment(\.dynamicTypeSize) private var typeSize

    var body: some View {
        if model.showsState(kinds) {
            Section(settings.localized(model.showsCapture(kinds) ? "Graphics capture" : "Save state")) {
                if model.showsCapture(kinds) { captureRows }
                toggle("Include a save state", id: "report.capture.state", isOn: model.stateOn) {
                    model.setStateOn($0, kinds: kinds)
                }
                Text(settings.localized("Lets the team load the game at this exact point."))
                    .font(.caption)
                    .foregroundStyle(.secondary)
                if model.stateOn, model.state?.timing == .afterPause {
                    Text(settings.localized("Saved after the game ran on, because a memory card was busy."))
                        .font(.caption)
                } else if model.stateOn, model.stateFailed {
                    Text(settings.localized("The save state could not be made."))
                        .font(.caption)
                }
            }
            .onChange(of: model.statusText) { _, text in
                if !text.isEmpty { AccessibilityNotification.Announcement(text).post() }
            }
        }
    }

    @ViewBuilder private var captureRows: some View {
        toggle("Graphics capture", id: "report.capture", isOn: model.captureOn, value: model.statusText) {
            model.setCaptureOn($0, kinds: kinds)
        }
        Text(settings.localized("Replay data of the next moment of the game, so the team can see exactly what you saw. It is not a video."))
            .font(.caption)
            .foregroundStyle(.secondary)
        if model.captureOn {
            let layout = typeSize.isAccessibilitySize
                ? AnyLayout(VStackLayout(alignment: .leading, spacing: 8)) : AnyLayout(HStackLayout(spacing: 12))
            layout {
                if model.picture != nil || model.running {
                    HStack(spacing: 6) {
                        if let pausedFrame { thumb(pausedFrame) }
                        if let picture = model.picture { thumb(picture) }
                    }
                    .accessibilityHidden(true)
                }
                HStack(spacing: 8) {
                    if model.running && (model.files == nil || model.controller.busy) { ProgressView() }
                    Text(model.statusText)
                        .font(.subheadline)
                        .accessibilityHidden(true)
                }
            }
            if model.files != nil || model.message != nil, !model.limited, !model.running {
                Button(settings.localized("Capture again")) { model.captureAgain(kinds) }
                    .controllerAccessibilityTargetID("report.capture.again")
            }
            if kinds.contains(.graphics), !model.controller.hardcore {
                toggle("It flickers or only shows for a moment", id: "report.capture.flicker", isOn: model.flicker) {
                    model.flicker = $0
                }
            }
        }
    }

    private func thumb(_ image: UIImage) -> some View {
        Image(uiImage: image)
            .resizable()
            .scaledToFit()
            .frame(maxHeight: 90)
    }

    private func toggle(_ key: String, id: String, isOn: Bool, value: String? = nil,
                        set: @escaping (Bool) -> Void) -> some View {
        let binding = Binding(get: { isOn }, set: set)
        return Toggle(settings.localized(key), isOn: binding)
            .accessibilityValue([settings.localized(isOn ? "On" : "Off"), value ?? ""].filter { !$0.isEmpty }.joined(separator: ", "))
            .controllerAccessibilityToggleTarget(id: id, label: settings.localized(key), isOn: binding)
            .disabled(model.running)
    }
}
