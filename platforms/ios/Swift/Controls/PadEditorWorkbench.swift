// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

/// The shared editing surface for controller sequences and repeating pulses.
struct PadEditorWorkbench<Content: View>: View {
    @Environment(\.dismiss) private var dismiss
    var embedded = false
    let title: LocalizedStringKey
    let canSave: Bool
    let canUndo: Bool
    let canRedo: Bool
    let onUndo: () -> Void
    let onRedo: () -> Void
    let onSave: () -> Void
    @ViewBuilder let content: Content

    var body: some View {
        if embedded {
            editor
                .navigationBarBackButtonHidden()
        } else {
            NavigationStack { editor }
                .padEditorSurface()
        }
    }

    private var editor: some View {
        Group {
            if embedded {
                SettingsForm {
                    SettingsGroup {
                        VStack(alignment: .leading, spacing: 12) { content }
                            .buttonStyle(.borderless)
                    }
                }
                .environment(\.embeddedMacroEditor, true)
            } else {
                ScrollView {
                    VStack(alignment: .leading, spacing: 16) { content }
                        .padding(16)
                        .frame(maxWidth: 760)
                        .frame(maxWidth: .infinity)
                }
            }
        }
        .scrollDismissesKeyboard(.interactively)
        .toolbarBackground(.hidden, for: .navigationBar)
        .navigationTitle(title)
        .navigationBarTitleDisplayMode(.inline)
        .toolbar {
            ToolbarItem(placement: .cancellationAction) {
                Button("Cancel", role: .cancel) { dismiss() }
            }
            ToolbarItemGroup(placement: .topBarTrailing) {
                Button("Undo", systemImage: "arrow.uturn.backward", action: onUndo)
                    .labelStyle(.iconOnly)
                    .keyboardShortcut("z", modifiers: .command)
                    .disabled(!canUndo)
                Button("Redo", systemImage: "arrow.uturn.forward", action: onRedo)
                    .labelStyle(.iconOnly)
                    .keyboardShortcut("z", modifiers: [.command, .shift])
                    .disabled(!canRedo)
            }
            ToolbarItem(placement: .confirmationAction) {
                Button("Save", action: onSave)
                    .disabled(!canSave)
            }
        }
    }
}

private struct EmbeddedMacroEditorKey: EnvironmentKey {
    static let defaultValue = false
}

private extension EnvironmentValues {
    var embeddedMacroEditor: Bool {
        get { self[EmbeddedMacroEditorKey.self] }
        set { self[EmbeddedMacroEditorKey.self] = newValue }
    }
}

extension View {
    func padEditorSurface() -> some View {
        clearNavigationContainerBackground()
            .scrollContentBackground(.hidden)
            .presentationBackground(.clear)
            .glassSurface(clear: false, cornerRadius: 26)
            .environment(\.usesPerGamePanelRows, true)
            .environment(\.clearLiquidGlassUIEnabled, false)
            .environment(\.colorScheme, .dark)
            .contextMenuPanelTextAppearance()
    }
}

struct PadEditorPanel<Content: View>: View {
    let title: LocalizedStringKey
    let icon: String
    @ViewBuilder let content: Content

    init(_ title: LocalizedStringKey, icon: String, @ViewBuilder content: () -> Content) {
        self.title = title
        self.icon = icon
        self.content = content()
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Label(title, systemImage: icon)
                .font(.headline)
                .accessibilityAddTraits(.isHeader)
            content
        }
        .padEditorPanel()
    }
}

extension View {
    func padEditorPanel() -> some View {
        padding(14)
            .frame(maxWidth: .infinity, alignment: .leading)
            .modifier(PadEditorGlass(interactive: false))
    }
}

private struct PadEditorGlass: ViewModifier {
    @Environment(\.embeddedMacroEditor) private var embedded
    @Environment(\.accessibilityReduceTransparency) private var reduceTransparency
    let interactive: Bool

    func body(content: Content) -> some View {
        let shape = RoundedRectangle(cornerRadius: interactive ? 16 : 22)
        if embedded && !interactive {
            content
        } else if reduceTransparency {
            content.background(Color(uiColor: .secondarySystemBackground), in: shape)
                .overlay { shape.strokeBorder(.primary.opacity(0.14)).allowsHitTesting(false) }
        } else if #available(iOS 26, *) {
            content.glassEffect(.clear.interactive(interactive), in: shape)
        } else {
            content.background(.thinMaterial, in: shape)
                .overlay { shape.strokeBorder(.primary.opacity(0.12)).allowsHitTesting(false) }
        }
    }
}

