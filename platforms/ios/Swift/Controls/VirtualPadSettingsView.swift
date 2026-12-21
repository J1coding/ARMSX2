// VirtualPadSettingsView.swift — the touch controls page and its common settings
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

@MainActor
func selectVirtualPadSkin(id: String) {
    let library = VPadSkinLibraryStore.shared
    library.selectSkin(id: id)
    SettingsStore.shared.controller.virtualPadSkin = library.selectedDescriptor.virtualPadSkin
}

struct VirtualPadSettingsView: View {
    @State private var settings = SettingsStore.shared
    @State private var layoutPresets = PadLayoutPresetStore.shared
    @State private var skinLibrary = VPadSkinLibraryStore.shared
    @State private var showLayoutEditor = false

    init(onOpenPane: @escaping (SettingsPane) -> Void = { _ in }) {}

    private static let order = [
        "settings.virtual-pad.edit-layout",
        "settings.virtual-pad.default-layout",
        "settings.virtual-pad.button-skin",
        "settings.virtual-pad.opacity",
        "settings.virtual-pad.auto-hide",
        "settings.virtual-pad.auto-fullscreen",
        "settings.virtual-pad.hide-menu-button",
        "settings.virtual-pad.haptics",
        "settings.virtual-pad.skins",
        "settings.virtual-pad.buttons",
        "settings.virtual-pad.functions",
        "settings.virtual-pad.dynamic",
    ]

    var body: some View {
        SettingsForm(order: Self.order) {
            SettingsGroup("Layout") {
                PadLayoutFileNotice()
                SettingsButton("Edit Layout", id: "settings.virtual-pad.edit-layout", icon: "square.resize",
                               line: "Move and resize the buttons.",
                               info: "Drag buttons to move them. Pinch or drag the corner to resize.") {
                    showLayoutEditor = true
                }
                SettingsPicker("Default VPad Layout", id: "settings.virtual-pad.default-layout",
                               selection: Binding<String?>(
                                   get: { layoutPresets.globalPresetID },
                                   set: { layoutPresets.globalPresetID = $0 }
                               ),
                               options: [(nil as String?, "Current Layout")]
                                   + layoutPresets.presets.map { (Optional($0.id), $0.displayName) },
                               info: "The layout every game starts with. A game with its own layout keeps it.",
                               default: .some(nil))
            }

            SettingsGroup("Appearance") {
                SettingsPicker("Button Skin", id: "settings.virtual-pad.button-skin",
                               selection: Binding<String>(
                                   get: { skinLibrary.selectedSkinID },
                                   set: { selectVirtualPadSkin(id: $0) }
                               ),
                               options: skinLibrary.allDescriptors.map { ($0.id, $0.displayName) },
                               line: selectedSkinDetail,
                               info: "The look of the on-screen buttons. One game can use its own skin in its game settings.",
                               default: VPadSkinLibraryStore.defaultDescriptor.id)
                NumberRow(.padOpacity, value: Bindable(settings.controller).padOpacity, settings: settings)
                    .settingsRow("settings.virtual-pad.opacity",
                                 info: "How see-through the on-screen buttons are. Lower shows more of the game.")
            }

            SettingsGroup("Gameplay") {
                SettingsToggle("Hide Virtual Pad When Controller Is Connected", id: "settings.virtual-pad.auto-hide",
                               isOn: Bindable(settings.controller).autoHideVirtualPadWhenControllerConnected,
                               info: "Hides the on-screen buttons while a controller is connected, and shows them again when it disconnects.",
                               default: true)
                SettingsToggle("Auto Full Screen", id: "settings.virtual-pad.auto-fullscreen",
                               isOn: Bindable(settings.controller).autoFullscreen,
                               info: "Starts every game in full screen. Applies the next time a game starts.",
                               default: true)
                SettingsToggle("Hide Menu Button", id: "settings.virtual-pad.hide-menu-button",
                               isOn: Bindable(settings.controller).hideMenuButton,
                               line: "Tap the game to show it for a few seconds.",
                               info: "Hides the menu button in the corner while you play. Tap the game to show it for a few seconds; the controller shortcut still opens the menu.",
                               default: false)
                SettingsToggle("Haptic Feedback", id: "settings.virtual-pad.haptics",
                               isOn: Bindable(settings.controller).hapticFeedback,
                               info: "A short tap from the phone when you press an on-screen button.",
                               default: true)
            }

            SettingsGroup {
                SettingsLink(.virtualPadSkins, id: "settings.virtual-pad.skins")
                SettingsLink(.virtualPadButtons, id: "settings.virtual-pad.buttons")
                SettingsLink(.virtualPadFunctions, id: "settings.virtual-pad.functions")
                SettingsLink(.virtualPadDynamic, id: "settings.virtual-pad.dynamic")
            }
        }
        .navigationTitle(settings.localized("Virtual Pad"))
        .navigationBarTitleDisplayMode(.inline)
        .fullScreenCover(isPresented: $showLayoutEditor) {
            PadEditorView(
                context: PadLayoutEditorContext(
                    presetID: layoutPresets.globalPresetID,
                    gameIdentity: nil,
                    initialSnapshot: layoutPresets.effectiveSnapshot(for: nil)
                ),
                onDismiss: { showLayoutEditor = false }
            )
            .appStatusBarHidden()
        }
    }

