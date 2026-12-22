// PadShortcutButton.swift — a touch pad button that runs a command
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

struct PadShortcutButton: View {
    let shortcut: PadShortcut
    let position: PadGroupPosition
    let run: (PadShortcut) -> Void
    @State private var pressed = false
    @Environment(\.padOpacity) private var padOpacity
    @Environment(\.padSkinDescriptor) private var descriptor
    private let settings = SettingsStore.shared

    var body: some View {
        let width = 36 * position.scaleX, height = 36 * position.scaleY
        UIKitPadPressSurface(onPress: press) {
            ZStack {
                // The skin's own stick knob, so the button fits every skin.
                if let knob = ControllerAsset.image(
                    named: ControllerAsset.analogStickFileName(isLeft: true, descriptor: descriptor), descriptor: descriptor
                ) {
                    Image(uiImage: knob).resizable()
                } else {
                    Ellipse().fill(.thinMaterial)
                }
                Image(systemName: shortcut.symbol)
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
        .opacity(padOpacity * Double(position.opacity))
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(Text(settings.localized(shortcut.title)))
        .accessibilityAddTraits(.isButton)
        .accessibilityAction { run(shortcut) }
    }

    private func press(_ down: Bool) {
        pressed = down
        guard down else { return }
        if settings.controller.hapticFeedback { GameEventHaptics.shared.light.impactOccurred() }
        run(shortcut)
    }
}
