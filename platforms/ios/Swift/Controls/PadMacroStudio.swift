// PadMacroStudio.swift — controller palette, timeline and file exchange
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI
import UniformTypeIdentifiers

struct PadMacroStudio: View {
    var onTestMacro: ((PadMacroButton, SaveStateSlot) -> Void)? = nil
    var onRecordMacro: ((SaveStateSlot, PadMacroRecordOptions) -> Void)? = nil
    @Binding var draft: PadMacro?
    @State private var library = PadMacroLibrary.shared
    @State private var choosingTestState = false
    @State private var choosingRecordState = false
    @State private var testButtonID: UUID?
    @State private var importing = false
    @State private var exporting = false
    @State private var archive = PadMacroDocument()
    @State private var failure: String?
    @State private var deleting: PadMacro?
    @Environment(\.accessibilityReduceMotion) private var reduced
    var body: some View {
        Group {
            SettingsGroup("Sequences") {
                studioHeader
                ForEach(library.macros) { macro in
                    Button {
                        draft = macro
                    } label: {
                        PadMacroLibraryRow(macro: macro)
                    }
                    .swipeActions {
                        Button("Delete", role: .destructive) { deleting = macro }
                        Button("Export") { export([macro]) }.tint(.blue)
                    }
                    .contextMenu {
                        Button("Export Macro", systemImage: "square.and.arrow.up") { export([macro]) }
                        Button("Delete Macro", systemImage: "trash", role: .destructive) { deleting = macro }
                    }
                }
            }
            if onTestMacro != nil || onRecordMacro != nil {
                SettingsGroup("Live Test") {
                    if onRecordMacro != nil {
                        Button("Record Macro", systemImage: "record.circle") { choosingRecordState = true }
                            .disabled(library.macros.count >= PadMacroLibrary.maxMacros || ARMSX2Bridge.isRetroAchievementsHardcoreActive())
                    }
                    if onTestMacro != nil {
                    Picker("Test Button", selection: $testButtonID) {
                        Text("Select a button").tag(nil as UUID?)
                        ForEach(library.macroButtons) { Text($0.title).tag(Optional($0.id)) }
                    }
                    Button("Test In-Game", systemImage: "play.rectangle") { choosingTestState = true }
                        .disabled(!library.macroButtons.contains { $0.id == testButtonID } || ARMSX2Bridge.isRetroAchievementsHardcoreActive())
                    }
                }
            }
        }
        .sheet(isPresented: $choosingTestState) {
            if let onTestMacro, let button = library.macroButtons.first(where: { $0.id == testButtonID }) {
                MacroTestStatePicker { slot in
                    choosingTestState = false
                    onTestMacro(button, slot)
                }
            }
        }
        .onAppear {
            if testButtonID == nil { testButtonID = library.macroButtons.first(where: \.enabled)?.id ?? library.macroButtons.first?.id }
        }
        .sheet(isPresented: $choosingRecordState) {
            if let onRecordMacro {
                MacroTestStatePicker(onTest: { _ in }, onRecord: { slot, options in
                    choosingRecordState = false
                    onRecordMacro(slot, options)
                })
            }
        }
        .fileImporter(isPresented: $importing, allowedContentTypes: [.json]) { result in
            do {
                let url = try result.get()
                let access = url.startAccessingSecurityScopedResource()
                defer { if access { url.stopAccessingSecurityScopedResource() } }
                let file = try FileHandle(forReadingFrom: url)
                defer { try? file.close() }
                let data = try file.read(upToCount: PadMacroLibrary.maxFileBytes + 1) ?? Data()
                withAnimation(reduced ? nil : .snappy) { tryImport(data) }
            } catch {
                failure = error.localizedDescription
            }
        }
        .fileExporter(isPresented: $exporting, document: archive, contentType: .json,
                      defaultFilename: "ARMSX2-Macros") { result in
            if case let .failure(error) = result { failure = error.localizedDescription }
        }
        .alert("Macro File", isPresented: Binding(get: { failure != nil }, set: { if !$0 { failure = nil } })) {
            Button("OK") {}
        } message: { Text(failure ?? "") }
        .alert("Delete Macro?", isPresented: Binding(get: { deleting != nil }, set: { if !$0 { deleting = nil } })) {
            Button("Delete", role: .destructive) {
                if let deleting { withAnimation(reduced ? nil : .snappy) { library.removeMacro(id: deleting.id) } }
                deleting = nil
            }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("This also removes any custom buttons assigned to the macro.")
        }
    }

    private var studioHeader: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                Button("New Macro", systemImage: "plus") { draft = PadMacro() }
                    .buttonStyle(.borderedProminent)
                    .disabled(library.macros.count >= PadMacroLibrary.maxMacros)
                Spacer(minLength: 4)
                Menu {
                    Button("Import Macros", systemImage: "square.and.arrow.down") { importing = true }
                    Button("Export All Macros", systemImage: "square.and.arrow.up") { export(library.macros) }
                        .disabled(library.macros.isEmpty)
                } label: {
                    Label("Files", systemImage: "folder")
                        .padding(.vertical, 6)
                }
            }
            Text("Timed playback is unavailable in Hardcore Mode.")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private func tryImport(_ data: Data) {
        do { try library.importMacros(data) }
        catch { failure = error.localizedDescription }
    }

    private func export(_ macros: [PadMacro]) {
        archive = PadMacroDocument(macros: macros)
        exporting = true
    }
}

private struct PadMacroLibraryRow: View {
    let macro: PadMacro

    var body: some View {
        let keys = Set(macro.steps.flatMap(\.keys))
        let preview = PadMacroKey.allCases.filter { keys.contains($0) }.prefix(5)
        HStack(spacing: 12) {
            Image(systemName: "timeline.selection")
                .font(.headline)
                .foregroundStyle(Color.accentColor)
                .frame(width: 42, height: 42)
                .background(Color.accentColor.opacity(0.12), in: .rect(cornerRadius: 12))
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 6) {
                Text(macro.name).font(.headline).foregroundStyle(.primary)
                Text("\(macro.steps.count) steps · \(padMacroTime(macro.durationMS))")
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
                if !preview.isEmpty {
                    ViewThatFits(in: .horizontal) {
                        HStack(spacing: 4) {
                            ForEach(preview) { PadMacroKeyBadge(key: $0) }
                            if keys.count > preview.count { Text("+\(keys.count - preview.count)") }
                        }
                        Text("\(keys.count) buttons")
                    }
                    .font(.caption2)
                }
            }
            Spacer(minLength: 2)
            Image(systemName: "chevron.right")
                .font(.caption.weight(.semibold))
                .foregroundStyle(.tertiary)
                .accessibilityHidden(true)
        }
        .padding(.vertical, 4)
        .accessibilityElement(children: .combine)
    }
}

