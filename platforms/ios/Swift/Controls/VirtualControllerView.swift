// VirtualControllerView.swift — PS2 DualShock2 virtual controller
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

private struct MacroPlaybackArtworkKey: EnvironmentKey {
    static let defaultValue: GameplayShortcutCoordinator? = nil
}

extension EnvironmentValues {
    var macroPlaybackArtwork: GameplayShortcutCoordinator? {
        get { self[MacroPlaybackArtworkKey.self] }
        set { self[MacroPlaybackArtworkKey.self] = newValue }
    }
}
import UIKit

// Posted when a dynamic input zone classifies a touch as a tap, so the game
// screen can reveal a hidden menu button the zones would otherwise swallow.
let gameplaySurfaceTapNotification = Notification.Name("ARMSX2iOSGameplaySurfaceTap")

extension EnvironmentValues {
    @Entry var padBridge: EmulatorBridge? = nil
}

struct VirtualControllerView: View {
    @Environment(\.padBridge) private var padBridge
    private var bridge: EmulatorBridge { padBridge ?? .shared }
    @State private var settings = SettingsStore.shared
    @State private var dynamicSettings = SettingsStore.shared.dynamicThumbsticks
    @State private var skinLibrary = VPadSkinLibraryStore.shared
    @State private var swipeInput = SwipeCameraInputDriver()
    @State private var gyroscopeInput = VirtualPadGyroscopeController()
    @State private var ownedTouchActionSession = VirtualPadTouchActionSession()
    @State private var inputSessionGeneration = 0
    var isLandscape: Bool = false
    let layoutSnapshot: PadLayoutSnapshot
    var skinDescriptor: VPadSkinDescriptor? = nil
    var touchActionSession: VirtualPadTouchActionSession? = nil
    var largeLayout = false
    /// The scale of a layout sized for its area, which keeps skins and touch areas inside a portrait deck.
    /// Sticks get it through their layout scale, the L3/R3 badge from here.
    var fitScale: CGFloat? = nil
    var onFunction: ((PadFunction) -> Void)? = nil
    var onMacro: ((PadMacroButton, PadMacroButtonEdge) -> Void)? = nil
    var testMacroButton: PadMacroButton? = nil
    @State private var functionKnob: UIImage?

    private var useFixed: Bool { dynamicSettings.legacyThumbsticks }
    private var useFloating: Bool { dynamicSettings.dynamicThumbsticks }
    private var useSwipe: Bool { dynamicSettings.swipeCamera }
    private var useGyro: Bool { dynamicSettings.gyroscopeCamera }

    @State private var v2Layout: SkinManifestRuntimeLayout? = nil

    private var activeTouchActionSession: VirtualPadTouchActionSession {
        touchActionSession ?? ownedTouchActionSession
    }

    private var analogStickScale: CGFloat {
        CGFloat(SettingsStore.clampedAnalogStickScale(settings.controller.analogStickScale))
    }

    private var effectiveSkinDescriptor: VPadSkinDescriptor {
        skinDescriptor ?? skinLibrary.selectedDescriptor
    }

    // MARK: - Manifest v2 runtime rendering

    private var v2AssetsDirectory: URL? {
        let descriptor = effectiveSkinDescriptor
        guard descriptor.source == .imported, descriptor.manifestVersion == 2 else { return nil }
        return skinLibrary.importedAssetsDirectory(for: descriptor)
    }

    private var v2CacheKey: String {
        "\(effectiveSkinDescriptor.id)|\(isLandscape ? "l" : "p")|\(largeLayout ? "L" : "c")"
    }

    private func v2ControllerOverlay(layout: SkinManifestRuntimeLayout, assetsDirectory: URL, descriptor: VPadSkinDescriptor, w: CGFloat, h: CGFloat) -> some View {
        SkinManifestControllerOverlay(
            layout: layout,
            assetsDirectory: assetsDirectory,
            descriptor: descriptor,
            w: w,
            h: h,
            fitScale: fitScale,
            isLandscape: isLandscape,
            legacyThumbsticks: useFixed,
            swipeCamera: useSwipe,
            inputSessionGeneration: inputSessionGeneration,
            inputZones: dynamicInputZones(w: w, h: h, usesLayoutZones: false)
        )
    }

    private func functionObstacles(_ size: CGSize) -> [CGRect] {
        guard let layout = v2Layout else {
            return layoutSnapshot.controlGeometries(size: size, landscape: isLandscape,
                                                    analogStickScale: analogStickScale).map(\.hitFrame)
        }
        let sx = size.width / layout.mappingWidth
        let sy = size.height / layout.mappingHeight
        let scale = fitScale != nil && !isLandscape ? min(sx, sy) : max(sx, sy)
        let w = layout.mappingWidth * scale, h = layout.mappingHeight * scale
        return layout.controls.compactMap { control in
            if case .inert = control.placement { return nil }
            let frame = control.visualFrame
            let edge = control.hitInsets
            return CGRect(x: (size.width - w) / 2 + (frame.x - edge.left) * w,
                          y: (size.height - h) / 2 + (frame.y - edge.top) * h,
                          width: (frame.width + edge.left + edge.right) * w,
                          height: (frame.height + edge.top + edge.bottom) * h)
        }
    }

