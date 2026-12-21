// PadLayoutSnapshot.swift — pad layout value types: snapshot, portrait fit and editor geometry
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

struct PadLayoutSnapshot: Codable, Equatable {
    var portrait: [String: PadGroupPosition]
    var landscape: [String: PadGroupPosition]
    var perButtonPortrait: [String: PadGroupPosition]
    var perButtonLandscape: [String: PadGroupPosition]
    var controlVisibility: [String: Bool]
    // The Duo's open inner screen; nil plays the landscape layout there.
    var book: [String: PadGroupPosition]? = nil
    var perButtonBook: [String: PadGroupPosition]? = nil

    func inBook() -> PadLayoutSnapshot {
        var s = self
        s.landscape = book ?? landscape
        s.perButtonLandscape = perButtonBook ?? perButtonLandscape
        return s
    }

    func position(for id: String, landscape isLandscape: Bool) -> PadGroupPosition {
        let dict = isLandscape ? landscape : portrait
        let defaults = isLandscape ? PadLayoutStore.oldLandscape : PadLayoutStore.oldPortrait
        return dict[id] ?? defaults[id] ?? PadGroupPosition(x: 0.5, y: 0.5, scale: 1.0)
    }

    func perButtonPosition(for id: String, landscape isLandscape: Bool, areaW: CGFloat, areaH: CGFloat) -> PadGroupPosition {
        let dict = isLandscape ? perButtonLandscape : perButtonPortrait
        if let pos = dict[id] {
            return pos
        }

        let groupID = PadLayoutStore.groupID(for: id)
        let groupPos = position(for: groupID, landscape: isLandscape)
        let offset = VirtualPadButtonOffset.offset(for: id, isLandscape: isLandscape)
        let scaledOffsetX = offset.width * groupPos.scaleX
        let scaledOffsetY = offset.height * groupPos.scaleY
        var p = PadGroupPosition(
            x: groupPos.x + scaledOffsetX / areaW,
            y: groupPos.y + scaledOffsetY / areaH,
            scaleX: groupPos.scaleX,
            scaleY: groupPos.scaleY,
            hitScaleX: groupPos.hitScaleX,
            hitScaleY: groupPos.hitScaleY
        )
        p.opacity = groupPos.opacity
        return p
    }

    func isControlVisible(_ id: String) -> Bool {
        if let explicit = controlVisibility[id] {
            return explicit
        }
        let group = PadLayoutStore.groupID(for: id)
        return controlVisibility[group] ?? !PadLayoutStore.hiddenByDefault.contains(group)
    }

    func controlGeometries(
        size: CGSize,
        landscape isLandscape: Bool,
        analogStickScale: CGFloat,
        includeHidden: Bool = false,
        joined: Set<String> = [],
        functionIDs: [String] = []
    ) -> [PadEditorControlGeometry] {
        let shown = { (id: String) in includeHidden || isControlVisible(id) }
        func geometry(_ id: String, _ p: PadGroupPosition) -> PadEditorControlGeometry {
            let isStick = id == "lstick" || id == "rstick"
            let base = padEditorBaseSize(for: id, isLandscape: isLandscape, analogStickScale: analogStickScale)
            var g = PadEditorControlGeometry(
                id: id,
                center: CGPoint(x: p.x * size.width, y: p.y * size.height),
                baseSize: base,
                hitScaleX: isStick ? p.scaleX : p.hitScaleX,
                hitScaleY: isStick ? p.scaleY : p.hitScaleY,
                visibleScaleX: p.scaleX,
                visibleScaleY: p.scaleY
            )
            // A joined cluster takes touches over its buttons' areas: the spacing scales with the cluster, the buttons' own areas with Touch Area.
            if let first = PadLayoutStore.clusterMembers[id]?.first {
                let button = padEditorBaseSize(for: first, isLandscape: isLandscape, analogStickScale: analogStickScale)
                g.hitOverride = CGSize(
                    width: (base.width - button.width) * p.scaleX + PadLayoutMetrics.touchLength(baseLength: button.width, hitScale: p.hitScaleX),
                    height: (base.height - button.height) * p.scaleY + PadLayoutMetrics.touchLength(baseLength: button.height, hitScale: p.hitScaleY)
                )
            }
            return g
        }
        let buttons = PadLayoutStore.perButtonIDs.filter { shown($0) && !joined.contains(PadLayoutStore.groupID(for: $0)) }.map {
            geometry($0, perButtonPosition(for: $0, landscape: isLandscape, areaW: size.width, areaH: size.height))
        }
        let groups = (PadLayoutStore.groupIDs + functionIDs).filter { (PadLayoutStore.clusterMembers[$0] == nil || joined.contains($0)) && shown($0) }.map {
            geometry($0, position(for: $0, landscape: isLandscape))
        }
        return buttons + groups
    }