func padMacroTime(_ milliseconds: Int) -> String {
    if milliseconds < 1_000 { return "\(milliseconds.formatted()) ms" }
    return "\((Double(milliseconds) / 1_000).formatted(.number.precision(.fractionLength(0...3)))) s"
}

private struct PadMacroKeyBadge: View {
    let key: PadMacroKey

    var body: some View {
        Text(key.glyph)
            .font(.caption2.monospaced().weight(.semibold))
            .foregroundStyle(.primary)
            .padding(.horizontal, 6)
            .padding(.vertical, 3)
            .background(.primary.opacity(0.08), in: .capsule)
            .accessibilityLabel(key.title)
    }
}

private struct PadMacroDocument: FileDocument {
    static var readableContentTypes: [UTType] { [.json] }
    var macros: [PadMacro] = []

    init(macros: [PadMacro] = []) { self.macros = macros }

    init(configuration: ReadConfiguration) throws {
        guard let data = configuration.file.regularFileContents,
              data.count <= PadMacroLibrary.maxFileBytes else { throw CocoaError(.fileReadCorruptFile) }
        let archive = try JSONDecoder().decode(PadMacroArchive.self, from: data)
        guard archive.version == 1 else { throw CocoaError(.fileReadCorruptFile) }
        macros = archive.macros
    }

    func fileWrapper(configuration: WriteConfiguration) throws -> FileWrapper {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        return FileWrapper(regularFileWithContents: try encoder.encode(PadMacroArchive(macros: macros)))
    }
}

struct PadMacroEditor: View {
    let onSave: (PadMacro) -> Bool
    @Environment(\.dismiss) private var dismiss
    @Environment(\.accessibilityReduceMotion) private var reduced
    @Environment(\.scenePhase) private var scenePhase
    @FocusState private var nameFocused: Bool
    @State private var history: PadEditorHistory<PadMacro>
    @State private var selection: UUID?
    @State private var holdTogether = false
    @State private var pendingKeys: Set<PadMacroKey> = []
    @State private var previewStart: ContinuousClock.Instant?
    @State private var previewFinished = false
    @State private var activePreviewStep: UUID?
    @State private var failed = false

    init(macro: PadMacro, onSave: @escaping (PadMacro) -> Bool) {
        _history = State(initialValue: PadEditorHistory(macro))
        _selection = State(initialValue: macro.steps.first?.id)
        self.onSave = onSave
    }

    private var macro: PadMacro { history.value }
    private var motion: Animation? { reduced ? nil : .snappy(duration: 0.28) }

    var body: some View {
        PadEditorWorkbench(embedded: true, title: "Edit Macro", canSave: macro.isValid && previewStart == nil,
                           canUndo: history.canUndo, canRedo: history.canRedo,
                           onUndo: { restoreEdit(undo: true) }, onRedo: { restoreEdit(undo: false) }, onSave: save) {
            macroName
            transport
            controllerAndTimeline
            stepCards.disabled(previewStart != nil)
            if let index = macro.steps.firstIndex(where: { $0.id == selection }) {
                inspector(stepBinding(for: macro.steps[index]), index: index)
                    .disabled(previewStart != nil)
            }
            if macro.durationMS > PadMacro.maxDuration {
                Text("Keep the total duration at 120 seconds or less.").foregroundStyle(.orange)
            }
        }
        .alert("Couldn’t Save Macro", isPresented: $failed) { Button("OK") {} }
        .task(id: previewStart) {
            guard let start = previewStart else { return }
            do {
                try await ContinuousClock().sleep(until: start + .milliseconds(macro.durationMS))
                guard !Task.isCancelled, previewStart == start else { return }
                previewFinished = true
                previewStart = nil
                activePreviewStep = nil
            } catch { /* An edit, pause, or dismissal can stop the preview. */ }
        }
        .onChange(of: scenePhase) { _, phase in if phase != .active { stopPreview() } }
        .onChange(of: macro.steps) { _, _ in stopPreview() }
        .onDisappear { stopPreview() }
    }

    private var macroName: some View {
        PadEditorPanel("Macro Details", icon: "slider.horizontal.3") {
            TextField("Macro Name", text: Binding(
                get: { macro.name },
                set: { name in
                    var updated = macro
                    updated.name = String(name.prefix(80))
                    history.replace(updated, grouping: nameFocused ? "name" : nil)
                }
            ), prompt: Text("e.g. Jump and Shoot"))
            .font(.title3.bold())
            .focused($nameFocused)
            .onChange(of: nameFocused) { _, focused in if !focused { history.finishGroup() } }
        }
    }

    private var controllerAndTimeline: some View {
        PadEditorPanel("Controller", icon: "gamecontroller") {
            PadEditorInputModePicker(holdTogether: $holdTogether)
                .disabled(previewStart != nil)
            Text(holdTogether
                 ? "Select buttons to hold at the same time, then tap Add Hold."
                 : "Tap a button to add a step. Joystick directions edit the selected step.")
                .font(.footnote)
                .foregroundStyle(.secondary)
            if holdTogether { chordActions }
            PadEditorPlaybackView(
                plan: PadMacroPreviewPlan(steps: macro.steps), selection: selection, previewStart: previewStart,
                previewFinished: previewFinished, selectedKeys: holdTogether ? pendingKeys : [],
                selectedSticks: macro.steps.first(where: { $0.id == selection })?.sticks,
                onStepActivity: { id in if activePreviewStep != id { activePreviewStep = id } },
                onSelect: { id in stopPreview(); withAnimation(motion) { selection = id } },
                onKey: tapControllerKey, onJoystick: setControllerJoystick
            )
        }
    }

    private var transport: some View {
        PadEditorTransport(playTitle: "Play Preview", playing: previewStart != nil, canPlay: macro.durationMS > 0,
                           onPlay: { previewFinished = false; previewStart = .now }, onStop: stopPreview)
    }

    private var chordActions: some View {
        let keys = PadMacroKey.allCases.filter { pendingKeys.contains($0) }
        return HStack {
            Button("Add Hold", systemImage: "plus.circle.fill") {
                append(keys)
                pendingKeys.removeAll()
            }
            .buttonStyle(.borderedProminent)
            .disabled(keys.isEmpty || macro.steps.count >= PadMacroStep.maxSteps)
            Button("Clear") { pendingKeys.removeAll() }
                .buttonStyle(.bordered)
                .disabled(keys.isEmpty)
        }
        .disabled(previewStart != nil)
    }

    private func save() {
        history.finishGroup()
        if onSave(macro) { dismiss() } else { failed = true }
    }

    private func restoreEdit(undo: Bool) {
        stopPreview()
        withAnimation(motion) {
            if undo { history.undo() } else { history.redo() }
            if !macro.steps.contains(where: { $0.id == selection }) { selection = macro.steps.first?.id }
        }
    }