    var body: some View {
        GeometryReader { geo in
            let descriptor = effectiveSkinDescriptor
            let skin = descriptor.virtualPadSkin
            let usesFullSkin = ControllerAsset.gameplayFullSkinImage(descriptor: descriptor, isLandscape: isLandscape) != nil
            let v2Assets = v2AssetsDirectory

            ZStack {
                if isLandscape {
                    Group {
                        if let v2 = v2Layout, let assets = v2Assets {
                            v2ControllerOverlay(layout: v2, assetsDirectory: assets, descriptor: descriptor, w: geo.size.width, h: geo.size.height)
                        } else {
                            landscapeLayout(w: geo.size.width, h: geo.size.height)
                        }
                    }
                    .environment(\.padOpacity, Double(settings.controller.padOpacity))
                    .environment(\.padSkin, skin)
                    .environment(\.padSkinDescriptor, descriptor)
                    .environment(\.padUsesFullSkin, usesFullSkin)
                } else {
                    Group {
                        if let v2 = v2Layout, let assets = v2Assets {
                            v2ControllerOverlay(layout: v2, assetsDirectory: assets, descriptor: descriptor, w: geo.size.width, h: geo.size.height)
                        } else {
                            portraitLayout(w: geo.size.width, h: geo.size.height)
                        }
                    }
                    .environment(\.padOpacity, Double(settings.controller.padOpacity))
                    .environment(\.padSkin, skin)
                    .environment(\.padSkinDescriptor, descriptor)
                    .environment(\.padUsesFullSkin, usesFullSkin)
                }
                if let onFunction {
                    let saved = PadMacroLibrary.shared.enabledButtons
                    let buttons = testMacroButton.map { test in
                        saved.contains(where: { $0.id == test.id })
                            ? saved.map { $0.id == test.id ? test : $0 }
                            : saved + [test]
                    } ?? saved
                    if settings.controller.functionButtonMask != 0 || !buttons.isEmpty {
                        PadFunctionStrip(controller: settings.controller, size: geo.size,
                                         landscape: isLandscape,
                                         layout: layoutSnapshot.placingFunctionButtons(size: geo.size, landscape: isLandscape,
                                                                                       macroIDs: buttons.map(\.layoutID)) {
                                             functionObstacles(geo.size)
                                         },
                                         descriptor: descriptor, knob: functionKnob, perform: onFunction, macroEdge: onMacro,
                                         macroButtons: buttons, testButtonID: testMacroButton?.id)
                            .zIndex(2)
                    }
                }
                MacroFloatingStickPlaybackArtwork(
                    size: geo.size,
                    left: (useFloating || stickFloats(true, landscape: isLandscape)) && isVisible("lstick")
                        ? pos("lstick", landscape: isLandscape) : nil,
                    right: (useSwipe || useFloating || stickFloats(false, landscape: isLandscape)) && isVisible("rstick")
                        ? pos("rstick", landscape: isLandscape) : nil
                )
                .allowsHitTesting(false)
                .accessibilityHidden(true)
            }
        }
        // A DualShock does not mirror in Arabic or Kurdish, and layouts and touch areas are in left-to-right points.
        .environment(\.layoutDirection, .leftToRight)
        // Prepare mask images before gameplay input so the first press cannot decode/scan on the hot path.
        .onAppear {
            ARMSX2VirtualPadMaskImageCache.prewarm(descriptor: effectiveSkinDescriptor)
            activeTouchActionSession.refreshHardcoreAutomaticFireRestriction()
            configureAuxiliaryInputs()
        }
        .onChange(of: skinLibrary.selectedSkinID) { _, _ in
            ARMSX2VirtualPadMaskImageCache.prewarm(descriptor: effectiveSkinDescriptor)
        }
        .onChange(of: skinDescriptor) { _, _ in
            ARMSX2VirtualPadMaskImageCache.prewarm(descriptor: effectiveSkinDescriptor)
        }
        .onChange(of: useSwipe) { _, _ in
            resetDynamicInputs()
            configureAuxiliaryInputs()
        }
        .onChange(of: useGyro) { _, _ in
            configureAuxiliaryInputs()
        }
        .onChange(of: useFixed) { _, _ in
            resetDynamicInputs()
        }
        .onChange(of: useFloating) { _, _ in
            resetDynamicInputs()
        }
        .onChange(of: dynamicSettings.convertSwipeToDynamicJoystick) { _, _ in
            resetDynamicInputs()
        }
        .onChange(of: dynamicSettings.leftThumbstickActionsEnabled) { _, _ in
            resetDynamicInputs()
        }
        .onChange(of: dynamicSettings.rightThumbstickActionsEnabled) { _, _ in
            resetDynamicInputs()
        }
        .onReceive(NotificationCenter.default.publisher(for: UIApplication.willResignActiveNotification)) { _ in
            cancelActiveInputSession()
        }
        .onReceive(NotificationCenter.default.publisher(for: UIApplication.didBecomeActiveNotification)) { _ in
            activeTouchActionSession.refreshHardcoreAutomaticFireRestriction()
            configureAuxiliaryInputs()
        }
        .onReceive(
            NotificationCenter.default.publisher(
                for: .ARMSX2RetroAchievementsStateChanged
            )
        ) { _ in
            activeTouchActionSession.refreshHardcoreAutomaticFireRestriction()
        }
        .onDisappear {
            stopAuxiliaryInputs()
        }
        .task(id: v2CacheKey) {
            v2Layout = SkinManifestRuntimeLayout.make(
                for: effectiveSkinDescriptor,
                isLandscape: isLandscape,
                device: largeLayout ? .ipad : .iphone,
                screenClass: SkinManifestRuntimeLayout.currentScreenClass()
            )
            functionKnob = nil
            if onFunction != nil, let directory = v2AssetsDirectory,
               let stick = v2Layout?.controls.first(where: {
                   if case .thumbstick(.left, _) = $0.placement { return true }
                   return false
               }) {
                functionKnob = SkinManifestRuntimeLayout.image(
                    forRelativePath: stick.knobAssetPath ?? stick.normalAssetPath, in: directory)
            }
        }
        // A fold moves the pad to the other screen and its touches never end.
        .onChange(of: largeLayout) { resetDynamicInputs() }

    }

