// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

typealias PadRapidFireDraft = PadEditorHistory<PadMacroButton>

struct PadRapidFireEditor: View {
    @Environment(\.dismiss) private var dismiss
    @Environment(\.scenePhase) private var scenePhase
    @FocusState private var nameFocused: Bool
    let onTest: ((PadRapidFireDraft, SaveStateSlot) -> Void)?
    let onSave: (PadMacroButton) -> Bool
    @State private var history: PadRapidFireDraft
    @State private var auditionPlan: PadMacroPreviewPlan
    @State private var previewStart: ContinuousClock.Instant?
    @State private var previewFinished = false
    @State private var saveFailed = false
    @State private var showingTestPicker = false

    init(draft: PadRapidFireDraft, onTest: ((PadRapidFireDraft, SaveStateSlot) -> Void)? = nil,
         onSave: @escaping (PadMacroButton) -> Bool) {
        _history = State(initialValue: draft)
        _auditionPlan = State(initialValue: Self.makePlan(for: draft.value.rapidFire ?? PadRapidFire()))
        self.onTest = onTest
        self.onSave = onSave
    }

    private var pattern: PadRapidFire { history.value.rapidFire ?? PadRapidFire() }
    private var canSave: Bool {
        pattern.isValid && !history.value.title.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }

    var body: some View {
        PadEditorWorkbench(title: "Rapid Fire", canSave: canSave && previewStart == nil,
                           canUndo: history.canUndo, canRedo: history.canRedo,
                           onUndo: { stopPreview(); history.undo() },
                           onRedo: { stopPreview(); history.redo() }, onSave: save) {
            details
            transport
            controller
            PadRapidFireSettings(pattern: pattern, edit: updatePattern, finishGroup: finishGroup)
                .disabled(previewStart != nil)
        }
        .sheet(isPresented: $showingTestPicker) {
            if let onTest {
                MacroTestStatePicker { slot in
                    showingTestPicker = false
                    history.finishGroup()
                    onTest(history, slot)
                }
            }
        }
        .alert("Couldn’t Save Rapid Fire Macro", isPresented: $saveFailed) { Button("OK") {} }
        .task(id: previewStart) {
            guard let start = previewStart else { return }
            do {
                try await ContinuousClock().sleep(until: start + .milliseconds(auditionPlan.durationMS))
                guard !Task.isCancelled, previewStart == start else { return }
                previewStart = nil
                previewFinished = true
            } catch { /* Stopping or leaving the editor cancels this preview. */ }
        }
        .onChange(of: pattern) { _, pattern in
            stopPreview()
            auditionPlan = Self.makePlan(for: pattern)
        }
        .onChange(of: scenePhase) { _, phase in if phase != .active { stopPreview() } }
        .onDisappear { stopPreview() }
    }

    private var details: some View {
        PadEditorPanel("Macro Details", icon: "slider.horizontal.3") {
            TextField("Macro Name", text: buttonBinding(\.title))
                .font(.title3.bold())
                .focused($nameFocused)
                .onChange(of: nameFocused) { _, focused in if !focused { history.finishGroup() } }
            Picker("Icon", selection: buttonBinding(\.icon)) {
                ForEach(PadMacroButton.icons, id: \.self) { icon in
                    Label(icon.replacingOccurrences(of: ".", with: " "), systemImage: icon).tag(icon)
                }
            }
            .pickerStyle(.menu)
            Toggle("Show on Virtual Pad", isOn: buttonBinding(\.enabled))
        }
    }

    private var transport: some View {
        VStack(alignment: .leading, spacing: 6) {
            PadEditorTransport(playTitle: "Test Pattern", playing: previewStart != nil,
                               canPlay: pattern.isValid, onPlay: playPreview, onStop: stopPreview,
                               onTestInGame: onTest == nil ? nil : { showingTestPicker = true },
                               canTestInGame: pattern.isValid && !ARMSX2Bridge.isRetroAchievementsHardcoreActive())
            Text(onTest == nil
                 ? "Test Pattern lights up the controller. For a live test, open this editor from the Quick Menu."
                 : "Test Pattern previews the pulses here. Test In-Game lets you try this draft from a save state.")
                .font(.footnote)
                .foregroundStyle(.secondary)
        }
    }

    private var controller: some View {
        PadEditorPanel("Controller", icon: "gamecontroller") {
            PadEditorInputModePicker(holdTogether: Binding(get: { pattern.holdTogether }, set: { together in
                var next = pattern
                next.holdTogether = together
                if !together { next.keys = Array(next.keys.prefix(1)) }
                changePattern(next, nil)
            }))
            .disabled(previewStart != nil)
            Text(pattern.keys.isEmpty ? "Select a controller button." : pattern.keys.map(\.title).joined(separator: " + "))
                .font(.footnote)
                .foregroundStyle(.secondary)
            PadEditorPlaybackView(plan: auditionPlan, selection: nil, previewStart: previewStart,
                                  previewFinished: previewFinished, selectedKeys: Set(pattern.keys),
                                  allowsJoystickDirections: false, timelineTitle: "Pulse Timeline", onKey: selectKey)
        }
    }