    private func stepBinding(for step: PadMacroStep) -> Binding<PadMacroStep> {
        Binding(get: { macro.steps.first(where: { $0.id == step.id }) ?? step }, set: { edited in
            var updated = macro
            guard let index = updated.steps.firstIndex(where: { $0.id == step.id }) else { return }
            updated.steps[index] = edited
            history.replace(updated)
        })
    }

    private func tapControllerKey(_ key: PadMacroKey) {
        if holdTogether {
            withAnimation(motion) {
                if pendingKeys.remove(key) == nil { pendingKeys.insert(key) }
            }
        } else {
            append([key])
        }
    }

    private func setControllerJoystick(_ joystick: PadMacroJoystick, _ direction: PadMacroJoystickDirection?) {
        let index = macro.steps.firstIndex { $0.id == selection }
        guard index != nil || (direction != nil && macro.steps.count < PadMacroStep.maxSteps) else { return }
        let axes = joystick.setting(direction?.axes ?? 0x7f7f,
                                    in: index.flatMap { macro.steps[$0].sticks } ?? PadMacroStep.neutralSticks)
        let sticks = axes == PadMacroStep.neutralSticks ? nil : axes
        withAnimation(motion) {
            if let index {
                var updated = macro
                updated.steps[index].sticks = sticks
                history.replace(updated)
            } else {
                let step = PadMacroStep(sticks: sticks)
                var updated = macro
                updated.steps.append(step)
                history.replace(updated)
                selection = step.id
            }
        }
    }

    private func stopPreview() {
        previewStart = nil
        previewFinished = false
        activePreviewStep = nil
    }

    private var stepCards: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text("Edit Steps").font(.headline).accessibilityAddTraits(.isHeader)
            ScrollViewReader { proxy in
                ScrollView(.horizontal) {
                    LazyHStack(spacing: 8) {
                        ForEach(Array(macro.steps.enumerated()), id: \.element.id) { index, step in
                            let active = activePreviewStep == step.id
                            Button {
                                withAnimation(motion) { selection = step.id }
                            } label: {
                                VStack(alignment: .leading, spacing: 4) {
                                    Label("Step \(index + 1)", systemImage: active ? "play.fill" : "circle")
                                        .font(.caption2.weight(.semibold))
                                        .foregroundStyle(active ? Color.green : Color.secondary)
                                    Text(step.hasInput ? step.glyphs : "Delay")
                                        .font(.subheadline.bold()).lineLimit(2)
                                    Text(padMacroTime(step.durationMS)).font(.caption.monospacedDigit())
                                }
                                .padding(10)
                                .frame(minWidth: 92, maxWidth: 174, minHeight: 76, alignment: .leading)
                                .background(active ? Color.green.opacity(0.14) :
                                            selection == step.id ? Color.accentColor.opacity(0.20) : Color.secondary.opacity(0.08),
                                            in: .rect(cornerRadius: 12))
                                .overlay {
                                    RoundedRectangle(cornerRadius: 12)
                                        .strokeBorder(active ? Color.green :
                                            selection == step.id ? Color.accentColor.opacity(0.75) : .clear,
                                            lineWidth: active ? 2 : 1)
                                }
                                .animation(reduced ? nil : .easeOut(duration: 0.14), value: active)
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel("Step \(index + 1), \(step.hasInput ? step.glyphs : "Delay")")
                            .accessibilityValue(!step.hasInput
                                ? "Wait \(padMacroTime(step.delayMS))"
                                : "Hold \(padMacroTime(step.holdMS)), wait \(padMacroTime(step.delayMS))")
                            .accessibilityAddTraits(selection == step.id ? .isSelected : [])
                            .draggable("ARMSX2Step:\(step.id.uuidString)")
                            .dropDestination(for: String.self) { items, _ in
                                accept(items, at: step.id)
                            }
                            .id(step.id)
                            .transition(.scale(scale: 0.85).combined(with: .opacity))
                        }
                        Button {
                            append([])
                        } label: {
                            Label("Delay", systemImage: "plus.circle")
                                .padding(10).frame(minHeight: 72)
                                .background(.primary.opacity(0.07), in: .rect(cornerRadius: 12))
                        }
                        .buttonStyle(.plain)
                        .disabled(macro.steps.count >= PadMacroStep.maxSteps)
                        .dropDestination(for: String.self) { items, _ in accept(items, at: nil) }
                        .id("append-macro-step")
                    }
                    .padding(.vertical, 5)
                }
                .onChange(of: selection) { _, id in
                    if let id { withAnimation(motion) { proxy.scrollTo(id) } }
                }
                .onChange(of: activePreviewStep) { _, id in
                    if let id {
                        withAnimation(reduced ? nil : .easeOut(duration: 0.15)) { proxy.scrollTo(id) }
                    }
                }
            }
        }
        .padEditorPanel()
    }

    private func inspector(_ step: Binding<PadMacroStep>, index: Int) -> some View {
        let value = step.wrappedValue
        let start = macro.steps.prefix(index).reduce(0) { $0 + $1.durationMS }
        return VStack(alignment: .leading, spacing: 10) {
            HStack {
                Label("Step \(index + 1)", systemImage: "slider.horizontal.3").font(.headline)
                Spacer()
                Text("Starts at \(padMacroTime(start))")
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
            }
            if value.hasInput {
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 45), spacing: 4)], alignment: .leading, spacing: 4) {
                    ForEach(value.keys) { PadMacroKeyBadge(key: $0) }
                }
                Stepper("Hold together: \(step.wrappedValue.holdMS) ms", value: step.holdMS,
                        in: PadMacroStep.minHold...PadMacroStep.maxHold, step: 10)
            }
            Stepper(!value.hasInput ? "Wait: \(value.delayMS) ms" : "Wait after release: \(value.delayMS) ms",
                    value: step.delayMS, in: 0...PadMacroStep.maxDelay, step: 10)
            if let sticks = value.sticks {
                PadMacroStickFineAdjustments(sticks: sticks) { step.wrappedValue.sticks = $0 }
            }
            Divider()
            HStack {
                Menu("Edit Buttons", systemImage: "gamecontroller") {
                    ForEach(PadMacroKey.allCases) { key in
                        let selected = step.wrappedValue.keys.contains(key)
                        Button(key.title, systemImage: selected ? "checkmark" : "circle") {
                            if selected { step.wrappedValue.keys.removeAll { $0 == key } }
                            else { step.wrappedValue.keys.append(key) }
                        }
                    }
                }
                Spacer()
                Button("Remove Step", systemImage: "trash", role: .destructive) {
                    withAnimation(motion) {
                        var updated = macro
                        updated.steps.removeAll { $0.id == value.id }
                        history.replace(updated)
                        selection = updated.steps.isEmpty ? nil : updated.steps[min(index, updated.steps.count - 1)].id
                    }
                }
            }
        }
        .padEditorPanel()
    }

    private func append(_ keys: [PadMacroKey]) {
        guard previewStart == nil, macro.steps.count < PadMacroStep.maxSteps else { return }
        let step = PadMacroStep(keys: keys, delayMS: keys.isEmpty ? 250 : 60)
        withAnimation(motion) {
            var updated = macro
            updated.steps.append(step)
            history.replace(updated)
            selection = step.id
        }
    }

    private func accept(_ items: [String], at target: UUID?) -> Bool {
        guard previewStart == nil, let item = items.first else { return false }
        if item.hasPrefix("ARMSX2Key:"), let raw = Int(item.dropFirst(10)), let key = PadMacroKey(rawValue: raw) {
            if let target, let i = macro.steps.firstIndex(where: { $0.id == target }) {
                withAnimation(motion) {
                    var updated = macro
                    if !updated.steps[i].keys.contains(key) { updated.steps[i].keys.append(key) }
                    history.replace(updated)
                    selection = target
                }
            } else {
                guard macro.steps.count < PadMacroStep.maxSteps else { return false }
                append([key])
            }
            return true
        }
        guard item.hasPrefix("ARMSX2Step:"), let source = UUID(uuidString: String(item.dropFirst(11))),
              source != target, let index = macro.steps.firstIndex(where: { $0.id == source }) else { return false }
        withAnimation(motion) {
            var updated = macro
            let step = updated.steps.remove(at: index)
            let newIndex = target.flatMap { id in updated.steps.firstIndex(where: { $0.id == id }) } ?? updated.steps.count
            updated.steps.insert(step, at: newIndex)
            history.replace(updated)
            selection = source
        }
        return true
    }
}