    private var selectedSkinDetail: String {
        let descriptor = skinLibrary.selectedDescriptor
        if descriptor.source == .imported {
            if descriptor.linkedLayoutPresetID != nil {
                return "Uses imported controller art. A recommended layout is saved separately and only applies when selected."
            }
            return "Uses imported controller art without changing the active layout."
        }
        return descriptor.virtualPadSkin.detail
    }
}

/// Raw values are persistent INI bit positions, independent of display order.
enum PadFunction: Int, CaseIterable, Identifiable {
    case slower = 0, faster = 1, normal = 2, turbo = 8
    case eePlus = 9, eeMinus = 10
    case save = 3, load = 4, undo = 5, skipMPEG = 6, osd = 7, screenshot = 11
    case recordMacro = 12

    var id: Int { rawValue }
    var bit: Int { 1 << rawValue }
    var layoutID: String { "function_\(rawValue)" }

    static func forLayout(_ id: String) -> Self? {
        guard id.hasPrefix("function_"), let value = Int(id.dropFirst("function_".count)) else { return nil }
        return Self(rawValue: value)
    }
    var rowID: String { "settings.virtual-pad.function.\(rawValue)" }

    var label: String {
        switch self {
        case .slower: "Fast Forward -"
        case .faster: "Fast Forward +"
        case .normal: "Normal Speed"
        case .turbo: "Fast Forward 1000%"
        case .eePlus: "EE+"
        case .eeMinus: "EE-"
        case .screenshot: "Screenshot"
        case .recordMacro: "Record Macro Mode"
        case .save: "Save State"
        case .load: "Load State"
        case .undo: "Undo Save or Load"
        case .skipMPEG: "Turn Skip MPEG On/Off"
        case .osd: "Cycle OSD"
        }
    }

    var icon: String {
        switch self {
        case .slower: "minus"
        case .faster: "plus"
        case .normal: "1x.circle"
        case .turbo: "forward.fill"
        case .eePlus, .eeMinus: "cpu"
        case .screenshot: "camera.fill"
        case .recordMacro: "record.circle"
        case .save: "square.and.arrow.down.fill"
        case .load: "square.and.arrow.up.fill"
        case .undo: "arrow.uturn.backward"
        case .skipMPEG: "forward.end.fill"
        case .osd: "gauge.with.dots.needle.67percent"
        }
    }

    static func selected(_ mask: Int) -> [PadFunction] {
        allCases.filter { mask & $0.bit != 0 }
    }
}

struct VirtualPadFunctionsPage: View {
    var onDone: (() -> Void)? = nil
    var onTestMacro: ((PadMacroButton, SaveStateSlot) -> Void)? = nil
    var onTestRapidFire: ((PadRapidFireDraft, SaveStateSlot) -> Void)? = nil
    var onRecordMacro: ((SaveStateSlot, PadMacroRecordOptions) -> Void)? = nil
    var recordedMacro: PadMacro? = nil
    var onOpenRecording: (() -> Void)? = nil
    var restoredMacroDraft: PadMacroButton? = nil
    var onReceiveRestoredMacroDraft: (() -> Void)? = nil
    var restoredRapidFireDraft: PadRapidFireDraft? = nil
    var onReceiveRestoredRapidFireDraft: (() -> Void)? = nil
    @State private var macros = PadMacroLibrary.shared
    @State private var editingSequence: PadMacro?
    @State private var editingMacroButton: PadMacroButton?
    @State private var rapidFireOpen = false
    @Environment(\.menuControllerInputRouter) private var input
    @State private var controller = SettingsStore.shared.controller
    private static let positionID = "settings.virtual-pad.function.position"
    private static let iconID = "settings.virtual-pad.function.icon-transparency"
    private static let textID = "settings.virtual-pad.function.text-transparency"
    private static let shadowID = "settings.virtual-pad.function.shadow"
    private static let recordJoysticksID = "settings.virtual-pad.function.record-joysticks"