    private static func makePlan(for pattern: PadRapidFire) -> PadMacroPreviewPlan {
        PadMacroPreviewPlan(steps: pattern.isValid ? pattern.auditionSteps : [])
    }

    private func playPreview() {
        auditionPlan = Self.makePlan(for: pattern)
        previewFinished = false
        previewStart = .now
    }

    private func stopPreview() {
        previewStart = nil
        previewFinished = false
    }

    private func save() {
        history.finishGroup()
        var button = history.value
        button.title = button.title.trimmingCharacters(in: .whitespacesAndNewlines)
        if onSave(button) { dismiss() } else { saveFailed = true }
    }

    private func finishGroup() { history.finishGroup() }

    private func changePattern(_ pattern: PadRapidFire, _ grouping: String?) {
        var next = history.value
        next.rapidFire = pattern
        history.replace(next, grouping: grouping)
    }

    private func updatePattern(_ grouping: String?, _ update: (inout PadRapidFire) -> Void) {
        var next = pattern
        update(&next)
        changePattern(next, grouping)
    }

    private func buttonBinding<Value>(_ key: WritableKeyPath<PadMacroButton, Value>) -> Binding<Value> {
        Binding(get: { history.value[keyPath: key] }, set: { value in
            var next = history.value
            next[keyPath: key] = value
            if key == \PadMacroButton.title { next.title = String(next.title.prefix(40)) }
            history.replace(next, grouping: key == \PadMacroButton.title && nameFocused ? "name" : nil)
        })
    }

    private func selectKey(_ key: PadMacroKey) {
        var next = pattern
        if !next.holdTogether {
            next.keys = [key]
        } else if next.keys.contains(key) {
            next.keys.removeAll { $0 == key }
        } else {
            next.keys.append(key)
        }
        changePattern(next, nil)
    }
}

private struct PadRapidFireSettings: View {
    let pattern: PadRapidFire
    let edit: (String?, (inout PadRapidFire) -> Void) -> Void
    let finishGroup: () -> Void
    @State private var activeSliders: Set<String> = []

    var body: some View {
        PadEditorPanel("Activation", icon: "bolt") {
            Picker("Activation", selection: binding(\.activation)) {
                ForEach(PadRapidFire.Activation.allCases) { Text($0.title).tag($0) }
            }
            .pickerStyle(.segmented)
            if pattern.activation == .burst {
                Stepper("Pulses per burst: \(pattern.burstCount)", value: binding(\.burstCount), in: 1...30)
            }
            Group {
                switch pattern.activation {
                case .hold: Text("Repeats while the Virtual Pad button is held.")
                case .toggle: Text("Tap to start, then tap again to stop.")
                case .burst: Text("One tap plays the selected number of pulses.")
                }
            }
            .font(.footnote)
            .foregroundStyle(.secondary)
        }
        PadEditorPanel("Pulse Timing", icon: "waveform.path") {
            Picker("Timing Preset", selection: timingPreset) {
                Text("Custom").tag(-1)
                Text("Fast").tag(0)
                Text("Balanced").tag(1)
                Text("Slow").tag(2)
            }
            .pickerStyle(.menu)
            timeSlider("Press Duration", key: \.pressMS, id: "press")
            Toggle("Randomized Time", isOn: binding(\.randomized))
            if pattern.randomized {
                PadRapidFireRangeSlider(lower: binding(\.lowerGapMS, grouping: "range"),
                                        upper: binding(\.upperGapMS, grouping: "range")) { track("range", $0) }
            } else {
                timeSlider("Between Button Presses", key: \.gapMS, id: "gap")
            }
            Text("Each press and release lasts at least one emulated frame. The visual test illustrates the pattern at 60 Hz; try it in-game for the actual timing.")
                .font(.footnote)
                .foregroundStyle(.secondary)
        }
    }

    private var timingPreset: Binding<Int> {
        Binding(get: {
            guard !pattern.randomized else { return -1 }
            return (0...2).first {
                pattern.gapMS == [34.0, 65.0, 150.0][$0] && pattern.pressMS == [17.0, 34.0, 50.0][$0]
            } ?? -1
        }, set: { index in
            guard (0...2).contains(index) else { return }
            edit(nil) {
                $0.gapMS = [34, 65, 150][index]
                $0.pressMS = [17, 34, 50][index]
                $0.randomized = false
            }
        })
    }

    private func binding<Value>(_ key: WritableKeyPath<PadRapidFire, Value>, grouping: String? = nil) -> Binding<Value> {
        Binding(get: { pattern[keyPath: key] }, set: { value in
            edit(grouping.flatMap { activeSliders.contains($0) ? $0 : nil }) { $0[keyPath: key] = value }
        })
    }

    private func track(_ id: String, _ editing: Bool) {
        if editing { activeSliders.insert(id) }
        else { activeSliders.remove(id); finishGroup() }
    }