struct PadEditorTransport: View {
    let playTitle: LocalizedStringKey
    let playing: Bool
    let canPlay: Bool
    let onPlay: () -> Void
    let onStop: () -> Void
    var onTestInGame: (() -> Void)? = nil
    var canTestInGame = false

    var body: some View {
        if #available(iOS 26, *) {
            GlassEffectContainer(spacing: 8) { actions }
        } else {
            actions
        }
    }

    private var actions: some View {
        ViewThatFits(in: .horizontal) {
            HStack(spacing: 8) {
                previewButton.fixedSize(horizontal: true, vertical: false)
                if let onTestInGame { testButton(onTestInGame).fixedSize(horizontal: true, vertical: false) }
            }
            VStack(alignment: .leading, spacing: 8) {
                previewButton
                if let onTestInGame { testButton(onTestInGame) }
            }
        }
    }

    private var previewButton: some View {
        Button(playing ? "Stop Preview" : playTitle, systemImage: playing ? "stop.fill" : "play.fill",
               action: playing ? onStop : onPlay)
            .buttonStyle(PadEditorActionStyle())
            .disabled(!playing && !canPlay)
    }

    private func testButton(_ action: @escaping () -> Void) -> some View {
        Button("Test In-Game", systemImage: "gamecontroller", action: action)
            .buttonStyle(PadEditorActionStyle())
            .disabled(!canTestInGame || playing)
    }
}

private struct PadEditorActionStyle: ButtonStyle {
    @Environment(\.isEnabled) private var isEnabled

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(.subheadline.weight(.semibold))
            .padding(.horizontal, 13)
            .frame(minHeight: 44)
            .contentShape(.rect(cornerRadius: 16))
            .modifier(PadEditorGlass(interactive: isEnabled))
            .opacity(!isEnabled ? 0.46 : configuration.isPressed ? 0.82 : 1)
    }
}

struct PadEditorInputModePicker: View {
    @Binding var holdTogether: Bool

    var body: some View {
        Picker("Controller Input Mode", selection: $holdTogether) {
            Text("Single Button").tag(false)
            Text("Hold Together").tag(true)
        }
        .pickerStyle(.segmented)
    }
}

/// A visual-only preview; its clock and the controller highlights stay inside this subtree.
struct PadEditorPlaybackView: View {
    let plan: PadMacroPreviewPlan
    let selection: UUID?
    let previewStart: ContinuousClock.Instant?
    var previewFinished = false
    var selectedKeys: Set<PadMacroKey> = []
    var selectedSticks: UInt32?
    var allowsJoystickDirections = true
    var timelineTitle: LocalizedStringKey = "Timeline"
    var onStepActivity: (UUID?) -> Void = { _ in }
    var onSelect: (UUID) -> Void = { _ in }
    let onKey: (PadMacroKey) -> Void
    var onJoystick: (PadMacroJoystick, PadMacroJoystickDirection?) -> Void = { _, _ in }

    var body: some View {
        let playing = previewStart != nil
        TimelineView(.animation(minimumInterval: 1.0 / 60, paused: !playing)) { _ in
            let elapsed = previewStart.map(elapsedSince) ?? (previewFinished ? Double(plan.durationMS) : nil)
            let active = playing ? elapsed.flatMap { plan.clip(at: $0)?.id } : nil
            let held = playing ? elapsed.flatMap { plan.heldInput(at: $0) } : nil
            VStack(alignment: .leading, spacing: 8) {
                PadMacroControllerPalette(selectedKeys: playing ? [] : selectedKeys,
                                          pressedKeys: Set(held?.keys ?? []),
                                          selectedSticks: playing ? nil : selectedSticks,
                                          pressedSticks: held?.sticks, interactive: !playing,
                                          allowsJoystickDirections: allowsJoystickDirections,
                                          onTap: onKey, onJoystick: onJoystick)
                HStack {
                    Label(timelineTitle, systemImage: "timeline.selection")
                        .font(.headline)
                        .accessibilityAddTraits(.isHeader)
                    Spacer()
                    Text(padMacroTime(plan.durationMS))
                        .font(.caption.monospacedDigit())
                        .foregroundStyle(.secondary)
                }
                PadMacroTimelineBar(plan: plan, selection: selection, elapsed: elapsed, playing: playing,
                                    activePreviewStep: active, select: onSelect)
            }
            .onChange(of: active, initial: true) { _, id in onStepActivity(id) }
        }
    }

    private func elapsedSince(_ start: ContinuousClock.Instant) -> Double {
        let time = start.duration(to: .now).components
        return min(Double(plan.durationMS), max(0, Double(time.seconds) * 1_000 + Double(time.attoseconds) / 1e15))
    }
}