    private func pos(_ id: String, landscape: Bool) -> PadGroupPosition {
        layoutSnapshot.position(for: id, landscape: landscape)
    }

    private func perButtonPos(_ id: String, landscape: Bool, w: CGFloat, h: CGFloat) -> PadGroupPosition {
        layoutSnapshot.perButtonPosition(for: id, landscape: landscape, areaW: w, areaH: h)
    }

    private func isVisible(_ id: String) -> Bool {
        layoutSnapshot.isControlVisible(id)
    }

    /// The widest circle around `center` that stays below a fitted portrait deck's top edge, which borders the game.
    private func deckCaptureLimit(_ center: CGPoint, landscape: Bool) -> CGFloat? {
        guard fitScale != nil && !landscape else { return nil }
        return 2 * max(0, center.y)
    }

    @ViewBuilder
    private func placedPadButton(
        id: String,
        label: String,
        w: CGFloat,
        h: CGFloat,
        btn: ARMSX2PadButton,
        landscape: Bool,
        areaW: CGFloat,
        areaH: CGFloat,
        perButton: Bool = false
    ) -> some View {
        let p = perButton ? perButtonPos(id, landscape: landscape, w: areaW, h: areaH) : pos(id, landscape: landscape)
        PadBtn(label: label, w: w, h: h, btn: btn, visibleScaleX: p.scaleX, visibleScaleY: p.scaleY, hitScaleX: p.hitScaleX, hitScaleY: p.hitScaleY)
            .position(x: p.x * areaW, y: p.y * areaH)
            .opacity(p.opacity)
    }

    /// Each arrow shows on its own key, else the old editor's "dpad" group key. The 8-way surface needs
    /// all four, as the face buttons' combo surface does; otherwise each shown arrow stands alone.
    @ViewBuilder
    private func placedDPad(landscape: Bool, areaW: CGFloat, areaH: CGFloat) -> some View {
        let dpadW = VirtualPadButtonOffset.dpadButtonWidth(isLandscape: landscape)
        if settings.controller.dpadDiagonalsEnabled && isVisible("up") && isVisible("down") && isVisible("left") && isVisible("right") {
            placedCompositeDPad(landscape: landscape, areaW: areaW, areaH: areaH)
        } else {
            if isVisible("up") {
                placedPadButton(id: "up", label: "▲", w: dpadW, h: dpadW, btn: .up, landscape: landscape, areaW: areaW, areaH: areaH, perButton: true)
            }
            if isVisible("down") {
                placedPadButton(id: "down", label: "▼", w: dpadW, h: dpadW, btn: .down, landscape: landscape, areaW: areaW, areaH: areaH, perButton: true)
            }
            if isVisible("left") {
                placedPadButton(id: "left", label: "◀", w: dpadW, h: dpadW, btn: .left, landscape: landscape, areaW: areaW, areaH: areaH, perButton: true)
            }
            if isVisible("right") {
                placedPadButton(id: "right", label: "▶", w: dpadW, h: dpadW, btn: .right, landscape: landscape, areaW: areaW, areaH: areaH, perButton: true)
            }
        }
    }

    // 8-way D-pad for diagonals. Its capture circle and deadzone come from the four
    // cardinal buttons, so it follows custom layouts, per-orientation sizing and hit scaling.
    private func placedCompositeDPad(landscape: Bool, areaW: CGFloat, areaH: CGFloat) -> some View {
        let entries: [(id: String, button: ARMSX2PadButton, label: String)] = [
            ("up", .up, "▲"), ("down", .down, "▼"), ("left", .left, "◀"), ("right", .right, "▶")
        ]
        let dpadW = VirtualPadButtonOffset.dpadButtonWidth(isLandscape: landscape)

        var faces: [CompositeDPadFaceInfo] = []
        var centers: [CGPoint] = []
        for entry in entries {
            let p = perButtonPos(entry.id, landscape: landscape, w: areaW, h: areaH)
            let center = CGPoint(x: p.x * areaW, y: p.y * areaH)
            centers.append(center)
            faces.append(CompositeDPadFaceInfo(
                button: entry.button,
                label: entry.label,
                center: center,
                baseSize: dpadW,
                visibleScaleX: p.scaleX,
                visibleScaleY: p.scaleY,
                hitScaleX: p.hitScaleX,
                hitScaleY: p.hitScaleY,
                opacity: p.opacity
            ))
        }

        let centroid = CGPoint(
            x: centers.reduce(0, { $0 + $1.x }) / CGFloat(centers.count),
            y: centers.reduce(0, { $0 + $1.y }) / CGFloat(centers.count)
        )
        let distances = centers.map { hypot($0.x - centroid.x, $0.y - centroid.y) }
        let maxTouchHalf = faces.map { PadLayoutMetrics.touchLength(baseLength: dpadW, hitScale: $0.hitScaleX) / 2 }.max() ?? 0
        let captureRadius = (distances.max() ?? 0) + maxTouchHalf
        let nearestDistance = distances.min() ?? captureRadius
        let deadzone = nearestDistance * 0.20

        return CompositeDPadView(
            faces: faces,
            centroid: centroid,
            captureDiameter: min(captureRadius * 2, deckCaptureLimit(centroid, landscape: landscape) ?? .infinity),
            deadzone: deadzone
        )
    }