/// Holds and release gaps share one track; glyphs sit inside the hold that plays them.
struct PadMacroTimelineBar: View {
    private enum Anchor: Hashable {
        case page(Int)
        case step(UUID)
    }

    let plan: PadMacroPreviewPlan
    let selection: UUID?
    let elapsed: Double?
    let playing: Bool
    var canSelectWhilePlaying = false
    var activePreviewStep: UUID? = nil
    let select: (UUID) -> Void
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @ScaledMetric(relativeTo: .caption) private var trackHeight = 36.0
    @ScaledMetric(relativeTo: .caption) private var rulerHeight = 24.0
    @ScaledMetric(relativeTo: .caption) private var labelSize = 13.0

    var body: some View {
        if plan.durationMS > 0 {
            GeometryReader { geometry in
                let viewport = max(1, geometry.size.width)
                let width = max(viewport, min(CGFloat(plan.durationMS) * 0.65, 78_000))
                let scale = width / CGFloat(plan.durationMS)
                let pageWidth = viewport * 0.75
                let playheadX = elapsed.map { CGFloat($0) * scale }
                let followPage = playing ? playheadX.map { Int($0 / pageWidth) } : nil

                ScrollViewReader { proxy in
                    ScrollView(.horizontal) {
                        track(width: width, scale: scale)
                            .overlay(alignment: .topLeading) {
                                if width > viewport {
                                    pageAnchors(width: width, pageWidth: pageWidth)
                                }
                                if let playheadX {
                                    playhead(x: min(width - 1, playheadX), live: activePreviewStep != nil)
                                }
                            }
                    }
                    .onChange(of: followPage, initial: true) { _, page in
                        // Advance by pages, not on each animation tick.
                        if let page, width > viewport {
                            withAnimation(reduceMotion || canSelectWhilePlaying || page == 0 ? nil : .easeOut(duration: 0.2)) {
                                proxy.scrollTo(Anchor.page(page), anchor: .leading)
                            }
                        }
                    }
                    .onChange(of: selection) { _, id in
                        if !playing, let id, plan.clips.contains(where: { $0.id == id }) {
                            proxy.scrollTo(Anchor.step(id))
                        }
                    }
                }
                .background(Color.secondary.opacity(0.06), in: .rect(cornerRadius: 10))
                .clipShape(.rect(cornerRadius: 10))
                .environment(\.layoutDirection, .leftToRight)
            }
            .frame(height: rulerHeight + trackHeight + 8)
            .accessibilityHidden(true) // The editable cards expose full-size, spoken step controls.
        } else {
            Label("Add a button or wait to start the timeline.", systemImage: "waveform.path")
                .font(.footnote)
                .foregroundStyle(.secondary)
                .frame(maxWidth: .infinity, minHeight: 60)
                .background(Color.secondary.opacity(0.08), in: .rect(cornerRadius: 10))
        }
    }

    private func pageAnchors(width: CGFloat, pageWidth: CGFloat) -> some View {
        LazyHStack(spacing: 0) {
            ForEach(0..<Int(ceil(width / pageWidth)), id: \.self) { page in
                Color.clear
                    .frame(width: min(pageWidth, width - CGFloat(page) * pageWidth), height: 1)
                    .id(Anchor.page(page))
            }
        }
        .allowsHitTesting(false)
    }

    private func track(width: CGFloat, scale: CGFloat) -> some View {
        VStack(spacing: 0) {
            ruler(width: width, scale: scale)
            LazyHStack(spacing: 0) {
                ForEach(plan.clips) { clip in
                    clipView(clip, scale: scale)
                        .id(Anchor.step(clip.id))
                }
            }
            .frame(height: trackHeight)
            .disabled(playing && !canSelectWhilePlaying)
        }
        .frame(width: width)
    }

    private func ruler(width: CGFloat, scale: CGFloat) -> some View {
        let desiredSpacing = max(labelSize * 5.5 / scale, CGFloat(plan.durationMS) / 160)
        let power = pow(10.0, floor(log10(Double(max(1, desiredSpacing)))))
        let step = [1, 2, 5, 10].map { Double($0) * power }.first { $0 >= Double(desiredSpacing) } ?? power * 10
        let ticks = Array(stride(from: 0, to: plan.durationMS, by: max(1, Int(step))))
        return ZStack(alignment: .topLeading) {
            Color.secondary.opacity(0.08)
            ForEach(ticks, id: \.self) { tick in
                VStack(alignment: .leading, spacing: 2) {
                    Text(padMacroTime(tick))
                        .font(.caption2.monospacedDigit())
                        .foregroundStyle(.secondary)
                        .padding(.leading, 3)
                    Rectangle().fill(.secondary.opacity(0.6)).frame(width: 1, height: 4)
                }
                .fixedSize()
                .offset(x: CGFloat(tick) * scale, y: 3)
            }
        }
        .frame(width: width, height: rulerHeight)
        .clipped()
    }

