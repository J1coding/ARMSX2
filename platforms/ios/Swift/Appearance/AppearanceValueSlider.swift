// SPDX-License-Identifier: GPL-3.0+
import SwiftUI

struct AppearanceValueSlider: View {
    let title: String
    let readout: String
    @Binding var value: Double
    let range: ClosedRange<Double>
    var step: Double = 1

    var body: some View {
        VStack(alignment: .leading, spacing: 5) {
            ViewThatFits(in: .horizontal) {
                HStack {
                    Text(SettingsStore.shared.localized(title)).fixedSize()
                    Spacer()
                    readoutLabel.fixedSize()
                }
                VStack(alignment: .leading) {
                    Text(SettingsStore.shared.localized(title))
                    readoutLabel
                }
            }
            .accessibilityHidden(true)
            HStack(spacing: 6) {
                Slider(value: $value, in: range, step: step) { Text(SettingsStore.shared.localized(title)) }
                    .accessibilityValue(readout)
                    .frame(minHeight: 44)
            }
        }
        .controllerAccessibilityAdjustableTarget(
            label: SettingsStore.shared.localized(title), value: readout,
            onActivate: { adjust(by: 1) },
            onIncrement: { adjust(by: 1) },
            onDecrement: { adjust(by: -1) }
        )
    }

    private func adjust(by direction: Double) {
        let next = ((value - range.lowerBound) / step).rounded() + direction
        value = min(range.upperBound, max(range.lowerBound, range.lowerBound + next * step))
    }

    private var readoutLabel: some View {
        Text(readout).font(.subheadline.monospacedDigit()).foregroundStyle(Color.accentColor)
    }
}

