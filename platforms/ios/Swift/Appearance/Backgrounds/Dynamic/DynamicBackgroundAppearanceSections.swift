// DynamicBackgroundAppearanceSections.swift — moving background, its quality and effects
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI
import UIKit

struct DynamicBackgroundAppearanceSections: View {
    @State private var settings = SettingsStore.shared
    private var preferences: DynamicAppearancePreferences { settings.appearance.dynamicAppearancePreferences }

    var body: some View {
        Group {
            // Like the other appearance controls, this marks the choice as the player's,
            // so the automatic no-JIT theme leaves it alone.
            SettingsToggle("Use Dynamic Background", id: "settings.appearance.dynamic-background", isOn: Binding(
                get: { settings.appearance.dynamicBackgroundsEnabled },
                set: { enabled in
                    settings.appearance.beginCustomThemeEditing()
                    settings.appearance.dynamicBackgroundsEnabled = enabled
                }
            ), line: "Moving background.",
                           info: "Turn off motion to capture a high-resolution still that updates with your theme. Your own picture or video takes priority.",
                           default: true)

            HStack(spacing: 8) {
                Picker(
                    settings.localized("Background Style"),
                    selection: styleBinding
                ) {
                    ForEach(DynamicBackgroundStyle.allCases) { style in
                        Label(
                            settings.localized(style.title),
                            systemImage: style.systemImage
                        )
                        .tag(style)
                    }
                }
                .pickerStyle(.menu)
                .settingsMenuTint()
                .buttonStyle(.plain)
                .frame(maxWidth: .infinity, alignment: .leading)

                SettingsValueStepButtons(
                    previousAccessibilityLabel: settings.localized(
                        "Previous Background Style"
                    ),
                    nextAccessibilityLabel: settings.localized(
                        "Next Background Style"
                    ),
                    canSelectPrevious: canSelectPreviousStyle,
                    canSelectNext: canSelectNextStyle,
                    selectPrevious: { moveStyle(by: -1) },
                    selectNext: { moveStyle(by: 1) }
                )
            }
            .controllerAccessibilityOptionsPickerTarget(
                id: nil,
                label: settings.localized("Background Style"),
                selection: styleBinding,
                options: DynamicBackgroundStyle.allCases.map {
                    (id: $0, title: settings.localized($0.title))
                }
            )
            .settingsRow("settings.appearance.background-style")

            DynamicWallpaperEditorButton(preferences: preferences)
            SettingsLink(.appearanceBackground, id: "settings.appearance.background-options",
                         line: "Pictures, fit, quality, particles")

            NumberRow(
                .backgroundDim,
                value: Binding(
                    get: { settings.appearance.backgroundDim },
                    set: { value in
                        settings.appearance.beginCustomThemeEditing()
                        settings.appearance.backgroundDim = value
                    }
                ),
                settings: settings
            )
            .settingsRow("settings.appearance.background-dim", line: "Darkens the background.",
                         info: "Darkens the background so text on top is easier to read.")
            WallpaperCaptureButton(preferences: preferences, dim: settings.appearance.backgroundDim)
        }
    }

    private var styleBinding: Binding<DynamicBackgroundStyle> {
        Binding(
            get: { preferences.dynamicBackground },
            set: { style in
                selectStyle(style)
            }
        )
    }

    private var selectedStyleIndex: Int? {
        DynamicBackgroundStyle.allCases.firstIndex(
            of: preferences.dynamicBackground
        )
    }

    private var canSelectPreviousStyle: Bool {
        guard let selectedStyleIndex else { return false }
        return selectedStyleIndex > DynamicBackgroundStyle.allCases.startIndex
    }

    private var canSelectNextStyle: Bool {
        guard let selectedStyleIndex else { return false }
        return selectedStyleIndex
            < DynamicBackgroundStyle.allCases.index(
                before: DynamicBackgroundStyle.allCases.endIndex
            )
    }

    private func moveStyle(by offset: Int) {
        guard let selectedStyleIndex else { return }
        let styles = DynamicBackgroundStyle.allCases
        let nextIndex = min(
            max(selectedStyleIndex + offset, styles.startIndex),
            styles.index(before: styles.endIndex)
        )
        guard nextIndex != selectedStyleIndex else { return }
        selectStyle(styles[nextIndex])
    }

    private func selectStyle(_ style: DynamicBackgroundStyle) {
        guard style != preferences.dynamicBackground else { return }
        settings.appearance.beginCustomThemeEditing()
        var preferences = self.preferences

        if style == .playStation3XMBByMart,
           !preferences.hasSelectedPlayStation3XMBByMart {
            if !preferences.isPlayStation3XMBPresetExplicit {
                preferences.particleSettings.playStation3XMB.gradientPreset = .theme
            }
            preferences.hasSelectedPlayStation3XMBByMart = true
        }

        preferences.dynamicBackground = style
        settings.appearance.dynamicAppearancePreferences = preferences
        UISelectionFeedbackGenerator().selectionChanged()
    }
}

struct WallpaperCaptureButton: View {
    let preferences: DynamicAppearancePreferences
    let dim: Double
    @State private var capturing = false

    var body: some View {
        let title = capturing ? "Saving Background…" : "Capture Background"
        SettingsButton(title, id: "settings.appearance.capture-background",
                       icon: "camera", line: "4K or 8K PNG · Background only",
                       info: "Save the first frame of this theme without menus or controls.") {
            chooseSize()
        }
        .disabled(capturing)
    }