    private func timeSlider(_ label: LocalizedStringKey, key: WritableKeyPath<PadRapidFire, Double>, id: String) -> some View {
        let milliseconds = binding(key, grouping: id)
        return VStack(alignment: .leading, spacing: 6) {
            LabeledContent {
                Text(rapidFireTime(milliseconds.wrappedValue)).monospacedDigit()
            } label: { Text(label) }
            Slider(value: Binding(get: { PadRapidFire.sliderPosition(milliseconds.wrappedValue) },
                                  set: { milliseconds.wrappedValue = PadRapidFire.milliseconds(at: $0) }),
                   in: 0...1) { Text(label) } onEditingChanged: { track(id, $0) }
                .accessibilityValue(rapidFireTime(milliseconds.wrappedValue))
            HStack {
                Text("0.01 ms")
                Spacer()
                Text("1 s")
            }
            .font(.caption2).foregroundStyle(.secondary)
        }
    }
}

private func rapidFireTime(_ value: Double) -> String {
    value == 1000 ? "1 s" : "\(value.formatted(.number.precision(.fractionLength(0...2)))) ms"
}

/// Two independently focusable knobs on a logarithmic track.
private struct PadRapidFireRangeSlider: View {
    @Binding var lower: Double
    @Binding var upper: Double
    let onEditingChanged: (Bool) -> Void
    @State private var lastUpper = true
    @GestureState private var dragging = false

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            LabeledContent("Randomized Gap", value: "\(rapidFireTime(lower)) – \(rapidFireTime(upper))")
                .monospacedDigit()
            GeometryReader { geometry in
                let inset: CGFloat = 19
                let width = max(1, geometry.size.width - inset * 2)
                let lowX = inset + width * PadRapidFire.sliderPosition(lower)
                let highX = inset + width * PadRapidFire.sliderPosition(upper)
                ZStack(alignment: .leading) {
                    Capsule().fill(Color.secondary.opacity(0.24))
                        .frame(width: width, height: 5).offset(x: inset)
                    Capsule().fill(Color.accentColor)
                        .frame(width: max(0, highX - lowX), height: 5).offset(x: lowX)
                    knob(isUpper: false, x: lowX, y: geometry.size.height / 2, width: width, inset: inset)
                        .zIndex(lastUpper ? 0 : 1)
                    knob(isUpper: true, x: highX, y: geometry.size.height / 2, width: width, inset: inset)
                        .zIndex(lastUpper ? 1 : 0)
                }
            }
            .frame(height: 44)
            .coordinateSpace(name: "rapid-fire-gap")
            .onChange(of: dragging) { _, active in if !active { onEditingChanged(false) } }
            HStack {
                Text("0.01 ms")
                Spacer()
                Text("1 s")
            }
            .font(.caption2).foregroundStyle(.secondary)
        }
    }

    private func knob(isUpper: Bool, x: CGFloat, y: CGFloat, width: CGFloat, inset: CGFloat) -> some View {
        Image(systemName: isUpper ? "chevron.right" : "chevron.left")
            .font(.caption2.weight(.bold))
            .foregroundStyle(Color.accentColor)
            .frame(width: 27, height: 27)
            .background(.background, in: .circle)
            .overlay { Circle().strokeBorder(Color.accentColor.opacity(0.5)) }
            .frame(width: 44, height: 44)
            .contentShape(Rectangle())
            .position(x: x, y: y)
            .gesture(DragGesture(minimumDistance: 0, coordinateSpace: .named("rapid-fire-gap"))
                .updating($dragging) { _, active, _ in active = true }
                .onChanged { drag in
                    onEditingChanged(true)
                    // If both handles meet, the drag direction chooses how to open the range again.
                    let target = lower == upper ? drag.translation.width >= 0 : isUpper
                    lastUpper = target
                    set(isUpper: target, position: (drag.location.x - inset) / width)
                })
            .accessibilityElement(children: .ignore)
            .accessibilityLabel(isUpper ? "Maximum randomized gap" : "Minimum randomized gap")
            .accessibilityValue(rapidFireTime(isUpper ? upper : lower))
            .accessibilityAdjustableAction { direction in
                let position = PadRapidFire.sliderPosition(isUpper ? upper : lower)
                if direction == .increment { set(isUpper: isUpper, position: position + 0.025) }
                else if direction == .decrement { set(isUpper: isUpper, position: position - 0.025) }
                onEditingChanged(false)
            }
    }

    private func set(isUpper: Bool, position: Double) {
        let value = PadRapidFire.milliseconds(at: position)
        if isUpper { upper = max(lower, value) }
        else { lower = min(upper, value) }
    }
}

#Preview("Rapid Fire Editor") {
    PadRapidFireEditor(draft: PadRapidFireDraft(PadMacroButton(title: "Rapid Fire", icon: "bolt.fill", macroID: UUID(),
                                      rapidFire: PadRapidFire(keys: [.cross], randomized: true)))) { _ in true }
}