    // Composite face-button cluster used when face-button combo zones are enabled.
    // Derives its centroid and capture circle from the four action-button positions.
    private func placedCompositeFaceButtons(landscape: Bool, areaW: CGFloat, areaH: CGFloat) -> some View {
        let entries: [(id: String, button: ARMSX2PadButton, sym: String, clr: Color)] = [
            ("triangle", .triangle, "△", .green),
            ("cross", .cross, "✕", .blue),
            ("square", .square, "□", .pink),
            ("circle", .circle, "○", .red)
        ]
        let actionSz = VirtualPadButtonOffset.actionButtonSize

        var faces: [CompositeFaceButtonInfo] = []
        var centers: [CGPoint] = []
        for entry in entries {
            let p = perButtonPos(entry.id, landscape: landscape, w: areaW, h: areaH)
            let center = CGPoint(x: p.x * areaW, y: p.y * areaH)
            centers.append(center)
            faces.append(CompositeFaceButtonInfo(
                button: entry.button,
                symbol: entry.sym,
                color: entry.clr,
                center: center,
                baseSize: actionSz,
                visibleScaleX: p.scaleX,
                visibleScaleY: p.scaleY,
                hitScaleX: p.hitScaleX,
                hitScaleY: p.hitScaleY,
                opacity: p.opacity
            ))
        }

        let centroid = CGPoint(
            x: centers.reduce(0, { $0 + $1.x }) / CGFloat(centers.count),
            y: centers.reduce(0, { $0 + $1.y }) / CGFloat(centers.count)
        )
        let captureRadius = faces.map { face in
            let centerDistance = hypot(face.center.x - centroid.x, face.center.y - centroid.y)
            let halfW = PadLayoutMetrics.touchLength(baseLength: face.baseSize, hitScale: face.hitScaleX) / 2
            let halfH = PadLayoutMetrics.touchLength(baseLength: face.baseSize, hitScale: face.hitScaleY) / 2
            return centerDistance + hypot(halfW, halfH)
        }.max() ?? 0

        return CompositeFaceView(
            faces: faces,
            centroid: centroid,
            captureDiameter: min(captureRadius * 2, deckCaptureLimit(centroid, landscape: landscape) ?? .infinity)
        )
    }

    @ViewBuilder
    private func placedPSButton(
        id: String,
        sym: String,
        clr: Color,
        sz: CGFloat,
        btn: ARMSX2PadButton,
        landscape: Bool,
        areaW: CGFloat,
        areaH: CGFloat
    ) -> some View {
        let p = perButtonPos(id, landscape: landscape, w: areaW, h: areaH)
        PSBtn(sym: sym, clr: clr, sz: sz, btn: btn, visibleScaleX: p.scaleX, visibleScaleY: p.scaleY, hitScaleX: p.hitScaleX, hitScaleY: p.hitScaleY)
            .position(x: p.x * areaW, y: p.y * areaH)
            .opacity(p.opacity)
    }

    @ViewBuilder
    private func placedStick(
        id: String,
        isLeft: Bool,
        landscape: Bool,
        areaW: CGFloat,
        areaH: CGFloat
    ) -> some View {
        let p = pos(id, landscape: landscape)
        if ((p.floating.map { !$0 } ?? useFixed)) && !(!isLeft && useSwipe) {
            let center = CGPoint(x: p.x * areaW, y: p.y * areaH)
            StickView(
                isLeft: isLeft,
                sizeScale: analogStickScale,
                layoutScale: p.scale,
                captureLimit: deckCaptureLimit(center, landscape: landscape),
                badgeScale: fitScale ?? 1
            )
            .position(center)
            .opacity(p.opacity)
            .id(inputSessionGeneration)
        }
    }

    /// A stick's stored mode wins; an unset stick follows the global Dynamic Thumbsticks setting.
    private func stickFloats(_ isLeft: Bool, landscape: Bool) -> Bool {
        pos(isLeft ? "lstick" : "rstick", landscape: landscape).floating ?? useFloating
    }

    private func floatingZone(_ isLeft: Bool, landscape: Bool, w: CGFloat, h: CGFloat) -> CGRect {
        let share = pos(isLeft ? "lstick" : "rstick", landscape: landscape).zone ?? PadLayoutMetrics.defaultZone(isLeft: isLeft)
        return CGRect(x: share.minX * w, y: share.minY * h, width: share.width * w, height: share.height * h)
    }