    private static let resetID = "settings.virtual-pad.function.reset"

    private var order: [String] {
        var rows = [PadFunction.recordMacro.rowID, Self.recordJoysticksID,
                    "pad.macro.new-button", "pad.macro.rapid-fire"]
        rows += macros.macroButtons.map(\.layoutID)
        rows += PadFunction.allCases.filter { $0 != .recordMacro }.map(\.rowID)
        rows += [Self.positionID, Self.iconID, Self.textID, Self.shadowID]
        return rows + [Self.resetID]
    }

    var body: some View {
        SettingsForm(order: order) {
            SettingsGroup("Recording", note: "Record Macro Mode adds a button to the Virtual Pad. Tap it in-game to start or stop capture. Recording is unavailable in Hardcore Mode.") {
                shortcut(.recordMacro)
                SettingsToggle("Record Joysticks", id: Self.recordJoysticksID, isOn: $controller.macroRecordJoysticks)
            }
            configuration
            PadMacroStudio(onTestMacro: onTestMacro, onRecordMacro: onRecordMacro,
                           draft: $editingSequence)
            shortcuts
            buttonAppearance
            SettingsGroup {
                SettingsButton("Reset Macro Studio", id: Self.resetID, icon: "arrow.counterclockwise",
                               line: "Reset buttons and their positions. Saved macros are kept.",
                               role: .destructive, action: confirmReset)
            }
        }
        .navigationTitle(SettingsStore.shared.localized("Macro Studio"))
        .navigationBarTitleDisplayMode(.inline)
        .toolbarBackground(.hidden, for: .navigationBar)
        // Keep the editor attached to the page, not to a reusable sequence row.
        .navigationDestination(isPresented: Binding(
            get: { editingSequence != nil },
            set: { if !$0 { editingSequence = nil } }
        )) {
            if let editingSequence {
                PadMacroEditor(macro: editingSequence) { macros.save($0) }
            }
        }
        .navigationDestination(isPresented: $rapidFireOpen) {
            PadRapidFireLibraryView(onTest: onTestRapidFire, restoredDraft: restoredRapidFireDraft,
                                    onReceiveRestoredDraft: onReceiveRestoredRapidFireDraft)
        }
        .toolbar {
            if let onDone {
                ToolbarItem(placement: .cancellationAction) { Button("Back", action: onDone) }
            }
        }
        .controllerAccessibilityNavigation(controllerInput: input,
                                           isActive: onDone != nil && editingMacroButton == nil && editingSequence == nil && !rapidFireOpen,
                                           scopeKey: "quick.function-buttons", priority: 620,
                                           onBack: { onDone?(); return onDone != nil })
        .onAppear {
            if let recordedMacro {
                editingSequence = recordedMacro
                onOpenRecording?()
            }
            if restoredRapidFireDraft != nil { rapidFireOpen = true }
            if let restoredMacroDraft {
                editingMacroButton = restoredMacroDraft
                onReceiveRestoredMacroDraft?()
            }
        }
        .sheet(item: $editingMacroButton) { button in
            let remove: (() -> Void)? = macros.buttons.contains(where: { $0.id == button.id })
                ? { macros.removeButton(id: button.id) } : nil
            PadMacroButtonEditor(button: button, macros: macros.macros, onRemove: remove,
                                 onTestMacro: onTestMacro) { macros.save($0) }
        }
    }

    @ViewBuilder private var configuration: some View {
        SettingsGroup("Macro Buttons") {
            SettingsButton("Add Custom Macro Button", id: "pad.macro.new-button", icon: "plus.circle") {
                if let macro = macros.macros.first {
                    editingMacroButton = PadMacroButton(title: String(macro.name.prefix(40)),
                                                       icon: "play.fill", macroID: macro.id)
                }
            }
            .disabled(macros.macros.isEmpty || macros.buttons.count >= PadMacroLibrary.maxButtons)
            SettingsButton("Add Rapid Fire Button", id: "pad.macro.rapid-fire", icon: "bolt.circle") {
                rapidFireOpen = true
            }
            ForEach(macros.macroButtons) { button in
                SettingsButton(button.title, id: button.layoutID, icon: button.symbol,
                               line: button.enabled ? button.trigger.mode.title : "Hidden") {
                    editingMacroButton = button
                }
            }
        }
    }