    private func clipView(_ clip: PadMacroPreviewPlan.Clip, scale: CGFloat) -> some View {
        let holdWidth = CGFloat(clip.holdMS) * scale
        let waitWidth = CGFloat(clip.step.delayMS) * scale
        let selected = clip.id == selection
        let active = clip.id == activePreviewStep
        return Button { select(clip.id) } label: {
            HStack(spacing: 0) {
                if holdWidth > 0 {
                    Color.blue.opacity(active || selected ? 0.94 : 0.75)
                        .overlay {
                            if holdWidth >= 12 {
                                holdLabel(clip.step, width: holdWidth)
                            }
                        }
                        .frame(width: holdWidth)
                        .clipped()
                }
                if waitWidth > 0 {
                    (active ? Color.green.opacity(0.17) : Color.secondary.opacity(0.19))
                        .overlay {
                            if waitWidth >= 48 {
                                Text("Wait").font(.caption2).foregroundStyle(.secondary)
                            }
                        }
                        .frame(width: waitWidth)
                }
            }
            .overlay(alignment: .trailing) {
                Rectangle().fill(Color.primary.opacity(0.22))
                    .frame(width: min(1, holdWidth + waitWidth))
            }
            .overlay {
                if active || selected {
                    Rectangle().strokeBorder(active ? Color.green : Color.primary.opacity(0.65), lineWidth: active ? 2 : 1)
                }
            }
            .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: active)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
    }

    private func holdLabel(_ step: PadMacroStep, width: CGFloat) -> some View {
        let directions = step.joystickDirections
        return ViewThatFits(in: .horizontal) {
            HStack(spacing: 4) {
                if !step.keys.isEmpty { Text(step.keys.map(\.glyph).joined(separator: " ")) }
                ForEach(directions, id: \.0) { joystick, direction in
                    VStack(spacing: 0) {
                        Text(direction.glyph)
                        Text(joystick.abbreviation).font(.system(size: labelSize * 0.71, weight: .bold, design: .monospaced))
                    }
                    .accessibilityLabel("\(joystick.title) \(direction.title)")
                }
            }
            .fixedSize(horizontal: true, vertical: false)
            Text(directions.isEmpty ? step.glyphs : directions.map { $0.0.abbreviation + $0.1.glyph }.joined(separator: " "))
                .lineLimit(1)
                .fixedSize(horizontal: !directions.isEmpty, vertical: false)
            if !directions.isEmpty {
                Text(directions.map { $0.1.glyph }.joined())
                    .lineLimit(1).minimumScaleFactor(0.5)
            }
        }
        .font(.system(size: labelSize, weight: .semibold, design: .monospaced))
        .foregroundStyle(.white)
        .padding(.horizontal, min(4, width * 0.08))
    }

    private func playhead(x: CGFloat, live: Bool) -> some View {
        VStack(spacing: 0) {
            Image(systemName: "triangle.fill")
                .font(.system(size: 9, weight: .bold))
                .rotationEffect(.degrees(180))
            Rectangle().frame(width: 2, height: rulerHeight + trackHeight - 9)
        }
        .foregroundStyle(live ? Color.green : Color.primary)
        .shadow(color: live ? Color.green.opacity(0.55) : Color.black.opacity(0.30), radius: live ? 3 : 1)
        .offset(x: x - 4)
        .allowsHitTesting(false)
    }
}
/// Shared editor controller. Stick direction and stick clicks are separate controls.
struct PadMacroControllerPalette: View {
    let selectedKeys: Set<PadMacroKey>
    var pressedKeys: Set<PadMacroKey> = []
    var selectedSticks: UInt32? = nil
    var pressedSticks: UInt32? = nil
    var interactive = true
    var allowsJoystickDirections = true
    let onTap: (PadMacroKey) -> Void
    let onJoystick: (PadMacroJoystick, PadMacroJoystickDirection?) -> Void
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        GeometryReader { geometry in
            let w = max(1, geometry.size.width)
            let h = geometry.size.height
            let pad = min(90, w * 0.29)
            let button = min(37, w * 0.106)
            ZStack {
                chassis
                shoulder(.l2, width: w * 0.29).position(x: w * 0.22, y: 20)
                shoulder(.r2, width: w * 0.29).position(x: w * 0.78, y: 20)
                shoulder(.l1, width: w * 0.29).position(x: w * 0.22, y: 51)
                shoulder(.r1, width: w * 0.29).position(x: w * 0.78, y: 51)

                cluster([.up, .right, .down, .left], button: button)
                    .position(x: w * 0.20, y: 120)
                cluster([.triangle, .circle, .cross, .square], button: button)
                    .position(x: w * 0.80, y: 120)

                VStack(spacing: 8) {
                    Image(systemName: "gamecontroller.fill")
                        .font(.caption)
                        .foregroundStyle(.tertiary)
                        .accessibilityHidden(true)
                    HStack(spacing: 4) {
                        key(.select, width: w * 0.105, height: 27, compact: true)
                        key(.start, width: w * 0.105, height: 27, compact: true)
                    }
                }
                .position(x: w / 2, y: 122)

                stick(.left, size: pad).position(x: w * 0.30, y: h - 66)
                stick(.right, size: pad).position(x: w * 0.70, y: h - 66)
            }
        }
        .frame(height: 300)
        .frame(maxWidth: 420)
        .frame(maxWidth: .infinity)
        .environment(\.layoutDirection, .leftToRight)
        .allowsHitTesting(interactive)
        .accessibilityElement(children: .contain)
        .accessibilityLabel("DualShock 2 controller")
    }

    private var chassis: some View {
        DualShockOutline()
            .stroke(Color.primary.opacity(0.23), lineWidth: 1)
            .padding(.top, 32)
            .accessibilityHidden(true)
    }

    private func shoulder(_ input: PadMacroKey, width: CGFloat) -> some View {
        key(input, width: width, height: 27, compact: true)
    }

    private func cluster(_ keys: [PadMacroKey], button: CGFloat) -> some View {
        let span = button + 2
        return ZStack {
            ForEach(Array(keys.enumerated()), id: \.element) { index, input in
                let x: CGFloat = index == 1 ? span : index == 3 ? -span : 0
                let y: CGFloat = index == 0 ? -span : index == 2 ? span : 0
                key(input, width: button, height: button).offset(x: x * 0.79, y: y * 0.79)
            }
        }
    }

    private func stick(_ joystick: PadMacroJoystick, size: CGFloat) -> some View {
        let selected = PadMacroJoystickDirection.nearest(to: joystick.axes(in: selectedSticks ?? PadMacroStep.neutralSticks))
        let live = PadMacroJoystickDirection.nearest(to: joystick.axes(in: pressedSticks ?? PadMacroStep.neutralSticks))
        return VStack(spacing: 3) {
            MacroJoystickOctagon(joystick: joystick, selected: selected, live: live, diameter: size) { direction in
                onJoystick(joystick, direction)
            }
            .allowsHitTesting(allowsJoystickDirections)
            .accessibilityHidden(!allowsJoystickDirections)
            key(joystick == .left ? .l3 : .r3, width: 40, height: 23, compact: true)
        }
    }

    private func key(_ input: PadMacroKey, width: CGFloat, height: CGFloat, compact: Bool = false) -> some View {
        let active = pressedKeys.contains(input)
        let selected = selectedKeys.contains(input)
        let tint: Color = active ? .green : selected ? .primary : .secondary
        let text = input == .select ? "SEL" : input.glyph
        return Button { onTap(input) } label: {
            Text(text)
                .font(.system(size: compact ? 10 : 16, weight: .bold, design: .monospaced))
                .foregroundStyle(active ? Color.black : Color.primary)
                .frame(width: width, height: height)
                .background(active ? Color.green : tint.opacity(selected ? 0.35 : 0.17), in: .rect(cornerRadius: compact ? 7 : 10))
                .overlay { RoundedRectangle(cornerRadius: compact ? 7 : 10).strokeBorder(tint.opacity(0.55)) }
                .scaleEffect(active && !reduceMotion ? 0.88 : 1)
                .animation(reduceMotion ? nil : .easeOut(duration: 0.10), value: active)
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityLabel(input.title)
        .accessibilityAddTraits(active || selected ? .isSelected : [])
        .draggable("ARMSX2Key:\(input.rawValue)")
    }
}