    /// Pack only missing controls. The editor freezes these positions on the first edit,
    /// so moving one button never reflows the rest under the player's finger.
    @MainActor func placingFunctionButtons(size: CGSize, landscape isLandscape: Bool,
                                           macroIDs: [String]? = nil,
                                           obstacles: () -> [CGRect]) -> Self {
        guard size.width >= 44, size.height >= 44 else { return self }
        let controller = SettingsStore.shared.controller
        let ids = PadFunction.selected(controller.functionButtonMask).map(\.layoutID)
            + (macroIDs ?? PadMacroLibrary.shared.enabledButtons.map(\.layoutID))
        var positions = isLandscape ? landscape : portrait
        let missing = ids.filter { positions[$0] == nil }
        guard !missing.isEmpty else { return self }

        var occupied = obstacles()
        for id in ids {
            guard let p = positions[id] else { continue }
            let w = PadLayoutMetrics.touchLength(baseLength: 39, hitScale: p.hitScaleX)
            let h = PadLayoutMetrics.touchLength(baseLength: 39, hitScale: p.hitScaleY)
            occupied.append(CGRect(x: p.x * size.width - w / 2, y: p.y * size.height - h / 2, width: w, height: h))
        }
        let pitch: CGFloat = 46
        let columns = max(1, min(9, Int((size.width - (isLandscape ? 124 : 8)) / pitch)))
        let rows = max(1, Int((size.height - 32) / pitch))
        var slots: [CGPoint] = []
        var fallback: [(CGPoint, CGFloat)] = []
        for row in 0..<rows {
            let start = controller.functionButtonsBelow ? size.height - 48 : 28
            let y = min(size.height - 22, max(22, start + CGFloat(row) * pitch * (controller.functionButtonsBelow ? -1 : 1)))
            var free: [CGPoint] = []
            for col in 0..<columns {
                let x = size.width / 2 + (CGFloat(col) - CGFloat(columns - 1) / 2) * pitch
                let center = CGPoint(x: x, y: y)
                let target = CGRect(x: x - 22, y: y - 22, width: 44, height: 44)
                let overlap = occupied.reduce(CGFloat.zero) { sum, rect in
                    let intersection = rect.intersection(target)
                    return sum + intersection.width * intersection.height
                }
                if overlap == 0 { free.append(center) } else { fallback.append((center, overlap)) }
            }
            let take = min(free.count, missing.count - slots.count)
            slots += free.dropFirst((free.count - take) / 2).prefix(take)
            if slots.count == missing.count { break }
        }
        // Keep every shortcut editable even on dense skins.
        slots += fallback.sorted { $0.1 < $1.1 }.map(\.0)
        for (id, point) in zip(missing, slots) {
            positions[id] = PadGroupPosition(x: point.x / size.width, y: point.y / size.height,
                                             scale: 1, hitScale: 44 / PadLayoutMetrics.minimumTouchLength)
        }
        var result = self
        if isLandscape { result.landscape = positions } else { result.portrait = positions }
        return result
    }

    /// True while no other control's own touch area reaches R1's. The face buttons' combo surface still can.
    func r1StandsClear(size: CGSize, analogStickScale: CGFloat) -> Bool {
        let pieces = controlGeometries(size: size, landscape: false, analogStickScale: analogStickScale)
        guard let r1 = pieces.first(where: { $0.id == "r1" })?.hitFrame.insetBy(dx: 1, dy: 1) else { return false }
        return !pieces.contains { $0.id != "r1" && $0.hitFrame.intersects(r1) }
    }


    func portraitEnvelope(analogStickScale: CGFloat) -> (top: CGFloat, height: CGFloat) {
        let reference = CGSize(width: PadPortraitFit.referenceDeckWidth, height: PadPortraitFit.referenceDeckHeight)
        let geometries = controlGeometries(size: reference, landscape: false, analogStickScale: analogStickScale)
        // Touch areas count only up to the deck edges, where the fitted layout clips them.
        guard let top = geometries.map({ max($0.hitFrame.minY, 0) }).min() else { return (0, 0) }
        // StickView draws its 18 pt badge right under the stick.
        let bottom = geometries.map {
            min($0.hitFrame.maxY, PadPortraitFit.referenceDeckHeight) + ($0.id.hasSuffix("stick") ? 18 : 0)
        }.max() ?? top
        return (top, bottom - top)
    }

