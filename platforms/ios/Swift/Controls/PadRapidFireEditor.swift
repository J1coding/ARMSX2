// PadRapidFireEditor.swift — what a rapid fire button presses, and how fast
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

extension PadRapidFire.Mode {
    var title: String {
        switch self {
        case .hold: "While Held"
        case .toggle: "Tap On, Tap Off"
        case .count: "Fixed Number"
        }
    }

    var line: String {
        switch self {
        case .hold: "Fires while your finger is on it."
        case .toggle: "Fires until you tap it again or pause the game."
        case .count: "One tap fires this many times."
        }
    }
}

struct PadRapidFireEditor: View {
    let editor: PadEditor
    @State var button: PadRapidFire

    @State private var settings = SettingsStore.shared
    @Environment(\.dismiss) private var dismiss
    @Environment(\.menuControllerInputRouter) private var controllerInput

    private var isNew: Bool { !editor.draft.rapidFire.contains { $0.id == button.id } }
    private var isRandom: Bool { button.longestGapMS != nil }

    private var order: [String] {
        ["rapid.cancel", "rapid.save"] + PadRapidFire.buttonIDs.map { "rapid.button.\($0)" } + ["rapid.mode"]
            + (button.mode == .count ? ["rapid.count"] : []) + ["rapid.press", "rapid.random", "rapid.gap"]
            + (isRandom ? ["rapid.longest-gap"] : []) + (isNew ? [] : ["rapid.delete"])
    }

    var body: some View {
        NavigationStack {
            SettingsForm(order: order) {
                SettingsGroup {
                    TextField(settings.localized("Name"), text: $button.name)
                        .submitLabel(.done)
                    SwatchGrid(values: PadRapidFire.symbols, isSelected: { $0 == button.symbol }) {
                        button.symbol = $0
                    } label: { symbol in
                        Image(systemName: symbol).font(.title3)
                    }
                }
                SettingsGroup("Buttons to Press", note: "Pick more than one to press them together.") {
                    SwatchGrid(values: PadRapidFire.buttonIDs, width: 60, isSelected: button.buttons.contains, select: toggle) { id in
                        face(id)
                            .controllerAccessibilityActionTarget(id: "rapid.button.\(id)", label: padPieceName(id)) { toggle(id) }
                    }
                }
                SettingsGroup("Firing", note: "Rapid fire is off in Hardcore mode.") {
                    SettingsPicker("When to Fire", id: "rapid.mode", selection: $button.mode,
                                   options: PadRapidFire.Mode.allCases.map { ($0, $0.title) }, line: button.mode.line)
                    if button.mode == .count {
                        NumberRow(.rapidFireCount, value: $button.count, settings: settings).settingsRow("rapid.count")
                    }
                    NumberRow(.rapidFirePress, value: $button.pressMS, settings: settings)
                        .settingsRow("rapid.press",
                                     info: "A game looks at the buttons once per frame, so anything shorter than 17 ms lasts one frame.")
                    SettingsToggle("Random Pause", id: "rapid.random", isOn: Binding(
                        get: { isRandom },
                        set: { button.longestGapMS = $0 ? min(button.gapMS * 2, PadRapidFire.timeRange.upperBound) : nil }
                    ), info: "Every pause gets its own length, somewhere between the shortest and the longest.")
                    NumberRow(isRandom ? .rapidFireShortestGap : .rapidFireGap, value: Binding(
                        get: { button.gapMS },
                        set: {
                            button.gapMS = $0
                            button.longestGapMS = button.longestGapMS.map { max($0, button.gapMS) }
                        }
                    ), settings: settings).settingsRow("rapid.gap")
                    if let longest = button.longestGapMS {
                        NumberRow(.rapidFireLongestGap, value: Binding(
                            get: { longest },
                            set: {
                                button.longestGapMS = $0
                                button.gapMS = min(button.gapMS, $0)
                            }
                        ), settings: settings).settingsRow("rapid.longest-gap")
                    }
                }
                if !isNew {
                    SettingsGroup {
                        SettingsButton("Delete Button", id: "rapid.delete", icon: "trash", role: .destructive) {
                            editor.delete(button)
                            dismiss()
                        }
                    }
                }
            }
            .navigationTitle(settings.localized("Rapid Fire"))
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button(settings.localized("Cancel")) { dismiss() }
                        .controllerAccessibilityActionTarget(id: "rapid.cancel", label: settings.localized("Cancel")) { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button(settings.localized("Save"), action: save)
                        .disabled(button.buttons.isEmpty)
                        .controllerAccessibilityActionTarget(id: "rapid.save", label: settings.localized("Save"), action: save)
                }
            }
        }
        .controllerAccessibilityNavigation(
            controllerInput: controllerInput, scopeKey: "pad.editor.rapid-fire", priority: 820,
            onBack: {
                dismiss()
                return true
            },
            declaredTargetOrder: order
        )
    }

    @ViewBuilder private func face(_ id: String) -> some View {
        let shapes = ["up": "arrowtriangle.up.fill", "down": "arrowtriangle.down.fill", "left": "arrowtriangle.left.fill",
                      "right": "arrowtriangle.right.fill", "cross": "xmark", "circle": "circle", "square": "square", "triangle": "triangle"]
        if let shape = shapes[id] {
            Image(systemName: shape).font(.body.bold()).accessibilityLabel(padPieceName(id))
        } else {
            Text(padPieceName(id)).font(.subheadline.bold()).lineLimit(1).minimumScaleFactor(0.7).padding(.horizontal, 6)
        }
    }

    private func toggle(_ id: String) {
        if let index = button.buttons.firstIndex(of: id) { button.buttons.remove(at: index) } else { button.buttons.append(id) }
    }

    private func save() {
        guard !button.buttons.isEmpty else { return }
        button.name = button.name.trimmingCharacters(in: .whitespacesAndNewlines)
        if button.name.isEmpty { button.name = settings.localized("Rapid Fire") }
        editor.save(button)
        dismiss()
    }
}