private struct DualShockOutline: Shape {
    func path(in rect: CGRect) -> Path {
        func p(_ x: CGFloat, _ y: CGFloat) -> CGPoint {
            CGPoint(x: rect.minX + rect.width * x, y: rect.minY + rect.height * y)
        }
        var path = Path()
        path.move(to: p(0.12, 0.06))
        path.addQuadCurve(to: p(0.31, 0.06), control: p(0.22, 0.01))
        path.addLine(to: p(0.35, 0.25))
        path.addLine(to: p(0.65, 0.25))
        path.addLine(to: p(0.69, 0.06))
        path.addQuadCurve(to: p(0.88, 0.06), control: p(0.78, 0.01))
        path.addLine(to: p(0.92, 0.35))
        path.addCurve(to: p(0.95, 0.94), control1: p(0.98, 0.51), control2: p(1.00, 0.87))
        path.addCurve(to: p(0.68, 0.80), control1: p(0.87, 1.02), control2: p(0.76, 0.93))
        path.addQuadCurve(to: p(0.62, 0.89), control: p(0.67, 0.88))
        path.addLine(to: p(0.38, 0.89))
        path.addQuadCurve(to: p(0.32, 0.80), control: p(0.33, 0.88))
        path.addCurve(to: p(0.05, 0.94), control1: p(0.24, 0.93), control2: p(0.13, 1.02))
        path.addCurve(to: p(0.08, 0.35), control1: p(0.00, 0.87), control2: p(0.02, 0.51))
        path.closeSubpath()
        return path
    }
}

struct PadMacroButtonEditor: View {
    @State private var button: PadMacroButton
    @State private var error = false
    @State private var choosingTestState = false
    let macros: [PadMacro]
    let onSave: (PadMacroButton) -> Bool
    let onRemove: (() -> Void)?
    let onTestMacro: ((PadMacroButton, SaveStateSlot) -> Void)?
    @Environment(\.dismiss) private var dismiss

    init(button: PadMacroButton, macros: [PadMacro], onRemove: (() -> Void)? = nil,
         onTestMacro: ((PadMacroButton, SaveStateSlot) -> Void)? = nil,
         onSave: @escaping (PadMacroButton) -> Bool) {
        _button = State(initialValue: button)
        self.macros = macros
        self.onRemove = onRemove
        self.onTestMacro = onTestMacro
        self.onSave = onSave
    }

    var body: some View {
        NavigationStack {
            Form {
                Section("Custom Button") {
                    TextField("Button Name", text: $button.title)
                        .onChange(of: button.title) { _, title in
                            if title.count > 40 { button.title = String(title.prefix(40)) }
                        }
                    Toggle("Show on Virtual Pad", isOn: $button.enabled)
                }
                triggerSection
                if onTestMacro != nil {
                    Section {
                        Button("Test In-Game", systemImage: "play.rectangle") { choosingTestState = true }
                            .disabled(!canSave || ARMSX2Bridge.isRetroAchievementsHardcoreActive())
                    } footer: {
                        Text("Try this configuration without saving it. Hardcore Mode disables in-game testing.")
                    }
                }
                Section("Button Icon") {
                    LazyVGrid(columns: [GridItem(.adaptive(minimum: 44), spacing: 8)], spacing: 8) {
                        ForEach(PadMacroButton.icons, id: \.self) { symbol in
                            Button {
                                button.icon = symbol
                            } label: {
                                Image(systemName: symbol)
                                    .frame(maxWidth: .infinity, minHeight: 44)
                                    .background(button.icon == symbol ? Color.accentColor.opacity(0.30) : Color.secondary.opacity(0.10),
                                                in: .rect(cornerRadius: 10))
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel(symbol.replacingOccurrences(of: ".", with: " "))
                            .accessibilityAddTraits(button.icon == symbol ? .isSelected : [])
                        }
                    }
                }
                if let onRemove {
                    Button("Remove Custom Button", role: .destructive) { onRemove(); dismiss() }
                }
            }
            .toolbarBackground(.hidden, for: .navigationBar)
            .navigationTitle("Macro Button")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("Cancel") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Save") {
                        if onSave(button) { dismiss() } else { error = true }
                    }
                    .disabled(!canSave)
                }
            }
            .alert("Couldn’t Save Button", isPresented: $error) { Button("OK") {} }
            .sheet(isPresented: $choosingTestState) {
                if let onTestMacro {
                    MacroTestStatePicker { slot in
                        choosingTestState = false
                        // The draft is retained while the checkpoint loads, so a failure returns here.
                        onTestMacro(button, slot)
                    }
                }
            }
        }
        .padEditorSurface()
    }

    private var canSave: Bool {
        !button.title.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            && macros.contains { $0.id == button.macroID }
    }

    private var triggerSection: some View {
        let trigger = $button.trigger
        return Section {
            Picker("Behavior", selection: trigger.mode) {
                ForEach(PadMacroTriggerMode.allCases) { Text($0.title).tag($0) }
            }
            Picker(button.trigger.mode == .fourState ? "Single Tap" : "Macro", selection: $button.macroID) {
                ForEach(macros) { Text($0.name).tag($0.id) }
            }
            if button.trigger.mode == .fourState {
                assignment(.hold, selection: trigger.holdMacroID)
                assignment(.doubleTap, selection: trigger.doubleTapMacroID)
                assignment(.doubleHold, selection: trigger.doubleHoldMacroID)
                Stepper("Hold threshold: \(button.trigger.holdThresholdMS) ms", value: trigger.holdThresholdMS,
                        in: PadMacroTriggerSettings.holdRange, step: 10)
                Stepper("Double-tap window: \(button.trigger.doubleTapWindowMS) ms", value: trigger.doubleTapWindowMS,
                        in: PadMacroTriggerSettings.doubleRange, step: 10)
            }
            if button.trigger.mode != .singleTap {
                Toggle("Repeat While Held", isOn: trigger.repeatWhileHeld)
                if button.trigger.repeatWhileHeld {
                    Stepper("Repeat gap: \(button.trigger.repeatGapMS) ms", value: trigger.repeatGapMS,
                            in: PadMacroTriggerSettings.gapRange, step: 10)
                }
            }
        } header: {
            Text("Activation")
        } footer: {
            switch button.trigger.mode {
            case .singleTap: Text("Runs once as soon as you touch the button.")
            case .hold: Text("Starts on touch and stops as soon as you release.")
            case .fourState: Text("Waits to distinguish taps from holds and a possible second tap. Hold actions stop on release.")
            }
        }
    }

    private func assignment(_ gesture: PadMacroGesture, selection: Binding<UUID?>) -> some View {
        Picker(gesture.title, selection: selection) {
            Text("Off").tag(nil as UUID?)
            ForEach(macros) { Text($0.name).tag(Optional($0.id)) }
        }
    }
}