    // V2 skins keep the global flags and the halves.
    @ViewBuilder
    private func dynamicInputZones(w: CGFloat, h: CGFloat, usesLayoutZones: Bool) -> some View {
        let conversionSettings = dynamicSettings.effectiveSwipeConversionSettings
        let visualRadius = CGFloat(dynamicSettings.thumbstickRadius)
        let rightAreaScale = CGFloat(
            min(max(dynamicSettings.rightThumbstickAreaScale, 1), 5)
        )
        let floats = { (isLeft: Bool) in
            usesLayoutZones ? stickFloats(isLeft, landscape: isLandscape) : useFloating
        }
        let zone = { (isLeft: Bool) in
            usesLayoutZones
                ? floatingZone(isLeft, landscape: isLandscape, w: w, h: h)
                : CGRect(x: isLeft ? 0 : w / 2, y: 0, width: w / 2, height: h)
        }
        let leftZone = zone(true), rightZone = zone(false)
        Group {
            if floats(true) && isVisible("lstick") {
                floatingStick(isLeft: true, zone: leftZone, w: w, h: h, usesLayout: usesLayoutZones)
            }

            if useSwipe && isVisible("rstick") {
                VirtualPadCameraSwipeView(
                    maximumTapDuration: dynamicSettings.tapMaximumDuration,
                    tapTravelTolerance: CGFloat(dynamicSettings.tapTravelTolerance),
                    convertsToDynamicJoystick: dynamicSettings.convertSwipeToDynamicJoystick,
                    thumbstickRadius: visualRadius,
                    maximumThumbstickRadius: visualRadius * rightAreaScale,
                    thumbstickDeadZone: CGFloat(dynamicSettings.deadZone),
                    convertIntoDynamicThumbstickThreshold: CGFloat(
                        conversionSettings.dynamicThumbstick
                    ),
                    pullingBackDistance: CGFloat(conversionSettings.pullingBack),
                    thumbstickOpacity: dynamicSettings.thumbstickOpacity,
                    baseOpacity: dynamicSettings.baseOpacity,
                    trailOpacity: dynamicSettings.trailOpacity,
                    hapticsEnabled: dynamicSettings.activationHaptics,
                    onDelta: {
                        swipeInput.add(delta: $0, isAiming: activeTouchActionSession.right.isAiming)
                    },
                    onDynamicJoystick: {
                        swipeInput.setDynamicJoystick($0)
                    },
                    onBegan: {
                        if dynamicSettings.dynamicCrosshairEnabled &&
                            dynamicSettings.showCrosshairWhileHoldingSwipe {
                            activeTouchActionSession.right.crosshairState
                                .swipeInteractionBegan()
                        }
                        if dynamicSettings.rightThumbstickActionsEnabled {
                            activeTouchActionSession.right.interactionBegan()
                        }
                    },
                    onActivity: {
                        if dynamicSettings.rightThumbstickActionsEnabled {
                            activeTouchActionSession.right.interactionActivity()
                        }
                    },
                    onTap: {
                        NotificationCenter.default.post(name: gameplaySurfaceTapNotification, object: nil)
                        if dynamicSettings.rightThumbstickActionsEnabled {
                            activeTouchActionSession.right.interactionTapped()
                        }
                    },
                    onReleased: {
                        if let button = dynamicSettings.swipeReleaseActionButton {
                            activeTouchActionSession.pulse(
                                button,
                                source: "cameraSwipe.release"
                            )
                        }
                    },
                    onEnded: {
                        activeTouchActionSession.right.crosshairState
                            .swipeInteractionEnded(
                                hideDelay: dynamicSettings.swipeCrosshairHideDelay
                            )
                        if dynamicSettings.rightThumbstickActionsEnabled {
                            activeTouchActionSession.right.interactionEnded()
                        }
                    }
                )
                .frame(width: rightZone.width, height: rightZone.height)
                .position(x: rightZone.midX, y: rightZone.midY)
                .opacity(usesLayoutZones ? pos("rstick", landscape: isLandscape).opacity : 1)
            } else if floats(false) && isVisible("rstick") {
                floatingStick(isLeft: false, zone: rightZone, w: w, h: h, usesLayout: usesLayoutZones)
            }
        }
        .id(inputSessionGeneration)
    }

    private func floatingStick(isLeft: Bool, zone: CGRect, w: CGFloat, h: CGFloat, usesLayout: Bool) -> some View {
        let p = pos(isLeft ? "lstick" : "rstick", landscape: isLandscape)
        return dynamicThumbstickZone(isLeft: isLeft, home: usesLayout ? CGPoint(x: p.x * w - zone.minX, y: p.y * h - zone.minY) : nil)
            .frame(width: zone.width, height: zone.height)
            .position(x: zone.midX, y: zone.midY)
            .opacity(usesLayout ? p.opacity : 1)
    }

    private func dynamicThumbstickZone(isLeft: Bool, home: CGPoint?) -> some View {
        let usesActions = isLeft
            ? dynamicSettings.leftThumbstickActionsEnabled
            : dynamicSettings.rightThumbstickActionsEnabled
        let actionController = isLeft
            ? activeTouchActionSession.left
            : activeTouchActionSession.right
        let visualRadius = CGFloat(dynamicSettings.thumbstickRadius)
        let areaScale = CGFloat(
            min(
                max(
                    isLeft
                        ? dynamicSettings.leftThumbstickAreaScale
                        : dynamicSettings.rightThumbstickAreaScale,
                    1
                ),
                5
            )
        )
        return DynamicThumbstickView(
            isLeft: isLeft,
            radius: visualRadius,
            maximumRadius: visualRadius * areaScale,
            deadZoneProgressRadius: isLeft ? visualRadius : nil,
            deadZone: CGFloat(dynamicSettings.deadZone),
            hapticsEnabled: dynamicSettings.activationHaptics,
            thumbstickOpacity: dynamicSettings.thumbstickOpacity,
            baseOpacity: dynamicSettings.baseOpacity,
            trailOpacity: dynamicSettings.trailOpacity,
            tapActionsEnabled: usesActions,
            maximumTapDuration: dynamicSettings.tapMaximumDuration,
            tapTravelTolerance: CGFloat(dynamicSettings.tapTravelTolerance),
            home: home,
            onVector: { vector in
                if isLeft {
                    bridge.setLeftStick(x: Float(vector.x), y: Float(vector.y))
                } else {
                    activeTouchActionSession.left.updateCameraMotion(vector, source: .thumbstick)
                    activeTouchActionSession.right.updateCameraMotion(vector, source: .thumbstick)
                    bridge.setRightStick(x: Float(vector.x), y: Float(vector.y))
                }
            },
            onInteractionBegan: { actionController.interactionBegan() },
            onInteractionActivity: { actionController.interactionActivity() },
            onInteractionTap: { actionController.interactionTapped() },
            onInteractionEnded: { actionController.interactionEnded() },
            onAnyTap: { NotificationCenter.default.post(name: gameplaySurfaceTapNotification, object: nil) }
        )
    }