    func fittedToPortraitDeck(_ fit: PadPortraitFit, size: CGSize, analogStickScale: CGFloat) -> PadLayoutSnapshot {
        var fitted = self
        fitted.portrait = Dictionary(uniqueKeysWithValues: PadLayoutStore.groupIDs.map { ($0, fit.fitted(position(for: $0, landscape: false), of: $0)) })
        // Extra buttons live in normalized deck coordinates, not in the reference skin.
        for (id, position) in portrait where isExtraPadButton(id) {
            fitted.portrait[id] = position
        }
        fitted.perButtonPortrait = Dictionary(uniqueKeysWithValues: perButtonPortrait.map { ($0.key, fit.fitted($0.value, of: $0.key)) })

        for g in fitted.controlGeometries(size: size, landscape: false, analogStickScale: analogStickScale) where !g.id.hasSuffix("stick") {
            let frame = g.hitFrame
            guard frame.minX < 0 || frame.minY < 0 || frame.maxX > size.width || frame.maxY > size.height else { continue }
            let isPerButton = PadLayoutStore.perButtonIDs.contains(g.id)
            var p = isPerButton
                ? fitted.perButtonPosition(for: g.id, landscape: false, areaW: size.width, areaH: size.height)
                : fitted.position(for: g.id, landscape: false)
            let roomX = max(0, min(g.center.x, size.width - g.center.x)) * 2
            let roomY = max(0, min(g.center.y, size.height - g.center.y)) * 2
            p.hitScaleX = min(p.hitScaleX, roomX / max(g.baseSize.width, PadLayoutMetrics.minimumTouchLength))
            p.hitScaleY = min(p.hitScaleY, roomY / max(g.baseSize.height, PadLayoutMetrics.minimumTouchLength))
            if isPerButton {
                fitted.perButtonPortrait[g.id] = p
            } else {
                fitted.portrait[g.id] = p
            }
        }
        return fitted
    }
}

extension PadLayoutSnapshot {
    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        portrait = try c.decode([String: PadGroupPosition].self, forKey: .portrait)
        landscape = try c.decode([String: PadGroupPosition].self, forKey: .landscape)
        perButtonPortrait = try c.decode([String: PadGroupPosition].self, forKey: .perButtonPortrait)
        perButtonLandscape = try c.decode([String: PadGroupPosition].self, forKey: .perButtonLandscape)
        controlVisibility = try c.decode([String: Bool].self, forKey: .controlVisibility)
        book = try? c.decodeIfPresent([String: PadGroupPosition].self, forKey: .book)
        perButtonBook = try? c.decodeIfPresent([String: PadGroupPosition].self, forKey: .perButtonBook)
        self = upgraded()
    }
}

/// The device a preset keeps its own layout copy for.
enum PadDeviceClass: String, Codable, CaseIterable {
    case phone, duo, tablet

    @MainActor static var current: PadDeviceClass {
#if targetEnvironment(macCatalyst)
        return .tablet
#else
        if AppState.shared.hingePresent { return .duo }
        return UIDevice.current.userInterfaceIdiom == .pad ? .tablet : .phone
#endif
    }
}

/// Places the reference portrait deck's layout in a shorter deck: x stays, sizes and rows scale by `scale`.
struct PadPortraitFit: Equatable {
    // The iPhone 18 Pro portrait deck the built-in layout was drawn on.
    static let referenceDeckWidth: CGFloat = 402
    static let referenceDeckHeight: CGFloat = 510.5
    // The smallest pad scale before the game gives up height on a short deck.
    static let outerMinimumScale: CGFloat = 0.70
    static let topGap: CGFloat = 4
    static let minimumHitScale: CGFloat = 44 / PadLayoutMetrics.minimumTouchLength

    let scale: CGFloat
    let envelopeTop: CGFloat
    let deckHeight: CGFloat

    init?(envelope: (top: CGFloat, height: CGFloat), deck: CGSize, barBase: CGFloat) {
        guard envelope.height > 0, deck.width > 0, deck.height > 0 else { return nil }
        scale = max(min(1, (deck.height - Self.topGap - barBase) / envelope.height), PadLayoutMetrics.minControlScale)
        envelopeTop = envelope.top
        deckHeight = deck.height
    }