    private func chooseSize() {
        guard !capturing else { return }
        let window = UIApplication.shared.connectedScenes.compactMap { ($0 as? UIWindowScene)?.keyWindow }.first
        let portrait = window.map { $0.bounds.width < $0.bounds.height } ?? false
        func option(_ k: Int) -> ControllerPrompt.Action {
            let w = (portrait ? 540 : 960) * k
            let h = (portrait ? 960 : 540) * k
            return .init(title: "\(k)K · \(w) × \(h)") {
                capture(k, pixels: CGSize(width: w, height: h))
            }
        }
        ControllerPrompt.shared.ask("Capture Background",
            message: "Save the theme’s first frame without controls to Files → ARMSX2 → Wallpapers. Rotate before capturing to change orientation.",
            actions: [option(4), option(8), .cancel])
    }

    private func capture(_ k: Int, pixels: CGSize) {
        guard !capturing else { return }
        capturing = true
        Task { @MainActor in
            defer { capturing = false }
            do {
                let filename = "\(preferences.dynamicBackground.title) - \(k)K - \(UUID().uuidString.prefix(8)).png"
                let url = URL.documentsDirectory.appending(path: "Wallpapers").appendingPathComponent(filename)
                let image = try await WallpaperCapture.render(preferences, pixels: pixels, dim: dim)
                try await Task.detached(priority: .userInitiated) {
                    try WallpaperCapture.save(image, to: url)
                }.value
                ControllerPrompt.shared.ask("Background Saved",
                    message: "Files → On My iPhone → ARMSX2 → Wallpapers\n\(filename)", actions: [.ok])
            } catch {
                ControllerPrompt.shared.ask("Could Not Save Background", message: error.localizedDescription, actions: [.ok])
            }
        }
    }
}

private struct DynamicWallpaperEditorButton: View {
    let preferences: DynamicAppearancePreferences
    @State private var draft = DynamicAppearancePreferences.standard
    @State private var target = ThemePaletteTarget.particles
    @State private var editing = false
    @State private var previewing = false

    var body: some View {
        SettingsButton("Colours & Effects", id: "settings.appearance.colours-effects",
                       icon: "paintpalette.fill", line: preferences.dynamicBackground.title,
                       info: "Edit this wallpaper’s scene, motion, colours and effects.") {
            draft = preferences
            target = .particles
            previewing = false
            editing = true
        }
        .sheet(isPresented: $editing) {
            ThemePaletteEditor(
                target: $target, preferences: $draft,
                isShowingBackgroundOnly: $previewing,
                dynamicBackground: draft.dynamicBackground
            ) {
                let appearance = SettingsStore.shared.appearance
                guard appearance.dynamicAppearancePreferences != draft else { return }
                appearance.beginCustomThemeEditing()
                appearance.dynamicAppearancePreferences = draft
            }
            .presentationDetents([.large])
        }
    }
}

struct DynamicBackgroundQualitySections: View {
    @State private var settings = SettingsStore.shared
    @State private var frameRates = UIFrameRateSettings.shared

    var body: some View {
        let fullQuality = frameRates.usesOriginalFullQualityLiveWallpapers
        let offLine = fullQuality ? "Off while Full Quality is on." : nil

        SettingsGroup("Quality") {
            SettingsToggle("Use Original Full Quality Live Wallpapers",
                           id: "settings.appearance.original-full-quality-live-wallpapers",
                           isOn: $frameRates.usesOriginalFullQualityLiveWallpapers,
                           line: "Sharpest background, uses more battery.",
                           info: "Full resolution and all effects. The four rows below are off while this is on.",
                           default: true)
            SettingsToggle("Use Lightweight Quality On Hot Temperature",
                           id: "settings.appearance.lightweight-quality-hot-temperature",
                           isOn: $frameRates.usesLightweightQualityOnHotTemperature,
                           info: "Lowers background quality while the device is very hot.",
                           default: true)
                .disabled(!fullQuality)
            SettingsPicker("Live Wallpaper Resolution", id: "settings.appearance.dynamic-wallpaper-resolution",
                           selection: $frameRates.dynamicWallpaperResolution, options: resolutionOptions,
                           line: offLine, info: "Lower values save power.", default: .sixth)
                .disabled(fullQuality)
            SettingsPicker("Face Button Resolution", id: "settings.appearance.dynamic-face-button-resolution",
                           selection: $frameRates.dynamicFaceButtonResolution, options: resolutionOptions,
                           line: offLine,
                           info: "How sharp the floating button shapes are drawn. Lower values save power.",
                           default: .performance)
                .disabled(fullQuality)
            NumberRow(
                settings.localized("Face Button Amount Percentage"),
                value: $frameRates.dynamicFaceButtonAmount,
                in: UIFrameRateSettings.dynamicFaceButtonAmountRange,
                format: .unitPercent, step: 0.05, icon: "gamecontroller.fill",
                default: 0.75, settings: settings
            )
            .disabled(fullQuality)
            .settingsRow("settings.appearance.dynamic-face-button-amount", line: offLine,
                         info: "How many floating button shapes the background shows.")
            NumberRow(
                settings.localized("Particle Amount"),
                value: $frameRates.dynamicParticleAmount,
                in: UIFrameRateSettings.dynamicParticleAmountRange,
                format: .unitPercent, step: 0.05, icon: "sparkles",
                default: 0.5, settings: settings
            )
            .disabled(fullQuality)
            .settingsRow("settings.appearance.dynamic-particle-amount", line: offLine,
                         info: "How many particles the background shows. Fewer save power.")
        }
    }

    private var resolutionOptions: [(id: DynamicWallpaperResolution, title: String)] {
        DynamicWallpaperResolution.allCases.map {
            (id: $0, title: frameRates.wallpaperResolutionTitle($0))
        }
    }
}