    private func configureAuxiliaryInputs() {
        swipeInput.bridge = bridge
        gyroscopeInput.bridge = bridge
        swipeInput.onCameraMotion = { motion in
            activeTouchActionSession.left.updateCameraMotion(motion, source: .swipe)
            activeTouchActionSession.right.updateCameraMotion(motion, source: .swipe)
        }
        gyroscopeInput.onCameraMotion = { motion in
            activeTouchActionSession.left.updateCameraMotion(motion, source: .gyroscope)
            activeTouchActionSession.right.updateCameraMotion(motion, source: .gyroscope)
        }
        if useSwipe {
            swipeInput.start()
        } else {
            swipeInput.stop()
        }
        gyroscopeInput.setEnabled(useGyro)
    }

    private func stopAuxiliaryInputs() {
        swipeInput.stop()
        gyroscopeInput.stop()
        swipeInput.onCameraMotion = nil
        gyroscopeInput.onCameraMotion = nil
        activeTouchActionSession.reset()
        bridge.resetVirtualPadAnalogInput()
    }

    private func resetDynamicInputs() {
        activeTouchActionSession.reset()
        bridge.resetVirtualPadAnalogInput()
        inputSessionGeneration &+= 1
    }

    private func cancelActiveInputSession() {
        stopAuxiliaryInputs()
        inputSessionGeneration &+= 1
    }

