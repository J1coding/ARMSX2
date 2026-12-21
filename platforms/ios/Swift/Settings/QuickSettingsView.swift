// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

/// Shortcuts use the same controls and write paths as the detailed panes.
struct QuickSettingsView: View {
    @State private var settings = SettingsStore.shared

    private static let order = [
        "quick.resolution", "quick.texture", "quick.fxaa", "quick.aspect",
        "quick.widescreen", "quick.fps", "quick.auto-tune", "quick.fast-boot", "quick.save",
        "quick.volume", "quick.skin", "quick.opacity", "quick.feedback", "quick.hide"
    ]

    var body: some View {
        SettingsForm(order: Self.order) {
            SettingsGroup("Picture") {
                SettingsPicker("Internal Resolution", id: "quick.resolution", selection: $settings.upscaleMultiplier,
                               options: UpscaleOptions.all, default: 1)
                SettingsPicker("Texture Super Resolution", id: "quick.texture", selection: $settings.textureUpscale,
                               options: SettingsOptions.textureUpscale, default: 0)
                    .disabled(settings.renderer == 13)
                SettingsToggle("FXAA", id: "quick.fxaa", isOn: $settings.fxaa, default: false)
                SettingsPicker("Aspect Ratio", id: "quick.aspect", selection: $settings.aspectRatio,
                               options: SettingsOptions.aspectRatio, default: 1)
                SettingsToggle("Widescreen Patches", id: "quick.widescreen", isOn: $settings.enableWidescreenPatches,
                               line: "Restart the game to apply.", default: false)
                SettingsToggle("Show FPS", id: "quick.fps", isOn: $settings.osdShowFPS)
            }
            SettingsGroup("Gameplay") {
                SettingsToggle("Automatic Performance Tuning", id: "quick.auto-tune", isOn: $settings.autoTune,
                               default: false)
                SettingsToggle("Fast Boot", id: "quick.fast-boot", isOn: $settings.fastBoot)
                SettingsToggle("Auto-save", id: "quick.save", isOn: $settings.autoSaveEnabled, default: true)
                NumberRow(.emulatorVolume, value: $settings.emulatorVolumePercent, settings: settings)
                    .settingsRow("quick.volume")
            }
            SettingsGroup("Virtual Pad") {
                SettingsLink(.virtualPadSkins, id: "quick.skin")
                NumberRow(.padOpacity, value: Bindable(settings.controller).padOpacity, settings: settings)
                    .settingsRow("quick.opacity")
                SettingsToggle("Haptic Feedback", id: "quick.feedback",
                               isOn: Bindable(settings.controller).hapticFeedback, default: true)
                SettingsToggle("Hide Virtual Pad When Controller Is Connected", id: "quick.hide",
                               isOn: Bindable(settings.controller).autoHideVirtualPadWhenControllerConnected, default: true)
            }
        }
        .navigationTitle(settings.localized("Quick Settings"))
        .navigationBarTitleDisplayMode(.inline)
    }
}