    private var buttonAppearance: some View {
        SettingsGroup("Appearance") {
            SettingsPicker("Starting Position", id: Self.positionID, selection: $controller.functionButtonsBelow,
                           options: [(false, "Top"), (true, "Bottom")],
                           line: "Move and resize individual buttons in Edit Layout.")
            appearanceSlider("Icon Transparency", id: Self.iconID, value: $controller.functionIconTransparency)
            appearanceSlider("Text Transparency", id: Self.textID, value: $controller.functionTextTransparency)
            appearanceSlider("Shadow", id: Self.shadowID, value: $controller.functionShadow)
        }
    }

    @ViewBuilder private var shortcuts: some View {
        SettingsGroup("Fast Forward", note: "Adjust in 25% steps. Normal Speed returns to 100%.") {
            shortcut(.slower)
            shortcut(.faster)
            shortcut(.normal)
            shortcut(.turbo)
        }
        SettingsGroup("EE Cycle Rate", note: "Manual steps suspend automatic adjustment. Hardcore Mode prevents negative rates.") {
            shortcut(.eePlus)
            shortcut(.eeMinus)
        }
        SettingsGroup("Save States", note: "Uses Quick Save. Hardcore Mode blocks loading states.") {
            shortcut(.save)
            shortcut(.load)
            shortcut(.undo)
        }
        SettingsGroup("Gameplay", note: "Skipping videos may break interactive cutscenes. Screenshots save without controls as PNGs.") {
            shortcut(.skipMPEG)
            shortcut(.osd)
            shortcut(.screenshot)
        }
    }

    private func confirmReset() {
        ControllerPrompt.shared.ask("Reset Macro Studio?",
            message: "Turn off all special buttons and reset their appearance and default layout positions on this device. Your macros, rapid-fire presets and per-game layouts will be kept.",
            actions: [.cancel, .init(title: "Reset Macro Studio", isDestructive: true) {
                let store = PadLayoutPresetStore.shared
                let preset = store.preset(id: store.globalPresetID)
                let layout = PadLayoutStore.shared
                var snapshot = preset?.snapshot(for: .current) ?? layout.snapshot()
                let ids = PadFunction.allCases.map(\.layoutID) + macros.buttons.map(\.layoutID)
                for id in ids {
                    snapshot.portrait[id] = nil
                    snapshot.landscape[id] = nil
                    snapshot.book?[id] = nil
                    snapshot.controlVisibility[id] = nil
                }
                if let preset {
                    do { try store.updatePreset(id: preset.id, snapshot: snapshot, for: .current) }
                    catch {
                        ControllerPrompt.shared.ask("Could Not Reset Layout", message: error.localizedDescription, actions: [.ok])
                        return
                    }
                } else {
                    layout.apply(snapshot: snapshot)
                    layout.save()
                }
                SettingsStore.shared.resetSpecialButtonSettings()
                macros.hideSpecialButtons()
            }])
    }

    private func appearanceSlider(_ title: String, id: String, value: Binding<Float>) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            LabeledContent(title) {
                Text(Double(value.wrappedValue).formatted(.percent.precision(.fractionLength(0))))
                    .monospacedDigit()
            }
            Slider(value: value, in: 0...1, step: 0.01) { Text(title) }
        }
        .settingsRow(id)
    }

    private func shortcut(_ function: PadFunction) -> some View {
        let enabled = Binding(
            get: { controller.functionButtonMask & function.bit != 0 },
            set: { value in
                if value { controller.functionButtonMask |= function.bit }
                else { controller.functionButtonMask &= ~function.bit }
            }
        )
        return HStack(spacing: 10) {
            PadFunctionIcon(function: function, descriptor: VPadSkinLibraryStore.shared.selectedDescriptor)
                .frame(width: 34, height: 34)
                .accessibilityHidden(true)
            Toggle(function.label, isOn: enabled)
        }
        .frame(minHeight: 44)
        .controllerAccessibilityToggleTarget(id: function.rowID, label: function.label, isOn: enabled)
        .settingsRowBackground(rowID: function.rowID)
    }
}