    // MARK: - Landscape: overlay on game screen
    @ViewBuilder
    func landscapeLayout(w: CGFloat, h: CGFloat) -> some View {
        ZStack {
            if let fullSkin = ControllerAsset.gameplayFullSkinImage(descriptor: effectiveSkinDescriptor, isLandscape: true) {
                Image(uiImage: fullSkin)
                    .resizable()
                    .interpolation(.high)
                    .antialiased(true)
                    .scaledToFill()
                    .frame(width: w, height: h)
                    .clipped()
                    .allowsHitTesting(false)
            }

            dynamicInputZones(w: w, h: h, usesLayoutZones: true)

            placedDPad(landscape: true, areaW: w, areaH: h)

            // The combo surface needs all four face buttons visible; otherwise each button stands alone.
            if settings.controller.faceComboZonesEnabled,
               isVisible("triangle") && isVisible("cross") && isVisible("square") && isVisible("circle") {
                placedCompositeFaceButtons(landscape: true, areaW: w, areaH: h)
            } else {
                let actionSz = VirtualPadButtonOffset.actionButtonSize
                if isVisible("triangle") {
                    placedPSButton(id: "triangle", sym: "△", clr: .green, sz: actionSz, btn: .triangle, landscape: true, areaW: w, areaH: h)
                }
                if isVisible("cross") {
                    placedPSButton(id: "cross", sym: "✕", clr: .blue, sz: actionSz, btn: .cross, landscape: true, areaW: w, areaH: h)
                }
                if isVisible("square") {
                    placedPSButton(id: "square", sym: "□", clr: .pink, sz: actionSz, btn: .square, landscape: true, areaW: w, areaH: h)
                }
                if isVisible("circle") {
                    placedPSButton(id: "circle", sym: "○", clr: .red, sz: actionSz, btn: .circle, landscape: true, areaW: w, areaH: h)
                }
            }

            if isVisible("l2") {
                placedPadButton(id: "l2", label: "L2", w: 130, h: 44, btn: .L2, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("l1") {
                placedPadButton(id: "l1", label: "L1", w: 120, h: 32, btn: .L1, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("r2") {
                placedPadButton(id: "r2", label: "R2", w: 130, h: 44, btn: .R2, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("r1") {
                placedPadButton(id: "r1", label: "R1", w: 120, h: 32, btn: .R1, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("select") {
                placedPadButton(id: "select", label: "SEL", w: 40, h: 22, btn: .select, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("start") {
                placedPadButton(id: "start", label: "START", w: 48, h: 22, btn: .start, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("lstick") {
                placedStick(id: "lstick", isLeft: true, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("rstick") {
                placedStick(id: "rstick", isLeft: false, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("l3") {
                placedPadButton(id: "l3", label: "L3", w: 36, h: 36, btn: .L3, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("r3") {
                placedPadButton(id: "r3", label: "R3", w: 36, h: 36, btn: .R3, landscape: true, areaW: w, areaH: h)
            }
            if isVisible("pressure") {
                placedPadButton(id: "pressure", label: "P½", w: 36, h: 36, btn: .pressure, landscape: true, areaW: w, areaH: h)
            }
        }
    }

    // MARK: - Portrait: controller fills its given area
    @ViewBuilder
    func portraitLayout(w: CGFloat, h: CGFloat) -> some View {
        ZStack {
            if let fullSkin = ControllerAsset.gameplayFullSkinImage(descriptor: effectiveSkinDescriptor, isLandscape: false) {
                Image(uiImage: fullSkin)
                    .resizable()
                    .interpolation(.high)
                    .antialiased(true)
                    .scaledToFill()
                    .frame(width: w, height: h)
                    .clipped()
                    .allowsHitTesting(false)
            }

            dynamicInputZones(w: w, h: h, usesLayoutZones: true)

            GeometryReader { cGeo in
                let cW = cGeo.size.width
                let cH = cGeo.size.height

                if isVisible("l2") {
                    placedPadButton(id: "l2", label: "L2", w: 110, h: 40, btn: .L2, landscape: false, areaW: cW, areaH: cH)
                }
                if isVisible("l1") {
                    placedPadButton(id: "l1", label: "L1", w: 100, h: 30, btn: .L1, landscape: false, areaW: cW, areaH: cH)
                }
                if isVisible("r2") {
                    placedPadButton(id: "r2", label: "R2", w: 110, h: 40, btn: .R2, landscape: false, areaW: cW, areaH: cH)
                }
                if isVisible("r1") {
                    placedPadButton(id: "r1", label: "R1", w: 100, h: 30, btn: .R1, landscape: false, areaW: cW, areaH: cH)
                        // Above the face buttons' combo surface, which can reach into it.
                        .zIndex(layoutSnapshot.r1StandsClear(size: cGeo.size, analogStickScale: CGFloat(settings.controller.analogStickScale)) ? 1 : 0)
                }
                if isVisible("select") {
                    placedPadButton(id: "select", label: "SEL", w: 42, h: 22, btn: .select, landscape: false, areaW: cW, areaH: cH)
                }
                if isVisible("start") {
                    placedPadButton(id: "start", label: "START", w: 48, h: 22, btn: .start, landscape: false, areaW: cW, areaH: cH)
                }

                placedDPad(landscape: false, areaW: cW, areaH: cH)

                // The combo surface needs all four face buttons visible; otherwise each button stands alone.
                if settings.controller.faceComboZonesEnabled,
                   isVisible("triangle") && isVisible("cross") && isVisible("square") && isVisible("circle") {
                    placedCompositeFaceButtons(landscape: false, areaW: cW, areaH: cH)
                } else {
                    let actionSz = VirtualPadButtonOffset.actionButtonSize
                    if isVisible("triangle") {
                        placedPSButton(id: "triangle", sym: "△", clr: .green, sz: actionSz, btn: .triangle, landscape: false, areaW: cW, areaH: cH)
                    }
                    if isVisible("cross") {
                        placedPSButton(id: "cross", sym: "✕", clr: .blue, sz: actionSz, btn: .cross, landscape: false, areaW: cW, areaH: cH)
                    }
                    if isVisible("square") {
                        placedPSButton(id: "square", sym: "□", clr: .pink, sz: actionSz, btn: .square, landscape: false, areaW: cW, areaH: cH)
                    }
                    if isVisible("circle") {
                        placedPSButton(id: "circle", sym: "○", clr: .red, sz: actionSz, btn: .circle, landscape: false, areaW: cW, areaH: cH)
                    }
                }

                if isVisible("lstick") {
                    placedStick(id: "lstick", isLeft: true, landscape: false, areaW: cW, areaH: cH)
                }
                if isVisible("rstick") {
                    placedStick(id: "rstick", isLeft: false, landscape: false, areaW: cW, areaH: cH)
                }
                if isVisible("l3") {
                    placedPadButton(id: "l3", label: "L3", w: 36, h: 36, btn: .L3, landscape: false, areaW: cW, areaH: cH)
                }
                if isVisible("r3") {
                    placedPadButton(id: "r3", label: "R3", w: 36, h: 36, btn: .R3, landscape: false, areaW: cW, areaH: cH)
                }
                if isVisible("pressure") {
                    placedPadButton(id: "pressure", label: "P½", w: 36, h: 36, btn: .pressure, landscape: false, areaW: cW, areaH: cH)
                }
            }
        }
    }
}

/// A floating stick has no knob at rest, so replay draws its position at the configured home.
private struct MacroFloatingStickPlaybackArtwork: View {
    @Environment(\.macroPlaybackArtwork) private var playback
    let size: CGSize
    let left: PadGroupPosition?
    let right: PadGroupPosition?

    var body: some View {
        if let axes = playback?.displayedMacroSticks {
            ForEach(PadMacroJoystick.allCases) { joystick in
                if let position = joystick == .left ? left : right {
                    let axis = joystick.axes(in: axes)
                    if axis != 0x7f7f {
                        ZStack {
                            Circle().strokeBorder(.white.opacity(0.48), lineWidth: 1)
                                .frame(width: 55, height: 55)
                            Circle().fill(.cyan.opacity(0.70))
                                .frame(width: 22, height: 22)
                                .offset(x: CGFloat(Int(axis & 255) - 127) / 128 * 16,
                                        y: CGFloat(Int(axis >> 8) - 127) / 128 * 16)
                        }
                        .position(x: position.x * size.width, y: position.y * size.height)
                    }
                }
            }
        }
    }
}

/// Use the actual left knob, even when a floating stick replaces it on screen.
struct PadFunctionIcon: View {
    var function: PadFunction? = nil
    var customSymbol: String? = nil
    let descriptor: VPadSkinDescriptor
    var knob: UIImage?
    @State private var appearance = SettingsStore.shared.controller

    private var usesText: Bool { function == .eePlus || function == .eeMinus || function == .turbo }

    var body: some View {
        let image = knob ?? ControllerAsset.image(
            named: ControllerAsset.analogStickFileName(isLeft: true, descriptor: descriptor),
            descriptor: descriptor
        )
        ZStack {
            Group {
                if let image { Image(uiImage: image).resizable().scaledToFit() }
                else { Circle().fill(.thinMaterial).overlay { Circle().strokeBorder(.primary.opacity(0.35)) } }
            }
            .opacity(1 - Double(min(max(appearance.functionIconTransparency, 0), 1)))
            Group {
                switch function {
                case .eePlus, .eeMinus: Text(verbatim: function?.label ?? "")
                case .turbo: Text(verbatim: "10×")
                default: Image(systemName: customSymbol ?? function?.icon ?? "play.fill")
                }
            }
                .font(.system(size: 15, weight: .bold, design: .rounded))
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(Double(min(max(appearance.functionShadow, 0), 1))), radius: 1.5, y: 0.5)
                .shadow(color: .black.opacity(Double(min(max(appearance.functionShadow, 0), 1)) * 0.6), radius: 1)
                .opacity(1 - Double(min(max(usesText ? appearance.functionTextTransparency : appearance.functionIconTransparency, 0), 1)))
        }
        .allowsHitTesting(false)
    }
}

private struct PadFunctionStyle: ButtonStyle {
    @Environment(\.accessibilityReduceMotion) private var reduced
    let opacity: Double

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .scaleEffect(configuration.isPressed && !reduced ? 0.88 : 1)
            .brightness(configuration.isPressed ? 0.22 : 0)
            .opacity(configuration.isPressed ? 1 : opacity)
            .animation(reduced ? nil : .snappy(duration: 0.16), value: configuration.isPressed)
    }
}

private struct PadFunctionStrip: View {
    let controller: SettingsStore.Controller
    let size: CGSize
    let landscape: Bool
    let layout: PadLayoutSnapshot
    let descriptor: VPadSkinDescriptor
    let knob: UIImage?
    let perform: (PadFunction) -> Void
    let macroEdge: ((PadMacroButton, PadMacroButtonEdge) -> Void)?
    let macroButtons: [PadMacroButton]
    let testButtonID: UUID?

    var body: some View {
        ZStack {
            ForEach(PadFunction.selected(controller.functionButtonMask)) { function in
                shortcut(id: function.layoutID, title: SettingsStore.shared.localized(function.label),
                         artwork: PadFunctionIcon(function: function, descriptor: descriptor, knob: knob)) {
                    perform(function)
                }
            }
            if let macroEdge {
                ForEach(macroButtons) { button in
                    if layout.isControlVisible(button.layoutID) || button.id == testButtonID {
                        let p = layout.position(for: button.layoutID, landscape: landscape)
                        PadMacroTouchButton(button: button, position: p, descriptor: descriptor, knob: knob,
                                            opacity: Double(controller.padOpacity) * Double(p.opacity),
                                            isTest: button.id == testButtonID, haptics: controller.hapticFeedback,
                                            send: macroEdge)
                            .position(x: p.x * size.width, y: p.y * size.height)
                            .zIndex(button.id == testButtonID ? 1 : 0)
                    }
                }
            }
        }
        .frame(width: size.width, height: size.height)
    }

    @ViewBuilder
    private func shortcut(id: String, title: String, artwork: PadFunctionIcon, action: @escaping () -> Void) -> some View {
        if layout.isControlVisible(id) {
            let p = layout.position(for: id, landscape: landscape)
            Button {
                if controller.hapticFeedback { GameEventHaptics.shared.light.impactOccurred() }
                action()
            } label: {
                artwork
                    .frame(width: 39, height: 39)
                    .scaleEffect(x: p.scaleX, y: p.scaleY)
                    .frame(width: PadLayoutMetrics.touchLength(baseLength: 39, hitScale: p.hitScaleX),
                           height: PadLayoutMetrics.touchLength(baseLength: 39, hitScale: p.hitScaleY))
                    .contentShape(Rectangle())
            }
            .buttonStyle(PadFunctionStyle(opacity: Double(controller.padOpacity) * Double(p.opacity)))
            .accessibilityLabel(title)
            .position(x: p.x * size.width, y: p.y * size.height)
        }
    }
}

private struct PadMacroTouchButton: View {
    let button: PadMacroButton
    let position: PadGroupPosition
    let descriptor: VPadSkinDescriptor
    let knob: UIImage?
    let opacity: Double
    let isTest: Bool
    let haptics: Bool
    let send: (PadMacroButton, PadMacroButtonEdge) -> Void
    @State private var pressed = false

    var body: some View {
        UIKitPadPressSurface(onPress: { down in
            pressed = down
            if down && haptics { GameEventHaptics.shared.light.impactOccurred() }
            send(button, down ? .down : .up)
        }, onCancel: {
            pressed = false
            send(button, .cancel)
        }) {
            PadFunctionIcon(customSymbol: button.symbol, descriptor: descriptor, knob: knob)
                .frame(width: 39, height: 39)
                .overlay {
                    if isTest { Circle().strokeBorder(.cyan, lineWidth: 2) }
                }
                .scaleEffect(x: position.scaleX * (pressed ? 0.88 : 1), y: position.scaleY * (pressed ? 0.88 : 1))
                .opacity(pressed || isTest ? 1 : opacity)
                .allowsHitTesting(false)
        }
        .frame(width: PadLayoutMetrics.touchLength(baseLength: 39, hitScale: position.hitScaleX),
               height: PadLayoutMetrics.touchLength(baseLength: 39, hitScale: position.hitScaleY))
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(isTest ? "Test Button: \(button.title)" : button.title)
        .accessibilityAddTraits(.isButton)
        .accessibilityAction { send(button, .activate) }
        .onDisappear { send(button, .cancel) }
    }
}
