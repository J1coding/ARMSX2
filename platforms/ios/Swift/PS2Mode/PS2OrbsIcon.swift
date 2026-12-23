// PS2OrbsIcon.swift — the library's PS2 Mode button: the main menu's ring of orbs, turning
// SPDX-License-Identifier: GPL-3.0+

#if !ARMSX2_APP_STORE
import SwiftUI

/// Seven orbs on a tilted ring, each with a fading trail, the far side smaller and dimmer.
/// Drawn here, so no picture from the BIOS ships. Android's Ps2OrbsIcon turns the same way; this
/// one is far smaller, so its ring is wider and its orbs larger.
struct PS2OrbsIcon: View {
    let isPaused: Bool

    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private static let edge = Color(red: 0.62, green: 0.85, blue: 1)
    private static let glow = Color(red: 0.24, green: 0.56, blue: 0.82)
    private static let ground = LinearGradient(
        colors: [Color(red: 0.01, green: 0.02, blue: 0.05), Color(red: 0.04, green: 0.1, blue: 0.17)],
        startPoint: .top, endPoint: .bottom
    )

    var body: some View {
        PS2OrbsRing(isTurning: !isPaused && !reduceMotion)
            .clipShape(Circle())
            .background {
                Circle()
                    .fill(Self.ground)
                    .shadow(color: Self.glow.opacity(0.5), radius: 4)
            }
            .overlay { Circle().strokeBorder(Self.edge.opacity(0.55), lineWidth: 1) }
            .frame(width: PS2OrbsRing.width, height: PS2OrbsRing.width)
    }
}

/// The orbs are alike, so the picture repeats each time one reaches the next one's place. Those
/// frames are drawn once and Core Animation plays them, which costs the app nothing while it idles.
private struct PS2OrbsRing: UIViewRepresentable {
    let isTurning: Bool

    static let width = 40.0
    private static let orbs = 7
    private static let secondsPerTurn = 7.0
    private static let framesPerSecond = 30
    private static let animationKey = "turn"

    private static let edge = UIColor(red: 0.62, green: 0.85, blue: 1, alpha: 1)
    private static let glow = UIColor(red: 0.24, green: 0.56, blue: 0.82, alpha: 1)
    private static let trail = UIColor(red: 0.23, green: 0.5, blue: 0.72, alpha: 1)

    private static let frames: [CGImage] = {
        let count = Int(secondsPerTurn / Double(orbs) * Double(framesPerSecond))
        let renderer = UIGraphicsImageRenderer(size: CGSize(width: width, height: width))
        return (0..<count).compactMap { frame in
            renderer.image { draw($0.cgContext, turn: Double(frame) / Double(count * orbs)) }.cgImage
        }
    }()

    func makeUIView(context: Context) -> UIView {
        let view = UIView()
        view.isUserInteractionEnabled = false
        view.layer.contents = Self.frames.first
        return view
    }

    func updateUIView(_ view: UIView, context: Context) {
        guard isTurning != (view.layer.animation(forKey: Self.animationKey) != nil) else { return }
        guard isTurning else { return view.layer.removeAnimation(forKey: Self.animationKey) }
        let turn = CAKeyframeAnimation(keyPath: "contents")
        turn.values = Self.frames
        turn.calculationMode = .discrete
        turn.duration = Self.secondsPerTurn / Double(Self.orbs)
        turn.repeatCount = .infinity
        // Core Animation would drop it when the app goes to the background.
        turn.isRemovedOnCompletion = false
        let rate = Float(Self.framesPerSecond)
        turn.preferredFrameRateRange = CAFrameRateRange(minimum: rate / 2, maximum: rate, preferred: rate)
        view.layer.add(turn, forKey: Self.animationKey)
    }

    func sizeThatFits(_ proposal: ProposedViewSize, uiView: UIView, context: Context) -> CGSize? {
        CGSize(width: Self.width, height: Self.width)
    }

    /// Where the ring is at an angle, and how near that is: 0 at the back, 1 in front.
    private static func place(_ angle: Double) -> (point: CGPoint, near: Double) {
        let radius = width * 0.32, lean = 0.62, tilt = -0.32
        let x = cos(angle) * radius, y = -sin(angle) * radius * lean
        return (
            CGPoint(
                x: width * 0.5 + x * cos(tilt) - y * sin(tilt),
                y: width * 0.52 + x * sin(tilt) + y * cos(tilt)
            ),
            (sin(angle) + 1) / 2
        )
    }

    private static func draw(_ context: CGContext, turn: Double) {
        func fill(_ center: CGPoint, _ radius: Double, _ color: UIColor) {
            context.setFillColor(color.cgColor)
            context.fillEllipse(in: CGRect(x: center.x - radius, y: center.y - radius, width: radius * 2, height: radius * 2))
        }
        let angles = (0..<orbs).map { (turn + Double($0) / Double(orbs)) * 2 * .pi }
        for angle in angles {
            for step in 1...9 {
                let (point, near) = place(angle - Double(step) * 0.075)
                let depth = 0.55 + 0.45 * near
                let fade = 1 - Double(step) / 10
                fill(point, width * 0.045 * depth, trail.withAlphaComponent(0.6 * fade * depth))
            }
        }
        // The far orbs first, so the near ones cover them.
        for (point, near) in angles.map(place).sorted(by: { $0.near < $1.near }) {
            let depth = 0.6 + 0.4 * near
            let colors = [edge.withAlphaComponent(0.85 * depth), glow.withAlphaComponent(0.45 * depth), glow.withAlphaComponent(0)]
            if let gradient = CGGradient(colorsSpace: nil, colors: colors.map(\.cgColor) as CFArray, locations: [0, 0.35, 1]) {
                context.drawRadialGradient(gradient, startCenter: point, startRadius: 0,
                                           endCenter: point, endRadius: width * 0.19 * depth, options: [])
            }
            fill(point, width * 0.055 * depth, UIColor(white: 1, alpha: depth))
        }
    }
}
#endif