struct PadMacroJoystickOctagons: View {
    let axes: UInt32
    var liveAxes: UInt32? = nil
    var interactive = true
    var diameter: CGFloat = 128
    let onSelect: (PadMacroJoystick, PadMacroJoystickDirection?) -> Void

    var body: some View {
        ViewThatFits(in: .horizontal) {
            HStack(spacing: 14) { octagons }
            VStack(spacing: 12) { octagons }
        }
        .frame(maxWidth: .infinity)
    }

    private var octagons: some View {
        ForEach(PadMacroJoystick.allCases) { joystick in
            MacroJoystickOctagon(
                joystick: joystick,
                selected: PadMacroJoystickDirection.nearest(to: joystick.axes(in: axes)),
                live: liveAxes.flatMap { PadMacroJoystickDirection.nearest(to: joystick.axes(in: $0)) },
                diameter: diameter,
                onSelect: { onSelect(joystick, $0) }
            )
            .allowsHitTesting(interactive)
            .accessibilityElement(children: interactive ? .contain : .ignore)
            .accessibilityLabel(joystick.title)
            .accessibilityValue(interactive ? "" : liveAxes.flatMap {
                PadMacroJoystickDirection.nearest(to: joystick.axes(in: $0))?.title
            } ?? "Centered")
        }
    }
}

private struct MacroJoystickOctagon: View {
    let joystick: PadMacroJoystick
    let selected: PadMacroJoystickDirection?
    let live: PadMacroJoystickDirection?
    let diameter: CGFloat
    let onSelect: (PadMacroJoystickDirection?) -> Void

    var body: some View {
        VStack(spacing: 4) {
            Text(joystick.title).font(.caption.weight(.semibold))
            ZStack {
                ForEach(PadMacroJoystickDirection.allCases) { direction in
                    let index = direction.rawValue
                    let sector = MacroJoystickSector(index: index)
                    let angle = Double(index) * .pi / 4
                    let active = selected == direction
                    Button { onSelect(active ? nil : direction) } label: {
                        sector.fill(active ? Color.primary.opacity(0.35) :
                                        live == direction ? Color.green.opacity(0.60) : Color.secondary.opacity(0.15))
                            .overlay { sector.stroke(Color.primary.opacity(0.18), lineWidth: 1) }
                            .overlay {
                                Text(direction.glyph)
                                    .font(.system(size: 15, weight: .semibold))
                                    .foregroundStyle(Color.primary)
                                    .offset(x: sin(angle) * diameter * 0.35, y: -cos(angle) * diameter * 0.35)
                                    .allowsHitTesting(false)
                            }
                            .contentShape(sector)
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("\(joystick.title) \(direction.title)")
                    .accessibilityAddTraits(active ? .isSelected : [])
                }
                Button { onSelect(nil) } label: {
                    Circle().fill(.regularMaterial)
                        .overlay { Circle().strokeBorder(Color.primary.opacity(0.3)) }
                        .overlay { Image(systemName: "smallcircle.filled.circle").font(.caption2) }
                        .frame(width: diameter * 0.29, height: diameter * 0.29)
                        .contentShape(Circle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel("Center \(joystick.title)")
            }
            .frame(width: diameter, height: diameter)
        }
    }
}

/// Triangular button faces meet at the center, leaving a true octagonal outer gate.
private struct MacroJoystickSector: Shape {
    let index: Int

    func path(in rect: CGRect) -> Path {
        let angle = Double(index) * .pi / 4
        let radius = min(rect.width, rect.height) / 2 - 1
        let center = CGPoint(x: rect.midX, y: rect.midY)
        func point(_ angle: Double) -> CGPoint {
            CGPoint(x: center.x + sin(angle) * radius, y: center.y - cos(angle) * radius)
        }
        var path = Path()
        path.move(to: center)
        path.addLine(to: point(angle - .pi / 8))
        path.addLine(to: point(angle + .pi / 8))
        path.closeSubpath()
        return path
    }
}

struct PadMacroStickFineAdjustments: View {
    let sticks: UInt32
    let onEdit: (UInt32?) -> Void

    var body: some View {
        DisclosureGroup("Fine Stick Adjustments") {
            ForEach(0..<4) { axis in
                let title = ["Left X", "Left Y", "Right X", "Right Y"][axis]
                let shift = axis * 8
                let value = Binding(
                    get: { Double((sticks >> shift) & 0xff) },
                    set: { onEdit((sticks & ~(UInt32(255) << shift)) | (UInt32($0) << shift)) }
                )
                HStack {
                    Text(title).font(.caption)
                    Slider(value: value, in: 0...255, step: 1) { Text(title) }
                    Text("\(Int(value.wrappedValue) - 127)").font(.caption.monospacedDigit())
                }
            }
            Button("Remove Stick Motion") { onEdit(nil) }.font(.caption)
        }
    }
}

struct MacroTestStatePicker: View {
    let onTest: (SaveStateSlot) -> Void
    var onRecord: ((SaveStateSlot, PadMacroRecordOptions) -> Void)? = nil
    @State private var slots: [SaveStateSlot]?
    @State private var selectedID: Int?
    @State private var options = PadMacroRecordOptions()
    @Environment(\.dismiss) private var dismiss
    @State private var controller = SettingsStore.shared.controller

    var body: some View {
        NavigationStack {
            List {
                Section {
                    if let slots, slots.isEmpty {
                        ContentUnavailableView("No Save States", systemImage: "clock.arrow.circlepath",
                                               description: Text("Create a save state for this game before starting a test."))
                    } else if let slots {
                        Picker("Start From", selection: $selectedID) {
                            ForEach(slots) { slot in
                                LabeledContent {
                                    if let date = slot.modifiedDate { Text(date, format: .dateTime.month().day().hour().minute()) }
                                } label: {
                                    Text(slot.title(SettingsStore.shared))
                                }
                                .tag(Optional(slot.id))
                            }
                        }
                        .pickerStyle(.inline)
                        .labelsHidden()
                    } else {
                        ProgressView("Finding save states…")
                    }
                } footer: {
                    Text("Ending the test restores your current game position. Save-state slots aren’t overwritten, but any saves you make inside the game still write to its memory card.")
                }
                if onRecord != nil {
                    Section("Recording Settings") {
                        Toggle("Record Joysticks", isOn: $controller.macroRecordJoysticks)
                        if controller.macroRecordJoysticks {
                            Picker("Stick Detail", selection: $options.stickStep) {
                                Text("Smooth (fewer steps)").tag(UInt8(32))
                                Text("Balanced").tag(UInt8(24))
                                Text("Precise").tag(UInt8(8))
                            }
                        }
                        Toggle("Trim Trailing Wait", isOn: $options.trimTrailingWait)
                        Picker("Countdown", selection: $options.countdown) {
                            Text("Off").tag(0)
                            Text("3 seconds").tag(3)
                            Text("5 seconds").tag(5)
                        }
                        Picker("Take Limit", selection: $options.limitSeconds) {
                            ForEach([15, 30, 60, 120], id: \.self) { Text("\($0) seconds").tag($0) }
                        }
                    }
                }
            }
            .toolbarBackground(.hidden, for: .navigationBar)
            .navigationTitle(onRecord == nil ? "Test In-Game" : "Record Macro")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("Cancel") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button(onRecord == nil ? "Start Test" : "Open Recorder") {
                        guard let slot = slots?.first(where: { $0.id == selectedID }) else { return }
                        if let onRecord {
                            var recordingOptions = options
                            recordingOptions.recordSticks = controller.macroRecordJoysticks
                            onRecord(slot, recordingOptions)
                        }
                        else { onTest(slot) }
                    }
                    .disabled(selectedID == nil)
                }
            }
            .task {
                let files = await SaveStateFile.current()
                guard !Task.isCancelled else { return }
                let available = SaveStateSlot.rows(from: files, metadata: SaveStateMetadataStore.shared.metadata(for:))
                    .filter(\.occupied)
                slots = available
                selectedID = SaveStateSlot.latest(in: available)
            }
        }
        .padEditorSurface()
    }
}

#Preview("Macro timeline") {
    NavigationStack {
        PadMacroEditor(macro: PadMacro(name: "Example", steps: [
        PadMacroStep(keys: [.up, .cross]), PadMacroStep(delayMS: 350),
        PadMacroStep(keys: [.r1], holdMS: 500, delayMS: 200)
        ])) { _ in true }
    }
}

