// AppearanceInterfaceSections.swift — glass, library effects, status bar and navigation mode
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

struct AppearanceInterfaceSections: View, AppearanceSettingsEditing {
    @State private var settings = SettingsStore.shared

    var body: some View {
        SettingsGroup {
            SettingsToggle("Clear Glass", id: "settings.appearance.clear-liquid-glass",
                           isOn: manualBinding(for: \.appearance.clearLiquidGlassUI),
                           line: "See-through menus.", info: "Off uses a more solid glass.", default: true)
            SettingsToggle("Game Add-ons on Game Context Menu", id: "settings.appearance.inline-add-ons",
                           isOn: Bindable(settings.appearance).showGameAddOnsInContextMenu,
                           default: false)
            SettingsToggle("Gyro Parallax", id: "settings.appearance.gyro-parallax",
                           isOn: Bindable(settings.appearance).gyroParallax,
                           line: "Move image, video and live wallpapers with your device.", default: true)
            if settings.appearance.gyroParallax {
                MotionSliders(prefix: "settings.appearance.gyro-parallax", tuning: Bindable(settings.appearance).parallaxTuning)
            }
            SettingsToggle("Gyro Game Cards", id: "settings.appearance.gyro-game-cards",
                           isOn: Bindable(settings.appearance).gyroGameCards,
                           line: "Tilt or move your device to ripple the game library.", default: true)
            if settings.appearance.gyroGameCards {
                MotionSliders(prefix: "settings.appearance.gyro-game-cards", tuning: Bindable(settings.appearance).cardTuning)
            }
            SettingsToggle("Game-Card Zoom Animation", id: "settings.appearance.game-card-zoom",
                           isOn: manualBinding(for: \.appearance.gameCardZoomAnimationEnabled),
                           info: "Game covers grow a little when you select or press them.",
                           default: true)
            SettingsToggle("Folder Animation", id: "settings.appearance.folder-animation",
                           isOn: Bindable(settings.appearance).folderAnimation,
                           line: "Zoom game cards in and out when opening and closing folders.", default: true)
            SettingsToggle("Game Online Info", id: "settings.appearance.online-info",
                           isOn: Bindable(settings.appearance).gameOnlineInfo,
                           line: "Show game details at launch. Tap anywhere to play.",
                           info: "Uses the disc ID to look up OPL metadata and optional add-on catalogs. Includes the launch card even when zoom is off.", default: true)
            if settings.appearance.gameOnlineInfo {
                GameInfoControls(options: Bindable(settings.appearance).gameInfoOptions)
            }
            SettingsToggle("Favorite Glowing Effect", id: "settings.appearance.favorite-glowing-effect",
                           isOn: manualBinding(for: \.appearance.favoriteGlowingEffectEnabled),
                           info: "Favourite games glow in the library.",
                           default: false)
            SettingsToggle("Cover Colours in Game Menus", id: "settings.appearance.game-menu-cover-colours",
                           isOn: Bindable(settings.appearance).gameMenuCoverColoursEnabled,
                           line: "Game menus take the cover's colours.",
                           info: "The pause menu and a game's own settings use colours from its cover instead of the theme.",
                           default: true)
        }

        SettingsGroup("Status Bar") {
            SettingsToggle("Hide Status Bar During Intro", id: "settings.appearance.hide-intro-status-bar",
                           isOn: manualBinding(for: \.appearance.hideIntroStatusBar),
                           info: "Hides the clock, network and battery.", default: true)
            SettingsToggle("Hide Status Bar in Menus", id: "settings.appearance.hide-menu-status-bar",
                           isOn: manualBinding(for: \.appearance.hideMenuStatusBar),
                           info: "Hides the clock and battery at the top while you are in the menus.",
                           default: true)
            SettingsToggle("Hide Status Bar During Gameplay", id: "settings.appearance.hide-gameplay-status-bar",
                           isOn: manualBinding(for: \.appearance.hideGameplayStatusBar),
                           info: "Hides the clock and battery at the top while you play.",
                           default: true)
        }
    }
}

private struct GameInfoControls: View {
    @Binding var options: GameInfoOptions

    var body: some View {
        AppearanceValueSlider(title: "Game Info Duration", readout: "\(Int(options.duration)) s",
                    value: $options.duration, range: 1...30)
            .settingsRow("settings.appearance.online-info.duration")
        SettingsToggle("Game Description", id: "settings.appearance.online-info.description",
                       isOn: $options.description, default: true)
        SettingsToggle("Disc Details", id: "settings.appearance.online-info.disc",
                       isOn: $options.discDetails, default: true)
        SettingsToggle("Available Downloads", id: "settings.appearance.online-info.downloads",
                       isOn: $options.downloads, default: true)
        AppearanceValueSlider(title: "Game Info Panel Tint", readout: options.panelTint.formatted(.percent),
                    value: $options.panelTint, range: 0...0.85, step: 0.05)
            .settingsRow("settings.appearance.online-info.tint")
    }
}

private struct MotionSliders: View {
    let prefix: String
    @Binding var tuning: MenuMotionTuning

    var body: some View {
        slider("Sensitivity", "sensitivity", $tuning.sensitivity, 0.25...3)
        slider("Wobble Intensity", "intensity", $tuning.intensity, 0...2)
        slider("Speed", "speed", $tuning.speed, 0.5...2)
        slider("Haptic Feedback Strength", "haptics", $tuning.haptics, 0...1)
    }

    private func slider(_ label: String, _ key: String, _ value: Binding<Double>, _ range: ClosedRange<Double>) -> some View {
        AppearanceValueSlider(title: label, readout: value.wrappedValue.formatted(.percent.precision(.fractionLength(0))),
                    value: value, range: range, step: 0.05)
            .settingsRow("\(prefix).\(key)")
    }
}

struct AppearanceNavigationModeSections: View {
    @State private var frameRates = UIFrameRateSettings.shared

    var body: some View {
        SettingsGroup("Navigation Mode") {
            SettingsToggle("Ask Before Controller Navigation", id: "settings.appearance.ask-controller-navigation",
                           isOn: $frameRates.asksBeforeControllerNavigation,
                           info: "Asks before switching between touch and controller.", default: true)
            SettingsToggle("Ask Before Touch Navigation", id: "settings.appearance.ask-touch-navigation",
                           isOn: $frameRates.asksBeforeTouchNavigation,
                           info: "When you touch the screen while using a controller, asks before the menus switch to touch.",
                           default: true)
            SettingsToggle("Change Theme with L2 and R2", id: "settings.appearance.theme-triggers",
                           isOn: $frameRates.changesThemeWithTriggers,
                           info: "L2 and R2 switch to the previous or next theme in the menus.",
                           default: false)
        }
    }
}