    func fitted(_ p: PadGroupPosition, of id: String) -> PadGroupPosition {
        // Opposite D-pad arrows sit closer than about 44 pt, so their touch areas shrink with the pad.
        let minimumHit = PadLayoutStore.groupID(for: id) == "dpad" ? 0 : Self.minimumHitScale
        var q = p
        q.y = (Self.topGap + (p.y * Self.referenceDeckHeight - envelopeTop) * scale) / deckHeight
        q.scaleX = p.scaleX * scale
        q.scaleY = p.scaleY * scale
        q.hitScaleX = max(p.hitScaleX * scale, min(p.hitScaleX, minimumHit))
        q.hitScaleY = max(p.hitScaleY * scale, min(p.hitScaleY, minimumHit))
        return q
    }
}

extension PadPortraitFit {
    /// The deck a per-button position is derived in, so a stored edit fits back to its drop point.
    func referenceArea(deckWidth: CGFloat) -> CGSize {
        CGSize(width: deckWidth / scale, height: Self.referenceDeckHeight)
    }

    /// The stored y of a control dropped at `y` in the fitted deck.
    func storedY(_ y: CGFloat) -> CGFloat {
        min(max(((y * deckHeight - Self.topGap) / scale + envelopeTop) / Self.referenceDeckHeight, 0), 1)
    }
}

struct PadEditorControlGeometry {
    let id: String
    let center: CGPoint
    let baseSize: CGSize
    let hitScaleX: CGFloat
    let hitScaleY: CGFloat
    let visibleScaleX: CGFloat
    let visibleScaleY: CGFloat
    /// Set for a joined cluster, whose touch area is its buttons' areas together.
    var hitOverride: CGSize?

    /// What the eye sees, which snapping lines up; touches use `hitFrame`.
    var visibleFrame: CGRect {
        let w = baseSize.width * visibleScaleX, h = baseSize.height * visibleScaleY
        return CGRect(x: center.x - w / 2, y: center.y - h / 2, width: w, height: h)
    }

    var hitSize: CGSize {
        if let hitOverride { return hitOverride }
        if isStick(id) {
            return CGSize(
                width: PadLayoutMetrics.visibleLength(baseLength: baseSize.width, visibleScale: hitScaleX),
                height: PadLayoutMetrics.visibleLength(baseLength: baseSize.height, visibleScale: hitScaleY)
            )
        }
        return CGSize(
            width: PadLayoutMetrics.touchLength(baseLength: baseSize.width, hitScale: hitScaleX),
            height: PadLayoutMetrics.touchLength(baseLength: baseSize.height, hitScale: hitScaleY)
        )
    }

    var hitFrame: CGRect {
        CGRect(x: center.x - hitSize.width / 2, y: center.y - hitSize.height / 2, width: hitSize.width, height: hitSize.height)
    }
}

func isStick(_ id: String) -> Bool {
    id == "lstick" || id == "rstick"
}

func isExtraPadButton(_ id: String) -> Bool {
    PadFunction.forLayout(id) != nil || PadMacroButton.isLayoutID(id)
}

func padEditorBaseSize(for id: String, isLandscape: Bool, analogStickScale: CGFloat) -> CGSize {
    if isExtraPadButton(id) { return CGSize(width: 39, height: 39) }
    switch id {
    case "dpad", "action":
        let members = PadLayoutStore.clusterMembers[id] ?? []
        let button = padEditorBaseSize(for: members.first ?? id, isLandscape: isLandscape, analogStickScale: analogStickScale)
        let reach = members.map { VirtualPadButtonOffset.offset(for: $0, isLandscape: isLandscape) }
        return CGSize(
            width: button.width + 2 * (reach.map { abs($0.width) }.max() ?? 0),
            height: button.height + 2 * (reach.map { abs($0.height) }.max() ?? 0)
        )
    case "up", "down", "left", "right":
        let width = VirtualPadButtonOffset.dpadButtonWidth(isLandscape: isLandscape)
        return CGSize(width: width, height: width)
    case "triangle", "circle", "square", "cross":
        let size = VirtualPadButtonOffset.actionButtonSize
        return CGSize(width: size, height: size)
    case "l1", "r1":
        return isLandscape ? CGSize(width: 120, height: 32) : CGSize(width: 100, height: 30)
    case "l2", "r2":
        return isLandscape ? CGSize(width: 130, height: 44) : CGSize(width: 110, height: 40)
    case "lstick", "rstick":
        let size = 68 * min(max(analogStickScale, 0.8), 1.6)
        return CGSize(width: size, height: size)
    case "select":
        return CGSize(width: isLandscape ? 40 : 42, height: 22)
    case "start":
        return CGSize(width: 48, height: 22)
    case "l3", "r3", "pressure":
        return CGSize(width: 36, height: 36)
    default:
        return CGSize(width: 60, height: 40)
    }
}