#Preview("Empty macro") {
    NavigationStack { PadMacroEditor(macro: PadMacro()) { _ in true } }
}

struct PadRapidFireLibraryView: View {
    var onTest: ((PadRapidFireDraft, SaveStateSlot) -> Void)? = nil
    var restoredDraft: PadRapidFireDraft? = nil
    var onReceiveRestoredDraft: (() -> Void)? = nil
    @State private var library = PadMacroLibrary.shared
    @State private var draft: PadRapidFireDraft?
    @State private var deleting: PadMacroButton?

    var body: some View {
        List {
            Section {
                Button("New Rapid Fire Macro", systemImage: "plus.circle") {
                    draft = PadRapidFireDraft(PadMacroButton(title: "Rapid Fire", icon: "bolt.fill", macroID: UUID(),
                                                             rapidFire: PadRapidFire()))
                }
                .disabled(library.buttons.count >= PadMacroLibrary.maxButtons)
            } footer: {
                Text("Each enabled preset adds a button to the Virtual Pad. Move or resize it in Edit Layout. Rapid Fire is unavailable in Hardcore Mode.")
            }
            Section("Rapid Fire Macros") {
                if library.rapidFireButtons.isEmpty {
                    Text("No Rapid Fire macros yet.").foregroundStyle(.secondary)
                }
                ForEach(library.rapidFireButtons) { button in
                    Button {
                        draft = PadRapidFireDraft(button)
                    } label: {
                        VStack(alignment: .leading, spacing: 4) {
                            Label(button.title, systemImage: button.symbol).font(.headline)
                            if let pattern = button.rapidFire {
                                Text("\(pattern.keys.map(\.glyph).joined(separator: " + ")) · \(pattern.activation.title)\(button.enabled ? "" : " · Hidden")")
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                        }
                    }
                    .swipeActions {
                        Button("Delete", role: .destructive) { deleting = button }
                    }
                    .contextMenu {
                        Button("Duplicate", systemImage: "plus.square.on.square") {
                            var copy = button
                            copy.id = UUID()
                            copy.title = String(button.title.prefix(33)) + " Copy"
                            draft = PadRapidFireDraft(copy)
                        }
                        .disabled(library.buttons.count >= PadMacroLibrary.maxButtons)
                        Button("Delete", systemImage: "trash", role: .destructive) { deleting = button }
                    }
                }
            }
        }
        .scrollContentBackground(.hidden)
        .toolbarBackground(.hidden, for: .navigationBar)
        .navigationTitle("Rapid Fire")
        .onAppear {
            guard let restoredDraft else { return }
            draft = restoredDraft
            onReceiveRestoredDraft?()
        }
        .sheet(item: $draft) { draft in
            PadRapidFireEditor(draft: draft, onTest: onTest) { library.save($0) }
        }
        .alert("Delete Rapid Fire Macro?", isPresented: Binding(
            get: { deleting != nil }, set: { if !$0 { deleting = nil } }
        )) {
            Button("Cancel", role: .cancel) { deleting = nil }
            Button("Delete", role: .destructive) {
                if let deleting { library.removeButton(id: deleting.id) }
                deleting = nil
            }
        }
    }

}


#Preview("Joystick directions") {
    PadMacroJoystickOctagons(axes: 0x7fff257f, liveAxes: 0x7f7ffF7f) { _, _ in }
        .padding()
}
