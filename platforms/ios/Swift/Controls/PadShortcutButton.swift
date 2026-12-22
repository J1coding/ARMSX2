// PadShortcutButton.swift — the touch pad's own round buttons, for commands and rapid fire
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

struct PadShortcutButton: View {
    let shortcut: PadShortcut
    let position: PadGroupPosition
    let run: (PadShortcut) -> Void

    var body: some View {
        PadIconButton(symbol: shortcut.symbol, name: SettingsStore.shared.localized(shortcut.title), position: position) { down in
            if down { run(shortcut) }
        }
    }
}

struct PadRapidFireButton: View {
    let button: PadRapidFire
    let position: PadGroupPosition
    @State private var playing = false

    var body: some View {
        PadIconButton(symbol: button.symbol, name: button.name, position: position, lit: playing) { down in
            switch (down, button.mode) {
            case (true, .toggle) where playing, (false, .hold):
                EmulatorBridge.shared.stop(button)
                playing = false
            case (true, _):
                playing = EmulatorBridge.shared.start(button)
            case (false, _):
                break
            }
        }
        // A burst ends by itself, and pausing ends any of them.
        .task(id: playing) {
            while playing, !Task.isCancelled {
                try? await Task.sleep(for: .milliseconds(100))
                playing = ARMSX2Bridge.isPadMacroPlaying(button.id)
            }
        }
        .onAppear { playing = ARMSX2Bridge.isPadMacroPlaying(button.id) }
    }
}

private struct PadIconButton: View {
    let symbol: String
    let name: String
    let position: PadGroupPosition
    var lit = false
    let press: (Bool) -> Void
    @State private var pressed = false
    @Environment(\.padOpacity) private var padOpacity
    @Environment(\.padSkinDescriptor) private var descriptor
    @Environment(\.uiAccentColour) private var accent

    var body: some View {
        let width = 36 * position.scaleX, height = 36 * position.scaleY
        UIKitPadPressSurface(onPress: changed) {
            ZStack {
                // The skin's own stick knob, so the button fits every skin.
                if let knob = ControllerAsset.image(
                    named: ControllerAsset.analogStickFileName(isLeft: true, descriptor: descriptor), descriptor: descriptor
                ) {
                    Image(uiImage: knob).resizable()
                } else {
                    Ellipse().fill(.thinMaterial)
                }
                if lit { Ellipse().strokeBorder(accent, lineWidth: 2) }
                Image(systemName: symbol)
                    .font(.system(size: min(width, height) * 0.4, weight: .bold))
                    .foregroundStyle(.white)
                    .shadow(color: .black, radius: 1.5, y: 0.5)
            }
            .frame(width: width, height: height)
            .scaleEffect(pressed ? 0.91 : 1)
        }
        .frame(
            width: PadLayoutMetrics.touchLength(baseLength: 36, hitScale: position.hitScaleX),
            height: PadLayoutMetrics.touchLength(baseLength: 36, hitScale: position.hitScaleY)
        )
        .opacity((lit ? 1 : padOpacity) * Double(position.opacity))
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(Text(name))
        .accessibilityAddTraits(.isButton)
        .accessibilityAction {
            press(true)
            press(false)
        }
    }

    private func changed(_ down: Bool) {
        pressed = down
        if down, SettingsStore.shared.controller.hapticFeedback { GameEventHaptics.shared.light.impactOccurred() }
        press(down)
    }
}
